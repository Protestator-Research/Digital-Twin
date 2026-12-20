// Port of the unit tests of DTServerRust/src/payload/time.rs.

#include <gtest/gtest.h>

#include <chrono>
#include <string_view>

#include "Payload/TimePoint.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace std::chrono;

namespace
{
    TimePoint at(int Y, unsigned Mo, unsigned D, int H, int Mi, int S, int Ms)
    {
        // convert to milliseconds first: hours/minutes may be 32 bit (MSVC) and overflow for far years
        return TimePoint{sys_days{year{Y} / month{Mo} / day{D}}} + hours{H} + minutes{Mi} + seconds{S} + milliseconds{Ms};
    }

    TimePoint parsed(std::string_view S)
    {
        const auto R = parseTimePoint(S);
        EXPECT_TRUE(R.ok()) << S;
        return R.ok() ? R.value() : TimePoint{};
    }
} // namespace

TEST(TimePointTests, FormatsWithMillisecondsAndZ)
{
    EXPECT_EQ(formatTimePoint(at(2026, 11, 17, 9, 40, 12, 345)), "2026-11-17T09:40:12.345Z");
    EXPECT_EQ(formatTimePoint(at(2026, 1, 2, 3, 4, 5, 0)), "2026-01-02T03:04:05.000Z");
    EXPECT_EQ(formatTimePoint(at(2026, 1, 2, 3, 4, 5, 7)), "2026-01-02T03:04:05.007Z");
}

TEST(TimePointTests, SubMillisecondPartIsFloored)
{
    const sys_time<nanoseconds> T = sys_days{year{2026} / 1 / 1} + nanoseconds{999'999'999};
    EXPECT_EQ(formatTimePoint(T), "2026-01-01T00:00:00.999Z");
    // before the epoch the floor goes towards the past
    const sys_time<nanoseconds> Before = sys_time<nanoseconds>{nanoseconds{-1}};
    EXPECT_EQ(formatTimePoint(Before), "1969-12-31T23:59:59.999Z");
}

TEST(TimePointTests, ParsesWithAndWithoutFraction)
{
    const TimePoint Expected = at(2026, 11, 17, 9, 40, 12, 0);
    EXPECT_EQ(parsed("2026-11-17T09:40:12Z"), Expected);
    EXPECT_EQ(parsed("2026-11-17T09:40:12.345Z"), at(2026, 11, 17, 9, 40, 12, 345));
    EXPECT_EQ(parsed("2026-11-17T09:40:12.5Z"), at(2026, 11, 17, 9, 40, 12, 500));
    EXPECT_EQ(parsed("2026-11-17T09:40:12.05Z"), at(2026, 11, 17, 9, 40, 12, 50));
    // more than three digits are cut off, like in the C++ parser
    EXPECT_EQ(parsed("2026-11-17T09:40:12.123987Z"), at(2026, 11, 17, 9, 40, 12, 123));
    // a dot without digits is accepted by the C++ parser
    EXPECT_EQ(parsed("2026-11-17T09:40:12.Z"), Expected);
}

TEST(TimePointTests, RoundTrip)
{
    for (const char *S : {"2026-11-17T09:40:12.345Z", "1970-01-01T00:00:00.000Z", "2024-02-29T23:59:59.999Z"})
        EXPECT_EQ(formatTimePoint(parsed(S)), S);
}

TEST(TimePointTests, RejectsInvalidInput)
{
    for (const char *S : {"",
                          "2026-11-17",
                          "2026-11-17T09:40:12",
                          "2026-11-17T09:40:12+01:00",
                          "2026-11-17 09:40:12Z",
                          "2026-13-17T09:40:12Z",
                          "2026-02-30T09:40:12Z",
                          "2026-11-17T25:40:12Z",
                          "2026-11-17T09:40:12.3ZZ",
                          "2026-11-17T09:40:12.3z",
                          "abcd-11-17T09:40:12Z",
                          "2026-11-17T09:40:12Zjunk",
                          "2026-11-17T09:40:12.34x5Z"})
    {
        const auto R = parseTimePoint(S);
        EXPECT_FALSE(R.ok()) << "\"" << S << "\" should be rejected";
        if (!R.ok())
            EXPECT_EQ(R.error().Kind, PayloadErrorKind::InvalidTime);
    }
}

TEST(TimePointTests, UnixMillisConversion)
{
    EXPECT_EQ(toUnixMillis(parsed("1970-01-01T00:00:01.250Z")), 1250);
    EXPECT_EQ(toUnixMillis(parsed("2026-11-17T09:40:12.345Z")), 1794908412345);
    EXPECT_EQ(fromUnixMillis(1794908412345), parsed("2026-11-17T09:40:12.345Z"));
    EXPECT_EQ(formatTimePoint(fromUnixMillis(0)), "1970-01-01T00:00:00.000Z");
}

TEST(TimePointTests, YearsOutsideFourDigitsFormatLikeChrono)
{
    EXPECT_EQ(formatTimePoint(at(-1, 1, 2, 3, 4, 5, 6)), "-0001-01-02T03:04:05.006Z");
    EXPECT_EQ(formatTimePoint(at(0, 1, 1, 0, 0, 0, 0)), "0000-01-01T00:00:00.000Z");
    EXPECT_EQ(formatTimePoint(at(9999, 12, 31, 23, 59, 59, 999)), "9999-12-31T23:59:59.999Z");
    EXPECT_EQ(formatTimePoint(at(10000, 1, 2, 3, 4, 5, 6)), "+10000-01-02T03:04:05.006Z");
    EXPECT_EQ(formatTimePoint(at(-12345, 1, 2, 3, 4, 5, 6)), "-12345-01-02T03:04:05.006Z");
}
