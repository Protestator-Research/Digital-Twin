#include "Broker/Limits.h"

#include <gtest/gtest.h>

using namespace DIGITAL_TWIN_SERVER;

TEST(BrokerLimitsTest, DefaultsMatchTheRustServer)
{
    const BrokerLimits Limits;
    EXPECT_EQ(Limits.MaxPacketSize, 262144u);
    EXPECT_EQ(Limits.MaxConnections, 1000u);
    EXPECT_EQ(Limits.MaxConnectionsPerIp, 20u);
    EXPECT_EQ(Limits.MaxSubscriptionsPerSession, 100u);
    EXPECT_EQ(Limits.MaxPendingSendBytes, 4u * 1024 * 1024);
    EXPECT_EQ(Limits.MaxTopicLength, 512u);
    EXPECT_EQ(Limits.MaxTopicLevels, 16u);
    EXPECT_EQ(Limits.MaxConsecutiveSendOverflows, 3u);
    EXPECT_EQ(Limits.ConnectTimeoutSeconds, 10u);
    EXPECT_EQ(Limits.ReceiveMaximum, 100u);
    EXPECT_EQ(Limits.MaxQueuedMessages, 1000u);
    EXPECT_EQ(Limits.SessionExpiryMaxSeconds, 86400u);
    EXPECT_EQ(Limits.MaxPersistentSessions, 1000u);
}

TEST(BrokerLimitsTest, ComparesByValue)
{
    BrokerLimits A;
    BrokerLimits B;
    EXPECT_EQ(A, B);
    B.MaxPacketSize = 1;
    EXPECT_NE(A, B);
}
