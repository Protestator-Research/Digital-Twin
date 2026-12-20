#pragma once

// Verification of credentials against the SysMLv2 backend (`POST <base>/login`, as
// `SysMLAPIImplementation::loginUserWithPassword` of the C++ library does it). Port of DTServerRust/src/auth/sysml.rs.
//
// 2xx with a `bearer` token means valid, 401 and 403 mean rejected, everything else (throttling, server errors, network
// problems, an answer that does not look like a login response) means the check could not be made. The token is not
// used, kept or logged. Successful logins are remembered for a while (LoginCache).
//
// Uses libcurl: `curl_global_init` must have been called by the program (`main`) before the first check.
// TLS: the certificate of an https backend is verified (peer and host name). libcurl is built with the OpenSSL backend
// (not Schannel). On Windows the root store of the operating system is requested (CURLSSLOPT_NATIVE_CA, which only has
// an effect there). On other systems the CA bundle comes from SSL_CERT_FILE / SSL_CERT_DIR, from libcurl's compiled-in
// default, or from a well-known location that is probed once (see SysmlAuthenticator.cpp). The source is logged once.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "Auth/Authenticator.h"
#include "Auth/SysmlAuthOptions.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Largest login response that is read; a real one is a few hundred bytes. */
    inline constexpr std::size_t SYSML_MAX_RESPONSE_BYTES = 64 * 1024;
    /** Largest number of remembered logins. */
    inline constexpr std::size_t SYSML_CACHE_CAPACITY = 1024;

    /** Source of time of the cache; the default is std::chrono::steady_clock. Tests inject their own. */
    using AuthClock = std::function<std::chrono::steady_clock::time_point()>;

    // LoginHashFn, LoginSaltFn, LoginCacheHooks, MAX_AUTH_DURATION and SysmlAuthOptions are in Auth/SysmlAuthOptions.h.

    /**
     * The login URL for a backend address and port, built like `CommunicationService` does for its base URL: an address
     * that already contains a scheme is used as it is (the port is ignored then), otherwise port 443 means
     * `https://<url>`, port 80 `http://<url>` and any other port `http://<url>:<port>/`.
     */
    std::string loginUrl(std::string_view Address, std::uint16_t Port);

    /**
     * Remembers successful logins for a while. The password is never stored: the key is the user name and a SHA-256 of a
     * random per-instance salt and the password. Thread-safe. Fails closed: if the salt cannot be generated the cache
     * is disabled, and if a key cannot be derived contains() is false and insert() does nothing. A TTL above
     * MAX_AUTH_DURATION is clamped (no overflow when it is added to a time point).
     */
    class LoginCache
    {
    public:
        using Key = std::pair<std::string, std::array<std::uint8_t, 32>>;

        LoginCache(std::chrono::milliseconds Ttl, std::size_t Capacity, AuthClock Clock = {}, LoginCacheHooks Hooks = {});

        /** The cache key, or nullopt if the hash could not be computed. */
        std::optional<Key> key(std::string_view Username, std::span<const std::uint8_t> Password) const;
        bool contains(std::string_view Username, std::span<const std::uint8_t> Password);
        void insert(std::string_view Username, std::span<const std::uint8_t> Password);
        std::size_t size() const;

    private:
        bool enabled() const { return SaltOk && Ttl.count() > 0; }
        std::chrono::steady_clock::time_point now() const;

        std::chrono::milliseconds Ttl;
        std::size_t Capacity;
        AuthClock Clock;
        LoginHashFn Hash;
        bool SaltOk = false;
        std::array<std::uint8_t, 32> Salt{};
        mutable std::mutex Mutex;
        std::map<Key, std::chrono::steady_clock::time_point> Entries;
    };

    /** Counting semaphore whose wait is bounded by a deadline. Waiters are served in order of arrival (FIFO). */
    class DeadlineLimiter
    {
    public:
        explicit DeadlineLimiter(std::size_t Limit) : Free(Limit) {}
        /** True if a slot was taken (give it back with release()); false if the deadline passed first. */
        bool acquire(std::chrono::steady_clock::time_point Deadline);
        void release();

    private:
        std::mutex Mutex;
        std::condition_variable Cv;
        std::size_t Free;
        std::uint64_t NextTicket = 0;
        std::deque<std::uint64_t> Queue; // tickets of the waiting acquire() calls, oldest first
    };

    class SysmlAuthenticator final : public Authenticator
    {
    public:
        /** For an explicit login URL. */
        explicit SysmlAuthenticator(std::string LoginUrl, SysmlAuthOptions Options = {});

        /** For the backend at `Address` and `Port` (see loginUrl()). */
        static std::unique_ptr<SysmlAuthenticator> forAddress(std::string_view Address, std::uint16_t Port,
                                                              SysmlAuthOptions Options = {});

        /** The login URL requests go to (may contain credentials of the URL: log it only through redactUrl()). */
        const std::string &url() const { return Url; }

        AuthOutcome check(std::string_view Username, std::span<const std::uint8_t> Password,
                          std::chrono::steady_clock::time_point Deadline) override;

    private:
        AuthOutcome request(std::string_view Username, std::string_view Password,
                            std::chrono::steady_clock::time_point Deadline);

        std::string Url;
        SysmlAuthOptions Options;
        LoginCache Cache;
        DeadlineLimiter Limiter;
    };
}
