#include "Api/HostLog.h"

#include <algorithm>

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        /** The length of the valid UTF-8 sequence at the start of `Text` (2 to 4; 1 for ASCII), 0 if there is none. */
        std::size_t utf8Length(std::string_view Text)
        {
            const auto At = [&](std::size_t I) { return static_cast<unsigned char>(Text[I]); };
            const auto Continuation = [&](std::size_t I) { return I < Text.size() && (At(I) & 0xC0) == 0x80; };
            const unsigned char C = At(0);
            if (C < 0x80)
                return 1;
            if (C >= 0xC2 && C <= 0xDF)
                return Continuation(1) ? 2 : 0;
            if (C >= 0xE0 && C <= 0xEF)
            {
                if (!Continuation(1) || !Continuation(2))
                    return 0;
                if (C == 0xE0 && At(1) < 0xA0) // overlong
                    return 0;
                if (C == 0xED && At(1) >= 0xA0) // surrogate
                    return 0;
                return 3;
            }
            if (C >= 0xF0 && C <= 0xF4)
            {
                if (!Continuation(1) || !Continuation(2) || !Continuation(3))
                    return 0;
                if (C == 0xF0 && At(1) < 0x90) // overlong
                    return 0;
                if (C == 0xF4 && At(1) >= 0x90) // above U+10FFFF
                    return 0;
                return 4;
            }
            return 0;
        }
    }

    std::string HostLogFilter::sanitize(std::string_view Text)
    {
        static const char *Hex = "0123456789abcdef";
        std::string Out;
        Out.reserve(std::min(Text.size(), MAX_LENGTH));
        bool Cut = false;
        const auto Escape = [&](unsigned char C) {
            Out += "\\x";
            Out += Hex[C >> 4];
            Out += Hex[C & 15];
        };
        for (std::size_t I = 0; I < Text.size();)
        {
            const unsigned char C = static_cast<unsigned char>(Text[I]);
            // what is written for this character: a control character (also C1: U+0080..U+009F, `C2 80`..`C2 9F`) and a byte
            // that is not part of valid UTF-8 become `\xNN` (one per byte); valid UTF-8 is kept
            std::size_t Length = utf8Length(Text.substr(I));
            const bool C1 = Length == 2 && C == 0xC2 && static_cast<unsigned char>(Text[I + 1]) < 0xA0;
            const bool Control = C < 0x20 || C == 0x7f || C1;
            if (Length == 0 || Control)
            {
                const std::size_t Bytes = Length == 0 ? 1 : Length;
                if (Out.size() + 4 * Bytes > MAX_LENGTH - 3)
                {
                    Cut = true;
                    break;
                }
                for (std::size_t K = 0; K < Bytes; ++K)
                    Escape(static_cast<unsigned char>(Text[I + K]));
                I += Bytes;
                continue;
            }
            if (Out.size() + Length > MAX_LENGTH - 3)
            {
                Cut = true;
                break;
            }
            Out.append(Text.substr(I, Length));
            I += Length;
        }
        if (Cut)
            Out += "...";
        return Out;
    }

    HostLogDecision HostLogFilter::classify(std::string_view Raw, std::chrono::steady_clock::time_point Now)
    {
        HostLogDecision Result;
        std::string_view Line = Raw;
        while (!Line.empty() && (Line.back() == '\n' || Line.back() == '\r'))
            Line.remove_suffix(1);
        if (Line.empty())
            return Result;
        if (Line.find("creating path") != std::string_view::npos)
            return Result;
        // the level label sits behind the time stamp and the thread id, in the first bytes
        const std::string_view Head = Line.substr(0, std::min<std::size_t>(Line.size(), 80));
        const auto Has = [&](std::string_view Label) { return Head.find(Label) != std::string_view::npos; };
        if (Line.find("417ExpectationFailed") != std::string_view::npos)
        {
            std::lock_guard Lock(Mutex);
            if (ExpectLogged && Now - LastExpect < EXPECT_INTERVAL)
                return Result;
            ExpectLogged = true;
            LastExpect = Now;
            Result.Level = HostLogLevel::Warn;
            Result.Text = "a request with an unsupported Expect header was refused (417); further ones are not logged for 10 s";
            return Result;
        }
        if (Has(" FATAL ") || Has(" ERROR "))
            Result.Level = HostLogLevel::Error;
        else if (Has(" WARN "))
            Result.Level = HostLogLevel::Warn;
        else
            Result.Level = HostLogLevel::Debug;
        Result.Text = sanitize(Line);
        return Result;
    }
}
