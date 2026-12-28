// Tests of Broker.h / Broker.cpp (DTServerRust/src/broker/mod.rs has no unit tests; its behaviour is covered by the
// integration tests, these are the C++ specific parts: the lifetime of the io thread, the options, the ownership rule).

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <stdexcept>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/v6_only.hpp>

#include "Broker/Broker.h"
#include "Broker/BrokerTestSupport.h"
#include "Broker/IntegrationSupport.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    TEST(Broker, StartsOnAnEphemeralPortAndListensDualStack)
    {
        auto Server = startBroker();
        EXPECT_NE(Server->port(), 0);
        EXPECT_EQ(Server->localAddr().port(), Server->port());
        EXPECT_EQ(Server->connectionCount(), 0u);
        EXPECT_EQ(Server->subscriptionCount(), 0u);
        RawClient Raw = RawClient::connected(Server->port(), "x");
        EXPECT_EQ(Server->connectionCount(), 1u);
        EXPECT_EQ(Server->clientCount(), 1u);
        Server->shutdown();
    }

    TEST(Broker, ShutdownIsIdempotentAndTheDestructorAfterItIsHarmless)
    {
        auto Server = startBroker();
        Server->shutdown();
        Server->shutdown();
        EXPECT_EQ(Server->subscriptionCount(), 0u);
        Server.reset();
    }

    TEST(Broker, DestructionWithoutShutdownDoesNotHangWithOpenConnections)
    {
        auto Server = startBroker();
        std::vector<RawClient> Clients;
        for (int I = 0; I < 5; ++I)
            Clients.push_back(RawClient::connected(Server->port(), "c" + std::to_string(I)));
        const auto Started = std::chrono::steady_clock::now();
        Server.reset();
        EXPECT_LT(std::chrono::steady_clock::now() - Started, 5s);
        for (RawClient &Client : Clients)
            EXPECT_FALSE(Client.readUntilClosed().has_value());
    }

    TEST(Broker, StartAndShutdownFromDifferentThreads)
    {
        std::unique_ptr<Broker> Server;
        std::thread Starter([&] { Server = startBroker(); });
        Starter.join();
        RawClient Raw = RawClient::connected(Server->port(), "x");
        std::thread Stopper([&] { Server->shutdown(); });
        Stopper.join();
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
    }

    TEST(Broker, TheSharedThrottleIsTheOneOfTheBroker)
    {
        auto Shared = LoginThrottle::create(ThrottleConfig{});
        BrokerOptions Options;
        Options.SharedThrottle = Shared;
        auto Server = startBroker(std::move(Options));
        EXPECT_EQ(Server->throttle(), Shared);
        auto Own = startBroker();
        EXPECT_NE(Own->throttle(), nullptr);
        EXPECT_NE(Own->throttle(), Shared);
    }

    TEST(Broker, ReceiveMaximumZeroIsRaisedToOne)
    {
        BrokerLimits Limits;
        Limits.ReceiveMaximum = 0;
        auto Server = startBroker(Limits, ProtocolMode::V5);
        auto [Raw, Body] = RawClient::connected5(Server->port(), "rm");
        // Receive Maximum 1 is announced (property 0x21)
        bool Found = false;
        for (std::size_t I = 3; I + 2 < Body.size(); ++I)
            if (Body[I] == 0x21 && Body[I + 1] == 0 && Body[I + 2] == 1)
                Found = true;
        EXPECT_TRUE(Found);
    }

    TEST(Broker, AFailedStartReturnsPromptlyAndLeavesNothingBehind)
    {
        // The port is taken, by a dual stack and by an IPv4 listener (the broker tries both): start() throws, and the io
        // thread is not kept alive by anything (it is joined).
        boost::asio::io_context Other;
        boost::asio::ip::tcp::acceptor Taken(Other);
        {
            const boost::asio::ip::tcp::endpoint Any(boost::asio::ip::address_v6::any(), 0);
            Taken.open(Any.protocol());
            Taken.set_option(boost::asio::ip::v6_only(false));
            Taken.bind(Any);
            Taken.listen();
        }
        const std::uint16_t Port = Taken.local_endpoint().port();
        boost::asio::ip::tcp::acceptor TakenV4(Other, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::any(), Port));
        const auto Started = std::chrono::steady_clock::now();
        EXPECT_THROW(Broker::start(Port, BrokerOptions{}), boost::system::system_error);
        EXPECT_LT(std::chrono::steady_clock::now() - Started, 3s);
        // the port is free again afterwards and a broker can be started on another one
        Taken.close();
        TakenV4.close();
        auto Server = startBroker();
        EXPECT_NE(Server->port(), 0);
    }

    TEST(Broker, TheBrokerShutsTheStoreDownAndNoBarrierStaysParked)
    {
        auto Store = std::make_shared<RecordingSessionStore>();
        BrokerOptions Options;
        Options.Store = Store;
        auto Server = startBroker(std::move(Options));
        {
            auto [Raw, Present] = RawClient::connectedSession(Server->port(), "persistent", false);
            (void)Present;
            Store->hold();
            Raw.send(subscribeQos(1, {{"t", 1}}));
            EXPECT_TRUE(eventually([&] { return Store->held() == 1; }));
            Server->shutdown();
        }
        EXPECT_EQ(Store->shutdownCalls(), 1u);
        EXPECT_EQ(Store->held(), 0u) << "the parked barrier was completed (with false) by the shutdown of the store";
        Server->shutdown();
        EXPECT_EQ(Store->shutdownCalls(), 1u) << "idempotent";
    }

    TEST(Broker, CallsOnTheIoThreadFailLoudlyInsteadOfDeadlocking)
    {
        // The wall clock of the broker is called by the sweeper on the io thread: run the calls from there.
        std::atomic<Broker *> Target{nullptr};
        std::atomic<int> Done{0};
        std::atomic<bool> CountThrew{false};
        std::atomic<bool> ClientThrew{false};
        std::atomic<bool> ShutdownReturned{false};
        std::atomic<bool> Started{false};
        BrokerOptions Options;
        Options.SweepInterval = 10ms;
        Options.Clock = [&]() -> std::int64_t {
            Broker *Server = Target.load();
            if (Server && !Started.exchange(true))
            {
                try
                {
                    (void)Server->subscriptionCount();
                }
                catch (const std::logic_error &)
                {
                    CountThrew = true;
                }
                try
                {
                    (void)Server->clientCount();
                }
                catch (const std::logic_error &)
                {
                    ClientThrew = true;
                }
                Server->shutdown(); // must return (and do nothing)
                ShutdownReturned = true;
                Done = 1;
            }
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
        };
        auto Server = startBroker(std::move(Options));
        Target = Server.get();
        ASSERT_TRUE(eventually([&] { return Done.load() == 1; })) << "the io thread is stuck";
        EXPECT_TRUE(CountThrew);
        EXPECT_TRUE(ClientThrew);
        EXPECT_TRUE(ShutdownReturned);
        // the broker still works and shuts down normally from this thread
        RawClient Raw = RawClient::connected(Server->port(), "after");
        EXPECT_EQ(Server->clientCount(), 1u);
        Server->shutdown();
    }

    TEST(Broker, ConnectionObjectsAreDestroyedAfterEveryWayOfEnding)
    {
        // A cycle Connection -> SessionOut -> sink -> Connection (or via the session) would keep the objects alive for
        // ever: the count of live connection objects must return to 0 after each way a connection can end.
        BrokerLimits Limits;
        Limits.ConnectTimeoutSeconds = 1;
        Limits.MaxPendingSendBytes = 32 * 1024;
        BrokerOptions Options;
        Options.Limits = Limits;
        Options.Protocol = ProtocolMode::Both;
        Options.Store = nullptr;
        auto Server = Broker::start(0, std::move(Options));
        const std::uint16_t Port = Server->port();
        // never sent CONNECT: closed at the CONNECT timeout
        { RawClient Silent = RawClient::open(Port); EXPECT_FALSE(Silent.readUntilClosed().has_value()); }
        // clean DISCONNECT, and a connection that is just dropped
        {
            RawClient A = RawClient::connected(Port, "a");
            A.send({0xE0, 0});
            EXPECT_FALSE(A.readUntilClosed().has_value());
            RawClient B = RawClient::connected(Port, "b");
        }
        // a persistent session that stays behind offline, and a take-over of a session
        {
            auto [One, Present] = RawClient::connectedSession(Port, "keep", false);
            auto [Two, PresentTwo] = RawClient::connectedSession(Port, "keep", false);
            EXPECT_TRUE(PresentTwo);
            EXPECT_FALSE(One.readUntilClosed().has_value());
        }
        // a protocol error and a slow client
        {
            RawClient Bad = RawClient::connected(Port, "bad");
            Bad.send(publishPacket("a/+", "x"));
            EXPECT_FALSE(Bad.readUntilClosed().has_value());
        }
        EXPECT_TRUE(eventually([&] { return Server->aliveConnections() == 0; })) << "alive: " << Server->aliveConnections();
        EXPECT_TRUE(eventually([&] { return Server->connectionCount() == 0; }));
        // the offline session is still there, the connections are not
        EXPECT_EQ(Server->clientCount(), 1u);
    }
}
