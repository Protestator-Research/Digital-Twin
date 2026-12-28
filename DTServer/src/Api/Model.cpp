#include "Api/Model.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "Logging/Text.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        /** The number as JSON; NaN and infinity have no JSON form and become null. */
        ApiJson numberOrNull(double N)
        {
            if (!std::isfinite(N))
                return nullptr;
            return N;
        }

        bool isHexDigit(char C)
        {
            return (C >= '0' && C <= '9') || (C >= 'a' && C <= 'f') || (C >= 'A' && C <= 'F');
        }

        int hexValue(char C)
        {
            if (C >= '0' && C <= '9')
                return C - '0';
            if (C >= 'a' && C <= 'f')
                return C - 'a' + 10;
            return C - 'A' + 10;
        }

        /** Percent-decoding as form_urlencoded does: `%` followed by two hex digits is a byte, anything else stays. */
        std::string percentDecode(std::string_view In, bool PlusIsSpace)
        {
            std::string Out;
            Out.reserve(In.size());
            for (std::size_t I = 0; I < In.size(); ++I)
            {
                const char C = In[I];
                if (C == '+' && PlusIsSpace)
                    Out += ' ';
                else if (C == '%' && I + 2 < In.size() && isHexDigit(In[I + 1]) && isHexDigit(In[I + 2]))
                {
                    Out += static_cast<char>(hexValue(In[I + 1]) * 16 + hexValue(In[I + 2]));
                    I += 2;
                }
                else
                    Out += C;
            }
            return Out;
        }

        /**
         * Length of the valid UTF-8 sequence at the start of S (0 if there is none), and for an invalid one, in `Bad`, the
         * number of bytes of its maximal invalid prefix (what Rust's from_utf8_lossy replaces by one U+FFFD).
         */
        std::size_t utf8Sequence(std::string_view S, std::size_t &Bad)
        {
            const auto B = [&](std::size_t I) { return static_cast<unsigned char>(S[I]); };
            Bad = 1;
            const unsigned char C = B(0);
            if (C < 0x80)
                return 1;
            std::size_t Need = 0;
            unsigned char Lo = 0x80, Hi = 0xBF;
            if (C >= 0xC2 && C <= 0xDF)
                Need = 1;
            else if (C >= 0xE0 && C <= 0xEF)
            {
                Need = 2;
                if (C == 0xE0)
                    Lo = 0xA0;
                if (C == 0xED)
                    Hi = 0x9F;
            }
            else if (C >= 0xF0 && C <= 0xF4)
            {
                Need = 3;
                if (C == 0xF0)
                    Lo = 0x90;
                if (C == 0xF4)
                    Hi = 0x8F;
            }
            else
                return 0;
            for (std::size_t I = 1; I <= Need; ++I)
            {
                if (I >= S.size())
                {
                    Bad = I;
                    return 0;
                }
                const unsigned char Next = B(I);
                const unsigned char From = I == 1 ? Lo : 0x80;
                const unsigned char To = I == 1 ? Hi : 0xBF;
                if (Next < From || Next > To)
                {
                    Bad = I;
                    return 0;
                }
            }
            return Need + 1;
        }

        /** Rust's String::from_utf8_lossy. */
        std::string lossyUtf8(std::string_view In)
        {
            std::string Out;
            Out.reserve(In.size());
            std::size_t I = 0;
            while (I < In.size())
            {
                std::size_t Bad = 1;
                const std::size_t Length = utf8Sequence(In.substr(I), Bad);
                if (Length > 0)
                {
                    Out.append(In.substr(I, Length));
                    I += Length;
                }
                else
                {
                    Out += "\xEF\xBF\xBD";
                    I += Bad;
                }
            }
            return Out;
        }

        bool isValidUtf8(std::string_view In)
        {
            std::size_t I = 0;
            while (I < In.size())
            {
                std::size_t Bad = 1;
                const std::size_t Length = utf8Sequence(In.substr(I), Bad);
                if (Length == 0)
                    return false;
                I += Length;
            }
            return true;
        }

        /** An integer as Rust's `str::parse` reads it: an optional sign, digits only, no overflow. */
        template <typename T> std::optional<T> parseInteger(std::string_view Text)
        {
            bool Negative = false;
            if (!Text.empty() && (Text.front() == '+' || Text.front() == '-'))
            {
                Negative = Text.front() == '-';
                Text.remove_prefix(1);
            }
            if (Text.empty())
                return std::nullopt;
            unsigned long long Magnitude = 0;
            for (const char C : Text)
            {
                if (C < '0' || C > '9')
                    return std::nullopt;
                const unsigned Digit = static_cast<unsigned>(C - '0');
                if (Magnitude > (std::numeric_limits<unsigned long long>::max() - Digit) / 10)
                    return std::nullopt;
                Magnitude = Magnitude * 10 + Digit;
            }
            const auto Largest = static_cast<unsigned long long>(std::numeric_limits<T>::max());
            if (Negative)
            {
                if (Magnitude > Largest + 1)
                    return std::nullopt;
                return static_cast<T>(-static_cast<long long>(Magnitude - (Magnitude > 0 ? 1 : 0)) - (Magnitude > 0 ? 1 : 0));
            }
            if (Magnitude > Largest)
                return std::nullopt;
            return static_cast<T>(Magnitude);
        }

        std::optional<std::string> parseCommit(const std::map<std::string, std::string> &Map)
        {
            const auto It = Map.find("commit");
            if (It == Map.end())
                return std::nullopt;
            return parseUuid(It->second, "commit");
        }

        /** A subtree path: no NUL (PostgreSQL text cannot hold it), no trailing separators. */
        std::string cleanPath(std::string_view Text)
        {
            if (Text.find('\0') != std::string_view::npos)
                throw ApiError::badRequest("path contains a NUL character");
            while (!Text.empty() && Text.back() == '/')
                Text.remove_suffix(1);
            return std::string(Text);
        }

        std::optional<Instant> optionalTime(const std::map<std::string, std::string> &Map, const char *Key)
        {
            const auto It = Map.find(Key);
            if (It == Map.end())
                return std::nullopt;
            return parseTime(It->second, Key);
        }
    }

    std::string_view kindWord(std::int16_t Kind)
    {
        switch (Kind)
        {
        case 1:
            return "package";
        case 2:
            return "component";
        case 3:
            return "port";
        case 4:
            return "measurable";
        case 5:
            return "controllable";
        case 6:
            return "attribute";
        default:
            return "unknown";
        }
    }

    std::optional<std::string_view> valueTypeWord(std::optional<std::int16_t> ValueType)
    {
        if (!ValueType)
            return std::nullopt;
        switch (*ValueType)
        {
        case 1:
            return "real";
        case 2:
            return "integer";
        case 3:
            return "boolean";
        case 4:
            return "rational";
        case 5:
            return "complex";
        case 6:
            return "string";
        default:
            return "unknown";
        }
    }

    std::string_view sourceWord(std::int16_t Source)
    {
        switch (Source)
        {
        case 1:
            return "client";
        case 2:
            return "derived";
        case 3:
            return "checkpoint";
        default:
            return "unknown";
        }
    }

    ApiJson decodeValue(std::optional<std::int16_t> ValueType, std::optional<double> Num, std::optional<std::string_view> Text,
                        const std::optional<nlohmann::json> &Json)
    {
        if (ValueType)
        {
            switch (*ValueType)
            {
            case 1:
                if (Num)
                    return numberOrNull(*Num);
                break;
            case 2:
                if (Text)
                    return std::string(*Text);
                if (Num)
                {
                    // an integer column holds whole numbers up to 2^53, which int64 represents exactly
                    const double N = *Num;
                    if (std::isfinite(N) && std::trunc(N) == N && std::fabs(N) < 9'007'199'254'740'992.0)
                        return static_cast<std::int64_t>(N);
                    return numberOrNull(N);
                }
                break;
            case 3:
                if (Num)
                    return *Num != 0.0;
                break;
            case 4:
                if (Text)
                    return std::string(*Text);
                break;
            case 5:
                if (Json)
                    return ApiJson(*Json);
                break;
            case 6:
                if (Text)
                    return std::string(*Text);
                break;
            default:
                break;
            }
        }
        if (Json)
            return ApiJson(*Json);
        if (Text)
            return std::string(*Text);
        if (Num)
            return numberOrNull(*Num);
        return nullptr;
    }

    namespace
    {
        bool inRange(char32_t Cp, char32_t Lo, char32_t Hi)
        {
            return Cp >= Lo && Cp <= Hi;
        }

        /** Characters that Rust's `{:?}` writes as `\u{..}`: not printable, or a mark that extends the previous grapheme. */
        bool needsUnicodeEscape(char32_t Cp)
        {
            if (Cp < 0x20 || inRange(Cp, 0x7F, 0xA0)) // controls, DEL, C1 controls and the no-break space
                return true;
            if (Cp == 0xAD || Cp == 0x34F || Cp == 0x61C || Cp == 0x180E || Cp == 0x1680) // soft hyphen, Cf, ogham space mark
                return true;
            if (inRange(Cp, 0x2000, 0x200F) || inRange(Cp, 0x2028, 0x202F) || inRange(Cp, 0x205F, 0x206F) || Cp == 0x3000 ||
                Cp == 0xFEFF || inRange(Cp, 0xFFF0, 0xFFFB) || inRange(Cp, 0xFFFE, 0xFFFF)) // spaces, format characters, specials
                return true;
            if (inRange(Cp, 0xD800, 0xDFFF) || inRange(Cp, 0xE000, 0xF8FF) || inRange(Cp, 0xFDD0, 0xFDEF)) // surrogates, private use, noncharacters
                return true;
            if (inRange(Cp, 0xF0000, 0x10FFFF) || (Cp & 0xFFFE) == 0xFFFE) // planes 15-16 (private use), noncharacters
                return true;
            if (inRange(Cp, 0xE0000, 0xE0FFF)) // tags and variation selectors supplement
                return true;
            // Grapheme_Extend (the combining marks of the common scripts, variation selectors)
            return inRange(Cp, 0x300, 0x36F) || inRange(Cp, 0x483, 0x489) || inRange(Cp, 0x591, 0x5BD) || Cp == 0x5BF ||
                   inRange(Cp, 0x5C1, 0x5C2) || inRange(Cp, 0x5C4, 0x5C5) || Cp == 0x5C7 || inRange(Cp, 0x610, 0x61A) ||
                   inRange(Cp, 0x64B, 0x65F) || Cp == 0x670 || inRange(Cp, 0x6D6, 0x6DC) || inRange(Cp, 0x6DF, 0x6E4) ||
                   inRange(Cp, 0x6E7, 0x6E8) || inRange(Cp, 0x6EA, 0x6ED) || Cp == 0xE31 || inRange(Cp, 0xE34, 0xE3A) ||
                   inRange(Cp, 0xE47, 0xE4E) || inRange(Cp, 0x1AB0, 0x1AFF) || inRange(Cp, 0x1DC0, 0x1DFF) ||
                   inRange(Cp, 0x20D0, 0x20FF) || inRange(Cp, 0x302A, 0x302F) || inRange(Cp, 0x3099, 0x309A) ||
                   inRange(Cp, 0xFE00, 0xFE0F) || inRange(Cp, 0xFE20, 0xFE2F);
        }

        /** The code point at Text[Pos] and its length; a byte that is not valid UTF-8 counts as U+FFFD of length 1. */
        std::pair<char32_t, std::size_t> decodeAt(std::string_view Text, std::size_t Pos)
        {
            const auto B = [&](std::size_t I) { return static_cast<unsigned char>(Text[Pos + I]); };
            const unsigned char C = B(0);
            std::size_t Length = 1;
            char32_t Cp = C;
            if (C >= 0xC2 && C <= 0xDF)
            {
                Length = 2;
                Cp = C & 0x1Fu;
            }
            else if (C >= 0xE0 && C <= 0xEF)
            {
                Length = 3;
                Cp = C & 0x0Fu;
            }
            else if (C >= 0xF0 && C <= 0xF4)
            {
                Length = 4;
                Cp = C & 0x07u;
            }
            else if (C >= 0x80)
                return {0xFFFD, 1};
            if (Length == 1)
                return {Cp, 1};
            if (Pos + Length > Text.size())
                return {0xFFFD, 1};
            for (std::size_t I = 1; I < Length; ++I)
            {
                if ((B(I) & 0xC0) != 0x80)
                    return {0xFFFD, 1};
                Cp = (Cp << 6) | (B(I) & 0x3Fu);
            }
            if ((Length == 3 && Cp < 0x800) || (Length == 4 && (Cp < 0x10000 || Cp > 0x10FFFF)))
                return {0xFFFD, 1};
            return {Cp, Length};
        }
    }

    std::string debugString(std::string_view Text)
    {
        std::string Out = "\"";
        for (std::size_t Pos = 0; Pos < Text.size();)
        {
            const auto [Cp, Length] = decodeAt(Text, Pos);
            switch (Cp)
            {
            case '"':
                Out += "\\\"";
                break;
            case '\\':
                Out += "\\\\";
                break;
            case '\n':
                Out += "\\n";
                break;
            case '\r':
                Out += "\\r";
                break;
            case '\t':
                Out += "\\t";
                break;
            case '\0':
                Out += "\\0";
                break;
            default:
                if (needsUnicodeEscape(Cp) || (Cp == 0xFFFD && Length == 1)) // the latter: a byte that is not UTF-8
                {
                    char Buffer[16];
                    std::snprintf(Buffer, sizeof Buffer, "\\u{%x}", static_cast<unsigned>(Cp));
                    Out += Buffer;
                }
                else
                    Out.append(Text.substr(Pos, Length));
            }
            Pos += Length;
        }
        Out += '"';
        return Out;
    }

    std::optional<std::string> decodePathSegment(std::string_view Segment)
    {
        std::string Decoded = percentDecode(Segment, false);
        if (!isValidUtf8(Decoded))
            return std::nullopt;
        return Decoded;
    }

    std::map<std::string, std::string> queryMap(std::optional<std::string_view> Raw, std::initializer_list<std::string_view> Allowed)
    {
        std::map<std::string, std::string> Map;
        const std::string_view Query = Raw.value_or(std::string_view{});
        std::size_t Start = 0;
        while (Start <= Query.size())
        {
            std::size_t End = Query.find('&', Start);
            if (End == std::string_view::npos)
                End = Query.size();
            const std::string_view Pair = Query.substr(Start, End - Start);
            Start = End + 1;
            if (Pair.empty())
                continue;
            const std::size_t Equals = Pair.find('=');
            const std::string Key = lossyUtf8(percentDecode(Pair.substr(0, Equals), true));
            const std::string Value =
                Equals == std::string_view::npos ? std::string() : lossyUtf8(percentDecode(Pair.substr(Equals + 1), true));

            bool Known = false;
            for (const std::string_view Name : Allowed)
                Known = Known || Name == Key;
            if (!Known)
            {
                std::string List;
                for (const std::string_view Name : Allowed)
                {
                    if (!List.empty())
                        List += ", ";
                    List += Name;
                }
                throw ApiError::badRequest("unknown parameter " + debugString(Key) + " (expected: " + List + ")");
            }
            if (!Map.emplace(Key, Value).second)
                throw ApiError::badRequest("parameter " + debugString(Key) + " is given more than once");
        }
        return Map;
    }

    std::string parseUuid(std::string_view Text, std::string_view What)
    {
        const auto Invalid = [&] { return ApiError::badRequest(std::string(What) + " is not a valid UUID"); };
        std::string_view S = Text::trim(Text);
        // the forms of Rust's Uuid::try_parse: hyphenated, simple, braced and urn
        if (S.size() == 45 && S.substr(0, 9) == "urn:uuid:")
            S.remove_prefix(9);
        else if (S.size() == 38 && S.front() == '{' && S.back() == '}')
            S = S.substr(1, 36);
        std::string Hex;
        if (S.size() == 36)
        {
            for (std::size_t I = 0; I < 36; ++I)
            {
                const bool Dash = I == 8 || I == 13 || I == 18 || I == 23;
                if (Dash ? S[I] != '-' : !isHexDigit(S[I]))
                    throw Invalid();
                if (!Dash)
                    Hex += S[I];
            }
        }
        else if (S.size() == 32)
        {
            for (const char C : S)
            {
                if (!isHexDigit(C))
                    throw Invalid();
                Hex += C;
            }
        }
        else
            throw Invalid();
        for (char &C : Hex)
            if (C >= 'A' && C <= 'F')
                C = static_cast<char>(C - 'A' + 'a');
        return Hex.substr(0, 8) + "-" + Hex.substr(8, 4) + "-" + Hex.substr(12, 4) + "-" + Hex.substr(16, 4) + "-" + Hex.substr(20);
    }

    Instant parseTime(std::string_view Text, std::string_view What)
    {
        const std::string Trimmed(Text::trim(Text));
        auto Parsed = parseRfc3339(Trimmed);
        if (!Parsed)
        {
            std::string Replaced = Trimmed;
            if (const auto Space = Replaced.find(' '); Space != std::string::npos)
                Replaced[Space] = '+';
            Parsed = parseRfc3339(Replaced);
        }
        if (!Parsed)
            throw ApiError::badRequest(std::string(What) + " is not a valid RFC 3339 timestamp (for example 2026-01-10T10:00:00Z)");
        return *Parsed;
    }

    ElementsParams ElementsParams::parse(std::optional<std::string_view> Raw)
    {
        const auto Map = queryMap(Raw, {"commit"});
        return ElementsParams{parseCommit(Map)};
    }

    StateParams StateParams::parse(std::optional<std::string_view> Raw, const Instant &Now)
    {
        const auto Map = queryMap(Raw, {"at", "commit", "path"});
        std::optional<std::string> Path;
        if (const auto It = Map.find("path"); It != Map.end())
        {
            std::string Cleaned = cleanPath(It->second);
            if (!Cleaned.empty())
                Path = std::move(Cleaned);
        }
        StateParams Params;
        Params.At = optionalTime(Map, "at").value_or(Now);
        Params.Commit = parseCommit(Map);
        Params.Path = std::move(Path);
        return Params;
    }

    std::string Cursor::format() const
    {
        return formatTime(ReceivedAt) + "," + std::to_string(ChangeNo) + "," + std::to_string(ElementNo) + "," + std::to_string(Source);
    }

    Cursor Cursor::parse(std::string_view Text)
    {
        const auto Invalid = [] { return ApiError::badRequest("after is not a cursor from a previous response"); };
        std::vector<std::string_view> Parts;
        std::string_view Rest = Text::trim(Text);
        for (;;)
        {
            const std::size_t Comma = Rest.find(',');
            if (Comma == std::string_view::npos)
            {
                Parts.push_back(Rest);
                break;
            }
            Parts.push_back(Rest.substr(0, Comma));
            Rest.remove_prefix(Comma + 1);
        }
        if (Parts.size() != 4)
            throw Invalid();
        Cursor Result;
        try
        {
            Result.ReceivedAt = parseTime(Parts[0], "after");
        }
        catch (const ApiError &)
        {
            throw Invalid();
        }
        const auto ChangeNo = parseInteger<std::int64_t>(Parts[1]);
        const auto ElementNo = parseInteger<std::int32_t>(Parts[2]);
        const auto Source = parseInteger<std::int16_t>(Parts[3]);
        if (!ChangeNo || !ElementNo || !Source)
            throw Invalid();
        Result.ChangeNo = *ChangeNo;
        Result.ElementNo = *ElementNo;
        Result.Source = *Source;
        return Result;
    }

    SeriesParams SeriesParams::parse(std::optional<std::string_view> Raw)
    {
        const auto Map = queryMap(Raw, {"path", "from", "to", "limit", "commit", "after"});
        SeriesParams Params;
        const auto PathIt = Map.find("path");
        Params.Path = cleanPath(PathIt == Map.end() ? std::string_view{} : std::string_view(PathIt->second));
        if (Params.Path.empty())
            throw ApiError::badRequest("the parameter path is required");
        Params.From = optionalTime(Map, "from");
        Params.To = optionalTime(Map, "to");
        if (Params.From && Params.To && *Params.From > *Params.To)
            throw ApiError::badRequest("from is later than to");
        if (const auto It = Map.find("limit"); It != Map.end())
        {
            const auto Limit = parseInteger<std::int64_t>(Text::trim(It->second));
            if (!Limit || *Limit < 1 || *Limit > API_MAX_LIMIT)
                throw ApiError::badRequest("limit must be a number from 1 to " + std::to_string(API_MAX_LIMIT));
            Params.Limit = *Limit;
        }
        Params.Commit = parseCommit(Map);
        if (const auto It = Map.find("after"); It != Map.end())
            Params.After = Cursor::parse(It->second);
        return Params;
    }
}
