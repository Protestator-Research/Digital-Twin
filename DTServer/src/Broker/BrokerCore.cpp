#include "Broker/BrokerCore.h"

#include <algorithm>
#include <limits>

#include <boost/system/error_code.hpp>

#include "Broker/Topic.h"
#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        BrokerLimits normalized(BrokerLimits Limits)
        {
            // 0 is not a legal Receive Maximum (the CONNACK would announce it)
            Limits.ReceiveMaximum = std::max<std::uint16_t>(Limits.ReceiveMaximum, 1);
            return Limits;
        }

        bool startsWith(std::string_view Text, std::string_view Prefix)
        {
            return Text.size() >= Prefix.size() && Text.substr(0, Prefix.size()) == Prefix;
        }
    }

    BrokerCore::BrokerCore(boost::asio::any_io_executor Executor, BrokerCoreOptions &Options)
        : Limits(normalized(Options.Limits)),
          Protocol(Options.Protocol),
          EnforceSessionOwner(Options.EnforceSessionOwner),
          Persist(std::move(Options.Store)),
          Tracker(ConnectionTracker::create(Options.Limits.MaxConnections, Options.Limits.MaxConnectionsPerIp)),
          Executor(Executor),
          Clock(Options.Clock ? std::move(Options.Clock) : std::function<std::int64_t()>([] { return nowUnixMs(); })),
          SweepInterval(Options.SweepInterval),
          SessionLimitsValue(Limits),
          SweepTimer(Executor)
    {
        SessionId NextId = 1;
        const std::int64_t Now = Clock();
        for (SessionSnapshot &Snapshot : Options.Initial)
        {
            // the limit may have been lowered since the session was stored
            Snapshot.ExpirySeconds = std::min(Snapshot.ExpirySeconds, Limits.SessionExpiryMaxSeconds);
            NextId = std::max(NextId, Snapshot.Id == std::numeric_limits<SessionId>::max() ? Snapshot.Id : Snapshot.Id + 1);
            for (const StoredSubscription &Sub : Snapshot.Subscriptions)
                Subscriptions.addSubscription(Snapshot.Id, Sub.Filter, std::numeric_limits<std::size_t>::max(), Sub.GrantedQos,
                                              Sub.NoLocal);
            const SessionId Id = Snapshot.Id;
            auto Session = ClientSession::restore(std::move(Snapshot), SessionLimitsValue, Persist, Now);
            ByClientId[Session->ClientId] = Id;
            ById[Id] = std::move(Session);
        }
        NextSessionId.store(NextId);
    }

    std::shared_ptr<BrokerCore> BrokerCore::create(boost::asio::any_io_executor Executor, BrokerCoreOptions Options)
    {
        std::shared_ptr<BrokerCore> Core(new BrokerCore(Executor, Options));
        std::weak_ptr<BrokerCore> Weak = Core;
        Core->Bus = std::make_shared<BrokerHub>(Core->Limits, Core->Protocol, Executor, [Weak](Message Item) {
            if (auto Locked = Weak.lock())
                Locked->dispatch(std::move(Item), std::nullopt, ServerPublishQos);
        });
        return Core;
    }

    SessionId BrokerCore::nextSessionId()
    {
        return NextSessionId.fetch_add(1, std::memory_order_relaxed);
    }

    std::uint64_t BrokerCore::nextConnId()
    {
        return NextConnId.fetch_add(1, std::memory_order_relaxed);
    }

    void BrokerCore::close()
    {
        Thread.check("BrokerCore::close");
        Closed.store(true, std::memory_order_seq_cst);
        Bus->close();
    }

    BrokerCore::~BrokerCore()
    {
        // subscribers of the hub see the end of the stream when the core dies without close() (Rust drops the senders)
        if (Bus)
            Bus->close();
    }

    void BrokerCore::shutdown()
    {
        close();
        stopSweeper();
    }

    bool BrokerCore::dispatch(Message Item, std::optional<SessionId> Publisher, QoS Qos)
    {
        Thread.check("BrokerCore::dispatch");
        Bus->offer(Item);
        const auto Targets = Subscriptions.targetsFrom(Item.topicView(), Publisher);
        if (Targets.empty())
            return false;
        bool QueuedDurably = false;
        for (const auto &[Id, Granted] : Targets)
        {
            if (const auto It = ById.find(Id); It != ById.end())
                QueuedDurably |= It->second->deliver(Item, minQos(Qos, Granted));
        }
        return QueuedDurably;
    }

    AttachResult BrokerCore::attach(AttachRequest Request)
    {
        Thread.check("BrokerCore::attach");
        AttachResult Result;
        const std::int64_t Now = Clock();
        std::shared_ptr<ClientSession> Existing;
        if (const auto It = ByClientId.find(std::string(Request.ClientId)); It != ByClientId.end())
        {
            if (const auto Found = ById.find(It->second); Found != ById.end())
                Existing = Found->second;
        }
        // An expired session is as good as gone, whoever asks. One that ends with its connection (expiry 0) is never
        // resumed: it is only still here because its connection has not been cleaned up yet.
        const bool Expired = Existing && Existing->isExpired(Now);
        if (Existing && !Expired && EnforceSessionOwner)
        {
            // A session belongs to the user that created it. Whether the client asks for a clean start does not matter:
            // it must not be able to destroy the session of somebody else either.
            const bool SameUser = Existing->Username.has_value() == Request.Username.has_value() &&
                                  (!Request.Username || *Existing->Username == *Request.Username);
            if (!SameUser)
            {
                Result.Error = AttachError::IdentifierRejected;
                return Result;
            }
        }
        const bool Replace = Existing && (Request.Clean || Expired || !Existing->isPersistent());
        if ((!Existing || Replace) && Request.ExpirySeconds > 0)
        {
            std::size_t Persistent = static_cast<std::size_t>(
                std::count_if(ById.begin(), ById.end(), [](const auto &Entry) { return Entry.second->isPersistent(); }));
            if (Replace && Existing->isPersistent())
            {
                // the new session takes the place of the old one
                --Persistent;
            }
            if (Persistent >= Limits.MaxPersistentSessions)
            {
                Result.Error = AttachError::QuotaExceeded;
                return Result;
            }
        }
        if (Replace)
        {
            removeLocked(Existing);
            Existing.reset();
        }
        const bool SessionPresent = Existing != nullptr;
        std::shared_ptr<ClientSession> Session = std::move(Existing);
        if (!Session)
        {
            const SessionId Id = nextSessionId();
            std::optional<std::string> Username;
            if (Request.Username)
                Username = std::string(*Request.Username);
            Session = std::make_shared<ClientSession>(Id, std::string(Request.ClientId), std::move(Username), SessionLimitsValue, Persist);
            ByClientId[std::string(Request.ClientId)] = Id;
            ById[Id] = Session;
        }
        AttachParams Params;
        Params.ConnId = Request.ConnId;
        Params.Out = std::move(Request.Out);
        Params.Version = Request.Version;
        Params.ExpirySeconds = Request.ExpirySeconds;
        Params.ReceiveMaximum = Request.ReceiveMaximum;
        Params.MaximumPacketSize = Request.MaximumPacketSize;
        const bool Submitted = Session->attach(std::move(Params), Subscriptions);
        Result.Value = Attached{std::move(Session), SessionPresent, Submitted};
        return Result;
    }

    void BrokerCore::detach(const std::shared_ptr<ClientSession> &Session, std::uint64_t ConnId)
    {
        Thread.check("BrokerCore::detach");
        if (Session->detach(ConnId, Clock()) == Detached::Destroyed)
            removeLocked(Session);
    }

    std::size_t BrokerCore::sweepExpired(std::int64_t NowMs)
    {
        Thread.check("BrokerCore::sweepExpired");
        std::vector<std::shared_ptr<ClientSession>> Expired;
        for (const auto &[Id, Session] : ById)
        {
            if (Session->isExpired(NowMs))
                Expired.push_back(Session);
        }
        for (const auto &Session : Expired)
        {
            DT_LOG_DEBUG() << "session " << Session->Id << " client_id=" << Session->ClientId << " expired";
            removeLocked(Session);
        }
        return Expired.size();
    }

    void BrokerCore::removeLocked(const std::shared_ptr<ClientSession> &SessionRef)
    {
        // a copy: erasing from ById may drop the last reference of the object SessionRef refers to
        const std::shared_ptr<ClientSession> Session = SessionRef;
        Session->destroy();
        Subscriptions.removeAll(Session->Id);
        ById.erase(Session->Id);
        if (const auto It = ByClientId.find(Session->ClientId); It != ByClientId.end() && It->second == Session->Id)
            ByClientId.erase(It);
    }

    void BrokerCore::startSweeper()
    {
        Thread.check("BrokerCore::startSweeper");
        if (SweeperRunning || isClosed())
            return;
        SweeperRunning = true;
        scheduleSweep();
    }

    void BrokerCore::stopSweeper()
    {
        Thread.check("BrokerCore::stopSweeper");
        SweeperRunning = false;
        ++SweepGeneration;
        SweepTimer.cancel();
    }

    void BrokerCore::scheduleSweep()
    {
        SweepTimer.expires_after(SweepInterval);
        SweepTimer.async_wait([Weak = weak_from_this(), Generation = SweepGeneration](const boost::system::error_code &Error) {
            if (Error)
                return;
            const auto Self = Weak.lock();
            if (!Self || !Self->SweeperRunning || Self->SweepGeneration != Generation)
                return;
            const std::size_t N = Self->sweepExpired(Self->Clock());
            if (N > 0)
                DT_LOG_INFO() << "expired sessions removed: " << N;
            Self->scheduleSweep();
        });
    }

    SubscribeOutcome BrokerCore::subscribe(ClientSession &Session, std::uint64_t ConnId, ProtocolVersion Version,
                                           const std::vector<SubscribeEntry> &Entries)
    {
        Thread.check("BrokerCore::subscribe");
        SubscribeOutcome Outcome;
        // an old connection must not change the subscriptions of the new one
        if (!Session.isCurrent(ConnId))
        {
            Outcome.TakenOver = true;
            return Outcome;
        }
        const bool V5 = Version == ProtocolVersion::V5;
        Outcome.ReasonCodes.reserve(Entries.size());
        for (const SubscribeEntry &Entry : Entries)
        {
            // MQTT 5 has specific failure codes, 3.1.1 only the generic one
            const auto Failure = [V5](std::uint8_t V5Code) { return V5 ? V5Code : SubackCode::Failure; };
            if (V5 && startsWith(Entry.Filter, "$share/"))
            {
                Outcome.ReasonCodes.push_back(SubackCode::V5SharedNotSupported);
                continue;
            }
            if (!topicWithinLimits(Entry.Filter, Limits) || !isValidFilter(Entry.Filter))
            {
                Outcome.ReasonCodes.push_back(Failure(SubackCode::V5TopicFilterInvalid));
                continue;
            }
            switch (Subscriptions.addSubscription(Session.Id, Entry.Filter, Limits.MaxSubscriptionsPerSession, Entry.Qos, Entry.NoLocal))
            {
            case AddResult::QuotaExceeded:
                Outcome.ReasonCodes.push_back(Failure(SubackCode::V5QuotaExceeded));
                break;
            case AddResult::Added:
            case AddResult::Updated:
                // the requested QoS is granted: the SUBACK code of a level is the level
                Outcome.Durable |= Session.persistOp(SetSubscription{Session.Id, Entry.Filter, Entry.Qos, Entry.NoLocal});
                Outcome.ReasonCodes.push_back(qosBits(Entry.Qos));
                break;
            }
        }
        return Outcome;
    }

    UnsubscribeOutcome BrokerCore::unsubscribe(ClientSession &Session, std::uint64_t ConnId, const std::vector<std::string> &Filters)
    {
        Thread.check("BrokerCore::unsubscribe");
        UnsubscribeOutcome Outcome;
        if (!Session.isCurrent(ConnId))
        {
            Outcome.TakenOver = true;
            return Outcome;
        }
        Outcome.ReasonCodes.reserve(Filters.size());
        for (const std::string &Filter : Filters)
        {
            if (Subscriptions.remove(Session.Id, Filter))
            {
                Outcome.Durable |= Session.persistOp(RemoveSubscription{Session.Id, Filter});
                Outcome.ReasonCodes.push_back(UnsubackCode::Success);
            }
            else
            {
                Outcome.ReasonCodes.push_back(UnsubackCode::NoSubscriptionExisted);
            }
        }
        return Outcome;
    }

    std::size_t BrokerCore::clientCount() const
    {
        Thread.check("BrokerCore::clientCount");
        return ById.size();
    }

    std::size_t BrokerCore::subscriptionCount() const
    {
        Thread.check("BrokerCore::subscriptionCount");
        return Subscriptions.subscriptionCount();
    }

    std::shared_ptr<ClientSession> BrokerCore::findSession(SessionId Id) const
    {
        Thread.check("BrokerCore::findSession");
        const auto It = ById.find(Id);
        return It == ById.end() ? nullptr : It->second;
    }
}
