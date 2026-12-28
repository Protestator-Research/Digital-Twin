#pragma once

// Settings of the login throttle (`run.mqtt.auth_*`). Header-only (std only) so that Config can use the type without
// linking the Auth library. Port of `ThrottleConfig` of DTServerRust/src/auth/throttle.rs.

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace DIGITAL_TWIN_SERVER
{
    /** Longest `Window` / `Block` that is used; longer configured values are clamped (no overflow in time arithmetic). */
    inline constexpr std::chrono::milliseconds THROTTLE_MAX_DURATION = std::chrono::hours(24 * 365 * 100);

    /** Settings of the throttle (`run.mqtt.auth_*`). */
    struct ThrottleConfig
    {
        /** Failed logins within `Window` after which the user name / IP address is blocked; 0 disables the blocking. */
        std::uint32_t MaxFailures = 5;
        /** Length of the window in which failures are counted. */
        std::chrono::milliseconds Window = std::chrono::seconds(60);
        /** How long a blocked user name / IP address is refused immediately. */
        std::chrono::milliseconds Block = std::chrono::seconds(10);
        /** Simultaneously running checks per IP address; 0 means no limit. */
        std::size_t MaxPendingPerIp = 4;

        friend bool operator==(const ThrottleConfig &A, const ThrottleConfig &B) = default;
    };
}
