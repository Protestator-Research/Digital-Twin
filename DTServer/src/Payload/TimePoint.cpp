#include "Payload/TimePoint.h"

#include <cstdio>

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        bool isDigit(char C)
        {
            return C >= '0' && C <= '9';
        }
    } // namespace

    std::string formatTimePoint(TimePoint T)
    {
        using namespace std::chrono;
        const sys_days Days = floor<days>(T);
        const year_month_day Date{Days};
        const hh_mm_ss<milliseconds> Time{T - Days};
        // chrono (Rust): years 0..9999 as four digits, others signed: `-0001`, `+10000`
        const int Year = static_cast<int>(Date.year());
        char YearText[16];
        if (Year >= 0 && Year <= 9999)
            std::snprintf(YearText, sizeof(YearText), "%04d", Year);
        else
            std::snprintf(YearText, sizeof(YearText), "%c%04d", Year < 0 ? '-' : '+', Year < 0 ? -Year : Year);
        char Buffer[64];
        std::snprintf(Buffer, sizeof(Buffer), "%s-%02u-%02uT%02d:%02d:%02d.%03dZ", YearText,
                      static_cast<unsigned>(Date.month()), static_cast<unsigned>(Date.day()),
                      static_cast<int>(Time.hours().count()), static_cast<int>(Time.minutes().count()),
                      static_cast<int>(Time.seconds().count()), static_cast<int>(Time.subseconds().count()));
        return Buffer;
    }

    PayloadResult<TimePoint> parseTimePoint(std::string_view S)
    {
        using namespace std::chrono;
        const PayloadError Error{PayloadErrorKind::InvalidTime, std::string(S)};
        if (S.size() < 20 || S[4] != '-' || S[7] != '-' || S[10] != 'T' || S[13] != ':' || S[16] != ':')
            return Error;

        bool Valid = true;
        auto Number = [&](std::size_t From, std::size_t To) -> unsigned
        {
            unsigned Result = 0;
            for (std::size_t I = From; I < To; ++I)
            {
                if (!isDigit(S[I]))
                {
                    Valid = false;
                    return 0;
                }
                Result = Result * 10 + static_cast<unsigned>(S[I] - '0');
            }
            return Result;
        };
        const unsigned Year = Number(0, 4), Month = Number(5, 7), Day = Number(8, 10);
        const unsigned Hour = Number(11, 13), Minute = Number(14, 16), Second = Number(17, 19);
        if (!Valid)
            return Error;

        std::size_t Pos = 19;
        unsigned Millis = 0;
        if (S[Pos] == '.')
        {
            ++Pos;
            int Digits = 0;
            while (Pos < S.size() && isDigit(S[Pos]))
            {
                if (Digits < 3)
                {
                    Millis = Millis * 10 + static_cast<unsigned>(S[Pos] - '0');
                    ++Digits;
                }
                ++Pos;
            }
            while (Digits < 3)
            {
                Millis *= 10;
                ++Digits;
            }
        }
        if (S.substr(Pos) != "Z")
            return Error;

        const year_month_day Date{year{static_cast<int>(Year)}, month{Month}, day{Day}};
        if (!Date.ok() || Hour >= 24 || Minute >= 60 || Second >= 60)
            return Error;

        const sys_days Days{Date};
        return TimePoint{Days + hours{Hour} + minutes{Minute} + seconds{Second} + milliseconds{Millis}};
    }
} // namespace DIGITAL_TWIN_SERVER
