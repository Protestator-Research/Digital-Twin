#include "Api/ApiTime.h"

#include <array>
#include <chrono>
#include <cstdio>

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        constexpr std::int64_t SECONDS_PER_DAY = 86400;

        bool isLeapYear(std::int64_t Year)
        {
            return (Year % 4 == 0 && Year % 100 != 0) || Year % 400 == 0;
        }

        unsigned daysInMonth(std::int64_t Year, unsigned Month)
        {
            static constexpr std::array<unsigned, 12> Days = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
            return Month == 2 && isLeapYear(Year) ? 29u : Days[Month - 1];
        }

        struct Civil
        {
            std::int64_t Year;
            unsigned Month;
            unsigned Day;
        };

        // Howard Hinnant's algorithm (public domain).
        Civil civilFromDays(std::int64_t Z)
        {
            Z += 719468;
            const std::int64_t Era = (Z >= 0 ? Z : Z - 146096) / 146097;
            const auto Doe = static_cast<unsigned>(Z - Era * 146097);
            const unsigned Yoe = (Doe - Doe / 1460 + Doe / 36524 - Doe / 146096) / 365;
            const std::int64_t Y = static_cast<std::int64_t>(Yoe) + Era * 400;
            const unsigned Doy = Doe - (365 * Yoe + Yoe / 4 - Yoe / 100);
            const unsigned Mp = (5 * Doy + 2) / 153;
            const unsigned D = Doy - (153 * Mp + 2) / 5 + 1;
            const unsigned M = Mp < 10 ? Mp + 3 : Mp - 9;
            return {Y + (M <= 2 ? 1 : 0), M, D};
        }

        std::int64_t floorDiv(std::int64_t A, std::int64_t B)
        {
            std::int64_t Q = A / B;
            if ((A % B != 0) && ((A < 0) != (B < 0)))
                --Q;
            return Q;
        }

        bool isDigit(char C)
        {
            return C >= '0' && C <= '9';
        }

        /** Reads exactly `Count` digits at `Pos`; nullopt if there are not that many. */
        std::optional<unsigned> digits(std::string_view S, std::size_t Pos, std::size_t Count)
        {
            if (Pos + Count > S.size())
                return std::nullopt;
            unsigned Value = 0;
            for (std::size_t I = 0; I < Count; ++I)
            {
                if (!isDigit(S[Pos + I]))
                    return std::nullopt;
                Value = Value * 10 + static_cast<unsigned>(S[Pos + I] - '0');
            }
            return Value;
        }

        Instant makeInstant(std::int64_t Year, unsigned Month, unsigned Day, unsigned Hour, unsigned Minute,
                            std::int64_t Second, std::uint32_t Nanos, std::int64_t OffsetSeconds)
        {
            Instant T;
            T.Seconds = daysFromCivil(Year, Month, Day) * SECONDS_PER_DAY + Hour * 3600 + Minute * 60 + Second - OffsetSeconds;
            T.Nanos = Nanos;
            return T;
        }

        /** The year, month and so on of an instant. */
        struct Fields
        {
            Civil Date;
            unsigned Hour, Minute, Second;
        };

        Fields fieldsOf(const Instant &T)
        {
            const std::int64_t Days = floorDiv(T.Seconds, SECONDS_PER_DAY);
            const auto SecondOfDay = static_cast<unsigned>(T.Seconds - Days * SECONDS_PER_DAY);
            return {civilFromDays(Days), SecondOfDay / 3600, SecondOfDay % 3600 / 60, SecondOfDay % 60};
        }

        std::string formatYear(std::int64_t Year)
        {
            char Buffer[32];
            if (Year < 0)
                std::snprintf(Buffer, sizeof Buffer, "-%04lld", static_cast<long long>(-Year));
            else if (Year > 9999)
                std::snprintf(Buffer, sizeof Buffer, "+%lld", static_cast<long long>(Year));
            else
                std::snprintf(Buffer, sizeof Buffer, "%04lld", static_cast<long long>(Year));
            return Buffer;
        }
    }

    Instant Instant::now()
    {
        const auto Since = std::chrono::system_clock::now().time_since_epoch();
        const auto Secs = std::chrono::floor<std::chrono::seconds>(Since);
        Instant T;
        T.Seconds = Secs.count();
        T.Nanos = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Since - Secs).count());
        return T;
    }

    Instant Instant::fromCivil(std::int64_t Year, unsigned Month, unsigned Day, unsigned Hour, unsigned Minute,
                               unsigned Second, std::uint32_t Nanos)
    {
        return makeInstant(Year, Month, Day, Hour, Minute, Second, Nanos, 0);
    }

    std::int64_t daysFromCivil(std::int64_t Year, unsigned Month, unsigned Day)
    {
        Year -= Month <= 2 ? 1 : 0;
        const std::int64_t Era = (Year >= 0 ? Year : Year - 399) / 400;
        const auto Yoe = static_cast<unsigned>(Year - Era * 400);
        const unsigned Doy = (153 * (Month > 2 ? Month - 3 : Month + 9) + 2) / 5 + Day - 1;
        const unsigned Doe = Yoe * 365 + Yoe / 4 - Yoe / 100 + Doy;
        return Era * 146097 + static_cast<std::int64_t>(Doe) - 719468;
    }

    std::string formatTime(const Instant &T)
    {
        const Fields F = fieldsOf(T);
        char Buffer[64];
        std::snprintf(Buffer, sizeof Buffer, "-%02u-%02uT%02u:%02u:%02u", F.Date.Month, F.Date.Day, F.Hour, F.Minute, F.Second);
        std::string Text = formatYear(F.Date.Year) + Buffer;
        if (T.Nanos != 0)
        {
            char Fraction[16];
            if (T.Nanos % 1'000'000 == 0)
                std::snprintf(Fraction, sizeof Fraction, ".%03u", T.Nanos / 1'000'000);
            else if (T.Nanos % 1000 == 0)
                std::snprintf(Fraction, sizeof Fraction, ".%06u", T.Nanos / 1000);
            else
                std::snprintf(Fraction, sizeof Fraction, ".%09u", T.Nanos);
            Text += Fraction;
        }
        Text += 'Z';
        return Text;
    }

    std::string formatTimeForSql(const Instant &Time)
    {
        // sqlx encodes `(t - 2000-01-01).num_microseconds()`: the microseconds are cut toward ZERO from the PostgreSQL
        // epoch, so a time before 2000 is rounded up (toward the epoch), a time after it down.
        constexpr std::int64_t POSTGRES_EPOCH = 946'684'800; // 2000-01-01T00:00:00Z
        Instant T = Time;
        const std::uint32_t Rest = T.Nanos % 1000;
        T.Nanos -= Rest;
        if (Rest != 0 && T.Seconds < POSTGRES_EPOCH)
        {
            T.Nanos += 1000;
            if (T.Nanos >= 1'000'000'000)
            {
                T.Nanos -= 1'000'000'000;
                ++T.Seconds;
            }
        }
        const Fields F = fieldsOf(T);
        const bool BeforeCommonEra = F.Date.Year <= 0;
        const std::int64_t Year = BeforeCommonEra ? 1 - F.Date.Year : F.Date.Year;
        char Buffer[96];
        std::snprintf(Buffer, sizeof Buffer, "%04lld-%02u-%02u %02u:%02u:%02u.%06u+00%s", static_cast<long long>(Year), F.Date.Month,
                      F.Date.Day, F.Hour, F.Minute, F.Second, T.Nanos / 1000, BeforeCommonEra ? " BC" : "");
        return Buffer;
    }

    std::optional<Instant> parseRfc3339(std::string_view S)
    {
        if (S.size() < 19)
            return std::nullopt;
        const auto Year = digits(S, 0, 4);
        const auto Month = digits(S, 5, 2);
        const auto Day = digits(S, 8, 2);
        const auto Hour = digits(S, 11, 2);
        const auto Minute = digits(S, 14, 2);
        auto Second = digits(S, 17, 2);
        if (!Year || !Month || !Day || !Hour || !Minute || !Second)
            return std::nullopt;
        if (S[4] != '-' || S[7] != '-' || S[13] != ':' || S[16] != ':')
            return std::nullopt;
        if (*Month < 1 || *Month > 12 || *Day < 1 || *Day > daysInMonth(*Year, *Month))
            return std::nullopt;
        if (S[10] != 't' && S[10] != 'T' && S[10] != ' ')
            return std::nullopt;
        if (*Hour > 23 || *Minute > 59 || *Second > 60)
            return std::nullopt;

        std::size_t Pos = 19;
        std::uint32_t Nanos = 0;
        if (Pos < S.size() && S[Pos] == '.')
        {
            ++Pos;
            std::size_t Count = 0;
            std::uint64_t Value = 0;
            while (Pos < S.size() && isDigit(S[Pos]))
            {
                if (Count < 9)
                {
                    Value = Value * 10 + static_cast<unsigned>(S[Pos] - '0');
                    ++Count;
                }
                ++Pos;
            }
            if (Count == 0)
                return std::nullopt;
            for (std::size_t I = Count; I < 9; ++I)
                Value *= 10;
            Nanos = static_cast<std::uint32_t>(Value);
        }

        std::int64_t Offset = 0;
        if (Pos >= S.size())
            return std::nullopt;
        if (S[Pos] == 'Z' || S[Pos] == 'z')
        {
            ++Pos;
        }
        else
        {
            bool Negative = false;
            if (S[Pos] == '+')
                ++Pos;
            else if (S[Pos] == '-')
            {
                Negative = true;
                ++Pos;
            }
            else if (S.substr(Pos, 3) == "\xE2\x88\x92") // U+2212 MINUS SIGN
            {
                Negative = true;
                Pos += 3;
            }
            else
                return std::nullopt;
            const auto OffsetHours = digits(S, Pos, 2);
            if (!OffsetHours || Pos + 2 >= S.size() || S[Pos + 2] != ':')
                return std::nullopt;
            const auto OffsetMinutes = digits(S, Pos + 3, 2);
            if (!OffsetMinutes || *OffsetMinutes > 59 || *OffsetHours > 23)
                return std::nullopt;
            Offset = (static_cast<std::int64_t>(*OffsetHours) * 3600 + static_cast<std::int64_t>(*OffsetMinutes) * 60) * (Negative ? -1 : 1);
            Pos += 5;
        }
        if (Pos != S.size())
            return std::nullopt;
        return makeInstant(*Year, *Month, *Day, *Hour, *Minute, *Second, Nanos, Offset);
    }

    std::optional<Instant> parsePostgresTimestamp(std::string_view S)
    {
        // a year before the common era is written `0044-03-15 12:00:00+00 BC` (year 1 BC is the astronomical year 0)
        bool BeforeCommonEra = false;
        if (S.size() > 3 && S.substr(S.size() - 3) == " BC")
        {
            BeforeCommonEra = true;
            S.remove_suffix(3);
        }
        // date: YYYY-MM-DD (the year may have more than four digits)
        std::size_t Pos = 0;
        std::int64_t Year = 0;
        std::size_t YearDigits = 0;
        while (Pos < S.size() && isDigit(S[Pos]))
        {
            Year = Year * 10 + (S[Pos] - '0');
            ++Pos;
            if (++YearDigits > 9)
                return std::nullopt;
        }
        if (YearDigits < 4 || Pos >= S.size() || S[Pos] != '-')
            return std::nullopt;
        if (BeforeCommonEra)
        {
            if (Year == 0)
                return std::nullopt; // there is no year 0 BC
            Year = 1 - Year;
        }
        const auto Month = digits(S, Pos + 1, 2);
        const auto Day = digits(S, Pos + 4, 2);
        if (!Month || !Day || Pos + 3 >= S.size() || S[Pos + 3] != '-' || *Month < 1 || *Month > 12 || *Day < 1 ||
            *Day > daysInMonth(Year, *Month))
            return std::nullopt;
        Pos += 6;
        if (Pos >= S.size() || S[Pos] != ' ')
            return std::nullopt;
        ++Pos;
        const auto Hour = digits(S, Pos, 2);
        const auto Minute = digits(S, Pos + 3, 2);
        const auto Second = digits(S, Pos + 6, 2);
        if (!Hour || !Minute || !Second || Pos + 8 > S.size() || S[Pos + 2] != ':' || S[Pos + 5] != ':' || *Hour > 24 ||
            *Minute > 59 || *Second > 59)
            return std::nullopt;
        Pos += 8;
        std::uint32_t Nanos = 0;
        if (Pos < S.size() && S[Pos] == '.')
        {
            ++Pos;
            std::size_t Count = 0;
            std::uint64_t Value = 0;
            while (Pos < S.size() && isDigit(S[Pos]))
            {
                if (Count < 9)
                {
                    Value = Value * 10 + static_cast<unsigned>(S[Pos] - '0');
                    ++Count;
                }
                ++Pos;
            }
            if (Count == 0)
                return std::nullopt;
            for (std::size_t I = Count; I < 9; ++I)
                Value *= 10;
            Nanos = static_cast<std::uint32_t>(Value);
        }
        // offset: +hh, +hh:mm or +hh:mm:ss (or the same with -)
        std::int64_t Offset = 0;
        if (Pos >= S.size() || (S[Pos] != '+' && S[Pos] != '-'))
            return std::nullopt;
        const bool Negative = S[Pos] == '-';
        ++Pos;
        const auto OffsetHours = digits(S, Pos, 2);
        if (!OffsetHours)
            return std::nullopt;
        Offset = static_cast<std::int64_t>(*OffsetHours) * 3600;
        Pos += 2;
        for (const std::int64_t Unit : {60, 1})
        {
            if (Pos < S.size() && S[Pos] == ':')
            {
                const auto Part = digits(S, Pos + 1, 2);
                if (!Part)
                    return std::nullopt;
                Offset += static_cast<std::int64_t>(*Part) * Unit;
                Pos += 3;
            }
        }
        if (Negative)
            Offset = -Offset;
        if (Pos != S.size())
            return std::nullopt;
        return makeInstant(Year, *Month, *Day, *Hour, *Minute, *Second, Nanos, Offset);
    }
}
