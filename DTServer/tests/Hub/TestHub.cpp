#include "Hub/Hub.h"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace DIGITAL_TWIN_SERVER;
using namespace boost::asio::experimental::awaitable_operators;
namespace asio = boost::asio;

namespace
{
    Message makeMessage(const std::string &Payload, Origin From = Origin::Client)
    {
        return Message{From, makeTopic("t/x"), Bytes(std::string_view(Payload)), 1};
    }

    /** A minimal HubBackend: one subscriber list, no topic matching (everything matches). */
    class FakeBackend final : public HubBackend
    {
    public:
        SubscribeResult subscribe(std::string_view Filter, std::size_t Capacity, bool ClientsOnly) override
        {
            if (Capacity == 0)
                return {std::nullopt, HubError::ZeroCapacity};
            if (Filter.empty())
                return {std::nullopt, HubError::InvalidFilter};
            auto Channel = std::make_shared<HubChannel>(Capacity);
            Subs.push_back({Channel, ClientsOnly});
            return {HubSubscription(Channel), std::nullopt};
        }
        std::optional<HubError> publish(std::string_view Topic, Bytes Payload) override
        {
            if (Topic.empty())
                return HubError::InvalidTopic;
            for (auto &Sub : Subs)
                if (!Sub.ClientsOnly && Sub.Channel->offer(Message{Origin::Server, makeTopic(Topic), Payload, nowUnixMs()}) ==
                                            HubChannel::OfferResult::Dropped)
                    ++DroppedCount;
            return std::nullopt;
        }
        std::uint64_t droppedTotal() const override { return DroppedCount; }
        bool flush(std::chrono::milliseconds) override { return FlushResult; }
        bool FlushResult = true;

        struct Sub
        {
            std::shared_ptr<HubChannel> Channel;
            bool ClientsOnly;
        };
        std::vector<Sub> Subs;
        std::uint64_t DroppedCount = 0;
    };
}

TEST(HubChannelTest, SlowSubscriberDropsAndCounts)
{
    auto Channel = std::make_shared<HubChannel>(2);
    HubSubscription Sub(Channel);
    for (int I = 0; I < 10; ++I)
        Channel->offer(makeMessage(std::to_string(I)));
    EXPECT_EQ(Sub.dropped(), 8u);
    EXPECT_EQ(Sub.tryRecv()->Payload.view(), "0");
    EXPECT_EQ(Sub.tryRecv()->Payload.view(), "1");
    EXPECT_FALSE(Sub.tryRecv().has_value());
}

TEST(HubChannelTest, DroppingTheSubscriptionClosesTheChannel)
{
    auto Channel = std::make_shared<HubChannel>(2);
    {
        HubSubscription Sub(Channel);
        EXPECT_EQ(Channel->offer(makeMessage("a")), HubChannel::OfferResult::Queued);
    }
    EXPECT_TRUE(Channel->consumerClosed());
    EXPECT_EQ(Channel->offer(makeMessage("b")), HubChannel::OfferResult::Closed);
}

TEST(HubChannelTest, BlockingRecvTimesOutAndWakes)
{
    auto Channel = std::make_shared<HubChannel>(4);
    HubSubscription Sub(Channel);
    Message Out;
    EXPECT_EQ(Sub.recv(Out, std::chrono::milliseconds(20)), HubChannel::RecvStatus::Timeout);
    std::thread Producer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Channel->offer(makeMessage("late"));
    });
    EXPECT_EQ(Sub.recv(Out, std::chrono::seconds(5)), HubChannel::RecvStatus::Message);
    EXPECT_EQ(Out.Payload.view(), "late");
    Producer.join();
}

TEST(HubChannelTest, ProducerCloseDeliversQueuedThenEnds)
{
    auto Channel = std::make_shared<HubChannel>(4);
    HubSubscription Sub(Channel);
    Channel->offer(makeMessage("last"));
    Channel->closeProducer();
    Message Out;
    EXPECT_EQ(Sub.recv(Out, std::chrono::milliseconds(0)), HubChannel::RecvStatus::Message);
    EXPECT_EQ(Sub.recv(Out, std::chrono::seconds(5)), HubChannel::RecvStatus::Closed);
    EXPECT_FALSE(Sub.recvWait().has_value());
}

TEST(HubChannelTest, AsyncRecvFromACoroutine)
{
    asio::io_context Context;
    auto Channel = std::make_shared<HubChannel>(4);
    HubSubscription Sub(Channel);
    std::vector<std::string> Got;
    bool Ended = false;
    asio::co_spawn(
        Context,
        [&]() -> asio::awaitable<void> {
            for (;;)
            {
                auto Item = co_await Sub.asyncRecv();
                if (!Item.hasMessage())
                    break;
                Got.push_back(std::string(Item.Item.Payload.view()));
            }
            Ended = true;
        },
        asio::detached);
    std::thread Producer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Channel->offer(makeMessage("one"));
        Channel->offer(makeMessage("two"));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Channel->closeProducer();
    });
    Context.run();
    Producer.join();
    EXPECT_TRUE(Ended);
    ASSERT_EQ(Got.size(), 2u);
    EXPECT_EQ(Got[0], "one");
    EXPECT_EQ(Got[1], "two");
}

TEST(HubChannelTest, AsyncRecvRacedWithATimerStopsWaiting)
{
    asio::io_context Context;
    auto Channel = std::make_shared<HubChannel>(4);
    HubSubscription Sub(Channel);
    bool TimerWon = false;
    bool Finished = false;
    asio::co_spawn(
        Context,
        [&]() -> asio::awaitable<void> {
            const auto Executor = co_await asio::this_coro::executor;
            asio::steady_timer Timer(Executor, std::chrono::milliseconds(30));
            auto Result = co_await (Sub.asyncRecv() || Timer.async_wait(asio::use_awaitable));
            TimerWon = Result.index() == 1;
            Finished = true;
        },
        asio::detached);
    Context.run(); // must return: nothing arrives, the timer cancels the wait
    EXPECT_TRUE(Finished);
    EXPECT_TRUE(TimerWon);
    // The cancelled waiter is gone: a later offer queues and a new receive works.
    EXPECT_EQ(Channel->offer(makeMessage("after")), HubChannel::OfferResult::Queued);
    EXPECT_EQ(Sub.tryRecv()->Payload.view(), "after");
}

TEST(HubChannelTest, AsyncRecvCancelledThroughItsSlotIsInterrupted)
{
    asio::io_context Context;
    auto Channel = std::make_shared<HubChannel>(4);
    HubSubscription Sub(Channel);
    asio::cancellation_signal Signal;
    std::optional<HubChannel::RecvStatus> Got;
    asio::co_spawn(
        Context,
        [&]() -> asio::awaitable<void> {
            co_await asio::this_coro::throw_if_cancelled(false);
            Got = (co_await Sub.asyncRecv()).Status;
        },
        asio::bind_cancellation_slot(Signal.slot(), asio::detached));
    Context.poll();
    EXPECT_FALSE(Got.has_value());
    Signal.emit(asio::cancellation_type::terminal);
    Context.poll();
    ASSERT_TRUE(Got.has_value());
    EXPECT_EQ(*Got, HubChannel::RecvStatus::Interrupted);
}

TEST(HubChannelTest, InterruptWakesABlockingRecvFromAnotherThread)
{
    auto Channel = std::make_shared<HubChannel>(4);
    HubSubscription Sub(Channel);
    std::thread Stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Sub.interrupt();
    });
    Message Out;
    EXPECT_EQ(Sub.recv(Out, std::chrono::seconds(10)), HubChannel::RecvStatus::Interrupted);
    Stopper.join();
    // Sticky: further receives return at once, even with a message queued; tryRecv still drains.
    Channel->offer(makeMessage("queued"));
    EXPECT_EQ(Sub.recv(Out, std::chrono::seconds(10)), HubChannel::RecvStatus::Interrupted);
    EXPECT_EQ(Sub.tryRecv()->Payload.view(), "queued");
    Sub.resetInterrupt();
    Channel->offer(makeMessage("again"));
    EXPECT_EQ(Sub.recv(Out, std::chrono::seconds(10)), HubChannel::RecvStatus::Message);
}

TEST(HubChannelTest, InterruptWakesAPendingAsyncRecvFromAnotherThread)
{
    asio::io_context Context;
    auto Channel = std::make_shared<HubChannel>(4);
    HubSubscription Sub(Channel);
    std::optional<HubChannel::RecvStatus> Got;
    asio::co_spawn(
        Context,
        [&]() -> asio::awaitable<void> { Got = (co_await Sub.asyncRecv()).Status; },
        asio::detached);
    std::thread Stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Sub.interrupt();
    });
    Context.run();
    Stopper.join();
    ASSERT_TRUE(Got.has_value());
    EXPECT_EQ(*Got, HubChannel::RecvStatus::Interrupted);
}

TEST(HubChannelTest, DestroyingTheSubscriptionCompletesAPendingAsyncRecv)
{
    asio::io_context Context;
    auto Channel = std::make_shared<HubChannel>(4);
    auto Sub = std::make_unique<HubSubscription>(Channel);
    std::optional<HubChannel::RecvStatus> Got;
    std::atomic<bool> Started{false};
    asio::co_spawn(
        Context,
        [&]() -> asio::awaitable<void> {
            auto Receive = Sub->asyncRecv(); // captures the channel now
            Started = true;
            Got = (co_await std::move(Receive)).Status;
        },
        asio::detached);
    std::thread Destroyer([&] {
        while (!Started)
            std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Sub.reset(); // another thread, while the coroutine waits
    });
    Context.run();
    Destroyer.join();
    ASSERT_TRUE(Got.has_value());
    EXPECT_EQ(*Got, HubChannel::RecvStatus::Closed);
}

TEST(HubTest, DelegatesToTheBackendAndValidates)
{
    auto Backend = std::make_shared<FakeBackend>();
    Hub TheHub(Backend);
    EXPECT_EQ(TheHub.subscribe("a", 0).Error, HubError::ZeroCapacity);
    EXPECT_EQ(TheHub.subscribe("", 1).Error, HubError::InvalidFilter);
    auto All = TheHub.subscribe("#", 8);
    auto Clients = TheHub.subscribeClients("#", 1);
    ASSERT_TRUE(All);
    ASSERT_TRUE(Clients);
    EXPECT_FALSE(TheHub.publish("t", Bytes(std::string_view("x"))).has_value());
    EXPECT_EQ(TheHub.publish("", Bytes()), HubError::InvalidTopic);
    EXPECT_EQ(All.Subscription->tryRecv()->MessageOrigin, Origin::Server);
    EXPECT_FALSE(Clients.Subscription->tryRecv().has_value());
}

TEST(HubTest, DefaultHubIsClosed)
{
    Hub Closed;
    EXPECT_EQ(Closed.subscribe("a", 1).Error, HubError::Closed);
    EXPECT_EQ(Closed.publish("a", Bytes()), HubError::Closed);
    EXPECT_EQ(Closed.droppedTotal(), 0u);
    EXPECT_FALSE(Closed.flush(std::chrono::milliseconds(1)));
}

TEST(HubTest, FlushGoesToTheBackend)
{
    auto Backend = std::make_shared<FakeBackend>();
    const Hub TheHub(Backend);
    EXPECT_TRUE(TheHub.flush(std::chrono::milliseconds(1)));
    Backend->FlushResult = false;
    EXPECT_FALSE(TheHub.flush(std::chrono::milliseconds(1)));
}

TEST(HubTest, ErrorTextsMatchRust)
{
    EXPECT_STREQ(hubErrorMessage(HubError::InvalidFilter), "invalid topic filter");
    EXPECT_STREQ(hubErrorMessage(HubError::Closed), "the broker has been shut down");
}

TEST(MessageTest, NowUnixMsIsPlausible)
{
    EXPECT_GT(nowUnixMs(), 1'700'000'000'000LL);
}
