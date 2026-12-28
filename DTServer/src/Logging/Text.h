#pragma once

// Small text helpers shared by the modules (header only).

#include <cstddef>
#include <string_view>

namespace DIGITAL_TWIN_SERVER::Text
{
    /** Length in bytes of the Unicode White_Space code point at the start of S (like Rust's str::trim), 0 if none. */
    inline std::size_t whiteSpaceAt(std::string_view S)
    {
        if (S.empty())
            return 0;
        const auto B = [&](std::size_t I) { return static_cast<unsigned char>(S[I]); };
        if (B(0) == ' ' || (B(0) >= 0x09 && B(0) <= 0x0D))
            return 1;
        if (S.size() >= 2 && B(0) == 0xC2 && (B(1) == 0x85 || B(1) == 0xA0))
            return 2;
        if (S.size() >= 3 && B(0) >= 0xE0 && B(0) <= 0xEF && (B(1) & 0xC0) == 0x80 && (B(2) & 0xC0) == 0x80)
        {
            const unsigned Cp = ((B(0) & 0x0Fu) << 12) | ((B(1) & 0x3Fu) << 6) | (B(2) & 0x3Fu);
            if (Cp == 0x1680 || (Cp >= 0x2000 && Cp <= 0x200A) || Cp == 0x2028 || Cp == 0x2029 || Cp == 0x202F ||
                Cp == 0x205F || Cp == 0x3000)
                return 3;
        }
        return 0;
    }

    /** Removes leading and trailing Unicode white space (Rust's str::trim) from a UTF-8 string. */
    inline std::string_view trim(std::string_view S)
    {
        while (const std::size_t N = whiteSpaceAt(S))
            S.remove_prefix(N);
        // trailing: try the possible lengths 1..3 backwards
        for (;;)
        {
            bool Removed = false;
            for (std::size_t N = 1; N <= 3 && N <= S.size(); ++N)
            {
                if (whiteSpaceAt(S.substr(S.size() - N)) == N)
                {
                    S.remove_suffix(N);
                    Removed = true;
                    break;
                }
            }
            if (!Removed)
                return S;
        }
    }

    /** True if S is empty or only Unicode white space. */
    inline bool isBlank(std::string_view S)
    {
        return trim(S).empty();
    }
} // namespace DIGITAL_TWIN_SERVER::Text
