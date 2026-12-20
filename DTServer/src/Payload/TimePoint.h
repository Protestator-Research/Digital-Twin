#pragma once

// `time_point`: ISO 8601 in UTC with milliseconds and `Z`, e.g. `2026-11-17T09:40:12.345Z`.
// Port of `DTServerRust/src/payload/time.rs` (itself a port of StringExtention::timepointToString/FromString).

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "Payload/PayloadError.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Milliseconds since the Unix epoch (UTC). */
    using TimePoint = std::chrono::sys_time<std::chrono::milliseconds>;

    [[nodiscard]] inline TimePoint fromUnixMillis(std::int64_t Millis)
    {
        return TimePoint{std::chrono::milliseconds{Millis}};
    }

    [[nodiscard]] inline std::int64_t toUnixMillis(TimePoint T)
    {
        return T.time_since_epoch().count();
    }

    /** Formats with exactly three fractional digits: `YYYY-MM-DDTHH:MM:SS.fffZ`. */
    [[nodiscard]] std::string formatTimePoint(TimePoint T);

    /** Overload for any other precision (e.g. std::chrono::system_clock::now()); sub-millisecond parts are floored. */
    template <typename Duration> [[nodiscard]] std::string formatTimePoint(std::chrono::sys_time<Duration> T)
    {
        return formatTimePoint(std::chrono::floor<std::chrono::milliseconds>(T));
    }

    /**
     * Parses `YYYY-MM-DDTHH:MM:SS[.fff...]Z`. The fraction is optional (a dot without digits is accepted), is normalized
     * to milliseconds and digits after the third are ignored. The suffix `Z` is required, the date and time must exist.
     */
    [[nodiscard]] PayloadResult<TimePoint> parseTimePoint(std::string_view Text);
} // namespace DIGITAL_TWIN_SERVER
