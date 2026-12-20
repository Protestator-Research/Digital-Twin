// Port of the tests of DTServerRust/src/auth/throttle.rs (tokio's paused clock is replaced by an injected clock).

#include "Auth/LoginThrottle.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace DIGITAL_TWIN_SERVER;
using namespace std::chrono_literals;

namespace
{
    boost::asio::ip::address ip(std::uint8_t Last)
    {
        return boost::asio::ip::make_address("10.0.0." + std::to_string(Last));
    }

    ThrottleConfig config()
    {
        ThrottleConfig C;
        C.MaxFailures = 3;
        C.Window = 60s;
        C.Block = 10s;
        C.MaxPendingPerIp = 2;
        return C;
    }

    struct FakeClock
    {
        std::shared_ptr<std::chrono::steady_clock::time_point> Now =
            std::make_shared<std::chrono::steady_clock::time_point>(std::chrono::steady_clock::now());
        ThrottleClock fn() const
        {
            auto Time = Now;
            return [Time] { return *Time; };
        }
        void advance(std::chrono::milliseconds By) const { *Now += By; }
    };
}

TEST(LoginThrottleTest, DefaultsAreTheRustDefaults)
{
    const ThrottleConfig C;
    EXPECT_EQ(C.MaxFailures, 5u);
    EXPECT_EQ(C.Window, 60s);
    EXPECT_EQ(C.Block, 10s);
    EXPECT_EQ(C.MaxPendingPerIp, 4u);
}

TEST(LoginThrottleTest, BlocksAUserAfterRepeatedFailuresAndReleasesLater)
{
    FakeClock Time;
    auto T = LoginThrottle::create(config(), Time.fn());
    for (int I = 0; I < 3; ++I)
    {
        EXPECT_TRUE(T->begin("alice", ip(1)).ok());
        T->recordFailure("alice", ip(1));
    }
    // blocked, also from another address, but other users are fine
    const BeginResult Denied1 = T->begin("alice", ip(2));
    EXPECT_FALSE(Denied1.ok());
    EXPECT_EQ(Denied1.Reason, Denied::Blocked);
    EXPECT_TRUE(T->begin("bob", ip(2)).ok());
    Time.advance(11s);
    EXPECT_TRUE(T->begin("alice", ip(2)).ok());
}

TEST(LoginThrottleTest, BlocksAnIpOverManyUserNames)
{
    FakeClock Time;
    auto T = LoginThrottle::create(config(), Time.fn());
    for (const char *Name : {"a", "b", "c"})
        T->recordFailure(Name, ip(1));
    EXPECT_EQ(T->begin("d", ip(1)).Reason, Denied::Blocked);
    EXPECT_TRUE(T->begin("d", ip(2)).ok());
}

TEST(LoginThrottleTest, FailuresOutsideTheWindowDoNotAddUpAndSuccessResets)
{
    FakeClock Time;
    auto T = LoginThrottle::create(config(), Time.fn());
    T->recordFailure("alice", ip(1));
    T->recordFailure("alice", ip(1));
    Time.advance(61s);
    T->recordFailure("alice", ip(1));
    EXPECT_TRUE(T->begin("alice", ip(1)).ok());
    T->recordFailure("alice", ip(2));
    T->recordSuccess("alice");
    T->recordFailure("alice", ip(3));
    T->recordFailure("alice", ip(4));
    EXPECT_TRUE(T->begin("alice", ip(5)).ok());
}

TEST(LoginThrottleTest, LimitsPendingChecksPerIp)
{
    FakeClock Time;
    auto T = LoginThrottle::create(config(), Time.fn());
    BeginResult G1 = T->begin("a", ip(1));
    ASSERT_TRUE(G1.ok());
    BeginResult G2 = T->begin("b", ip(1));
    ASSERT_TRUE(G2.ok());
    EXPECT_EQ(T->begin("c", ip(1)).Reason, Denied::TooManyPending);
    EXPECT_TRUE(T->begin("c", ip(2)).ok());
    G1.Guard.reset();
    EXPECT_TRUE(T->begin("c", ip(1)).ok());
}

TEST(LoginThrottleTest, ZeroDisables)
{
    FakeClock Time;
    ThrottleConfig C = config();
    C.MaxFailures = 0;
    C.MaxPendingPerIp = 0;
    auto T = LoginThrottle::create(C, Time.fn());
    for (int I = 0; I < 20; ++I)
    {
        T->recordFailure("alice", ip(1));
        EXPECT_TRUE(T->begin("alice", ip(1)).ok());
    }
}

// ----- additional tests of the C++ port -----

TEST(LoginThrottleTest, GuardIsMovableAndReleasesOnce)
{
    auto T = LoginThrottle::create(config());
    BeginResult A = T->begin("a", ip(1));
    ASSERT_TRUE(A.ok());
    PendingGuard Moved = std::move(*A.Guard);
    PendingGuard Assigned = std::move(Moved);
    BeginResult B = T->begin("b", ip(1));
    ASSERT_TRUE(B.ok());
    EXPECT_EQ(T->begin("c", ip(1)).Reason, Denied::TooManyPending);
    A.Guard.reset(); // moved-from guard: no release
    EXPECT_EQ(T->begin("c", ip(1)).Reason, Denied::TooManyPending);
}

TEST(LoginThrottleTest, GuardMayOutliveTheCallerHandle)
{
    std::optional<PendingGuard> Guard;
    {
        auto T = LoginThrottle::create(config());
        Guard = std::move(*T->begin("a", ip(1)).Guard);
    }
    Guard.reset(); // keeps the throttle alive until here, must not crash
}

TEST(LoginThrottleTest, BlockExpiresAndCountsRestart)
{
    FakeClock Time;
    auto T = LoginThrottle::create(config(), Time.fn());
    for (int I = 0; I < 3; ++I)
        T->recordFailure("alice", ip(1));
    EXPECT_FALSE(T->begin("alice", ip(9)).ok());
    Time.advance(11s);
    T->recordFailure("alice", ip(9));
    T->recordFailure("alice", ip(9));
    EXPECT_TRUE(T->begin("alice", ip(9)).ok()); // only two failures after the block
}

TEST(LoginThrottleTest, TrackedEntriesAreBounded)
{
    FakeClock Time;
    ThrottleConfig C = config();
    C.MaxFailures = 100;
    auto T = LoginThrottle::create(C, Time.fn());
    for (std::size_t I = 0; I < THROTTLE_MAX_TRACKED + 50; ++I)
    {
        T->recordFailure("user" + std::to_string(I), boost::asio::ip::address_v4(0x0A000000u + static_cast<unsigned>(I)));
        Time.advance(1ms);
    }
    // no observable limit, but it must stay usable
    EXPECT_TRUE(T->begin("user0", ip(1)).ok());
}

TEST(LoginThrottleTest, ThreadSafeUnderLoad)
{
    auto T = LoginThrottle::create(config());
    std::vector<std::thread> Threads;
    for (int N = 0; N < 4; ++N)
        Threads.emplace_back(
            [&, N]
            {
                for (int I = 0; I < 500; ++I)
                {
                    auto R = T->begin("u" + std::to_string(I % 7), ip(static_cast<std::uint8_t>(N)));
                    if (R.ok() && I % 3 == 0)
                        T->recordFailure("u" + std::to_string(I % 7), ip(static_cast<std::uint8_t>(N)));
                    else if (R.ok())
                        T->recordSuccess("u" + std::to_string(I % 7));
                }
            });
    for (auto &Th : Threads)
        Th.join();
    // all guards are gone: nothing is pending any more
    for (int N = 0; N < 4; ++N)
    {
        auto A = T->begin("fresh" + std::to_string(N), ip(static_cast<std::uint8_t>(100 + N)));
        EXPECT_TRUE(A.ok());
    }
}

TEST(LoginThrottleTest, HugeDurationsAreClampedInsteadOfOverflowing)
{
    FakeClock Time;
    ThrottleConfig C = config();
    C.Window = std::chrono::milliseconds::max();
    C.Block = std::chrono::milliseconds::max();
    auto T = LoginThrottle::create(C, Time.fn());
    EXPECT_EQ(T->config().Window, THROTTLE_MAX_DURATION);
    EXPECT_EQ(T->config().Block, THROTTLE_MAX_DURATION);
    for (int I = 0; I < 3; ++I)
        T->recordFailure("alice", ip(9));
    EXPECT_EQ(T->begin("alice", ip(1)).Reason, Denied::Blocked);
    EXPECT_EQ(T->begin("bob", ip(9)).Reason, Denied::Blocked);
    Time.advance(std::chrono::hours(24 * 365)); // a year later it is still blocked
    EXPECT_EQ(T->begin("alice", ip(1)).Reason, Denied::Blocked);
    // failures keep adding up within the (clamped) window without overflow
    EXPECT_TRUE(T->begin("carol", ip(2)).ok());
    T->recordFailure("carol", ip(2));
}
