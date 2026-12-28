#pragma once

// Connection counting in total and per remote IP. Port of DTServerRust/src/broker/tracker.rs.
// Thread safety: the accept loop and the connection tasks all run on the io_context thread, but the tracker is cheap
// to protect, so it carries a mutex and may be used from several threads.

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>

namespace DIGITAL_TWIN_SERVER
{
    using IpAddress = boost::asio::ip::address;

    /** Normalizes the key: IPv4-mapped IPv6 addresses (`::ffff:a.b.c.d`) count like the plain IPv4 address. */
    IpAddress normalizeIp(const IpAddress &Address);

    /** normalizeIp() of the address of an endpoint. */
    IpAddress peerKey(const boost::asio::ip::tcp::endpoint &Endpoint);

    class ConnectionPermit;

    class ConnectionTracker : public std::enable_shared_from_this<ConnectionTracker>
    {
    public:
        static std::shared_ptr<ConnectionTracker> create(std::size_t MaxTotal, std::size_t MaxPerIp);

        /** Reserves a slot. The key has to be normalized (see normalizeIp). */
        bool tryAcquire(const IpAddress &Ip);

        /** Releases a slot. Releasing an IP without slot does nothing. */
        void release(const IpAddress &Ip);

        std::size_t total() const;

        /** Acquires a slot that is released when the permit is destroyed. Nullopt if a limit is reached. */
        std::optional<ConnectionPermit> acquirePermit(const IpAddress &Ip);

    private:
        ConnectionTracker(std::size_t MaxTotal, std::size_t MaxPerIp);

        std::size_t MaxTotal;
        std::size_t MaxPerIp;
        mutable std::mutex Mutex;
        std::size_t Total = 0;
        std::map<IpAddress, std::size_t> PerIp;
    };

    /** RAII guard for one connection slot (move-only). */
    class ConnectionPermit
    {
    public:
        ConnectionPermit(const ConnectionPermit &) = delete;
        ConnectionPermit &operator=(const ConnectionPermit &) = delete;
        ConnectionPermit(ConnectionPermit &&Other) noexcept;
        ConnectionPermit &operator=(ConnectionPermit &&Other) noexcept;
        ~ConnectionPermit();

    private:
        friend class ConnectionTracker;
        ConnectionPermit(std::shared_ptr<ConnectionTracker> Tracker, IpAddress Ip);
        void releaseSlot();

        std::shared_ptr<ConnectionTracker> Tracker;
        IpAddress Ip;
    };
}
