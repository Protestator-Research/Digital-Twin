#pragma once

// Protection of the login backend against guessing and floods: after too many failed logins of one user name or from
// one IP address within a window, further attempts are refused for a short time without asking the backend, and the
// number of simultaneously running checks per IP address is limited. Port of DTServerRust/src/auth/throttle.rs.
// Thread-safe (one mutex). IP addresses are used as given: callers normalize them (see Broker/Tracker.h normalizeIp).

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <boost/asio/ip/address.hpp>

#include "Auth/ThrottleConfig.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Largest number of tracked user names / IP addresses each; the entry with the oldest window goes first. */
    inline constexpr std::size_t THROTTLE_MAX_TRACKED = 10'000;

    // ThrottleConfig and THROTTLE_MAX_DURATION are in Auth/ThrottleConfig.h (header-only, used by Config).

    /** Why a login attempt is not even checked. */
    enum class Denied
    {
        /** Too many failures of this user name or from this IP address: answered like a wrong password. */
        Blocked,
        /** Too many checks of this IP address are running: answered like an unavailable backend. */
        TooManyPending
    };

    /** Source of time; the default is std::chrono::steady_clock. Tests inject their own. */
    using ThrottleClock = std::function<std::chrono::steady_clock::time_point()>;

    class LoginThrottle;

    /** A running check of an IP address; ends the count when destroyed (move-only). */
    class PendingGuard
    {
    public:
        PendingGuard(const PendingGuard &) = delete;
        PendingGuard &operator=(const PendingGuard &) = delete;
        PendingGuard(PendingGuard &&Other) noexcept;
        PendingGuard &operator=(PendingGuard &&Other) noexcept;
        ~PendingGuard();

    private:
        friend class LoginThrottle;
        PendingGuard(std::shared_ptr<LoginThrottle> Throttle, boost::asio::ip::address Ip, bool Counted);
        void release();

        std::shared_ptr<LoginThrottle> Throttle;
        boost::asio::ip::address Ip;
        bool Counted = false;
    };

    /** Result of LoginThrottle::begin(): either the guard to keep while the check runs, or the reason of the denial. */
    struct BeginResult
    {
        std::optional<PendingGuard> Guard;
        std::optional<Denied> Reason;

        bool ok() const { return Guard.has_value(); }
    };

    /** Shared by all sessions of a broker. */
    class LoginThrottle : public std::enable_shared_from_this<LoginThrottle>
    {
    public:
        static std::shared_ptr<LoginThrottle> create(ThrottleConfig Config, ThrottleClock Clock = {});

        /**
         * Decides whether a login of `Username` from `Ip` may be checked now. On success the returned guard has to be
         * kept while the check runs.
         */
        BeginResult begin(std::string_view Username, const boost::asio::ip::address &Ip);

        /** A check ended with "wrong credentials". */
        void recordFailure(std::string_view Username, const boost::asio::ip::address &Ip);

        /** A check ended with "valid": the failures of the user name are forgotten. */
        void recordSuccess(std::string_view Username);

        const ThrottleConfig &config() const { return Config; }

    private:
        friend class PendingGuard;
        LoginThrottle(ThrottleConfig Config, ThrottleClock Clock);

        struct Entry
        {
            std::uint32_t Failures = 0;
            std::chrono::steady_clock::time_point WindowStart;
            std::optional<std::chrono::steady_clock::time_point> BlockedUntil;
        };

        std::chrono::steady_clock::time_point now() const;
        template <typename Key> bool blocked(const std::map<Key, Entry> &Map, const Key &K, std::chrono::steady_clock::time_point Now) const;
        template <typename Key> void fail(std::map<Key, Entry> &Map, const Key &K);
        void endPending(const boost::asio::ip::address &Ip);

        ThrottleConfig Config;
        ThrottleClock Clock;
        std::mutex Mutex;
        std::map<std::string, Entry> Users;
        std::map<boost::asio::ip::address, Entry> Ips;
        std::map<boost::asio::ip::address, std::size_t> Pending;
    };
}
