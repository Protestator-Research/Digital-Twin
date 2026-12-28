// Port of the non-HTTP unit tests of DTServerRust/src/auth/sysml.rs (URL building, redaction, login cache) and the
// libcurl is initialised by the CurlEnvironment of tests/TestMain.cpp.

#include "Auth/SysmlAuthenticator.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <curl/curl.h>
#include <gtest/gtest.h>

#include "Logging/Redact.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace std::chrono_literals;

namespace
{
    std::span<const std::uint8_t> bytes(std::string_view Text)
    {
        return {reinterpret_cast<const std::uint8_t *>(Text.data()), Text.size()};
    }

    struct FakeClock
    {
        std::shared_ptr<std::chrono::steady_clock::time_point> Now =
            std::make_shared<std::chrono::steady_clock::time_point>(std::chrono::steady_clock::now());
        AuthClock fn() const
        {
            auto Time = Now;
            return [Time] { return *Time; };
        }
        void advance(std::chrono::milliseconds By) const { *Now += By; }
    };
}

TEST(SysmlUrlTest, UrlBuildingFollowsTheCppClient)
{
    EXPECT_EQ(loginUrl("structura.example", 443), "https://structura.example/login");
    EXPECT_EQ(loginUrl("structura.example", 80), "http://structura.example/login");
    EXPECT_EQ(loginUrl("localhost", 8088), "http://localhost:8088/login");
    // an address with a scheme is used as it is, the port is ignored
    EXPECT_EQ(loginUrl("https://h.example", 8088), "https://h.example/login");
    EXPECT_EQ(loginUrl("http://h.example:9000/", 1), "http://h.example:9000/login");
    // with a path
    EXPECT_EQ(loginUrl("https://h.example/api/", 443), "https://h.example/api/login");
}

TEST(SysmlUrlTest, UrlsAreRedactedForLogs)
{
    EXPECT_EQ(redactUrl("https://u:p@h.example/api"), "https://***@h.example/api");
    EXPECT_EQ(redactUrl("http://u@h:8/x@y"), "http://***@h:8/x@y");
    EXPECT_EQ(redactUrl("http://h.example/a@b"), "http://h.example/a@b");
    EXPECT_EQ(redactUrl("h.example"), "h.example");
}

TEST(SysmlOptionsTest, DefaultsAreTheRustDefaults)
{
    const SysmlAuthOptions Options;
    EXPECT_EQ(Options.CacheTtl, 300s);
    EXPECT_EQ(Options.MaxConcurrent, 8u);
    EXPECT_EQ(Options.ConnectTimeout, 10s);
    EXPECT_EQ(Options.Timeout, 15s);
}

TEST(SysmlAuthenticatorTest, ForAddressBuildsTheLoginUrl)
{
    EXPECT_EQ(SysmlAuthenticator::forAddress("localhost", 8088)->url(), "http://localhost:8088/login");
}

TEST(LoginCacheTest, CacheHitExpiryAndPasswordChange)
{
    FakeClock Time;
    LoginCache Cache(10s, 16, Time.fn());
    EXPECT_FALSE(Cache.contains("u", bytes("pw")));
    Cache.insert("u", bytes("pw"));
    EXPECT_TRUE(Cache.contains("u", bytes("pw")));
    // another password or user is no hit
    EXPECT_FALSE(Cache.contains("u", bytes("other")));
    EXPECT_FALSE(Cache.contains("v", bytes("pw")));
    Time.advance(9s);
    EXPECT_TRUE(Cache.contains("u", bytes("pw")));
    Time.advance(2s);
    EXPECT_FALSE(Cache.contains("u", bytes("pw")));
    EXPECT_EQ(Cache.size(), 0u);
}

TEST(LoginCacheTest, CacheIsBoundedAndCanBeDisabled)
{
    FakeClock Time;
    LoginCache Cache(100s, 3, Time.fn());
    for (std::uint8_t I = 0; I < 3; ++I)
    {
        const std::uint8_t Pw[] = {I};
        Cache.insert("u", Pw);
        Time.advance(1s);
    }
    const std::uint8_t Nine[] = {9};
    Cache.insert("u", Nine);
    EXPECT_EQ(Cache.size(), 3u);
    // the oldest one was dropped
    const std::uint8_t Zero[] = {0}, One[] = {1};
    EXPECT_FALSE(Cache.contains("u", Zero));
    EXPECT_TRUE(Cache.contains("u", One) && Cache.contains("u", Nine));

    LoginCache Off(0ms, 3, Time.fn());
    Off.insert("u", bytes("pw"));
    EXPECT_FALSE(Off.contains("u", bytes("pw")));
    EXPECT_EQ(Off.size(), 0u);
}

TEST(LoginCacheTest, CacheKeyDoesNotHoldThePassword)
{
    LoginCache Cache(10s, 4);
    const auto Derived = Cache.key("u", bytes("secret-password"));
    ASSERT_TRUE(Derived.has_value());
    const auto &[User, Hash] = *Derived;
    EXPECT_EQ(User, "u");
    const std::string HashText(Hash.begin(), Hash.end());
    EXPECT_EQ(HashText.find("secret"), std::string::npos);
    // the salt differs between caches
    LoginCache Other(10s, 4);
    EXPECT_NE(Other.key("u", bytes("secret-password"))->second, Hash);
    // and the key is stable within one cache
    EXPECT_EQ(Cache.key("u", bytes("secret-password"))->second, Hash);
}

TEST(LoginCacheTest, ExpiredEntriesAreDroppedBeforeTheOldestLiveOne)
{
    FakeClock Time;
    LoginCache Cache(10s, 2, Time.fn());
    Cache.insert("a", bytes("1"));
    Time.advance(5s);
    Cache.insert("b", bytes("2"));
    Time.advance(6s); // "a" expired, "b" alive
    Cache.insert("c", bytes("3"));
    EXPECT_TRUE(Cache.contains("b", bytes("2")));
    EXPECT_TRUE(Cache.contains("c", bytes("3")));
}

TEST(DeadlineLimiterTest, WaitIsBoundedByTheDeadline)
{
    DeadlineLimiter Limiter(1);
    EXPECT_TRUE(Limiter.acquire(std::chrono::steady_clock::now() + 1s));
    const auto Start = std::chrono::steady_clock::now();
    EXPECT_FALSE(Limiter.acquire(Start + 100ms));
    EXPECT_GE(std::chrono::steady_clock::now() - Start, 90ms);
    Limiter.release();
    EXPECT_TRUE(Limiter.acquire(std::chrono::steady_clock::now() + 1s));
}

TEST(LoginCacheTest, FailingHashFailsClosed)
{
    FakeClock Time;
    int Calls = 0;
    LoginCacheHooks Hooks;
    Hooks.Hash = [&Calls](std::span<const std::uint8_t>, std::span<const std::uint8_t>)
        -> std::optional<std::array<std::uint8_t, 32>>
    {
        ++Calls;
        return std::nullopt; // e.g. EVP_MD_CTX_new() returned null
    };
    LoginCache Cache(10s, 4, Time.fn(), Hooks);
    EXPECT_FALSE(Cache.key("u", bytes("pw")).has_value());
    // nothing is stored, and every password of every user is a miss (never an all-zero "hit")
    Cache.insert("u", bytes("pw"));
    EXPECT_EQ(Cache.size(), 0u);
    EXPECT_FALSE(Cache.contains("u", bytes("pw")));
    EXPECT_FALSE(Cache.contains("u", bytes("anything else")));
    EXPECT_GT(Calls, 0);
}

TEST(LoginCacheTest, HashFailingOnlyLaterNeverHitsAnotherPassword)
{
    FakeClock Time;
    bool Fail = false;
    LoginCacheHooks Hooks;
    Hooks.Hash = [&Fail](std::span<const std::uint8_t> Salt, std::span<const std::uint8_t> Pw)
        -> std::optional<std::array<std::uint8_t, 32>>
    {
        if (Fail)
            return std::nullopt;
        std::array<std::uint8_t, 32> Out{};
        for (std::size_t I = 0; I < Pw.size(); ++I)
            Out[I % 32] ^= static_cast<std::uint8_t>(Pw[I] + I + 1 + Salt[0]);
        return Out;
    };
    LoginCache Cache(10s, 4, Time.fn(), Hooks);
    Cache.insert("u", bytes("pw"));
    EXPECT_TRUE(Cache.contains("u", bytes("pw")));
    Fail = true;
    EXPECT_FALSE(Cache.contains("u", bytes("pw")));
    EXPECT_FALSE(Cache.contains("u", bytes("wrong")));
}

TEST(LoginCacheTest, NoSaltDisablesTheCache)
{
    FakeClock Time;
    LoginCacheHooks Hooks;
    Hooks.Salt = [](std::span<std::uint8_t>) { return false; };
    LoginCache Cache(10s, 4, Time.fn(), Hooks);
    Cache.insert("u", bytes("pw"));
    EXPECT_EQ(Cache.size(), 0u);
    EXPECT_FALSE(Cache.contains("u", bytes("pw")));
    EXPECT_FALSE(Cache.key("u", bytes("pw")).has_value());

    LoginCacheHooks Throwing;
    Throwing.Salt = [](std::span<std::uint8_t>) -> bool { throw std::runtime_error("no entropy"); };
    LoginCache Other(10s, 4, Time.fn(), Throwing);
    Other.insert("u", bytes("pw"));
    EXPECT_FALSE(Other.contains("u", bytes("pw")));
}

TEST(LoginCacheTest, HugeTtlIsClampedInsteadOfOverflowing)
{
    FakeClock Time;
    LoginCache Cache(std::chrono::milliseconds::max(), 4, Time.fn());
    Cache.insert("u", bytes("pw"));
    EXPECT_TRUE(Cache.contains("u", bytes("pw")));
    Time.advance(std::chrono::hours(24 * 365)); // a year later it is still valid
    EXPECT_TRUE(Cache.contains("u", bytes("pw")));
    EXPECT_FALSE(Cache.contains("u", bytes("other")));

    LoginCache Negative(std::chrono::milliseconds::min(), 4, Time.fn());
    Negative.insert("u", bytes("pw"));
    EXPECT_FALSE(Negative.contains("u", bytes("pw")));
}

TEST(SysmlAuthenticatorTest, ExceptionsNeverEscapeCheck)
{
    SysmlAuthOptions Options;
    Options.CacheHooks.Hash = [](std::span<const std::uint8_t>, std::span<const std::uint8_t>)
        -> std::optional<std::array<std::uint8_t, 32>> { throw std::runtime_error("hunter2 exploded"); };
    SysmlAuthenticator Auth("http://127.0.0.1:1/login", Options);
    AuthOutcome Outcome;
    EXPECT_NO_THROW(Outcome = Auth.check("alice", bytes("hunter2"), std::chrono::steady_clock::now() + 30s));
    EXPECT_EQ(Outcome, AuthOutcome::unavailable("login check failed"));
}

TEST(DeadlineLimiterTest, WaitersAreServedInOrderOfArrival)
{
    DeadlineLimiter Limiter(1);
    ASSERT_TRUE(Limiter.acquire(std::chrono::steady_clock::now() + 5s));
    std::mutex OrderMutex;
    std::vector<int> Order;
    std::vector<std::thread> Threads;
    for (int I = 0; I < 5; ++I)
    {
        Threads.emplace_back(
            [&, I]
            {
                if (Limiter.acquire(std::chrono::steady_clock::now() + 20s))
                {
                    {
                        std::lock_guard Lock(OrderMutex);
                        Order.push_back(I);
                    }
                    std::this_thread::sleep_for(10ms);
                    Limiter.release();
                }
            });
        std::this_thread::sleep_for(100ms); // this waiter is queued before the next one starts
    }
    Limiter.release();
    for (auto &T : Threads)
        T.join();
    EXPECT_EQ(Order, (std::vector<int>{0, 1, 2, 3, 4}));
}

TEST(DeadlineLimiterTest, ATimedOutWaiterDoesNotBlockTheOnesBehindIt)
{
    DeadlineLimiter Limiter(1);
    ASSERT_TRUE(Limiter.acquire(std::chrono::steady_clock::now() + 5s));
    std::atomic<bool> FirstGotIt{true}, SecondGotIt{false};
    std::thread First([&] { FirstGotIt = Limiter.acquire(std::chrono::steady_clock::now() + 150ms); });
    std::this_thread::sleep_for(50ms);
    std::thread Second(
        [&]
        {
            SecondGotIt = Limiter.acquire(std::chrono::steady_clock::now() + 10s);
            if (SecondGotIt)
                Limiter.release();
        });
    std::this_thread::sleep_for(250ms); // the first waiter has given up by now
    Limiter.release();
    First.join();
    Second.join();
    EXPECT_FALSE(FirstGotIt);
    EXPECT_TRUE(SecondGotIt);
}
