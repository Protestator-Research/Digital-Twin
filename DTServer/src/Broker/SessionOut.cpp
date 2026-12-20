#include "Broker/SessionOut.h"

#include <cstddef>
#include <utility>

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        constexpr std::uint8_t KickSlow = 1;
        constexpr std::uint8_t KickTakenOver = 2;
        constexpr std::uint8_t KickStoreUnavailable = 3;
    }

    SessionOut::SessionOut(std::shared_ptr<ConnectionSink> Sink, std::size_t MaxPending, std::size_t MaxOverflows,
                           boost::asio::any_io_executor Executor)
        : Sink(std::move(Sink)), MaxPending(MaxPending), MaxOverflows(MaxOverflows), Executor(std::move(Executor))
    {
    }

    std::shared_ptr<SessionOut> SessionOut::create(std::shared_ptr<ConnectionSink> Sink, std::size_t MaxPending,
                                                   std::size_t MaxOverflows, boost::asio::any_io_executor Executor)
    {
        return std::shared_ptr<SessionOut>(new SessionOut(std::move(Sink), MaxPending, MaxOverflows, std::move(Executor)));
    }

    void SessionOut::setVersion(ProtocolVersion Version)
    {
        VersionCode.store(Version == ProtocolVersion::V311 ? 1 : 2, std::memory_order_release);
    }

    std::optional<ProtocolVersion> SessionOut::version() const
    {
        switch (VersionCode.load(std::memory_order_acquire))
        {
        case 1:
            return ProtocolVersion::V311;
        case 2:
            return ProtocolVersion::V5;
        default:
            return std::nullopt;
        }
    }

    void SessionOut::kick(KickReason Reason)
    {
        std::uint8_t Expected = 0;
        std::uint8_t Code = KickSlow;
        switch (Reason)
        {
        case KickReason::Slow:
            Code = KickSlow;
            break;
        case KickReason::TakenOver:
            Code = KickTakenOver;
            break;
        case KickReason::StoreUnavailable:
            Code = KickStoreUnavailable;
            break;
        }
        KickCode.compare_exchange_strong(Expected, Code, std::memory_order_acq_rel, std::memory_order_acquire);
        if (Sink)
            Sink->kicked(*kicked());
    }

    std::optional<KickReason> SessionOut::kicked() const
    {
        switch (KickCode.load(std::memory_order_acquire))
        {
        case KickSlow:
            return KickReason::Slow;
        case KickTakenOver:
            return KickReason::TakenOver;
        case KickStoreUnavailable:
            return KickReason::StoreUnavailable;
        default:
            return std::nullopt;
        }
    }

    Offer SessionOut::offerPublish(const Message &Item)
    {
        const std::size_t Size = messageSize(Item);
        const std::size_t Before = Pending.fetch_add(Size, std::memory_order_acq_rel);
        if (Before + Size > MaxPending)
        {
            Pending.fetch_sub(Size, std::memory_order_acq_rel);
            const std::size_t N = Overflows.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (N >= MaxOverflows)
            {
                kick(KickReason::Slow);
                return Offer::DroppedAndKicked;
            }
            return Offer::Dropped;
        }
        Overflows.store(0, std::memory_order_release);
        if (!Sink || !Sink->send(OutPublishQos0{Item}))
        {
            Pending.fetch_sub(Size, std::memory_order_acq_rel);
            return Offer::Dropped;
        }
        return Offer::Queued;
    }

    bool SessionOut::sendPublish(const Message &Item, QoS Qos, std::uint16_t PacketId, bool Dup)
    {
        return Sink && Sink->send(OutPublishQos{Item, Qos, PacketId, Dup});
    }

    bool SessionOut::sendControl(WireBytes Packet)
    {
        const std::size_t Size = Packet.size();
        const std::size_t Before = Pending.fetch_add(Size, std::memory_order_acq_rel);
        if (Before + Size > MaxPending || !Sink || !Sink->send(OutRaw{std::move(Packet)}))
        {
            Pending.fetch_sub(Size, std::memory_order_acq_rel);
            kick(KickReason::Slow);
            return false;
        }
        return true;
    }

    bool SessionOut::sendOrdered(SessionStore *Persist, bool Durable, WireBytes Packet)
    {
        if (Persist == nullptr || (!Durable && Deferred.load(std::memory_order_acquire) == 0))
            return sendControl(std::move(Packet));
        Deferred.fetch_add(1, std::memory_order_acq_rel);
        Persist->barrier(Executor, BarrierHandler([Self = shared_from_this(), Packet = std::move(Packet)](bool Done) mutable {
                             if (!Done)
                             {
                                 // The store gave up: this acknowledgement is lost and later ones must not overtake it
                                 // (MQTT-4.6.0-2..4). Like Rust (the counter stays above 0) nothing more leaves on this
                                 // connection; it ends, and the client gets the redelivery after it reconnects.
                                 Self->kick(KickReason::StoreUnavailable);
                                 return;
                             }
                             Self->sendControl(std::move(Packet));
                             Self->Deferred.fetch_sub(1, std::memory_order_acq_rel);
                             if (Self->Sink)
                                 Self->Sink->deferredDecreased();
                         }));
        return true;
    }

    void SessionOut::releasePending(std::size_t Size)
    {
        Pending.fetch_sub(Size, std::memory_order_acq_rel);
    }

    void SessionOut::close(std::optional<WireBytes> Goodbye)
    {
        if (Sink)
            Sink->send(OutClose{std::move(Goodbye)});
    }
}
