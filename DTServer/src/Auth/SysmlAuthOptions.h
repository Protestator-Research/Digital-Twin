#pragma once

// Tuning of the SysmlAuthenticator. Header-only (std only) so that Config can use the type without linking the Auth
// library (no curl / OpenSSL types here).

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>

#include "Auth/Authenticator.h"

namespace DIGITAL_TWIN_SERVER
{
    /** SHA-256 of `Salt` followed by `Password`; nullopt if the hash cannot be computed. */
    using LoginHashFn = std::function<std::optional<std::array<std::uint8_t, 32>>(std::span<const std::uint8_t> Salt,
                                                                                std::span<const std::uint8_t> Password)>;
    /** Fills the buffer with random bytes; false if that is not possible. */
    using LoginSaltFn = std::function<bool(std::span<std::uint8_t> Out)>;

    /** Test seams of the login cache: an empty function selects the OpenSSL implementation. */
    struct LoginCacheHooks
    {
        LoginHashFn Hash;
        LoginSaltFn Salt;
    };

    /** Longest duration the cache and the throttle add to a time point; longer configured values are clamped. */
    inline constexpr std::chrono::milliseconds MAX_AUTH_DURATION = std::chrono::hours(24 * 365 * 100);

    /** Tuning of a SysmlAuthenticator. */
    struct SysmlAuthOptions
    {
        /** How long a successful login is remembered; zero disables the cache. */
        std::chrono::milliseconds CacheTtl = std::chrono::seconds(DEFAULT_AUTH_CACHE_TTL_S);
        /** Maximum number of simultaneous requests to the backend (0 counts as 1). */
        std::size_t MaxConcurrent = DEFAULT_AUTH_MAX_CONCURRENT;
        /** Time allowed to establish the connection to the backend. */
        std::chrono::milliseconds ConnectTimeout = std::chrono::seconds(10);
        /** Time allowed for one login request in total. */
        std::chrono::milliseconds Timeout = std::chrono::seconds(15);
        /** Test seams of the login cache (production code leaves them empty). */
        LoginCacheHooks CacheHooks;
    };
}
