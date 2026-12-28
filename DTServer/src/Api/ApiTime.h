#pragma once

// Points in time of the REST API, with nanosecond precision (like the `DateTime<Utc>` of the Rust API): parsing of
// RFC 3339 timestamps, formatting of the responses, and the conversion from and to the text form of PostgreSQL.

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace DIGITAL_TWIN_SERVER
{
    /** A point in time in UTC: seconds since 1970-01-01T00:00:00Z plus nanoseconds. */
    struct Instant
    {
        std::int64_t Seconds = 0;
        std::uint32_t Nanos = 0;

        friend auto operator<=>(const Instant &, const Instant &) = default;

        /** Now (system clock). */
        static Instant now();
        /** 2026-01-10 etc. from the calendar fields (UTC), for tests. */
        static Instant fromCivil(std::int64_t Year, unsigned Month, unsigned Day, unsigned Hour = 0, unsigned Minute = 0,
                                 unsigned Second = 0, std::uint32_t Nanos = 0);
    };

    /** Days since 1970-01-01 of a calendar date (proleptic Gregorian). */
    std::int64_t daysFromCivil(std::int64_t Year, unsigned Month, unsigned Day);

    /** A timestamp as RFC 3339 in UTC (`2026-01-10T10:05:00Z`, fractional seconds only when present: 3, 6 or 9 digits). */
    std::string formatTime(const Instant &T);

    /**
     * The text a timestamptz parameter is bound with: microseconds, UTC, understood by PostgreSQL. Like sqlx
     * (`num_microseconds` of the difference to 2000-01-01) the microseconds are cut toward zero from that epoch: a time
     * after it is rounded down, a time before it up.
     */
    std::string formatTimeForSql(const Instant &T);

    /**
     * Parses an RFC 3339 timestamp like chrono's `DateTime::parse_from_rfc3339`: `T`, `t` or a space between date and
     * time, a fraction of any length (beyond nanoseconds it is cut), `Z`/`z` or an offset `+hh:mm` / `-hh:mm` below 24
     * hours. A leap second (`:60`) counts as the following second.
     *
     * Accepted deviation from the Rust API: chrono keeps a leap second as a nanosecond field of 1 000 000 000 and writes
     * it back as `...:60Z` in a response that echoes the time; here the value has become the following second
     * (`...:00Z` of the next minute). The point in time is the same.
     */
    std::optional<Instant> parseRfc3339(std::string_view Text);

    /**
     * Parses the output of PostgreSQL for timestamptz (`2026-01-10 10:00:00.123456+00`, with ` BC` for a year before the
     * common era like sqlx/chrono). `infinity` and `-infinity` are NOT accepted (nullopt): sqlx cannot decode them either,
     * so the REST API answers 500 for such a row, as the Rust API does.
     */
    std::optional<Instant> parsePostgresTimestamp(std::string_view Text);
}
