#include "Broker/Tracker.h"

#include <utility>

namespace DIGITAL_TWIN_SERVER
{
    IpAddress normalizeIp(const IpAddress &Address)
    {
        if (Address.is_v6())
        {
            const auto V6 = Address.to_v6();
            if (V6.is_v4_mapped())
                return IpAddress(boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, V6));
        }
        return Address;
    }

    IpAddress peerKey(const boost::asio::ip::tcp::endpoint &Endpoint)
    {
        return normalizeIp(Endpoint.address());
    }

    ConnectionTracker::ConnectionTracker(std::size_t MaxTotalValue, std::size_t MaxPerIpValue)
        : MaxTotal(MaxTotalValue), MaxPerIp(MaxPerIpValue)
    {
    }

    std::shared_ptr<ConnectionTracker> ConnectionTracker::create(std::size_t MaxTotal, std::size_t MaxPerIp)
    {
        return std::shared_ptr<ConnectionTracker>(new ConnectionTracker(MaxTotal, MaxPerIp));
    }

    bool ConnectionTracker::tryAcquire(const IpAddress &Ip)
    {
        std::lock_guard Lock(Mutex);
        if (Total >= MaxTotal)
            return false;
        std::size_t Count = 0;
        if (const auto It = PerIp.find(Ip); It != PerIp.end())
            Count = It->second;
        if (Count >= MaxPerIp)
            return false;
        PerIp[Ip] = Count + 1;
        ++Total;
        return true;
    }

    void ConnectionTracker::release(const IpAddress &Ip)
    {
        std::lock_guard Lock(Mutex);
        const auto It = PerIp.find(Ip);
        if (It == PerIp.end())
            return;
        if (--It->second == 0)
            PerIp.erase(It);
        if (Total > 0)
            --Total;
    }

    std::size_t ConnectionTracker::total() const
    {
        std::lock_guard Lock(Mutex);
        return Total;
    }

    std::optional<ConnectionPermit> ConnectionTracker::acquirePermit(const IpAddress &Ip)
    {
        if (!tryAcquire(Ip))
            return std::nullopt;
        return ConnectionPermit(shared_from_this(), Ip);
    }

    ConnectionPermit::ConnectionPermit(std::shared_ptr<ConnectionTracker> TrackerValue, IpAddress IpValue)
        : Tracker(std::move(TrackerValue)), Ip(std::move(IpValue))
    {
    }

    ConnectionPermit::ConnectionPermit(ConnectionPermit &&Other) noexcept
        : Tracker(std::move(Other.Tracker)), Ip(std::move(Other.Ip))
    {
        Other.Tracker.reset();
    }

    ConnectionPermit &ConnectionPermit::operator=(ConnectionPermit &&Other) noexcept
    {
        if (this != &Other)
        {
            releaseSlot();
            Tracker = std::move(Other.Tracker);
            Ip = std::move(Other.Ip);
            Other.Tracker.reset();
        }
        return *this;
    }

    ConnectionPermit::~ConnectionPermit()
    {
        releaseSlot();
    }

    void ConnectionPermit::releaseSlot()
    {
        if (Tracker)
        {
            Tracker->release(Ip);
            Tracker.reset();
        }
    }
}
