// MQTT 5 and protocol mode tests against the real broker on an ephemeral port. Port of
// DTServerRust/tests/mqtt5_integration.rs. Raw socket tests use hand written packets (independent of the broker's own
// codec); the Paho library is the real client (MQTT 5 and 3.1.1).

#include "Broker/IntegrationSupport.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include "Broker/PahoSupport.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    namespace
    {
        /** CONNACK properties the broker announces to MQTT 5 clients with a maximum packet size of 1024. */
        const Buf ConnackProps1024 = {0x21, 0, 100, 0x25, 0, 0x27, 0, 0, 4, 0, 0x29, 0, 0x2A, 0};

        PahoClient::Settings v5Settings()
        {
            PahoClient::Settings Settings;
            Settings.V5 = true;
            return Settings;
        }

        BrokerLimits limits(const std::function<void(BrokerLimits &)> &Change)
        {
            BrokerLimits Result;
            Change(Result);
            return Result;
        }

        HubSubscription subscribeHub(const Hub &Bus, std::string_view Filter, std::size_t Capacity)
        {
            SubscribeResult Result = Bus.subscribe(Filter, Capacity);
            if (!Result)
                throw std::runtime_error("hub subscribe failed");
            return std::move(*Result.Subscription);
        }

        std::string text(const Buf &Bytes)
        {
            return std::string(Bytes.begin(), Bytes.end());
        }

        void expectDisconnect(RawClient &Raw, std::uint8_t Reason, const std::string &What)
        {
            auto Last = Raw.readUntilClosed();
            ASSERT_TRUE(Last.has_value()) << What;
            EXPECT_EQ(Last->First, 0xE0) << What;
            EXPECT_EQ(Last->Body, (Buf{Reason, 0})) << What;
        }
    }

    // --- protocol modes ---

    TEST(Mqtt5Integration, DefaultModeRefusesMqtt5WithAV5Connack)
    {
        auto Server = startBroker();
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send(connect5("v5"));
            // CONNACK in the MQTT 5 format: session present 0, reason 0x84 (unsupported protocol version), no properties
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_EQ(Read.Body, (Buf{0, 0x84, 0}));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // a 3.1.1 client still works
        RawClient Ok = RawClient::connected(Server->port(), "v4");
        Server->shutdown();
    }

    TEST(Mqtt5Integration, Mqtt5OnlyModeRefuses311WithReturnCode1)
    {
        auto Server = startBroker({}, ProtocolMode::V5);
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send(connectPacket("v4"));
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_EQ(Read.Body, (Buf{0, 0x01}));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // level 3 with the name MQTT is refused the same way, 3.1 (MQIsdp) is closed without reply
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send({0x10, 12, 0, 4, 'M', 'Q', 'T', 'T', 3, 2, 0, 10, 0, 0});
            EXPECT_EQ(Raw.readPacket().Body, (Buf{0, 0x01}));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // MQTT 5 is served
        auto [Raw, Body] = RawClient::connected5(Server->port(), "v5");
        EXPECT_EQ(Buf(Body.begin(), Body.begin() + 2), (Buf{0, 0}));
        Server->shutdown();
    }

    TEST(Mqtt5Integration, Mqtt5OnlyModeWithARealClient)
    {
        auto Server = startBroker({}, ProtocolMode::V5);
        auto Sub = PahoClient::connect(Server->port(), "sub", v5Settings());
        auto Publisher = PahoClient::connect(Server->port(), "pub", v5Settings());
        EXPECT_FALSE(Sub->sessionPresent());
        EXPECT_EQ(Sub->subscribe("twin/temperature", 0), std::vector<int>{0});
        Publisher->publish("twin/temperature", "21.5");
        const PahoMessage Got = Sub->nextPublish();
        EXPECT_EQ(Got.Topic, "twin/temperature");
        EXPECT_EQ(Got.Payload, "21.5");
        Server->shutdown();
    }

    TEST(Mqtt5Integration, BothModeConnects311And5ClientsThatExchangeMessages)
    {
        auto Server = startBroker({}, ProtocolMode::Both);
        auto V4 = PahoClient::connect(Server->port(), "v4");
        auto V5 = PahoClient::connect(Server->port(), "v5", v5Settings());
        EXPECT_EQ(V4->subscribe("from/v5", 0), std::vector<int>{0});
        EXPECT_EQ(V5->subscribe("from/v4", 0), std::vector<int>{0});

        V5->publish("from/v5", "to 3.1.1");
        V4->publish("from/v4", "to 5");
        PahoMessage Got = V4->nextPublish();
        EXPECT_EQ(Got.Topic, "from/v5");
        EXPECT_EQ(Got.Payload, "to 3.1.1");
        Got = V5->nextPublish();
        EXPECT_EQ(Got.Topic, "from/v4");
        EXPECT_EQ(Got.Payload, "to 5");
        EXPECT_EQ(Server->connectionCount(), 2u);
        Server->shutdown();
    }

    TEST(Mqtt5Integration, BothModeRawClientsSeeTheEncodingOfTheirOwnVersion)
    {
        auto Server = startBroker({}, ProtocolMode::Both);
        RawClient V4 = RawClient::connected(Server->port(), "v4");
        auto [V5, Body] = RawClient::connected5(Server->port(), "v5");
        V4.subscribe(1, {"t"});
        EXPECT_EQ(V5.subscribe5(1, {{"t", 0}}), (Buf{0x00}));

        // a 3.1.1 publish reaches both, with the PUBLISH format of each receiver
        V4.send(publishPacket("t", "one"));
        auto [Topic, Payload] = V4.readPublish();
        EXPECT_EQ(Topic, "t");
        EXPECT_EQ(text(Payload), "one");
        std::tie(Topic, Payload) = V5.readPublish5();
        EXPECT_EQ(Topic, "t");
        EXPECT_EQ(text(Payload), "one");
        // an MQTT 5 publish with properties arrives without them
        V5.send(publish5Packet("t", {0x02, 0, 0, 0, 9}, "two"));
        std::tie(Topic, Payload) = V4.readPublish();
        EXPECT_EQ(text(Payload), "two");
        std::tie(Topic, Payload) = V5.readPublish5();
        EXPECT_EQ(text(Payload), "two");
        Server->shutdown();
    }

    TEST(Mqtt5Integration, HubPublishesReachMqtt5Subscribers)
    {
        auto Server = startBroker({}, ProtocolMode::Both);
        Hub Bus = Server->hub();
        auto [V5, Body] = RawClient::connected5(Server->port(), "v5");
        V5.subscribe5(1, {{"srv/#", 0}});
        EXPECT_FALSE(Bus.publish("srv/x", Bytes(std::string_view("from the hub"))).has_value());
        auto [Topic, Payload] = V5.readPublish5();
        EXPECT_EQ(Topic, "srv/x");
        EXPECT_EQ(text(Payload), "from the hub");
        // and client publishes reach the hub
        HubSubscription Sub = subscribeHub(Bus, "c/#", 4);
        V5.send(publish5Packet("c/y", {}, "from v5"));
        Message Item;
        ASSERT_EQ(Sub.recv(Item, Wait), HubChannel::RecvStatus::Message);
        EXPECT_EQ(Item.topicView(), "c/y");
        EXPECT_EQ(Item.Payload.view(), "from v5");
        Server->shutdown();
    }

    // --- CONNECT / CONNACK ---

    TEST(Mqtt5Integration, ConnackAnnouncesWhatTheBrokerSupports)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxPacketSize = 1024; }), ProtocolMode::V5);
        {
            auto [Raw, Body] = RawClient::connected5(Server->port(), "props");
            // session present 0, reason 0, then the property block: receive maximum 100, retain not available, maximum
            // packet size, subscription identifiers and shared subscriptions not available
            Buf Expected{0, 0, static_cast<std::uint8_t>(ConnackProps1024.size())};
            append(Expected, ConnackProps1024);
            EXPECT_EQ(Body, Expected);
        }

        // the same through a real client
        auto Client = PahoClient::connect(Server->port(), "paho", v5Settings());
        const mqtt::properties &Props = Client->connackProperties();
        // Maximum QoS is not sent any more: absent means QoS 2
        EXPECT_FALSE(Props.contains(mqtt::property::MAXIMUM_QOS));
        ASSERT_TRUE(Props.contains(mqtt::property::RECEIVE_MAXIMUM));
        EXPECT_EQ(mqtt::get<std::uint16_t>(Props, mqtt::property::RECEIVE_MAXIMUM), 100);
        ASSERT_TRUE(Props.contains(mqtt::property::RETAIN_AVAILABLE));
        EXPECT_EQ(mqtt::get<std::uint8_t>(Props, mqtt::property::RETAIN_AVAILABLE), 0);
        ASSERT_TRUE(Props.contains(mqtt::property::MAXIMUM_PACKET_SIZE));
        EXPECT_EQ(mqtt::get<std::uint32_t>(Props, mqtt::property::MAXIMUM_PACKET_SIZE), 1024u);
        ASSERT_TRUE(Props.contains(mqtt::property::SHARED_SUBSCRIPTION_AVAILABLE));
        EXPECT_EQ(mqtt::get<std::uint8_t>(Props, mqtt::property::SHARED_SUBSCRIPTION_AVAILABLE), 0);
        EXPECT_FALSE(Props.contains(mqtt::property::ASSIGNED_CLIENT_IDENTIFIER));
        Server->shutdown();
    }

    TEST(Mqtt5Integration, ConnectPropertiesAreSkipped)
    {
        auto Server = startBroker({}, ProtocolMode::V5);
        // session expiry (0x11), receive maximum (0x21), maximum packet size (0x27), user property (0x26)
        const Buf Props = {0x11, 0, 0, 0, 60, 0x21, 0, 10, 0x27, 0, 0, 1, 0, 0x26, 0, 1, 'k', 0, 1, 'v'};
        RawClient Raw = RawClient::open(Server->port());
        Raw.send(connect5Raw(0b10, 30, Props, "withprops"));
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0x20);
        EXPECT_EQ(Buf(Read.Body.begin(), Read.Body.begin() + 2), (Buf{0, 0}));
        Raw.send(pingreq());
        EXPECT_EQ(Raw.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(Mqtt5Integration, EmptyClientIdIsAssignedInMqtt5AndCheckedIn311)
    {
        auto Server = startBroker({}, ProtocolMode::Both);
        // MQTT 5: allowed with clean start 1 and 0, the assigned id (0x12) is announced
        for (const std::uint8_t Flags : {std::uint8_t(0b10), std::uint8_t(0)})
        {
            RawClient Raw = RawClient::open(Server->port());
            Raw.send(connect5Raw(Flags, 30, {}, ""));
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_EQ(Buf(Read.Body.begin(), Read.Body.begin() + 2), (Buf{0, 0}));
            // property block: the 14 bytes of the standard announcements, then the assigned id as the last property:
            // 0x12, length (2 bytes), "dt-..."
            const Buf Props(Read.Body.begin() + 3, Read.Body.end());
            const std::size_t At = ConnackProps1024.size();
            ASSERT_GT(Props.size(), At + 3);
            EXPECT_EQ(Props[At], 0x12);
            const std::size_t Len = (Props[At + 1] << 8) | Props[At + 2];
            const std::string Id(Props.begin() + At + 3, Props.begin() + At + 3 + Len);
            EXPECT_EQ(Id.rfind("dt-", 0), 0u) << Id;
            EXPECT_EQ(At + 3 + Len, Props.size());
        }
        // 3.1.1 without clean session is still refused with 0x02
        RawClient Raw = RawClient::open(Server->port());
        Raw.send(connectRaw(0, 30, ""));
        EXPECT_EQ(Raw.readPacket().Body, (Buf{0, 0x02}));
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        Server->shutdown();
    }

    TEST(Mqtt5Integration, EmptyClientIdWithARealMqtt5Client)
    {
        auto Server = startBroker({}, ProtocolMode::V5);
        auto Client = PahoClient::connect(Server->port(), "", v5Settings());
        const mqtt::properties &Props = Client->connackProperties();
        ASSERT_TRUE(Props.contains(mqtt::property::ASSIGNED_CLIENT_IDENTIFIER));
        EXPECT_EQ(mqtt::get<std::string>(Props, mqtt::property::ASSIGNED_CLIENT_IDENTIFIER).rfind("dt-", 0), 0u);
        Server->shutdown();
    }

    // --- SUBSCRIBE / UNSUBSCRIBE ---

    TEST(Mqtt5Integration, SubackAndUnsubackCarryMqtt5ReasonCodes)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxSubscriptionsPerSession = 2; }), ProtocolMode::V5);
        auto [Raw, Body] = RawClient::connected5(Server->port(), "codes");
        // QoS 2 is granted as requested; shared subscriptions are not supported; "a/#/b" is invalid; the third filter
        // exceeds the quota of 2
        const Buf Codes = Raw.subscribe5(1, {{"a", 2}, {"$share/g/x", 0}, {"a/#/b", 0}, {"b", 0}, {"c", 0}});
        EXPECT_EQ(Codes, (Buf{0x02, 0x9E, 0x8F, 0x00, 0x97}));

        // UNSUBACK: one reason code per filter, 0x11 for a filter the session did not have
        Raw.send(unsubscribe5Packet(9, {"a", "nope"}));
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0xB0);
        EXPECT_EQ(Read.Body, (Buf{0, 9, 0, 0x00, 0x11}));
        Server->shutdown();
    }

    TEST(Mqtt5Integration, RealClientGetsMqtt5ReasonCodes)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxSubscriptionsPerSession = 1; }), ProtocolMode::Both);
        auto C = PahoClient::connect(Server->port(), "rc", v5Settings());
        EXPECT_EQ(C->subscribe("a", 1), std::vector<int>{1});
        EXPECT_EQ(C->subscribe("b", 0), std::vector<int>{0x97}); // quota exceeded
        EXPECT_EQ(C->subscribe("$share/g/c", 0), std::vector<int>{0x9E}); // shared subscriptions not supported
        Server->shutdown();
    }

    TEST(Mqtt5Integration, InvalidSubscriptionOptionsAreAMalformedPacket)
    {
        auto Server = startBroker({}, ProtocolMode::V5);
        // QoS 3, retain handling 3, reserved bits 6 and 7
        for (const std::uint8_t Options : std::vector<std::uint8_t>{0x03, 0x30, 0x40, 0x80})
        {
            auto [Raw, Body] = RawClient::connected5(Server->port(), "bad");
            Raw.send(subscribe5Packet(1, {{"t", Options}}));
            expectDisconnect(Raw, 0x81, "options " + std::to_string(Options));
        }
        Server->shutdown();
    }

    TEST(Mqtt5Integration, NoLocalKeepsOwnMessagesAway)
    {
        auto Server = startBroker({}, ProtocolMode::V5);
        auto [Me, B1] = RawClient::connected5(Server->port(), "me");
        auto [Other, B2] = RawClient::connected5(Server->port(), "other");
        // No Local on "mine", a normal subscription on "shared"
        Me.subscribe5(1, {{"mine", 0b100}, {"shared", 0}});
        Other.subscribe5(1, {{"mine", 0}, {"shared", 0}});

        Me.send(publish5Packet("mine", {}, "own"));
        // the other client gets it, the publisher does not
        EXPECT_EQ(text(Other.readPublish5().second), "own");
        Me.send(publish5Packet("shared", {}, "normal"));
        // the first PUBLISH the publisher sees is the one on the subscription without No Local
        auto [Topic, Payload] = Me.readPublish5();
        EXPECT_EQ(Topic, "shared");
        EXPECT_EQ(text(Payload), "normal");
        EXPECT_TRUE(Me.isSilentFor(Short));

        // a message from another client is delivered to the No Local subscriber
        Other.send(publish5Packet("mine", {}, "foreign"));
        std::tie(Topic, Payload) = Me.readPublish5();
        EXPECT_EQ(Topic, "mine");
        EXPECT_EQ(text(Payload), "foreign");
        Server->shutdown();
    }

    // --- server DISCONNECT with reason codes ---

    TEST(Mqtt5Integration, ProtocolViolationsEndWithADisconnectReasonCode)
    {
        auto Server = startBroker(limits([](BrokerLimits &L) { L.MaxPacketSize = 64; }), ProtocolMode::Both);
        struct Case
        {
            const char *Name;
            Buf Bytes;
            std::uint8_t Reason;
        };
        const std::vector<Case> Cases = {
            {"QoS 3 publish", packet(0x36, Buf{0, 1, 't', 0}), 0x81},
            {"second CONNECT", connect5("again"), 0x82},
            {"AUTH packet", {0xF0, 0}, 0x82},
            {"wildcard topic", publish5Packet("a/#", {}, "x"), 0x90},
            {"oversize packet", publish5Packet("t", {}, std::string(100, 'x')), 0x95},
            {"huge packet header", {0x30, 0xFF, 0xFF, 0xFF, 0x7F}, 0x95},
            {"truncated properties", packet(0x30, Buf{0, 1, 't', 9}), 0x81},
        };
        for (const Case &Item : Cases)
        {
            auto [Raw, Body] = RawClient::connected5(Server->port(), "violator");
            Raw.send(Item.Bytes);
            expectDisconnect(Raw, Item.Reason, Item.Name);
        }
        // the same violations close a 3.1.1 connection without any packet
        RawClient Raw = RawClient::connected(Server->port(), "violator311");
        Raw.send(packet(0x36, Buf{0, 1, 't', 0, 1}));
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        Server->shutdown();
    }

    TEST(Mqtt5Integration, KeepAliveTimeoutSendsADisconnectToMqtt5ClientsOnly)
    {
        auto Server = startBroker({}, ProtocolMode::Both);
        RawClient V5 = RawClient::open(Server->port());
        V5.send(connect5Raw(0b10, 1, {}, "ka5"));
        EXPECT_EQ(V5.readPacket().First, 0x20);
        RawClient V4 = RawClient::connectedKeepAlive(Server->port(), "ka4", 1);

        const auto Started = std::chrono::steady_clock::now();
        expectDisconnect(V5, 0x8D, "keep alive");
        EXPECT_GE(std::chrono::steady_clock::now() - Started, 1300ms);
        EXPECT_FALSE(V4.readUntilClosed().has_value());
        Server->shutdown();
    }

    TEST(Mqtt5Integration, ShutdownSendsADisconnectToMqtt5ClientsOnly)
    {
        auto Server = startBroker({}, ProtocolMode::Both);
        auto [V5, Body] = RawClient::connected5(Server->port(), "v5");
        RawClient V4 = RawClient::connected(Server->port(), "v4");
        Server->shutdown();
        // 0x8B: server shutting down
        expectDisconnect(V5, 0x8B, "shutdown");
        EXPECT_FALSE(V4.readUntilClosed().has_value());
    }

    TEST(Mqtt5Integration, ClientDisconnectVariantsAreAccepted)
    {
        auto Server = startBroker({}, ProtocolMode::V5);
        // without reason code, with reason code, with reason code and properties
        const std::vector<Buf> Variants = {
            {0xE0, 0}, {0xE0, 1, 0x00}, {0xE0, 2, 0x04, 0}, {0xE0, 7, 0x04, 5, 0x1F, 0, 2, 'h', 'i'}};
        for (const Buf &Bytes : Variants)
        {
            auto [Raw, Body] = RawClient::connected5(Server->port(), "bye");
            Raw.send(Bytes);
            EXPECT_FALSE(Raw.readUntilClosed().has_value()) << "length " << Bytes.size();
        }
        Server->shutdown();
    }

    TEST(Mqtt5Integration, PingAndPublishPropertiesWorkInMqtt5)
    {
        auto Server = startBroker({}, ProtocolMode::V5);
        auto [Raw, Body] = RawClient::connected5(Server->port(), "ping");
        Raw.send(pingreq());
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0xD0);
        EXPECT_TRUE(Read.Body.empty());
        Raw.subscribe5(1, {{"t", 0}});
        // content type (0x03), user property (0x26), correlation data (0x09) are skipped
        const Buf Props = {0x03, 0, 1, 'x', 0x26, 0, 1, 'k', 0, 1, 'v', 0x09, 0, 2, 1, 2};
        Raw.send(publish5Packet("t", Props, "payload"));
        auto [Topic, Payload] = Raw.readPublish5();
        EXPECT_EQ(Topic, "t");
        EXPECT_EQ(text(Payload), "payload");
        // an empty payload is fine
        Raw.send(publish5Packet("t", {}, ""));
        std::tie(Topic, Payload) = Raw.readPublish5();
        EXPECT_EQ(Topic, "t");
        EXPECT_TRUE(Payload.empty());
        Server->shutdown();
    }
}
