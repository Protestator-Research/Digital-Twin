// Port of the unit tests of DTServerRust/src/broker/tracker.rs.

#include <gtest/gtest.h>

#include <string>
#include <utility>

#include "Broker/Tracker.h"

using namespace DIGITAL_TWIN_SERVER;

namespace
{
    IpAddress ip(const std::string &Text)
    {
        return boost::asio::ip::make_address(Text);
    }
}

TEST(Tracker, PerIpLimit)
{
    auto T = ConnectionTracker::create(10, 2);
    EXPECT_TRUE(T->tryAcquire(ip("10.0.0.1")));
    EXPECT_TRUE(T->tryAcquire(ip("10.0.0.1")));
    EXPECT_FALSE(T->tryAcquire(ip("10.0.0.1")));
    EXPECT_TRUE(T->tryAcquire(ip("10.0.0.2")));
    EXPECT_EQ(T->total(), 3u);
    T->release(ip("10.0.0.1"));
    EXPECT_TRUE(T->tryAcquire(ip("10.0.0.1")));
}

TEST(Tracker, TotalLimit)
{
    auto T = ConnectionTracker::create(2, 10);
    EXPECT_TRUE(T->tryAcquire(ip("10.0.0.1")));
    EXPECT_TRUE(T->tryAcquire(ip("10.0.0.2")));
    EXPECT_FALSE(T->tryAcquire(ip("10.0.0.3")));
    T->release(ip("10.0.0.2"));
    EXPECT_TRUE(T->tryAcquire(ip("10.0.0.3")));
}

TEST(Tracker, ReleaseUnknownIsNoop)
{
    auto T = ConnectionTracker::create(2, 2);
    EXPECT_TRUE(T->tryAcquire(ip("10.0.0.1")));
    T->release(ip("10.0.0.9"));
    EXPECT_EQ(T->total(), 1u);
    T->release(ip("10.0.0.1"));
    T->release(ip("10.0.0.1"));
    EXPECT_EQ(T->total(), 0u);
}

TEST(Tracker, ZeroLimitsRejectEverything)
{
    EXPECT_FALSE(ConnectionTracker::create(0, 5)->tryAcquire(ip("10.0.0.1")));
    EXPECT_FALSE(ConnectionTracker::create(5, 0)->tryAcquire(ip("10.0.0.1")));
}

TEST(Tracker, Ipv4MappedCountsAsIpv4)
{
    EXPECT_EQ(normalizeIp(ip("::ffff:10.0.0.1")), ip("10.0.0.1"));
    EXPECT_EQ(normalizeIp(ip("2001:db8::1")), ip("2001:db8::1"));
    EXPECT_EQ(normalizeIp(ip("::1")), ip("::1"));
    auto T = ConnectionTracker::create(10, 1);
    EXPECT_TRUE(T->tryAcquire(normalizeIp(ip("10.0.0.1"))));
    EXPECT_FALSE(T->tryAcquire(normalizeIp(ip("::ffff:10.0.0.1"))));
}

TEST(Tracker, PermitReleasesOnDrop)
{
    auto T = ConnectionTracker::create(1, 1);
    {
        auto P = T->acquirePermit(ip("10.0.0.1"));
        ASSERT_TRUE(P.has_value());
        EXPECT_FALSE(T->acquirePermit(ip("10.0.0.1")).has_value());
        EXPECT_EQ(T->total(), 1u);
    }
    EXPECT_EQ(T->total(), 0u);
    EXPECT_TRUE(T->acquirePermit(ip("10.0.0.1")).has_value());
}

TEST(Tracker, PermitMoveReleasesOnlyOnce)
{
    auto T = ConnectionTracker::create(2, 2);
    auto P = T->acquirePermit(ip("10.0.0.1"));
    ASSERT_TRUE(P.has_value());
    {
        ConnectionPermit Moved(std::move(*P));
        EXPECT_EQ(T->total(), 1u);
    }
    EXPECT_EQ(T->total(), 0u);
    P.reset();
    EXPECT_EQ(T->total(), 0u);
}
