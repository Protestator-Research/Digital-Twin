// Port of the unit tests of DTServerRust/src/broker/topic.rs.

#include <gtest/gtest.h>

#include <string>
#include <tuple>
#include <vector>

#include "Broker/Topic.h"

using namespace DIGITAL_TWIN_SERVER;

TEST(Topic, MatchingTable)
{
    const std::vector<std::tuple<std::string, std::string, bool>> Cases = {
        {"a/b", "a/b", true},
        {"a/b", "a/c", false},
        {"a/b", "a", false},
        {"a", "a/b", false},
        {"+", "a", true},
        {"+", "a/b", false},
        {"a/+", "a/b", true},
        {"a/+", "a/b/c", false},
        {"a/+/c", "a/b/c", true},
        {"a/+/c", "a/b/d", false},
        {"+/+", "a/b", true},
        {"#", "a", true},
        {"#", "a/b/c", true},
        {"#", "", true},
        {"a/#", "a/b/c", true},
        {"a/#", "a", true},
        {"a/#", "b/c", false},
        {"a/#/b", "a/x/b", false},
        {"a/#/b", "a/b", false},
        {"a#", "a#", true},
        // empty levels
        {"", "", true},
        {"", "a", false},
        {"+", "", true},
        {"a//b", "a//b", true},
        {"a/+/b", "a//b", true},
        {"a//b", "a/x/b", false},
        {"/a", "/a", true},
        {"+/a", "/a", true},
        {"a/", "a/", true},
        {"a/+", "a/", true},
        {"a/", "a", false},
        // matching is case sensitive and does not special case `$`
        {"A", "a", false},
        {"#", "$SYS/x", true},
    };
    for (const auto &[Filter, Topic, Expected] : Cases)
        EXPECT_EQ(matchFilter(Filter, Topic), Expected) << "filter \"" << Filter << "\" topic \"" << Topic << "\"";
}

TEST(Topic, Limits)
{
    BrokerLimits Limits;
    Limits.MaxTopicLength = 10;
    Limits.MaxTopicLevels = 3;
    EXPECT_TRUE(topicWithinLimits("a/b/c", Limits));
    EXPECT_FALSE(topicWithinLimits("a/b/c/d", Limits));
    EXPECT_TRUE(topicWithinLimits("0123456789", Limits));
    EXPECT_FALSE(topicWithinLimits("01234567890", Limits));
    EXPECT_TRUE(topicWithinLimits("", Limits));
}

TEST(Topic, FilterSyntax)
{
    for (const char *Ok : {"a", "a/b", "+", "#", "a/+/b", "a/#", "+/#", "/", "a//b"})
        EXPECT_TRUE(isValidFilter(Ok)) << Ok;
    for (const char *Bad : {"", "a/#/b", "a#", "a+", "a/b#", "#/a", "++"})
        EXPECT_FALSE(isValidFilter(Bad)) << Bad;
    EXPECT_TRUE(isValidTopicName("a/b"));
    EXPECT_FALSE(isValidTopicName(""));
    EXPECT_FALSE(isValidTopicName("a/+"));
    EXPECT_FALSE(isValidTopicName("a/#"));
}
