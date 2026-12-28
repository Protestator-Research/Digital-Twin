#include "Broker/Topic.h"

#include <algorithm>
#include <cstddef>

namespace DIGITAL_TWIN_SERVER
{
    std::vector<std::string_view> splitTopic(std::string_view Text)
    {
        std::vector<std::string_view> Levels;
        std::size_t Start = 0;
        while (true)
        {
            const std::size_t Pos = Text.find('/', Start);
            if (Pos == std::string_view::npos)
            {
                Levels.push_back(Text.substr(Start));
                break;
            }
            Levels.push_back(Text.substr(Start, Pos - Start));
            Start = Pos + 1;
        }
        return Levels;
    }

    bool matchFilter(std::string_view Filter, std::string_view Topic)
    {
        const auto F = splitTopic(Filter);
        const auto T = splitTopic(Topic);
        for (std::size_t I = 0; I < F.size(); ++I)
        {
            if (F[I] == "#")
                return I + 1 == F.size();
            if (I >= T.size())
                return false;
            if (F[I] == "+")
                continue;
            if (F[I] != T[I])
                return false;
        }
        return F.size() == T.size();
    }

    bool topicWithinLimits(std::string_view Topic, const BrokerLimits &Limits)
    {
        if (Topic.size() > Limits.MaxTopicLength)
            return false;
        const std::size_t Levels = static_cast<std::size_t>(std::count(Topic.begin(), Topic.end(), '/')) + 1;
        return Levels <= Limits.MaxTopicLevels;
    }

    bool isValidFilter(std::string_view Filter)
    {
        if (Filter.empty())
            return false;
        const auto Levels = splitTopic(Filter);
        const std::size_t Last = Levels.size() - 1;
        for (std::size_t I = 0; I < Levels.size(); ++I)
        {
            const std::string_view Level = Levels[I];
            if (Level == "#")
            {
                if (I != Last)
                    return false;
            }
            else if (Level != "+" && Level.find_first_of("+#") != std::string_view::npos)
                return false;
        }
        return true;
    }

    bool isValidTopicName(std::string_view Topic)
    {
        return !Topic.empty() && Topic.find_first_of("+#") == std::string_view::npos;
    }
}
