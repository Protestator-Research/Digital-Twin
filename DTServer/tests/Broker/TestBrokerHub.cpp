// Port of the unit tests of DTServerRust/src/hub.rs (6 tests) against the broker's HubBackend (BrokerHub), plus tests of
// the contract at HubBackend::publish (posted delivery, order, closed state, other threads).
// Differences to Rust: Hub::publish is delivered by a handler posted to the io_context, so the tests drive it with
// runReady(); the message size check is the same.

#include "Broker/BrokerCore.h"

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Broker/BrokerTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::Testing;
namespace asio = boost::asio;

namespace
{
    class BrokerHubTest : public ::testing::Test
    {
    protected:
        asio::io_context Context;

        std::shared_ptr<BrokerCore> core(BrokerLimits Limits = {}, ProtocolMode Mode = ProtocolMode::V311)
        {
            BrokerCoreOptions Options;
            Options.Limits = Limits;
            Options.Protocol = Mode;
            return BrokerCore::create(Context.get_executor(), std::move(Options));
        }

        void runReady()
        {
            Context.restart();
            Context.poll();
        }

        static Bytes text(std::string_view Value) { return Bytes(Value); }
    };
}

TEST_F(BrokerHubTest, PublishReachesMatchingSubscribersOnly)
{
    auto Core = core();
    const Hub H = Core->hub();
    auto All = H.subscribe("#", 8);
    auto One = H.subscribe("a/+", 8);
    auto Other = H.subscribe("b", 8);
    ASSERT_TRUE(All && One && Other);
    EXPECT_FALSE(H.publish("a/x", text("1")).has_value());
    runReady();
    const auto First = All.Subscription->tryRecv();
    ASSERT_TRUE(First.has_value());
    EXPECT_EQ(First->Payload, text("1"));
    EXPECT_EQ(First->MessageOrigin, Origin::Server);
    const auto Second = One.Subscription->tryRecv();
    ASSERT_TRUE(Second.has_value());
    EXPECT_EQ(Second->topicView(), "a/x");
    EXPECT_FALSE(Other.Subscription->tryRecv().has_value());
}

TEST_F(BrokerHubTest, ClientOnlySubscriptionsAreNotOfferedServerMessages)
{
    auto Core = core();
    const Hub H = Core->hub();
    auto All = H.subscribe("t/#", 8);
    // capacity 1: a server message that took room would make the client message below a drop
    auto Clients = H.subscribeClients("t/#", 1);
    ASSERT_TRUE(All && Clients);
    for (int I = 0; I < 5; ++I)
        EXPECT_FALSE(H.publish("t/x", text("server")).has_value());
    runReady();
    EXPECT_EQ(Clients.Subscription->dropped(), 0u);
    EXPECT_FALSE(Clients.Subscription->tryRecv().has_value());
    const Message ClientMessage = message("t/x", "client");
    Core->hubBackend()->offer(ClientMessage);
    const auto Got = Clients.Subscription->tryRecv();
    ASSERT_TRUE(Got.has_value());
    EXPECT_EQ(*Got, ClientMessage);
    EXPECT_EQ(Clients.Subscription->dropped(), 0u);
    // the plain subscription still sees both kinds
    int Seen = 0;
    while (All.Subscription->tryRecv())
        ++Seen;
    EXPECT_EQ(Seen, 6);
    EXPECT_FALSE(H.subscribeClients("", 1));
    EXPECT_FALSE(H.subscribeClients("t", 0));
}

TEST_F(BrokerHubTest, SlowSubscriberDropsAndCountsWithoutBlocking)
{
    auto Core = core();
    const Hub H = Core->hub();
    auto Slow = H.subscribe("#", 2);
    ASSERT_TRUE(Slow);
    for (std::uint8_t I = 0; I < 10; ++I)
        EXPECT_FALSE(H.publish("t", Bytes(&I, 1)).has_value());
    runReady();
    EXPECT_EQ(Slow.Subscription->dropped(), 8u);
    EXPECT_EQ(H.droppedTotal(), 8u);
    EXPECT_EQ(Slow.Subscription->tryRecv()->Payload.data()[0], 0);
    EXPECT_EQ(Slow.Subscription->tryRecv()->Payload.data()[0], 1);
    EXPECT_FALSE(Slow.Subscription->tryRecv().has_value());
}

TEST_F(BrokerHubTest, ClosedSubscribersAreRemoved)
{
    auto Core = core();
    const Hub H = Core->hub();
    auto Sub = H.subscribe("#", 1);
    ASSERT_TRUE(Sub);
    EXPECT_FALSE(Core->hubBackend()->isEmpty());
    Sub.Subscription.reset(); // drop(sub)
    EXPECT_FALSE(H.publish("t", text("x")).has_value());
    runReady();
    EXPECT_TRUE(Core->hubBackend()->isEmpty());
}

TEST_F(BrokerHubTest, SizeCheckCountsThePacketIdOfQos1AtTheExactBoundary)
{
    /** Payload sizes (below, at, above the limit) for a publish of `Topic` at QoS 1 in `Mode`. */
    const auto Boundary = [this](ProtocolMode Mode, ProtocolVersion Version, std::string_view Topic) {
        const std::size_t Base = *publishEncodedLen(Version, Topic.size(), 0, QoS::AtLeastOnce);
        // the limit is chosen so that a payload of 100 bytes fills the packet exactly
        BrokerLimits Limits;
        Limits.MaxPacketSize = static_cast<std::uint32_t>(Base + 100);
        auto Core = core(Limits, Mode);
        const Hub H = Core->hub();
        std::vector<std::pair<std::size_t, bool>> Result;
        for (std::size_t N : {99u, 100u, 101u})
            Result.emplace_back(N, !H.publish(Topic, Bytes(std::vector<std::uint8_t>(N, 0))).has_value());
        return Result;
    };
    const std::vector<std::pair<std::size_t, bool>> Expected{{99, true}, {100, true}, {101, false}};
    EXPECT_EQ(Boundary(ProtocolMode::V311, V311, "a/b"), Expected);
    EXPECT_EQ(Boundary(ProtocolMode::Both, V5, "a/b"), Expected);
    // a QoS 0 sizing would have let one more byte pass
    const auto Qos0 = publishEncodedLen(V311, 3, 0, QoS::AtMostOnce);
    const auto Qos1 = publishEncodedLen(V311, 3, 0, QoS::AtLeastOnce);
    EXPECT_EQ(*Qos1, *Qos0 + 2);
    runReady();
}

TEST_F(BrokerHubTest, InputValidation)
{
    auto Core = core();
    const Hub H = Core->hub();
    EXPECT_EQ(H.subscribe("a/#/b", 1).Error, HubError::InvalidFilter);
    EXPECT_EQ(H.subscribe("a", 0).Error, HubError::ZeroCapacity);
    EXPECT_EQ(H.publish("a/+", Bytes()), HubError::InvalidTopic);
    EXPECT_EQ(H.publish("", Bytes()), HubError::InvalidTopic);
    const std::string Long(513, 'a');
    EXPECT_EQ(H.publish(Long, Bytes()), HubError::TopicTooLong);
}

// --- the contract of HubBackend (no Rust counterpart) ---

TEST_F(BrokerHubTest, PublishIsPostedNeverDeliveredInlineAndKeepsItsOrder)
{
    auto Core = core();
    const Hub H = Core->hub();
    auto Sub = H.subscribe("#", 8);
    ASSERT_TRUE(Sub);
    const std::int64_t Before = nowUnixMs();
    for (char C : std::string("abc"))
        EXPECT_FALSE(H.publish("t", Bytes(std::string_view(&C, 1))).has_value());
    // not delivered before the io_context runs, also not on the io thread itself
    EXPECT_FALSE(Sub.Subscription->tryRecv().has_value());
    runReady();
    std::string Order;
    std::int64_t Earliest = std::numeric_limits<std::int64_t>::max();
    while (const auto Item = Sub.Subscription->tryRecv())
    {
        Order += std::string(Item->Payload.view());
        Earliest = std::min(Earliest, Item->ReceivedAtMs);
    }
    EXPECT_EQ(Order, "abc");
    EXPECT_GE(Earliest, Before) << "ReceivedAtMs is taken when publish() is called";
}

TEST_F(BrokerHubTest, ClosedBrokerRefusesAndEndsTheSubscriptionsAfterTheQueuedMessages)
{
    auto Core = core();
    const Hub H = Core->hub();
    auto Sub = H.subscribe("#", 8);
    ASSERT_TRUE(Sub);
    Core->hubBackend()->offer(message("t", "queued"));
    Core->close();
    EXPECT_EQ(H.publish("t", Bytes()), HubError::Closed);
    EXPECT_EQ(H.subscribe("#", 1).Error, HubError::Closed);
    // validation still comes before the closed check, like in Rust
    EXPECT_EQ(H.publish("a/+", Bytes()), HubError::InvalidTopic);
    EXPECT_EQ(Sub.Subscription->tryRecv()->topicView(), "t");
    Message Out;
    EXPECT_EQ(Sub.Subscription->recv(Out, std::chrono::milliseconds(0)), HubChannel::RecvStatus::Closed);
    EXPECT_EQ(Hub().publish("t", Bytes()), HubError::Closed);
}

TEST_F(BrokerHubTest, SubscribeAndPublishFromOtherThreadsFollowTheContract)
{
    auto Core = core();
    const Hub H = Core->hub();
    std::atomic<int> Published{0};
    std::optional<HubSubscription> Sub;
    std::thread Worker([&] {
        // registered synchronously: a publish after subscribe() on the same thread reaches the subscriber
        auto Result = H.subscribe("w/#", 1000);
        Sub = std::move(Result.Subscription);
        for (int I = 0; I < 200; ++I)
        {
            if (!H.publish("w/x", Bytes(std::string_view("p"))))
                Published.fetch_add(1);
        }
    });
    Worker.join();
    ASSERT_TRUE(Sub.has_value());
    EXPECT_EQ(Published.load(), 200);
    runReady();
    int Seen = 0;
    while (Sub->tryRecv())
        ++Seen;
    EXPECT_EQ(Seen, 200);
}

// --- flush(): the barrier for "published, and delivered" ---

TEST_F(BrokerHubTest, FlushReturnsOnceEverythingPublishedBeforeWasDelivered)
{
    auto Core = core();
    const Hub H = Core->hub();
    auto Sub = H.subscribe("#", 1000);
    ASSERT_TRUE(Sub);
    auto Guard = asio::make_work_guard(Context);
    std::thread Io([&] { Context.run(); });
    for (int I = 0; I < 200; ++I)
        EXPECT_FALSE(H.publish("t", Bytes(std::string_view("p"))).has_value());
    EXPECT_TRUE(H.flush(std::chrono::seconds(10)));
    int Seen = 0;
    while (Sub.Subscription->tryRecv())
        ++Seen;
    EXPECT_EQ(Seen, 200) << "everything published before flush() is delivered when it returns";
    Guard.reset();
    Io.join();
}

TEST_F(BrokerHubTest, FlushOfAClosedHubReturnsFalseAtOnce)
{
    auto Core = core();
    const Hub H = Core->hub();
    Core->close();
    const auto Start = std::chrono::steady_clock::now();
    EXPECT_FALSE(H.flush(std::chrono::seconds(10)));
    EXPECT_LT(std::chrono::steady_clock::now() - Start, std::chrono::seconds(5));
    EXPECT_FALSE(Hub().flush(std::chrono::seconds(10)));
}

TEST_F(BrokerHubTest, FlushTimesOutAndIsWokenByClose)
{
    auto Core = core();
    const Hub H = Core->hub();
    // nothing runs the io_context: the no-op is never executed
    EXPECT_FALSE(H.flush(std::chrono::milliseconds(50)));
    std::atomic<bool> Result{true};
    const auto Start = std::chrono::steady_clock::now();
    std::thread Waiter([&] { Result = H.flush(std::chrono::seconds(20)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Core->hubBackend()->close();
    Waiter.join();
    EXPECT_FALSE(Result.load());
    EXPECT_LT(std::chrono::steady_clock::now() - Start, std::chrono::seconds(10));
}

TEST_F(BrokerHubTest, FlushOnTheIoThreadReturnsFalseInsteadOfDeadlocking)
{
    auto Core = core();
    const Hub H = Core->hub();
    std::optional<bool> Result;
    std::chrono::steady_clock::duration Took{};
    asio::post(Context, [&] {
        const auto Start = std::chrono::steady_clock::now();
        Result = H.flush(std::chrono::seconds(20));
        Took = std::chrono::steady_clock::now() - Start;
    });
    runReady();
    ASSERT_TRUE(Result.has_value());
    EXPECT_FALSE(*Result);
    EXPECT_LT(Took, std::chrono::seconds(5));
}

TEST_F(BrokerHubTest, FlushIsSafeWhenTheIoContextGoesAway)
{
    std::optional<asio::io_context> Local(std::in_place);
    BrokerCoreOptions Options;
    auto Core = BrokerCore::create(Local->get_executor(), std::move(Options));
    const Hub H = Core->hub();
    EXPECT_FALSE(H.flush(std::chrono::milliseconds(20)));
    Core->hubBackend()->close();
    Local.reset(); // the posted no-op is destroyed with the io_context: nothing dangles
    EXPECT_FALSE(H.flush(std::chrono::milliseconds(20)));
}
