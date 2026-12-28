// Port of the unit tests of DTServerRust/src/broker/subscriptions.rs.

#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "Broker/Subscriptions.h"

using namespace DIGITAL_TWIN_SERVER;

namespace
{
    std::vector<SessionId> sorted(std::vector<SessionId> V)
    {
        std::sort(V.begin(), V.end());
        return V;
    }

    using Target = std::pair<SessionId, QoS>;

    std::vector<Target> targets(const SubscriptionStore &S, std::string_view Topic, std::optional<SessionId> Publisher)
    {
        auto V = S.targetsFrom(Topic, Publisher);
        std::sort(V.begin(), V.end(),
                  [](const Target &A, const Target &B)
                  { return A.first != B.first ? A.first < B.first : qosBits(A.second) < qosBits(B.second); });
        return V;
    }

    using Ids = std::vector<SessionId>;
}

TEST(Subscriptions, AddUpdateAndQuota)
{
    SubscriptionStore S;
    EXPECT_EQ(S.add(1, "a", 2), AddResult::Added);
    EXPECT_EQ(S.add(1, "b", 2), AddResult::Added);
    EXPECT_EQ(S.add(1, "c", 2), AddResult::QuotaExceeded);
    // updating an existing filter never counts, even at the limit
    EXPECT_EQ(S.add(1, "a", 2), AddResult::Updated);
    EXPECT_EQ(S.filterCount(1), 2u);
    // other sessions have their own quota
    EXPECT_EQ(S.add(2, "c", 2), AddResult::Added);
    // a rejected add leaves no trace
    EXPECT_EQ(S.matching("c"), Ids{2});
}

TEST(Subscriptions, QuotaZeroLeavesNoState)
{
    SubscriptionStore S;
    EXPECT_EQ(S.add(1, "a", 0), AddResult::QuotaExceeded);
    EXPECT_TRUE(S.isEmpty());
}

TEST(Subscriptions, RemoveAndRemoveAll)
{
    SubscriptionStore S;
    S.add(1, "a", 10);
    S.add(1, "b/#", 10);
    S.add(2, "a", 10);
    EXPECT_TRUE(S.remove(1, "a"));
    EXPECT_FALSE(S.remove(1, "a"));
    EXPECT_EQ(S.matching("a"), Ids{2});
    EXPECT_EQ(S.filterCount(1), 1u);
    S.removeAll(1);
    EXPECT_EQ(S.filterCount(1), 0u);
    EXPECT_TRUE(S.matching("b/x").empty());
    S.removeAll(2);
    EXPECT_TRUE(S.isEmpty());
    // unknown session is fine
    S.removeAll(99);
    EXPECT_FALSE(S.remove(99, "x"));
}

TEST(Subscriptions, DedupOneDeliveryPerSession)
{
    SubscriptionStore S;
    S.add(1, "a/b", 10);
    S.add(1, "a/+", 10);
    S.add(1, "#", 10);
    S.add(2, "a/#", 10);
    EXPECT_EQ(sorted(S.matching("a/b")), (Ids{1, 2}));
}

TEST(Subscriptions, NoLocalExcludesOnlyThePublisher)
{
    SubscriptionStore S;
    S.addWithOptions(1, "a/#", 10, true);
    S.add(2, "a/#", 10);
    EXPECT_EQ(sorted(S.matchingFrom("a/b", 1)), Ids{2});
    EXPECT_EQ(sorted(S.matchingFrom("a/b", 2)), (Ids{1, 2}));
    EXPECT_EQ(sorted(S.matchingFrom("a/b", std::nullopt)), (Ids{1, 2}));
    EXPECT_EQ(sorted(S.matching("a/b")), (Ids{1, 2}));
}

TEST(Subscriptions, NoLocalNeedsEveryMatchingSubscriptionToHaveIt)
{
    SubscriptionStore S;
    S.addWithOptions(1, "a/#", 10, true);
    S.add(1, "a/b", 10);
    // the second subscription has no no-local: the publisher still gets the message once
    EXPECT_EQ(S.matchingFrom("a/b", 1), Ids{1});
    EXPECT_TRUE(S.matchingFrom("a/c", 1).empty());
}

TEST(Subscriptions, NoLocalIsReplacedByAnUpdateAndCleanedUp)
{
    SubscriptionStore S;
    S.addWithOptions(1, "a", 10, true);
    EXPECT_EQ(S.addWithOptions(1, "a", 10, false), AddResult::Updated);
    EXPECT_EQ(S.matchingFrom("a", 1), Ids{1});
    S.addWithOptions(1, "a", 10, true);
    EXPECT_TRUE(S.matchingFrom("a", 1).empty());
    S.remove(1, "a");
    EXPECT_TRUE(S.isEmpty());
    S.addWithOptions(1, "b", 10, true);
    S.removeAll(1);
    EXPECT_TRUE(S.isEmpty());
}

TEST(Subscriptions, HighestGrantedQosOfTheMatchingFiltersCounts)
{
    SubscriptionStore S;
    S.addSubscription(1, "a/b", 10, QoS::AtLeastOnce, false);
    S.addSubscription(1, "a/+", 10, QoS::ExactlyOnce, false);
    S.addSubscription(1, "#", 10, QoS::AtMostOnce, false);
    S.addSubscription(2, "a/#", 10, QoS::AtLeastOnce, false);
    S.add(3, "a/b", 10);
    // one entry per session, with the best QoS of its matching filters
    EXPECT_EQ(targets(S, "a/b", std::nullopt),
              (std::vector<Target>{{1, QoS::ExactlyOnce}, {2, QoS::AtLeastOnce}, {3, QoS::AtMostOnce}}));
    // only "#" matches
    EXPECT_EQ(targets(S, "x", std::nullopt), (std::vector<Target>{{1, QoS::AtMostOnce}}));
}

TEST(Subscriptions, UpdateReplacesTheQosAndNoLocalStaysPerSubscription)
{
    SubscriptionStore S;
    EXPECT_EQ(S.addSubscription(1, "t", 10, QoS::ExactlyOnce, true), AddResult::Added);
    EXPECT_TRUE(targets(S, "t", 1).empty());
    EXPECT_EQ(S.addSubscription(1, "t", 10, QoS::AtLeastOnce, false), AddResult::Updated);
    EXPECT_EQ(targets(S, "t", 1), (std::vector<Target>{{1, QoS::AtLeastOnce}}));
    EXPECT_EQ(S.subscriptionsOf(1), (std::vector<SubscriptionInfo>{{"t", QoS::AtLeastOnce, false}}));
    // a no local subscription with a higher QoS does not raise the QoS of the publisher's other match
    S.addSubscription(1, "#", 10, QoS::ExactlyOnce, true);
    EXPECT_EQ(targets(S, "t", 1), (std::vector<Target>{{1, QoS::AtLeastOnce}}));
    EXPECT_EQ(targets(S, "t", 2), (std::vector<Target>{{1, QoS::ExactlyOnce}}));
    EXPECT_TRUE(S.subscriptionsOf(9).empty());
}
