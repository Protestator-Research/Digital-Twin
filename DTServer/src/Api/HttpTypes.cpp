#include "Api/HttpTypes.h"

namespace DIGITAL_TWIN_SERVER
{
    bool equalsIgnoreCase(std::string_view A, std::string_view B)
    {
        if (A.size() != B.size())
            return false;
        for (std::size_t I = 0; I < A.size(); ++I)
        {
            char X = A[I], Y = B[I];
            if (X >= 'A' && X <= 'Z')
                X = static_cast<char>(X - 'A' + 'a');
            if (Y >= 'A' && Y <= 'Z')
                Y = static_cast<char>(Y - 'A' + 'a');
            if (X != Y)
                return false;
        }
        return true;
    }

    std::optional<std::string_view> ApiRequest::header(std::string_view Name) const
    {
        for (const auto &[Key, Value] : Headers)
            if (equalsIgnoreCase(Key, Name))
                return std::string_view(Value);
        return std::nullopt;
    }

    std::vector<std::string_view> ApiRequest::headerValues(std::string_view Name) const
    {
        std::vector<std::string_view> Values;
        for (const auto &[Key, Value] : Headers)
            if (equalsIgnoreCase(Key, Name))
                Values.emplace_back(Value);
        return Values;
    }
}
