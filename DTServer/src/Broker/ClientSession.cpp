#include "Broker/ClientSession.h"

#include <cassert>

#include <algorithm>
#include <limits>

#include "Broker/Codec.h"
#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        bool tooLarge(ProtocolVersion Version, const std::optional<std::uint32_t> &MaxPacketSize, const Message &Item,
                      QoS Qos)
        {
            if (!MaxPacketSize)
                return false;
            const auto Len = publishEncodedLen(Version, Item.Topic ? Item.Topic->size() : 0, Item.Payload.size(), Qos);
            return !Len || static_cast<std::uint64_t>(*Len) > static_cast<std::uint64_t>(*MaxPacketSize);
        }

        std::int64_t saturatingAdd(std::int64_t A, std::int64_t B)
        {
            if (B > 0 && A > std::numeric_limits<std::int64_t>::max() - B)
                return std::numeric_limits<std::int64_t>::max();
            if (B < 0 && A < std::numeric_limits<std::int64_t>::min() - B)
                return std::numeric_limits<std::int64_t>::min();
            return A + B;
        }
    }

    StoredEntry ClientSession::Entry::stored() const
    {
        StoredEntry Result;
        Result.Seq = Seq;
        Result.PacketId = PacketId;
        Result.EntryQos = Qos;
        Result.PubrecReceived = State == EntryState::PubrecReceived;
        Result.EntryOrigin = Item.MessageOrigin;
        Result.Topic = Item.Topic;
        Result.Payload = Item.Payload;
        Result.ReceivedAtMs = Item.ReceivedAtMs;
        return Result;
    }

    ClientSession::ClientSession(SessionId Id, std::string ClientId, std::optional<std::string> Username,
                                 SessionLimits Limits, std::shared_ptr<SessionStore> Persist)
        : Id(Id), ClientId(std::move(ClientId)), Username(std::move(Username)), Limits(Limits), Persist(std::move(Persist))
    {
    }

    std::shared_ptr<ClientSession> ClientSession::restore(SessionSnapshot Snapshot, SessionLimits Limits,
                                                          std::shared_ptr<SessionStore> Persist, std::int64_t NowMs)
    {
        auto Session = std::make_shared<ClientSession>(Snapshot.Id, std::move(Snapshot.ClientId),
                                                       std::move(Snapshot.Username), Limits, std::move(Persist));
        Session->Version = Snapshot.Version;
        Session->ExpirySeconds = Snapshot.ExpirySeconds;
        Session->DisconnectedAtMs = Snapshot.DisconnectedAtMs.value_or(NowMs);
        Session->InDb = true;
        for (StoredEntry &Stored : Snapshot.Outbound)
        {
            const std::uint64_t Next = Stored.Seq == std::numeric_limits<std::uint64_t>::max() ? Stored.Seq : Stored.Seq + 1;
            Session->NextSeq = std::max(Session->NextSeq, Next);
            Session->Ids[Stored.PacketId] = Stored.Seq;
            Session->QueuedBytes += (Stored.Topic ? Stored.Topic->size() : 0) + Stored.Payload.size();
            const bool Pubrec = Stored.PubrecReceived && Stored.EntryQos == QoS::ExactlyOnce;
            if (Pubrec)
                ++Session->InFlightCount;
            Entry Restored;
            Restored.Seq = Stored.Seq;
            Restored.PacketId = Stored.PacketId;
            Restored.Qos = Stored.EntryQos;
            Restored.State = Pubrec ? EntryState::PubrecReceived : EntryState::Queued;
            Restored.Dup = true;
            Restored.Item.MessageOrigin = Stored.EntryOrigin;
            Restored.Item.Topic = std::move(Stored.Topic);
            Restored.Item.Payload = std::move(Stored.Payload);
            Restored.Item.ReceivedAtMs = Stored.ReceivedAtMs;
            Session->Queue.push_back(std::move(Restored));
        }
        std::stable_sort(Session->Queue.begin(), Session->Queue.end(),
                         [](const Entry &A, const Entry &B) { return A.Seq < B.Seq; });
        Session->InboundQos2.insert(Snapshot.InboundQos2.begin(), Snapshot.InboundQos2.end());
        return Session;
    }

    // --- durable copy ---

    bool ClientSession::submit(Op Change)
    {
        if (Persist && !Closed && ExpirySeconds > 0 && InDb)
        {
            Persist->submit(std::move(Change));
            return true;
        }
        return false;
    }

    bool ClientSession::persistOp(Op Change)
    {
        Thread.check("ClientSession::persistOp");
        return submit(std::move(Change));
    }

    SessionSnapshot ClientSession::snapshot(const SubscriptionStore &Subscriptions) const
    {
        SessionSnapshot Result;
        Result.Id = Id;
        Result.ClientId = ClientId;
        Result.Username = Username;
        Result.Version = Version;
        Result.ExpirySeconds = ExpirySeconds;
        Result.DisconnectedAtMs = DisconnectedAtMs;
        for (const SubscriptionInfo &Info : Subscriptions.subscriptionsOf(Id))
            Result.Subscriptions.push_back({Info.Filter, Info.Granted, Info.NoLocal});
        for (const Entry &E : Queue)
            Result.Outbound.push_back(E.stored());
        Result.InboundQos2.assign(InboundQos2.begin(), InboundQos2.end());
        std::sort(Result.InboundQos2.begin(), Result.InboundQos2.end());
        return Result;
    }

    // --- connection ---

    bool ClientSession::current(std::uint64_t ConnId) const
    {
        return !Closed && Connection && Connection->Id == ConnId;
    }

    bool ClientSession::attach(AttachParams Params, const SubscriptionStore &Subscriptions)
    {
        Thread.check("ClientSession::attach");
        // start(), pump() and deliver() dereference the connection's SessionOut
        assert(Params.Out != nullptr && "ClientSession::attach needs a SessionOut");
        if (!Params.Out)
            return false;
        if (Connection)
        {
            auto Old = std::move(*Connection);
            Connection.reset();
            if (Old.Out)
                Old.Out->kick(KickReason::TakenOver);
        }
        Connection = Conn{Params.ConnId, std::move(Params.Out)};
        Started = false;
        Version = Params.Version;
        ReceiveMaximum = std::max<std::uint16_t>(Params.ReceiveMaximum, 1);
        MaxPacketSize = Params.MaximumPacketSize;
        ExpirySeconds = Params.ExpirySeconds;
        DisconnectedAtMs.reset();
        requeueSent();

        if (!Persist)
            return false;
        if (ExpirySeconds > 0 && !InDb)
        {
            Persist->submit(PutSession{snapshot(Subscriptions)});
            InDb = true;
            return true;
        }
        if (ExpirySeconds > 0)
        {
            Persist->submit(UpdateSession{Id, ExpirySeconds, std::nullopt});
            return true;
        }
        if (InDb)
        {
            Persist->submit(DeleteSession{Id});
            InDb = false;
            return true;
        }
        return false;
    }

    bool ClientSession::start(std::uint64_t ConnId)
    {
        Thread.check("ClientSession::start");
        if (!current(ConnId))
            return false;
        Started = true;
        const auto Out = Connection->Out;
        for (const Entry &E : Queue)
        {
            if (E.State == EntryState::PubrecReceived)
            {
                // already durable, so no barrier; the packet goes out before any PUBLISH
                Out->sendControl(encodePubrel(Version, E.PacketId, 0));
            }
        }
        pump();
        return true;
    }

    Detached ClientSession::detach(std::uint64_t ConnId, std::int64_t NowMs)
    {
        Thread.check("ClientSession::detach");
        if (!current(ConnId))
            return Detached::Stale;
        Connection.reset();
        Started = false;
        DisconnectedAtMs = NowMs;
        requeueSent();
        if (ExpirySeconds == 0)
        {
            closeLocked();
            return Detached::Destroyed;
        }
        submit(UpdateSession{Id, ExpirySeconds, NowMs});
        return Detached::Kept;
    }

    void ClientSession::destroy()
    {
        Thread.check("ClientSession::destroy");
        closeLocked();
    }

    void ClientSession::closeLocked()
    {
        if (Closed)
            return;
        Closed = true;
        Started = false;
        if (Connection)
        {
            auto Old = std::move(*Connection);
            Connection.reset();
            if (Old.Out)
                Old.Out->kick(KickReason::TakenOver);
        }
        if (InDb)
        {
            if (Persist)
                Persist->submit(DeleteSession{Id});
            InDb = false;
        }
        Queue.clear();
        Ids.clear();
        InboundQos2.clear();
        QueuedBytes = 0;
        InFlightCount = 0;
    }

    void ClientSession::requeueSent()
    {
        for (Entry &E : Queue)
        {
            if (E.State == EntryState::Sent)
            {
                E.State = EntryState::Queued;
                E.Dup = true;
                --InFlightCount;
            }
        }
    }

    bool ClientSession::applyDisconnectExpiry(std::uint64_t ConnId, std::uint32_t Requested, std::uint32_t MaxSeconds)
    {
        Thread.check("ClientSession::applyDisconnectExpiry");
        if (!current(ConnId))
            return true;
        if (ExpirySeconds == 0 && Requested != 0)
            return false;
        ExpirySeconds = std::min(Requested, MaxSeconds);
        return true;
    }

    bool ClientSession::isCurrent(std::uint64_t ConnId) const
    {
        Thread.check("ClientSession::isCurrent");
        return current(ConnId);
    }

    bool ClientSession::isExpired(std::int64_t NowMs) const
    {
        Thread.check("ClientSession::isExpired");
        if (DisconnectedAtMs && !Connection && !Closed)
            return NowMs >= saturatingAdd(*DisconnectedAtMs, static_cast<std::int64_t>(ExpirySeconds) * 1000);
        return false;
    }

    bool ClientSession::isPersistent() const
    {
        Thread.check("ClientSession::isPersistent");
        return !Closed && ExpirySeconds > 0;
    }

    bool ClientSession::isClosed() const
    {
        Thread.check("ClientSession::isClosed");
        return Closed;
    }

    // --- delivery to the client ---

    bool ClientSession::deliver(const Message &Item, QoS Qos)
    {
        Thread.check("ClientSession::deliver");
        if (Closed)
            return false;
        if (Qos == QoS::AtMostOnce)
        {
            if (Started && Connection)
            {
                // the client's Maximum Packet Size binds QoS 0 as well (MQTT 5, 3.1.2.11.4)
                if (!tooLarge(Version, MaxPacketSize, Item, Qos))
                    Connection->Out->offerPublish(Item);
            }
            return false;
        }
        // Messages of the server itself (initial values, registration requests) are not kept for a client that is not
        // there: nothing is retained, so a session that stays away would replay outdated values. Skipped silently: not
        // queued, no store op, not a drop. What was queued while the client was connected stays.
        if (Item.MessageOrigin == Origin::Server && !Connection)
            return false;
        if (Connection && tooLarge(Version, MaxPacketSize, Item, Qos))
        {
            DT_LOG_DEBUG() << "session " << Id << " message dropped: larger than the maximum packet size of the client (topic "
                           << Item.topicView() << ")";
            return false;
        }
        const std::size_t Size = messageSize(Item);
        if (QueuedBytes + Size > Limits.MaxBytes || Queue.size() >= Limits.MaxQueued)
        {
            // A full queue says nothing about the socket (small Receive Maximum, a backlog from an earlier connection),
            // so the client is not kicked: the message is dropped and counted.
            ++DroppedCount;
            if (!DropWarned)
            {
                DropWarned = true;
                DT_LOG_WARN() << "queue of the session is full: messages for it are dropped until the client acknowledges "
                                 "some (further drops of this episode are logged at debug level) session="
                              << Id << " client_id=" << ClientId << " connected=" << (Connection ? "true" : "false")
                              << " queued=" << Queue.size() << " queued_bytes=" << QueuedBytes
                              << " max_queued_messages=" << Limits.MaxQueued << " max_pending_send_bytes=" << Limits.MaxBytes
                              << " topic=" << Item.topicView();
            }
            else
            {
                DT_LOG_DEBUG() << "session " << Id << " message dropped: queue of the session is full (topic "
                               << Item.topicView() << ", online " << (Connection ? "true" : "false") << ")";
            }
            return false;
        }
        DropWarned = false;
        const std::uint16_t PacketId = allocatePacketId();
        const std::uint64_t Seq = NextSeq++;
        QueuedBytes += Size;
        Ids[PacketId] = Seq;
        Entry E;
        E.Seq = Seq;
        E.PacketId = PacketId;
        E.Qos = Qos;
        E.State = EntryState::Queued;
        E.Dup = false;
        E.Item = Item;
        StoredEntry Stored = E.stored();
        Queue.push_back(std::move(E));
        const bool Submitted = submit(Enqueue{Id, std::move(Stored)});
        pump();
        return Submitted;
    }

    std::uint16_t ClientSession::allocatePacketId()
    {
        for (;;)
        {
            NextPacketId = NextPacketId == std::numeric_limits<std::uint16_t>::max() ? 1 : static_cast<std::uint16_t>(NextPacketId + 1);
            if (!Ids.contains(NextPacketId))
                return NextPacketId;
        }
    }

    void ClientSession::pump()
    {
        if (!Started || !Connection)
            return;
        const std::shared_ptr<SessionOut> Out = Connection->Out;
        const std::size_t Window = ReceiveMaximum;
        std::size_t I = 0;
        while (InFlightCount < Window && I < Queue.size())
        {
            Entry &E = Queue[I];
            if (E.State != EntryState::Queued)
            {
                ++I;
                continue;
            }
            if (tooLarge(Version, MaxPacketSize, E.Item, E.Qos))
            {
                DT_LOG_DEBUG() << "session " << Id << " message dropped: larger than the maximum packet size of the client (topic "
                               << E.Item.topicView() << ")";
                removeAt(I);
                continue;
            }
            if (!Out->sendPublish(E.Item, E.Qos, E.PacketId, E.Dup))
                return;
            E.State = EntryState::Sent;
            ++InFlightCount;
            ++I;
        }
    }

    std::size_t ClientSession::find(std::uint16_t PacketId) const
    {
        const auto It = Ids.find(PacketId);
        if (It == Ids.end())
            return NotFound;
        const std::uint64_t Seq = It->second;
        const auto Pos = std::lower_bound(Queue.begin(), Queue.end(), Seq, [](const Entry &E, std::uint64_t Value) { return E.Seq < Value; });
        if (Pos == Queue.end() || Pos->Seq != Seq)
            return NotFound;
        return static_cast<std::size_t>(Pos - Queue.begin());
    }

    void ClientSession::removeAt(std::size_t Index)
    {
        if (Index >= Queue.size())
            return;
        const Entry Removed = std::move(Queue[Index]);
        Queue.erase(Queue.begin() + static_cast<std::ptrdiff_t>(Index));
        QueuedBytes -= messageSize(Removed.Item);
        Ids.erase(Removed.PacketId);
        if (Removed.State != EntryState::Queued)
            --InFlightCount;
        submit(DeleteOutbound{Id, Removed.Seq});
    }

    void ClientSession::onPuback(std::uint64_t ConnId, std::uint16_t PacketId)
    {
        Thread.check("ClientSession::onPuback");
        if (!current(ConnId))
            return;
        const std::size_t I = find(PacketId);
        if (I != NotFound)
        {
            const Entry &E = Queue[I];
            if (E.Qos == QoS::AtLeastOnce && E.State == EntryState::Sent)
            {
                removeAt(I);
                pump();
            }
        }
    }

    PubrecAction ClientSession::onPubrec(std::uint64_t ConnId, std::uint16_t PacketId, std::uint8_t Reason)
    {
        Thread.check("ClientSession::onPubrec");
        const PubrecAction Unknown = PubrecAction::release(Version == ProtocolVersion::V5 ? PubackReason::PacketIdentifierNotFound : 0, false);
        if (!current(ConnId))
            return PubrecAction::done();
        const std::size_t I = find(PacketId);
        if (I == NotFound)
            return Unknown;
        Entry &E = Queue[I];
        if (E.Qos != QoS::ExactlyOnce || E.State == EntryState::Queued)
            return Unknown;
        if (Reason >= 0x80)
        {
            // MQTT 5: the client refuses the message, the handshake ends here
            removeAt(I);
            pump();
            return PubrecAction::done();
        }
        if (E.State == EntryState::PubrecReceived)
        {
            // PUBREC repeated: the PUBREL may have been lost, send it again
            return PubrecAction::release(0, false);
        }
        E.State = EntryState::PubrecReceived;
        const std::uint64_t Seq = E.Seq;
        const bool Durable = submit(OutboundPubrec{Id, Seq});
        return PubrecAction::release(0, Durable);
    }

    void ClientSession::onPubcomp(std::uint64_t ConnId, std::uint16_t PacketId)
    {
        Thread.check("ClientSession::onPubcomp");
        if (!current(ConnId))
            return;
        const std::size_t I = find(PacketId);
        if (I != NotFound && Queue[I].State == EntryState::PubrecReceived)
        {
            removeAt(I);
            pump();
        }
    }

    // --- QoS 2 from the client ---

    Inbound ClientSession::inboundBegin(std::uint64_t ConnId, std::uint16_t PacketId, std::optional<std::size_t> MaxAwaiting)
    {
        Thread.check("ClientSession::inboundBegin");
        if (!current(ConnId))
            return Inbound::Stale;
        if (InboundQos2.contains(PacketId))
            return Inbound::Duplicate;
        if (MaxAwaiting && InboundQos2.size() >= *MaxAwaiting)
            return Inbound::Exceeded;
        InboundQos2.insert(PacketId);
        return Inbound::New;
    }

    bool ClientSession::inboundPersist(std::uint16_t PacketId)
    {
        Thread.check("ClientSession::inboundPersist");
        return InboundQos2.contains(PacketId) && submit(AddInbound{Id, PacketId});
    }

    InboundRelease ClientSession::inboundRelease(std::uint64_t ConnId, std::uint16_t PacketId)
    {
        Thread.check("ClientSession::inboundRelease");
        if (!current(ConnId) || InboundQos2.erase(PacketId) == 0)
            return {false, false};
        const bool Submitted = submit(RemoveInbound{Id, PacketId});
        return {true, Submitted};
    }

    // --- introspection ---

    std::uint64_t ClientSession::dropped() const
    {
        Thread.check("ClientSession::dropped");
        return DroppedCount;
    }

    std::size_t ClientSession::queueLen() const
    {
        Thread.check("ClientSession::queueLen");
        return Queue.size();
    }

    std::size_t ClientSession::queuedBytes() const
    {
        Thread.check("ClientSession::queuedBytes");
        return QueuedBytes;
    }

    std::size_t ClientSession::inFlight() const
    {
        Thread.check("ClientSession::inFlight");
        return InFlightCount;
    }

    std::vector<EntryInfo> ClientSession::entries() const
    {
        Thread.check("ClientSession::entries");
        std::vector<EntryInfo> Result;
        Result.reserve(Queue.size());
        for (const Entry &E : Queue)
            Result.push_back({E.PacketId, E.State, E.Dup});
        return Result;
    }

    std::vector<std::uint16_t> ClientSession::inboundIds() const
    {
        Thread.check("ClientSession::inboundIds");
        std::vector<std::uint16_t> Result(InboundQos2.begin(), InboundQos2.end());
        std::sort(Result.begin(), Result.end());
        return Result;
    }

    std::uint32_t ClientSession::expirySeconds() const
    {
        Thread.check("ClientSession::expirySeconds");
        return ExpirySeconds;
    }

    bool ClientSession::dropWarned() const
    {
        Thread.check("ClientSession::dropWarned");
        return DropWarned;
    }
}
