// Integration tests against the real broker on an ephemeral port. Port of DTServerRust/tests/broker_integration.rs
// (the rumqttc clients are Paho clients here, the raw socket tests use RawClient).

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Broker/IntegrationSupport.h"
#include "Broker/PahoSupport.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    namespace
    {
        HubSubscription subscribeHub(const Hub &Bus, std::string_view Filter, std::size_t Capacity)
        {
            SubscribeResult Result = Bus.subscribe(Filter, Capacity);
            if (!Result)
                throw std::runtime_error("hub subscribe failed");
            return std::move(*Result.Subscription);
        }

        Message receiveHub(HubSubscription &Subscription)
        {
            Message Item;
            if (Subscription.recv(Item, Wait) != HubChannel::RecvStatus::Message)
                throw std::runtime_error("no hub message");
            return Item;
        }

        std::optional<HubError> publishText(const Hub &Bus, std::string_view Topic, std::string_view Payload)
        {
            return Bus.publish(Topic, Bytes(Payload));
        }

        std::string text(const Buf &Bytes)
        {
            return std::string(Bytes.begin(), Bytes.end());
        }

        BrokerLimits limits(const std::function<void(BrokerLimits &)> &Change)
        {
            BrokerLimits Result;
            Change(Result);
            return Result;
        }
    }

    // --- clients written with the Paho library ---

    TEST(BrokerIntegration, PublishSubscribeRoundTripAndConnack)
    {
        auto Server = startBroker();
        auto Sub = PahoClient::connect(Server->port(), "sub");
        auto Publisher = PahoClient::connect(Server->port(), "pub");
        EXPECT_FALSE(Sub->sessionPresent());

        EXPECT_EQ(Sub->subscribe("twin/temperature", 0), std::vector<int>{0});
        Publisher->publish("twin/temperature", "21.5");
        const PahoMessage Got = Sub->nextPublish();
        EXPECT_EQ(Got.Topic, "twin/temperature");
        EXPECT_EQ(Got.Payload, "21.5");
        Server->shutdown();
    }

    TEST(BrokerIntegration, WildcardsAndDeduplication)
    {
        auto Server = startBroker();
        auto Sub = PahoClient::connect(Server->port(), "sub");
        auto Publisher = PahoClient::connect(Server->port(), "pub");
        // "a/b" and "a/+" and "#" all match a/b, the session still gets it once
        for (const char *Filter : {"a/b", "a/+", "#", "x/+/z"})
            Sub->subscribe(Filter, 0);
        Publisher->publish("a/b", "1");
        Publisher->publish("x/y/z", "2");
        EXPECT_EQ(Sub->nextPublish().Topic, "a/b");
        EXPECT_EQ(Sub->nextPublish().Topic, "x/y/z");
        EXPECT_TRUE(Sub->noPublishWithin(Short)) << "duplicate delivery";
        Server->shutdown();
    }

    TEST(BrokerIntegration, WildcardDoesNotDeliverNonMatchingTopics)
    {
        auto Server = startBroker();
        auto Sub = PahoClient::connect(Server->port(), "sub");
        auto Publisher = PahoClient::connect(Server->port(), "pub");
        Sub->subscribe("twin/+/value", 0);
        Sub->subscribe("other/#", 0);
        Publisher->publish("twin/a/other", "no");
        Publisher->publish("twin/a/b/value", "no");
        Publisher->publish("twin/a/value", "yes");
        Publisher->publish("other", "yes2");
        PahoMessage Got = Sub->nextPublish();
        EXPECT_EQ(Got.Topic, "twin/a/value");
        EXPECT_EQ(Got.Payload, "yes");
        Got = Sub->nextPublish();
        EXPECT_EQ(Got.Topic, "other");
        EXPECT_EQ(Got.Payload, "yes2");
        EXPECT_TRUE(Sub->noPublishWithin(Short));
        Server->shutdown();
    }

    TEST(BrokerIntegration, ClientReceivesItsOwnPublish)
    {
        // MQTT 3.1.1 has no no-local option: the publisher is a normal subscriber of its own topic
        auto Server = startBroker();
        auto Client = PahoClient::connect(Server->port(), "self");
        Client->subscribe("t", 0);
        Client->publish("t", "mine");
        const PahoMessage Got = Client->nextPublish();
        EXPECT_EQ(Got.Topic, "t");
        EXPECT_EQ(Got.Payload, "mine");
        Server->shutdown();
    }

    TEST(BrokerIntegration, UnsubscribeStopsDelivery)
    {
        auto Server = startBroker();
        auto Sub = PahoClient::connect(Server->port(), "sub");
        auto Publisher = PahoClient::connect(Server->port(), "pub");
        Sub->subscribe("t", 0);
        Publisher->publish("t", "1");
        Sub->nextPublish();

        Sub->unsubscribe("t");
        Publisher->publish("t", "2");
        EXPECT_TRUE(Sub->noPublishWithin(Short));
        Server->shutdown();
    }

    // --- hub ---

    TEST(BrokerIntegration, HubReceivesClientPublishesAndPublishesToClients)
    {
        auto Server = startBroker();
        Hub Bus = Server->hub();
        HubSubscription Internal = subscribeHub(Bus, "twin/#", 16);
        HubSubscription OnlyConnect = subscribeHub(Bus, "connectToTwin", 16);

        auto Client = PahoClient::connect(Server->port(), "client");
        Client->subscribe("server/+", 0);

        // client -> hub
        Client->publish("twin/x/value", "42");
        Client->publish("connectToTwin", R"({"a":1})");
        Message Item = receiveHub(Internal);
        EXPECT_EQ(Item.topicView(), "twin/x/value");
        EXPECT_EQ(Item.Payload.view(), "42");
        Item = receiveHub(OnlyConnect);
        EXPECT_EQ(Item.topicView(), "connectToTwin");
        EXPECT_EQ(Item.Payload.view(), R"({"a":1})");
        // the client is not an internal subscriber of its own other topic
        EXPECT_FALSE(Internal.tryRecv().has_value());

        // hub -> client
        EXPECT_FALSE(publishText(Bus, "server/status", "hello").has_value());
        const PahoMessage Got = Client->nextPublish();
        EXPECT_EQ(Got.Topic, "server/status");
        EXPECT_EQ(Got.Payload, "hello");
        // internal publishes also reach internal subscribers
        EXPECT_FALSE(publishText(Bus, "twin/y/value", "7").has_value());
        EXPECT_EQ(receiveHub(Internal).topicView(), "twin/y/value");
        Server->shutdown();
    }

    TEST(BrokerIntegration, SlowInternalSubscriberNeverBlocksTheBroker)
    {
        auto Server = startBroker();
        Hub Bus = Server->hub();
        HubSubscription Slow = subscribeHub(Bus, "#", 1); // never read
        auto Client = PahoClient::connect(Server->port(), "client");
        Client->subscribe("t", 0);

        auto Publisher = PahoClient::connect(Server->port(), "pub");
        for (int I = 0; I < 50; ++I)
            Publisher->publish("t", std::to_string(I));
        for (int I = 0; I < 50; ++I)
            EXPECT_EQ(Client->nextPublish().Payload, std::to_string(I));
        EXPECT_EQ(Slow.dropped(), 49u);
        EXPECT_EQ(Bus.droppedTotal(), 49u);
        Server->shutdown();
    }

    // --- protocol violations and limits (raw sockets) ---

    TEST(BrokerIntegration, Qos1PublishIsAcknowledgedWithPuback)
    {
        auto Server = startBroker();
        RawClient Raw = RawClient::connected(Server->port(), "q1");
        Raw.send(publishQos1("t", "x"));
        // packet identifier 1 comes back in the PUBACK, the connection stays open
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0x40);
        EXPECT_EQ(Read.Body, (Buf{0, 1}));
        Raw.send(pingreq());
        EXPECT_EQ(Raw.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(BrokerIntegration, SocketWithoutConnectIsClosedAfterTheTimeout)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.ConnectTimeoutSeconds = 1; }));
        RawClient Raw = RawClient::open(Server->port());
        const auto Started = std::chrono::steady_clock::now();
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        const auto Elapsed = std::chrono::steady_clock::now() - Started;
        EXPECT_GE(Elapsed, 900ms) << "closed too early";
        EXPECT_LT(Elapsed, 4s) << "closed too late";
        Server->shutdown();
    }

    TEST(BrokerIntegration, TricklingBytesDoesNotExtendTheConnectTimeout)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.ConnectTimeoutSeconds = 1; }));
        RawClient Raw = RawClient::open(Server->port());
        const Buf Bytes = connectPacket("slow");
        const auto Started = std::chrono::steady_clock::now();
        // one byte every 300 ms: the CONNECT would only be complete after 5 s
        std::optional<std::chrono::milliseconds> ClosedAfter;
        for (std::size_t I = 0; I + 1 < Bytes.size(); ++I)
        {
            if (!Raw.trySend(Buf{Bytes[I]}))
            {
                ClosedAfter = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - Started);
                break;
            }
            PacketRead Read = Raw.readPacketWithin(300ms);
            if (!Read.timedOut())
            {
                EXPECT_TRUE(Read.closed()) << "unexpected packet";
                ClosedAfter = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - Started);
                break;
            }
        }
        ASSERT_TRUE(ClosedAfter.has_value()) << "connection was not closed while trickling";
        EXPECT_GE(*ClosedAfter, 900ms);
        EXPECT_LT(*ClosedAfter, 2500ms);
        Server->shutdown();
    }

    TEST(BrokerIntegration, FirstPacketNotConnectClosesTheConnection)
    {
        auto Server = startBroker();
        for (const Buf &Bytes : {pingreq(), publishPacket("t", "x"), subscribePacket(1, {"t"})})
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send(Bytes);
            EXPECT_FALSE(Raw.readUntilClosed().has_value()) << "no packet expected before the close";
        }
        Server->shutdown();
    }

    TEST(BrokerIntegration, Mqtt5And31ClientsAreRefused)
    {
        // the default mode is MQTT 3.1.1 only; the MQTT 5 modes are covered in the MQTT 5 tests
        auto Server = startBroker();
        // MQTT 5: protocol level 5 and a properties length byte: CONNACK in the MQTT 5 format with reason code
        // 0x84 (unsupported protocol version) and an empty property block, then closed
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send({0x10, 13, 0, 4, 'M', 'Q', 'T', 'T', 5, 2, 0, 10, 0, 0, 0});
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_EQ(Read.Body, (Buf{0, 0x84, 0}));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // level 6 (unknown): CONNACK 0x01 in the 3.1.1 format, the version of the client is not known
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send({0x10, 12, 0, 4, 'M', 'Q', 'T', 'T', 6, 2, 0, 10, 0, 0});
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_EQ(Read.Body, (Buf{0, 0x01}));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // MQTT 3.1: protocol name "MQIsdp", level 3: wrong name, closed without a reply
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send({0x10, 14, 0, 6, 'M', 'Q', 'I', 's', 'd', 'p', 3, 2, 0, 10, 0, 0});
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        Server->shutdown();
    }

    TEST(BrokerIntegration, SecondConnectClosesTheConnection)
    {
        auto Server = startBroker();
        RawClient Raw = RawClient::connected(Server->port(), "twice");
        Raw.send(connectPacket("twice"));
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        Server->shutdown();
    }

    TEST(BrokerIntegration, SubscriptionQuotaAndInvalidFilters)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxSubscriptionsPerSession = 2; }));
        RawClient Raw = RawClient::connected(Server->port(), "quota");

        // third distinct filter exceeds the quota, an update of an existing filter does not count
        EXPECT_EQ(Raw.subscribe(1, {"a", "b", "c"}), (Buf{0x00, 0x00, 0x80}));
        EXPECT_EQ(Raw.subscribe(2, {"a"}), (Buf{0x00}));
        EXPECT_EQ(Raw.subscribe(3, {"d"}), (Buf{0x80}));

        // freeing a slot makes room again
        Raw.send(unsubscribePacket(4, {"b"}));
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0xB0);
        EXPECT_EQ(Read.Body, (Buf{0, 4}));
        EXPECT_EQ(Raw.subscribe(5, {"d"}), (Buf{0x00}));

        // invalid filters
        const std::string Long(513, 'x');
        std::string Deep = "l";
        for (int I = 0; I < 16; ++I)
            Deep += "/l";
        EXPECT_EQ(Raw.subscribe(6, {Long, Deep, "a/#/b", "a"}), (Buf{0x80, 0x80, 0x80, 0x00}));
        Server->shutdown();
    }

    TEST(BrokerIntegration, QuotaIsReportedToPahoClients)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxSubscriptionsPerSession = 1; }));
        auto Client = PahoClient::connect(Server->port(), "q");
        EXPECT_EQ(Client->subscribe("a", 0), std::vector<int>{0});
        EXPECT_EQ(Client->subscribe("b", 0), std::vector<int>{0x80});
        Server->shutdown();
    }

    TEST(BrokerIntegration, OversizePacketClosesTheConnection)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxPacketSize = 1024; }));

        // complete oversize packet
        {
            RawClient Raw = RawClient::connected(Server->port(), "big");
            Raw.send(publishPacket("t", Buf(2000, 'x')));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // only the header of a huge packet: rejected without waiting for the body
        {
            RawClient Raw = RawClient::connected(Server->port(), "huge");
            Raw.send({0x30, 0xFF, 0xFF, 0xFF, 0x7F});
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // exactly at the limit is accepted
        RawClient Ok = RawClient::connected(Server->port(), "exact");
        // fixed header 3 bytes (two byte remaining length), topic length 2 + name 1 => 6 bytes of overhead
        const Buf Message = publishPacket("t", Buf(1024 - 6, 'x'));
        EXPECT_EQ(Message.size(), 1024u);
        Ok.send(Message);
        Ok.send(pingreq());
        EXPECT_EQ(Ok.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(BrokerIntegration, PerIpConnectionLimit)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxConnectionsPerIp = 2; }));
        std::optional<RawClient> A = RawClient::connected(Server->port(), "a");
        RawClient B = RawClient::connected(Server->port(), "b");

        // the third connection is accepted by the kernel and closed right away
        {
            RawClient Third = RawClient::open(Server->port());
            Third.trySend(connectPacket("c"));
            EXPECT_FALSE(Third.readUntilClosed().has_value()) << "no CONNACK for a rejected connection";
        }

        // a slot becomes free when a client leaves
        A.reset();
        bool Accepted = false;
        for (int I = 0; I < 50 && !Accepted; ++I)
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.trySend(connectPacket("d"));
            PacketRead Read = Raw.readPacketWithin(500ms);
            if (Read.isPacket() && Read.First == 0x20)
                Accepted = true;
            else
                std::this_thread::sleep_for(100ms);
        }
        EXPECT_TRUE(Accepted) << "slot was not released";
        Server->shutdown();
    }

    TEST(BrokerIntegration, TotalConnectionLimit)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxConnections = 2; }));
        RawClient A = RawClient::connected(Server->port(), "a");
        RawClient B = RawClient::connected(Server->port(), "b");
        RawClient Third = RawClient::open(Server->port());
        Third.trySend(connectPacket("c"));
        EXPECT_FALSE(Third.readUntilClosed().has_value());
        Server->shutdown();
    }

    TEST(BrokerIntegration, KeepAliveOfTheClientIsEnforced)
    {
        auto Server = startBroker();

        // CONNACK carries no properties: session present 0, return code 0
        RawClient Raw = RawClient::open(Server->port());
        Raw.send(connectKeepAlive("ka", 1));
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0x20);
        EXPECT_EQ(Read.Body, (Buf{0, 0}));

        // a client that pings keeps its connection (3 pings over 2.1 s, limit is 1.5 s without traffic)
        for (int I = 0; I < 3; ++I)
        {
            std::this_thread::sleep_for(700ms);
            Raw.send(pingreq());
            EXPECT_EQ(Raw.readPacket().First, 0xD0);
        }
        // silence is punished after 1.5 x the keep alive of the client, by closing without a packet
        const auto Started = std::chrono::steady_clock::now();
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        const auto Elapsed = std::chrono::steady_clock::now() - Started;
        EXPECT_GE(Elapsed, 1300ms);
        EXPECT_LT(Elapsed, 4s);
        Server->shutdown();
    }

    TEST(BrokerIntegration, KeepAliveZeroDisablesTheTimeout)
    {
        auto Server = startBroker();
        RawClient Raw = RawClient::connectedKeepAlive(Server->port(), "quiet", 0);
        EXPECT_TRUE(Raw.isSilentFor(2500ms));
        Raw.send(pingreq());
        EXPECT_EQ(Raw.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(BrokerIntegration, PublishExceedingTopicLimitsIsDroppedWithoutDisconnect)
    {
        auto Server = startBroker();
        RawClient Sub = RawClient::connected(Server->port(), "sub");
        Sub.subscribe(1, {"#"});
        RawClient Raw = RawClient::connected(Server->port(), "pub");
        std::string Deep = "l";
        for (int I = 0; I < 16; ++I)
            Deep += "/l";
        Raw.send(publishPacket(Deep, "x"));
        Raw.send(publishPacket(std::string(513, 't'), "x"));
        Raw.send(publishPacket("ok", "y"));
        auto [Topic, Payload] = Sub.readPublish();
        EXPECT_EQ(Topic, "ok");
        EXPECT_EQ(text(Payload), "y");
        EXPECT_TRUE(Sub.isSilentFor(Short));
        // still connected
        Raw.send(pingreq());
        EXPECT_EQ(Raw.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(BrokerIntegration, PublishWithWildcardTopicClosesTheConnection)
    {
        auto Server = startBroker();
        RawClient Raw = RawClient::connected(Server->port(), "w");
        Raw.send(publishPacket("a/+", "x"));
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        Server->shutdown();
    }

    TEST(BrokerIntegration, SlowClientIsDroppedAndOthersAreNotAffected)
    {
        // The limit is much larger than the lag the publisher allows for the healthy client (8 x 100 KB), so this also
        // holds when the machine is busy.
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxPendingSendBytes = 2'000'000; }));
        Hub Bus = Server->hub();

        // never reads after subscribing
        RawClient Slow = RawClient::connected(Server->port(), "slow");
        Slow.subscribe(1, {"big"});
        RawClient Healthy = RawClient::connected(Server->port(), "healthy");
        Healthy.subscribe(1, {"big"});

        std::atomic<std::size_t> Received{0};
        std::atomic<bool> SizeOk{true};
        std::thread Reader([&] {
            try
            {
                for (int I = 0; I < 300; ++I)
                {
                    if (Healthy.readPublish().second.size() != 100'000)
                        SizeOk = false;
                    ++Received;
                }
            }
            catch (...)
            {
                SizeOk = false;
            }
        });

        // 300 x 100 KB = 30 MB, far more than the socket buffers of the stalled client can hold
        const Bytes Payload(Buf(100'000, 'z'));
        bool Stalled = false;
        for (std::size_t Sent = 0; Sent < 300 && !Stalled; ++Sent)
        {
            const auto WaitUntil = std::chrono::steady_clock::now() + 30s;
            while (Sent - Received.load() > 8)
            {
                if (std::chrono::steady_clock::now() > WaitUntil)
                {
                    Stalled = true;
                    break;
                }
                std::this_thread::sleep_for(1ms);
            }
            if (!Stalled)
                EXPECT_FALSE(Bus.publish("big", Payload).has_value());
        }
        EXPECT_FALSE(Stalled) << "the healthy client stopped receiving";
        if (Stalled)
            Healthy.close();
        Reader.join();
        EXPECT_TRUE(SizeOk);
        EXPECT_EQ(Received.load(), 300u);

        // the stalled client was disconnected: draining its socket ends in EOF or a reset
        std::size_t Drained = 0;
        for (;;)
        {
            PacketRead Read = Slow.readPacketWithin(10s);
            if (Read.isPacket())
                ++Drained;
            else if (Read.closed())
                break;
            else
            {
                ADD_FAILURE() << "slow client still connected after " << Drained << " packets";
                break;
            }
        }
        EXPECT_LT(Drained, 300u) << "slow client received all messages";
        Healthy.close();
        waitForConnections(*Server, 0);
        Server->shutdown();
    }

    TEST(BrokerIntegration, ShutdownClosesClientConnections)
    {
        auto Server = startBroker();
        RawClient Raw = RawClient::connected(Server->port(), "x");
        const std::uint16_t Port = Server->port();
        const auto Started = std::chrono::steady_clock::now();
        Server->shutdown();
        EXPECT_LT(std::chrono::steady_clock::now() - Started, 3s);
        // no DISCONNECT in MQTT 3.1.1, the connection is just closed
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        // the listener is gone
        boost::asio::io_context Ctx;
        boost::asio::ip::tcp::socket Socket(Ctx);
        boost::system::error_code Ec;
        Socket.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), Port), Ec);
        EXPECT_TRUE(Ec) << "the listener should be closed";
    }

    TEST(BrokerIntegration, AbruptDisconnectRemovesSubscriptionsAndReleasesTheSlot)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxConnectionsPerIp = 1; }));
        Hub Bus = Server->hub();
        {
            RawClient Raw = RawClient::connected(Server->port(), "gone");
            Raw.subscribe(1, {"t", "u/#"});
            EXPECT_EQ(Server->subscriptionCount(), 2u);
            EXPECT_EQ(Server->connectionCount(), 1u);
        } // dropped without DISCONNECT
        waitForConnections(*Server, 0);
        EXPECT_EQ(Server->subscriptionCount(), 0u);
        // the only slot of this IP is free again
        RawClient Another = RawClient::connected(Server->port(), "another");
        Another.subscribe(1, {"t"});
        EXPECT_FALSE(publishText(Bus, "t", "y").has_value());
        auto [Topic, Payload] = Another.readPublish();
        EXPECT_EQ(Topic, "t");
        EXPECT_EQ(text(Payload), "y");
        Server->shutdown();
    }

    // --- bounded memory, hub lifecycle, protocol details ---

    TEST(BrokerIntegration, PingFloodWithoutReadingDropsTheSession)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) {
            L.MaxPendingSendBytes = 64 * 1024;
            L.MaxConnectionsPerIp = 1;
        }));
        RawClient Raw = RawClient::connected(Server->port(), "flood");
        // never read: the PINGRESPs pile up first in the socket buffers, then in the broker's queue
        Buf Chunk;
        for (int I = 0; I < 32 * 1024; ++I)
            Chunk.insert(Chunk.end(), {0xC0, 0});
        bool Failed = false;
        for (int I = 0; I < 1000 && !Failed; ++I)
        {
            switch (Raw.sendWithin(Chunk, Wait))
            {
            case RawClient::WriteOutcome::Done:
                break;
            case RawClient::WriteOutcome::Failed:
                Failed = true;
                break;
            case RawClient::WriteOutcome::TimedOut:
                FAIL() << "broker stopped reading but did not drop the session";
            }
        }
        EXPECT_TRUE(Failed) << "session was not dropped after 64 MB of PINGREQs";
        Raw.close();
        waitForConnections(*Server, 0);
        // the slot is usable again
        RawClient Again = RawClient::connected(Server->port(), "again");
        Server->shutdown();
    }

    TEST(BrokerIntegration, HubIsClosedAfterShutdown)
    {
        auto Server = startBroker();
        Hub Bus = Server->hub();
        HubSubscription Sub = subscribeHub(Bus, "#", 4);
        Server->shutdown();
        Message Item;
        EXPECT_EQ(Sub.recv(Item, Wait), HubChannel::RecvStatus::Closed);
        EXPECT_EQ(publishText(Bus, "t", "x"), HubError::Closed);
        EXPECT_EQ(Bus.subscribe("#", 1).Error, HubError::Closed);
    }

    TEST(BrokerIntegration, DroppingTheBrokerShutsItDownLikeShutdown)
    {
        auto Server = startBroker();
        const std::uint16_t Port = Server->port();
        Hub Bus = Server->hub();
        HubSubscription Sub = subscribeHub(Bus, "#", 4);
        RawClient Raw = RawClient::connected(Port, "x");
        Server.reset();
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        Message Item;
        EXPECT_EQ(Sub.recv(Item, Wait), HubChannel::RecvStatus::Closed);
        EXPECT_EQ(publishText(Bus, "t", "x"), HubError::Closed);
        boost::asio::io_context Ctx;
        boost::asio::ip::tcp::socket Socket(Ctx);
        boost::system::error_code Ec;
        Socket.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), Port), Ec);
        EXPECT_TRUE(Ec);
    }

    TEST(BrokerIntegration, NothingButConnackIsSentBeforeTheConnectionIsEstablished)
    {
        auto Server = startBroker();
        // QoS 1 PUBLISH as first packet
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send(publishQos1("t", "x"));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // malformed CONNECT: reserved flag set
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send(connectRaw(0b11, 30, "c"));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // malformed CONNECT: truncated client id
        {
            RawClient Raw = RawClient::open(Server->port());
            Buf Body = stringBytes("MQTT");
            append(Body, Buf{4, 2, 0, 30, 0, 9, 'a'});
            Raw.send(packet(0x10, Body));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // oversize first packet
        auto Small = startBroker(limits([](BrokerLimits &L) { L.MaxPacketSize = 64; }));
        {
            RawClient Raw = RawClient::open(Small->port());
            Raw.send(connectPacket(std::string(100, 'x')));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        Small->shutdown();
        Server->shutdown();
    }

    TEST(BrokerIntegration, HubPublishRejectsPayloadsThatDoNotFit)
    {
        auto Server = startBroker();
        Hub Bus = Server->hub();
        // encoded size at QoS 1 = 1 + 3 (remaining length) + 2 + 1 (topic) + 2 (packet id) + payload
        EXPECT_FALSE(Bus.publish("t", Bytes(Buf(262'144 - 9, 0))).has_value());
        EXPECT_EQ(Bus.publish("t", Bytes(Buf(262'144 - 8, 0))), HubError::PayloadTooLarge);
        EXPECT_EQ(Bus.publish("t", Bytes(Buf(300'000'000, 0))), HubError::PayloadTooLarge);
        Server->shutdown();
    }

    TEST(BrokerIntegration, EmptyClientIdNeedsACleanSession)
    {
        auto Server = startBroker();
        Hub Bus = Server->hub();

        // clean session: accepted, the broker generates an id and does not announce it (CONNACK is 2 bytes)
        std::vector<RawClient> Sessions;
        for (std::uint16_t I = 0; I < 2; ++I)
        {
            auto [Raw, Body] = RawClient::connectedWith(Server->port(), connectRaw(0b10, 30, ""));
            EXPECT_EQ(Body, (Buf{0, 0}));
            Raw.subscribe(I, {"t"});
            Sessions.push_back(std::move(Raw));
        }
        // both anonymous sessions are separate sessions
        EXPECT_EQ(Server->connectionCount(), 2u);
        EXPECT_EQ(Server->subscriptionCount(), 2u);
        EXPECT_FALSE(publishText(Bus, "t", "x").has_value());
        for (RawClient &Raw : Sessions)
        {
            auto [Topic, Payload] = Raw.readPublish();
            EXPECT_EQ(Topic, "t");
            EXPECT_EQ(text(Payload), "x");
        }

        // no clean session: CONNACK 0x02 (identifier rejected), then the broker closes
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send(connectRaw(0b00, 30, ""));
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_EQ(Read.Body, (Buf{0, 0x02}));
            EXPECT_TRUE(Raw.readPacket().closed()) << "closed after the refusal";
        }

        // an explicit id is fine without clean session (there is no earlier session, so session present is 0)
        auto [Raw, Body] = RawClient::connectedWith(Server->port(), connectRaw(0b00, 30, "mine"));
        EXPECT_EQ(Body, (Buf{0, 0}));
        Server->shutdown();
    }

    TEST(BrokerIntegration, ReservedFlagsAndSubscriptionOptionsAreMalformed)
    {
        auto Server = startBroker();
        const std::vector<Buf> Cases = {
            {0x80, 5, 0, 1, 0, 1, 'a', 0},    // SUBSCRIBE with flags 0
            {0x83, 5, 0, 1, 0, 1, 'a', 0},    // SUBSCRIBE with flags 3
            {0xA0, 4, 0, 1, 0, 1, 'a'},       // UNSUBSCRIBE with flags 0
            {0xC1, 0},                        // PINGREQ with flags 1
            {0xE1, 0},                        // DISCONNECT with flags 1
            {0x82, 6, 0, 1, 0, 1, 'a', 3},    // requested QoS 3
            {0x82, 6, 0, 1, 0, 1, 'a', 4},    // reserved bit 2 (MQTT 5 no-local) set
            {0x82, 6, 0, 1, 0, 1, 'a', 0x10}, // reserved bit 4 (MQTT 5 retain handling) set
            {0x82, 3, 0, 1, 0},               // properties byte only, no filter
        };
        for (const Buf &Bytes : Cases)
        {
            RawClient Raw = RawClient::connected(Server->port(), "flags");
            Raw.send(Bytes);
            EXPECT_FALSE(Raw.readUntilClosed().has_value()) << "first byte " << int(Bytes[0]);
        }
        Server->shutdown();
    }

    TEST(BrokerIntegration, ConnectWithWillAndCredentials)
    {
        auto Server = startBroker();
        // flags: user name, password, will retain=0 qos=0, will flag, clean session
        const std::uint8_t Flags = 0b1100'0110;
        Buf Tail = stringBytes("will/topic");
        append(Tail, Buf{0, 3, 'b', 'y', 'e'}); // will message
        append(Tail, stringBytes("user"));
        append(Tail, Buf{0, 2, 0xDE, 0xAD}); // password (binary data)
        auto [Raw, Body] = RawClient::connectedWith(Server->port(), connectRaw(Flags, 30, "full", Tail));
        Raw.send(pingreq());
        EXPECT_EQ(Raw.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(BrokerIntegration, SubscribeGrantsTheRequestedQosAndDisconnectCloses)
    {
        auto Server = startBroker();
        Hub Bus = Server->hub();
        RawClient Raw = RawClient::connected(Server->port(), "qos");
        // SUBSCRIBE id 3: "t" requested with QoS 1, "u" with QoS 2; both are granted as requested
        Raw.send(packet(0x82, Buf{0, 3, 0, 1, 't', 1, 0, 1, 'u', 2}));
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0x90);
        EXPECT_EQ(Read.Body, (Buf{0, 3, 1, 2}));
        // the server's own publish is QoS 1, delivered with the lower of that and the granted QoS
        EXPECT_FALSE(publishText(Bus, "t", "x").has_value());
        const Received Got = Raw.readAnyPublish(false);
        EXPECT_EQ(Got.Topic, "t");
        EXPECT_EQ(text(Got.Payload), "x");
        EXPECT_EQ(Got.Qos, 1);
        Raw.send(ack(PubackFirst, Got.PacketId));
        // UNSUBACK is just the packet id
        Raw.send(unsubscribePacket(4, {"t", "u"}));
        Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0xB0);
        EXPECT_EQ(Read.Body, (Buf{0, 4}));
        // DISCONNECT from the client
        Raw.send({0xE0, 0x00});
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        waitForConnections(*Server, 0);
        EXPECT_EQ(Server->subscriptionCount(), 0u);
        Server->shutdown();
    }

    TEST(BrokerIntegration, TrackerSlotIsReleasedAfterKeepAliveTimeoutAndDecodeError)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxConnectionsPerIp = 2; }));
        RawClient Idle = RawClient::connectedKeepAlive(Server->port(), "idle", 1);
        RawClient Bad = RawClient::connected(Server->port(), "bad");
        // PUBLISH with the invalid QoS 3
        Bad.send(packet(0x36, Buf{0, 1, 't', 0, 1}));
        Bad.readUntilClosed();
        // the decode error released its slot while the idle client still holds one
        EXPECT_TRUE(eventually([&] { return Server->connectionCount() == 1; }));
        EXPECT_EQ(Server->connectionCount(), 1u);
        EXPECT_FALSE(Idle.readUntilClosed().has_value());
        waitForConnections(*Server, 0);
        Server->shutdown();
    }
}
