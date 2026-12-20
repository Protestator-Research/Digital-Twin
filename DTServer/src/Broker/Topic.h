#pragma once

// Topic name and filter helpers. Port of DTServerRust/src/broker/topic.rs.

#include <string_view>
#include <vector>

#include "Broker/Limits.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Splits a topic or filter into its levels. An empty string has one (empty) level. The views point into `Text`. */
    std::vector<std::string_view> splitTopic(std::string_view Text);

    /**
     * True if `Topic` matches `Filter`: `+` matches exactly one level (also an empty one), `#` matches the rest and only
     * counts as a wildcard when it is the last level of the filter (otherwise nothing matches). `a/#` also matches `a`.
     * `$` topics are not special cased.
     */
    bool matchFilter(std::string_view Filter, std::string_view Topic);

    /** Length (bytes) and level limits for topic names and filters. */
    bool topicWithinLimits(std::string_view Topic, const BrokerLimits &Limits);

    /** Syntax check for a subscription filter (MQTT 3.1.1, 4.7): not empty, `+` and `#` only as a whole level, `#` only last. */
    bool isValidFilter(std::string_view Filter);

    /** Syntax check for the topic name of a PUBLISH: not empty and without wildcards. */
    bool isValidTopicName(std::string_view Topic);
}
