// QoS 1 and 2, resumable sessions: the handshakes in both directions, downgrade to the subscription QoS, redelivery after a
// reconnect, offline queueing, session take-over and expiry, flow control. Port of DTServerRust/tests/qos_integration.rs.
// Raw clients pin the bytes, Paho clients show that real clients cope.

#include "Broker/IntegrationSupport.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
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
        std::unique_ptr<Broker> both(BrokerLimits Limits = {})
        {
            return startBroker(Limits, ProtocolMode::Both);
        }

        /** A raw 3.1.1 subscriber that subscribed to `Filter` with `Qos`. */
        RawClient rawSubscriber(std::uint16_t Port, std::string_view Id, bool Clean, const std::string &Filter, std::uint8_t Qos)
        {
            auto [Raw, Present] = RawClient::connectedSession(Port, Id, Clean);
            (void)Present;
            Raw.send(subscribeQos(1, {{Filter, Qos}}));
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x90);
            EXPECT_EQ(Read.Body, (Buf{0, 1, Qos}));
            return std::move(Raw);
        }

        RawClient session(std::uint16_t Port, std::string_view Id, bool Clean)
        {
            auto [Raw, Present] = RawClient::connectedSession(Port, Id, Clean);
            (void)Present;
            return std::move(Raw);
        }

        RawClient connect5Only(std::uint16_t Port, std::string_view Id)
        {
            auto [Raw, Body] = RawClient::connected5(Port, Id);
            return std::move(Raw);
        }

        bool sameReceived(const Received &A, const Received &B)
        {
            return A.Topic == B.Topic && A.Payload == B.Payload && A.Qos == B.Qos && A.Dup == B.Dup && A.PacketId == B.PacketId;
        }

        using Ack = std::pair<std::uint16_t, std::optional<std::uint8_t>>;
        const Ack NoReason(std::uint16_t Id) { return {Id, std::nullopt}; }

        void expectFirst(RawClient &Raw, std::uint8_t First)
        {
            PacketRead Read = Raw.readPacket();
            EXPECT_TRUE(Read.isPacket());
            EXPECT_EQ(Read.First, First);
        }

        PahoClient::Settings v5(bool Clean = true, std::optional<std::uint32_t> Expiry = std::nullopt)
        {
            PahoClient::Settings Settings;
            Settings.V5 = true;
            Settings.Clean = Clean;
            Settings.SessionExpiry = Expiry;
            return Settings;
        }

        PahoClient::Settings v311(bool Clean)
        {
            PahoClient::Settings Settings;
            Settings.Clean = Clean;
            return Settings;
        }
    }

    // --- round trips ---

    TEST(QosIntegration, Qos1RoundTripWithRawClientsIn311)
    {
        auto Server = both();
        RawClient Sub = rawSubscriber(Server->port(), "sub", true, "t", 1);
        RawClient Publisher = session(Server->port(), "pub", true);

        Publisher.send(publishWithId("t", "hello", 1, 7));
        EXPECT_EQ(Publisher.readAck(PubackFirst), NoReason(7));
        const Received Got = Sub.readAnyPublish(false);
        EXPECT_EQ(Got.Topic, "t");
        EXPECT_EQ(asText(Got.Payload), "hello");
        EXPECT_EQ(Got.Qos, 1);
        EXPECT_FALSE(Got.Dup);
        EXPECT_NE(Got.PacketId, 0);
        Sub.send(ack(PubackFirst, Got.PacketId));
        // the acknowledged message is not sent again, and the connection works on
        Sub.send(pingreq());
        EXPECT_EQ(Sub.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(QosIntegration, Qos2RoundTripWithRawClientsIn311)
    {
        auto Server = both();
        RawClient Sub = rawSubscriber(Server->port(), "sub", true, "t", 2);
        RawClient Publisher = session(Server->port(), "pub", true);

        // publisher side: PUBLISH, PUBREC, PUBREL, PUBCOMP
        Publisher.send(publishWithId("t", "once", 2, 3));
        EXPECT_EQ(Publisher.readAck(PubrecFirst), NoReason(3));
        // subscriber side: PUBLISH, PUBREC, PUBREL, PUBCOMP
        const Received Got = Sub.readAnyPublish(false);
        EXPECT_EQ(Got.Qos, 2);
        EXPECT_EQ(asText(Got.Payload), "once");
        Sub.send(ack(PubrecFirst, Got.PacketId));
        EXPECT_EQ(Sub.readAck(PubrelFirst), NoReason(Got.PacketId));
        Sub.send(ack(PubcompFirst, Got.PacketId));
        Publisher.send(ack(PubrelFirst, 3));
        EXPECT_EQ(Publisher.readAck(PubcompFirst), NoReason(3));
        // exactly once
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Server->shutdown();
    }

    TEST(QosIntegration, Qos1AndQos2RoundTripWithRawClientsInMqtt5)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient Sub = connect5Only(Port, "sub5");
        EXPECT_EQ(Sub.subscribe5(1, {{"t", 2}}), (Buf{2}));
        RawClient Publisher = connect5Only(Port, "pub5");

        Publisher.send(publish5WithId("t", "one", 1, 11));
        EXPECT_EQ(Publisher.readAck(PubackFirst), NoReason(11));
        Received Got = Sub.readAnyPublish(true);
        EXPECT_EQ(Got.Qos, 1);
        EXPECT_EQ(asText(Got.Payload), "one");
        Sub.send(ack(PubackFirst, Got.PacketId));

        Publisher.send(publish5WithId("t", "two", 2, 12));
        EXPECT_EQ(Publisher.readAck(PubrecFirst), NoReason(12));
        Got = Sub.readAnyPublish(true);
        EXPECT_EQ(Got.Qos, 2);
        EXPECT_EQ(asText(Got.Payload), "two");
        Sub.send(ack(PubrecFirst, Got.PacketId));
        EXPECT_EQ(Sub.readAck(PubrelFirst), NoReason(Got.PacketId));
        Sub.send(ack(PubcompFirst, Got.PacketId));
        Publisher.send(ack(PubrelFirst, 12));
        EXPECT_EQ(Publisher.readAck(PubcompFirst), NoReason(12));
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Server->shutdown();
    }

    void paho1And2RoundTrip(bool V5Clients)
    {
        auto Server = both();
        PahoClient::Settings Settings = V5Clients ? v5() : v311(true);
        auto Sub = PahoClient::connect(Server->port(), "sub", Settings);
        auto Publisher = PahoClient::connect(Server->port(), "pub", Settings);
        EXPECT_EQ(Sub->subscribe("t", 2), std::vector<int>{2});
        for (const auto &[Qos, Payload] : {std::pair<int, const char *>{1, "one"}, {2, "two"}})
        {
            Publisher->publish("t", Payload, Qos); // returns when the handshakes are complete
            const PahoMessage Got = Sub->nextPublish();
            EXPECT_EQ(Got.Qos, Qos);
            EXPECT_FALSE(Got.Dup);
            EXPECT_EQ(Got.Payload, Payload);
        }
        EXPECT_TRUE(Sub->noPublishWithin(Short));
        Server->shutdown();
    }

    TEST(QosIntegration, Qos1AndQos2RoundTripWithPahoIn311)
    {
        paho1And2RoundTrip(false);
    }

    TEST(QosIntegration, Qos1AndQos2RoundTripWithPahoInMqtt5)
    {
        paho1And2RoundTrip(true);
    }

    // --- delivery QoS ---

    TEST(QosIntegration, DeliveryQosIsTheLowerOfPublishAndSubscription)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient S0 = rawSubscriber(Port, "s0", true, "t", 0);
        RawClient S1 = rawSubscriber(Port, "s1", true, "t", 1);
        RawClient S2 = rawSubscriber(Port, "s2", true, "t", 2);
        RawClient Publisher = session(Port, "pub", true);

        for (const auto &[Qos, Id] : {std::pair<std::uint8_t, std::uint16_t>{0, 0}, {1, 1}, {2, 2}})
        {
            if (Qos == 0)
                Publisher.send(publishPacket("t", "m"));
            else
            {
                Publisher.send(publishWithId("t", "m", Qos, Id));
                Publisher.readAck(Qos == 1 ? PubackFirst : PubrecFirst);
            }
            for (const auto &[Raw, Granted] : {std::pair<RawClient *, std::uint8_t>{&S0, 0}, {&S1, 1}, {&S2, 2}})
            {
                const Received Got = Raw->readAnyPublish(false);
                EXPECT_EQ(Got.Qos, std::min(Qos, Granted)) << "published " << int(Qos) << ", granted " << int(Granted);
                // acknowledge so that nothing stays in flight
                if (Got.Qos == 1)
                    Raw->send(ack(PubackFirst, Got.PacketId));
                else if (Got.Qos == 2)
                {
                    Raw->send(ack(PubrecFirst, Got.PacketId));
                    Raw->readAck(PubrelFirst);
                    Raw->send(ack(PubcompFirst, Got.PacketId));
                }
            }
            if (Qos == 2)
            {
                Publisher.send(ack(PubrelFirst, Id));
                Publisher.readAck(PubcompFirst);
            }
        }
        Server->shutdown();
    }

    TEST(QosIntegration, OverlappingFiltersDeliverOnceWithTheHighestGrantedQos)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient Sub = rawSubscriber(Port, "sub", true, "a/b", 0);
        Sub.send(subscribeQos(2, {{"a/+", 1}, {"#", 0}}));
        PacketRead Read = Sub.readPacket();
        EXPECT_EQ(Read.First, 0x90);
        EXPECT_EQ(Read.Body, (Buf{0, 2, 1, 0}));
        RawClient Publisher = session(Port, "pub", true);
        Publisher.send(publishWithId("a/b", "m", 2, 1));
        Publisher.readAck(PubrecFirst);
        const Received Got = Sub.readAnyPublish(false);
        EXPECT_EQ(Got.Qos, 1);
        Sub.send(ack(PubackFirst, Got.PacketId));
        EXPECT_TRUE(Sub.isSilentFor(Short)) << "one delivery per session";
        Server->shutdown();
    }

    // --- sessions: redelivery, offline queue, present flag ---

    TEST(QosIntegration, UnacknowledgedPublishesAreSentAgainWithDupAfterAReconnect)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        std::optional<RawClient> Sub = rawSubscriber(Port, "keeper", false, "t", 1);
        RawClient Publisher = session(Port, "pub", true);
        for (std::uint16_t I = 0; I < 2; ++I)
        {
            Publisher.send(publishWithId("t", I == 0 ? "first" : "other", 1, 1 + I));
            Publisher.readAck(PubackFirst);
        }
        const Received First = Sub->readAnyPublish(false);
        const Received Second = Sub->readAnyPublish(false);
        EXPECT_FALSE(First.Dup);
        EXPECT_FALSE(Second.Dup);
        // the first is acknowledged, the second is not; then the connection breaks
        Sub->send(ack(PubackFirst, First.PacketId));
        Sub.reset();

        {
            auto [Again, Present] = RawClient::connectedSession(Port, "keeper", false);
            EXPECT_TRUE(Present) << "the session was kept";
            const Received Resent = Again.readAnyPublish(false);
            Received Expected;
            Expected.Topic = "t";
            Expected.Payload = bytesOf("other");
            Expected.Qos = 1;
            Expected.Dup = true;
            Expected.PacketId = Second.PacketId;
            EXPECT_TRUE(sameReceived(Resent, Expected));
            Again.send(ack(PubackFirst, Resent.PacketId));
            Again.send(pingreq());
            EXPECT_EQ(Again.readPacket().First, 0xD0) << "nothing else was pending";
        }
        // acknowledged for good: a third connection gets nothing
        auto [Third, Present] = RawClient::connectedSession(Port, "keeper", false);
        EXPECT_TRUE(Present);
        EXPECT_TRUE(Third.isSilentFor(Short));
        Server->shutdown();
    }

    TEST(QosIntegration, AQos2FlowIsContinuedWithPubrelAfterAReconnect)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        std::optional<RawClient> Sub = rawSubscriber(Port, "keeper", false, "t", 2);
        RawClient Publisher = session(Port, "pub", true);
        for (std::uint16_t Id = 1; Id <= 2; ++Id)
        {
            Publisher.send(publishWithId("t", "m" + std::to_string(Id), 2, Id));
            Publisher.readAck(PubrecFirst);
        }
        const Received First = Sub->readAnyPublish(false);
        const Received Second = Sub->readAnyPublish(false);
        // PUBREC for the first only, then the connection breaks before PUBCOMP
        Sub->send(ack(PubrecFirst, First.PacketId));
        Sub->readAck(PubrelFirst);
        Sub.reset();

        auto [Again, Present] = RawClient::connectedSession(Port, "keeper", false);
        EXPECT_TRUE(Present);
        // PUBREL first (the PUBLISH must not be repeated), then the message that was not acknowledged
        EXPECT_EQ(Again.readAck(PubrelFirst), NoReason(First.PacketId));
        const Received Resent = Again.readAnyPublish(false);
        EXPECT_EQ(asText(Resent.Payload), "m2");
        EXPECT_TRUE(Resent.Dup);
        EXPECT_EQ(Resent.PacketId, Second.PacketId);
        Again.send(ack(PubcompFirst, First.PacketId));
        Again.send(ack(PubrecFirst, Resent.PacketId));
        Again.readAck(PubrelFirst);
        Again.send(ack(PubcompFirst, Resent.PacketId));
        Again.send(pingreq());
        EXPECT_EQ(Again.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(QosIntegration, MessagesForAnOfflineSessionAreQueuedInOrder)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        {
            RawClient Sub = rawSubscriber(Port, "sleeper", false, "t/#", 1);
        }
        waitForConnections(*Server, 0);
        // the subscription outlives the connection
        EXPECT_EQ(Server->subscriptionCount(), 1u);

        RawClient Publisher = session(Port, "pub", true);
        for (std::uint16_t I = 0; I < 3; ++I)
        {
            Publisher.send(publishWithId("t/x", "m" + std::to_string(I), 1, I + 1));
            Publisher.readAck(PubackFirst);
        }
        // QoS 0 is not kept for an offline session
        Publisher.send(publishPacket("t/x", "qos0"));
        Publisher.send(pingreq());
        Publisher.readPacket();

        auto [Sub, Present] = RawClient::connectedSession(Port, "sleeper", false);
        EXPECT_TRUE(Present);
        for (int I = 0; I < 3; ++I)
        {
            const Received Got = Sub.readAnyPublish(false);
            EXPECT_EQ(asText(Got.Payload), "m" + std::to_string(I));
            EXPECT_EQ(Got.Qos, 1);
            EXPECT_FALSE(Got.Dup);
            Sub.send(ack(PubackFirst, Got.PacketId));
        }
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Server->shutdown();
    }

    TEST(QosIntegration, OfflineQueueingWorksForPahoClientsInBothVersions)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        // 3.1.1
        {
            auto Keeper = PahoClient::connect(Port, "keeper", v311(false));
            EXPECT_FALSE(Keeper->sessionPresent());
            Keeper->subscribe("t", 1);
            Keeper->disconnect();
        }
        waitForConnections(*Server, 0);
        auto Publisher = PahoClient::connect(Port, "pub", v311(true));
        Publisher->publish("t", "while away", 1); // the PUBACK of the publisher means the message is queued
        auto Keeper = PahoClient::connect(Port, "keeper", v311(false));
        EXPECT_TRUE(Keeper->sessionPresent());
        EXPECT_EQ(Keeper->nextPublish().Payload, "while away");

        // MQTT 5
        {
            auto Keeper5 = PahoClient::connect(Port, "keeper5", v5(false, 600));
            EXPECT_FALSE(Keeper5->sessionPresent());
            Keeper5->subscribe("u", 1);
            Keeper5->disconnect();
        }
        waitForConnections(*Server, 2);
        auto Publisher5 = PahoClient::connect(Port, "pub5", v5());
        Publisher5->publish("u", "while away", 1);
        auto Keeper5 = PahoClient::connect(Port, "keeper5", v5(false, 600));
        EXPECT_TRUE(Keeper5->sessionPresent());
        EXPECT_EQ(Keeper5->nextPublish().Payload, "while away");
        Server->shutdown();
    }

    TEST(QosIntegration, SessionPresentFollowsTheCleanFlag)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        // 3.1.1
        auto Check311 = [&](bool Clean, bool ExpectPresent, const char *What) {
            auto [Raw, Present] = RawClient::connectedSession(Port, "c", Clean);
            EXPECT_EQ(Present, ExpectPresent) << What;
        };
        Check311(false, false, "nothing to resume");
        Check311(false, true, "resumed");
        // a clean session destroys the old one, and leaves none behind
        Check311(true, false, "clean");
        Check311(false, false, "none left behind");

        // MQTT 5: the session lives only with an expiry
        auto Check5 = [&](bool Clean, std::uint32_t Expiry, std::uint8_t ExpectPresent, const char *What) {
            auto [Raw, Body] = RawClient::connected5Session(Port, "c5", Clean, Expiry);
            EXPECT_EQ(Body[0], ExpectPresent) << What;
        };
        Check5(false, 0, 0, "first");
        waitForConnections(*Server, 0);
        Check5(false, 0, 0, "expiry 0 ends the session with the connection");
        waitForConnections(*Server, 0);
        Check5(false, 100, 0, "new");
        waitForConnections(*Server, 0);
        Check5(false, 100, 1, "resumed");
        waitForConnections(*Server, 0);
        Check5(true, 100, 0, "clean start");
        Server->shutdown();
    }

    // --- take over ---

    TEST(QosIntegration, ASecondConnectionWithTheSameClientIdTakesTheSessionOver)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();

        // MQTT 5: the old connection gets DISCONNECT 0x8E
        auto [Old, OldBody] = RawClient::connected5Session(Port, "same", false, 600);
        EXPECT_EQ(Old.subscribe5(1, {{"t", 1}}), (Buf{1}));
        auto [New, Body] = RawClient::connected5Session(Port, "same", false, 600);
        EXPECT_EQ(Body[0], 1) << "the new connection resumes the session";
        auto Last = Old.readUntilClosed();
        ASSERT_TRUE(Last.has_value());
        EXPECT_EQ(Last->First, 0xE0);
        EXPECT_EQ(Last->Body, (Buf{0x8E, 0}));
        // the subscription moved with the session, and the cleanup of the old connection did not disturb it
        RawClient Publisher = connect5Only(Port, "pub");
        Publisher.send(publish5WithId("t", "for new", 1, 1));
        Publisher.readAck(PubackFirst);
        EXPECT_EQ(asText(New.readAnyPublish(true).Payload), "for new");
        EXPECT_EQ(Server->subscriptionCount(), 1u);

        // MQTT 3.1.1: just closed
        RawClient Old311 = session(Port, "same311", false);
        Old311.send(subscribeQos(1, {{"u", 1}}));
        Old311.readPacket();
        auto [New311, Present] = RawClient::connectedSession(Port, "same311", false);
        EXPECT_TRUE(Present);
        EXPECT_FALSE(Old311.readUntilClosed().has_value());
        Publisher.send(publish5WithId("u", "for new", 1, 2));
        Publisher.readAck(PubackFirst);
        EXPECT_EQ(asText(New311.readAnyPublish(false).Payload), "for new");
        Server->shutdown();
    }

    TEST(QosIntegration, ATakeOverWithCleanStartReplacesTheSession)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        auto [Old, OldBody] = RawClient::connected5Session(Port, "same", false, 600);
        Old.subscribe5(1, {{"t", 1}});
        auto [New, Body] = RawClient::connected5Session(Port, "same", true, 600);
        EXPECT_EQ(Body[0], 0);
        auto Last = Old.readUntilClosed();
        ASSERT_TRUE(Last.has_value());
        EXPECT_EQ(Last->Body, (Buf{0x8E, 0}));
        // the subscriptions of the destroyed session are gone
        EXPECT_EQ(Server->subscriptionCount(), 0u);
        Server->shutdown();
    }

    // --- session expiry ---

    TEST(QosIntegration, AnOfflineSessionExpiresAndTheSweeperRemovesIt)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        {
            auto [Raw, Body] = RawClient::connected5Session(Port, "short", false, 1);
            Raw.subscribe5(1, {{"t", 1}});
        }
        waitForConnections(*Server, 0);
        EXPECT_EQ(Server->subscriptionCount(), 1u) << "kept while offline";
        // 1 s expiry plus up to one sweep interval
        EXPECT_TRUE(eventually([&] { return Server->subscriptionCount() == 0; })) << "expired session removed";
        auto [Raw, Body] = RawClient::connected5Session(Port, "short", false, 1);
        EXPECT_EQ(Body[0], 0);
        Server->shutdown();
    }

    TEST(QosIntegration, TheBrokerCapsTheSessionExpiryAndSaysSo)
    {
        auto Server = both(limitsOf([](BrokerLimits &L) { L.SessionExpiryMaxSeconds = 10; }));
        const std::uint16_t Port = Server->port();
        auto Announced = [](const Buf &Body) {
            const Buf Needle = {0x11, 0, 0, 0, 10};
            return std::search(Body.begin(), Body.end(), Needle.begin(), Needle.end()) != Body.end();
        };
        auto [C1, Body1] = RawClient::connected5Session(Port, "big", false, 100);
        EXPECT_TRUE(Announced(Body1)) << "CONNACK carries the shorter expiry";
        auto [C2, Body2] = RawClient::connected5Session(Port, "ok", false, 10);
        EXPECT_FALSE(Announced(Body2)) << "not announced when granted as asked";
        auto [C3, Body3] = RawClient::connected5Session(Port, "zero", true, 0);
        EXPECT_EQ(std::count(Body3.begin(), Body3.end(), 0x11), 0);
        Server->shutdown();
    }

    TEST(QosIntegration, DisconnectCanLowerTheSessionExpiryButRaisingZeroIsAProtocolError)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        auto DisconnectWithExpiry = [](std::uint32_t Expiry) {
            Buf P = {0xE0, 7, 0x00, 5, 0x11};
            append(P, be32(Expiry));
            return P;
        };
        // expiry 100 lowered to 0: the session ends with the connection
        {
            auto [Raw, Body] = RawClient::connected5Session(Port, "lower", false, 100);
            Raw.subscribe5(1, {{"t", 0}});
            Raw.send(DisconnectWithExpiry(0));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        waitForConnections(*Server, 0);
        EXPECT_EQ(Server->subscriptionCount(), 0u);

        // expiry 0 cannot be raised by DISCONNECT: protocol error
        {
            auto [Raw, Body] = RawClient::connected5Session(Port, "raise", false, 0);
            Raw.subscribe5(1, {{"t", 0}});
            Raw.send(DisconnectWithExpiry(100));
            auto Last = Raw.readUntilClosed();
            ASSERT_TRUE(Last.has_value());
            EXPECT_EQ(Last->First, 0xE0);
            EXPECT_EQ(Last->Body, (Buf{0x82, 0}));
        }
        waitForConnections(*Server, 0);
        EXPECT_EQ(Server->subscriptionCount(), 0u);

        // 100 stays 100
        {
            auto [Raw, Body] = RawClient::connected5Session(Port, "keep", false, 100);
            Raw.subscribe5(1, {{"t", 0}});
            Raw.send(packet(0xE0, Buf{0x00}));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        waitForConnections(*Server, 0);
        EXPECT_EQ(Server->subscriptionCount(), 1u);
        Server->shutdown();
    }

    TEST(QosIntegration, TooManyPersistentSessionsAreRefused)
    {
        auto Server = both(limitsOf([](BrokerLimits &L) { L.MaxPersistentSessions = 1; }));
        const std::uint16_t Port = Server->port();
        RawClient First = session(Port, "first", false);
        // 3.1.1: server unavailable
        {
            RawClient Raw = RawClient::open(Port);
            Raw.send(connectSession("second", false));
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_EQ(Read.Body, (Buf{0, 0x03}));
            EXPECT_FALSE(Raw.readUntilClosed().has_value());
        }
        // MQTT 5: quota exceeded
        {
            RawClient Raw = RawClient::open(Port);
            Raw.send(connect5Session("second5", false, 60));
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_EQ(Read.Body, (Buf{0, 0x97, 0}));
        }
        // sessions that end with their connection are not counted, and the first can reconnect
        RawClient Clean = session(Port, "clean", true);
        auto [Zero, ZeroBody] = RawClient::connected5Session(Port, "zero", false, 0);
        auto [Again, Present] = RawClient::connectedSession(Port, "first", false);
        EXPECT_TRUE(Present);
        Server->shutdown();
    }

    // --- who owns a session ---

    namespace
    {
        Buf connectAs(int Level, const std::string &Id, const std::string &User, bool Clean)
        {
            const std::uint8_t Flags = 0b1100'0000 | (Clean ? 0b10 : 0);
            Buf Tail = stringBytes(User);
            append(Tail, Buf{0, 1, 'p'});
            if (Level == 4)
                return connectRaw(Flags, 30, Id, Tail);
            Buf Body = stringBytes("MQTT");
            append(Body, Buf{5, Flags, 0, 30, 5, 0x11, 0, 0, 0x01, 0x00}); // session expiry 256
            append(Body, stringBytes(Id));
            append(Body, Tail);
            return packet(0x10, Body);
        }
    }

    TEST(QosIntegration, ASessionBelongsToTheUserThatCreatedIt)
    {
        BrokerOptions Options;
        Options.Protocol = ProtocolMode::Both;
        Options.Auth = std::make_shared<FakeAuthenticator>();
        auto Server = startBroker(std::move(Options));
        const std::uint16_t Port = Server->port();
        for (const auto &[Level, Rejected] : {std::pair<int, std::uint8_t>{4, 0x02}, {5, 0x85}})
        {
            const std::string Id = "shared" + std::to_string(Level);
            {
                RawClient Alice = RawClient::open(Port);
                Alice.send(connectAs(Level, Id, "alice", false));
                EXPECT_EQ(Alice.readPacket().First, 0x20);
            }
            waitForConnections(*Server, 0);
            // another user is refused with a resume and with a clean start alike
            for (const bool Clean : {false, true})
            {
                RawClient Bob = RawClient::open(Port);
                Bob.send(connectAs(Level, Id, "bob", Clean));
                PacketRead Read = Bob.readPacket();
                EXPECT_EQ(Read.First, 0x20);
                EXPECT_EQ(Read.Body[1], Rejected) << "level " << Level << " clean " << Clean;
                EXPECT_FALSE(Bob.readUntilClosed().has_value());
            }
            // the refusals destroyed nothing: alice resumes
            RawClient Alice = RawClient::open(Port);
            Alice.send(connectAs(Level, Id, "alice", false));
            PacketRead Read = Alice.readPacket();
            EXPECT_EQ(Read.Body[0], 1) << "level " << Level;
            EXPECT_EQ(Read.Body[1], 0) << "level " << Level;
        }
        Server->shutdown();
    }

    // --- flow control ---

    TEST(QosIntegration, NoMoreThanTheClientsReceiveMaximumIsInFlight)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        // MQTT 5 client with Receive Maximum 2
        auto [Sub, Body] = RawClient::connected5Session(Port, "slow", true, 0, {0x21, 0, 2});
        EXPECT_EQ(Sub.subscribe5(1, {{"t", 1}}), (Buf{1}));
        RawClient Publisher = connect5Only(Port, "pub");
        for (std::uint16_t I = 0; I < 5; ++I)
        {
            Publisher.send(publish5WithId("t", "m" + std::to_string(I), 1, I + 1));
            Publisher.readAck(PubackFirst);
        }
        const Received M0 = Sub.readAnyPublish(true);
        const Received M1 = Sub.readAnyPublish(true);
        EXPECT_EQ(asText(M0.Payload), "m0");
        EXPECT_EQ(asText(M1.Payload), "m1");
        EXPECT_TRUE(Sub.isSilentFor(Short)) << "window of 2 is full";
        // every acknowledgement lets the next message in order through
        Sub.send(ack(PubackFirst, M0.PacketId));
        const Received M2 = Sub.readAnyPublish(true);
        EXPECT_EQ(asText(M2.Payload), "m2");
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Sub.send(ack(PubackFirst, M1.PacketId));
        Sub.send(ack(PubackFirst, M2.PacketId));
        EXPECT_EQ(asText(Sub.readAnyPublish(true).Payload), "m3");
        EXPECT_EQ(asText(Sub.readAnyPublish(true).Payload), "m4");
        // the packet identifiers of messages in flight at the same time differ
        EXPECT_NE(M0.PacketId, M1.PacketId);
        Server->shutdown();
    }

    TEST(QosIntegration, AFullSessionQueueDropsMessagesButDoesNotDisconnectTheClient)
    {
        auto Server = both(limitsOf([](BrokerLimits &L) {
            L.MaxPendingSendBytes = 100;
            L.MaxConsecutiveSendOverflows = 3;
        }));
        const std::uint16_t Port = Server->port();
        auto [Sub, Body] = RawClient::connected5Session(Port, "slow", false, 600, {0x21, 0, 1});
        Sub.subscribe5(1, {{"t", 1}});
        RawClient Publisher = connect5Only(Port, "pub");
        // 41 bytes each: two fit into 100 bytes, the other three are dropped
        for (std::uint16_t I = 0; I < 5; ++I)
        {
            Publisher.send(publish5WithId("t", std::string(40, 'x'), 1, I + 1));
            Publisher.readAck(PubackFirst);
        }
        const Received First = Sub.readAnyPublish(true);
        EXPECT_TRUE(Sub.isSilentFor(Short)) << "window of 1";
        Sub.send(ack(PubackFirst, First.PacketId));
        const Received Second = Sub.readAnyPublish(true);
        Sub.send(ack(PubackFirst, Second.PacketId));
        // the connection was not kicked and nothing else is queued
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Sub.send(pingreq());
        EXPECT_EQ(Sub.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(QosIntegration, MessagesLargerThanTheClientsMaximumPacketSizeAreNotSent)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        // Maximum Packet Size 40
        auto [Sub, Body] = RawClient::connected5Session(Port, "small", true, 0, {0x27, 0, 0, 0, 40});
        Sub.subscribe5(1, {{"t", 1}});
        RawClient Publisher = connect5Only(Port, "pub");
        Publisher.send(publish5WithId("t", std::string(100, 'x'), 1, 1));
        Publisher.readAck(PubackFirst);
        Publisher.send(publish5WithId("t", "fits", 1, 2));
        Publisher.readAck(PubackFirst);
        EXPECT_EQ(asText(Sub.readAnyPublish(true).Payload), "fits");
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Server->shutdown();
    }

    // --- publishes from a client: duplicates, limits ---

    TEST(QosIntegration, ARepeatedQos2PublishWithTheSameIdIsDeliveredOnce)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient Sub = rawSubscriber(Port, "sub", true, "t", 2);
        RawClient Publisher = session(Port, "pub", true);
        Publisher.send(publishWithId("t", "once", 2, 5));
        EXPECT_EQ(Publisher.readAck(PubrecFirst), NoReason(5));
        // the client did not see the PUBREC and repeats the PUBLISH
        Publisher.send(publishWithId("t", "once", 2, 5, true));
        EXPECT_EQ(Publisher.readAck(PubrecFirst), NoReason(5));
        const Received Got = Sub.readAnyPublish(false);
        EXPECT_EQ(asText(Got.Payload), "once");
        Sub.send(ack(PubrecFirst, Got.PacketId));
        Sub.readAck(PubrelFirst);
        Sub.send(ack(PubcompFirst, Got.PacketId));
        EXPECT_TRUE(Sub.isSilentFor(Short)) << "delivered once";
        // PUBREL ends it; the same id is then a new message
        Publisher.send(ack(PubrelFirst, 5));
        EXPECT_EQ(Publisher.readAck(PubcompFirst), NoReason(5));
        Publisher.send(publishWithId("t", "again", 2, 5));
        Publisher.readAck(PubrecFirst);
        EXPECT_EQ(asText(Sub.readAnyPublish(false).Payload), "again");
        Server->shutdown();
    }

    TEST(QosIntegration, PubrelForAnUnknownIdIsAnsweredPerVersion)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient V311 = session(Port, "v311", true);
        V311.send(ack(PubrelFirst, 9));
        EXPECT_EQ(V311.readAck(PubcompFirst), NoReason(9));
        RawClient V5 = connect5Only(Port, "v5");
        V5.send(ack(PubrelFirst, 9));
        EXPECT_EQ(V5.readAck(PubcompFirst), (Ack{9, 0x92}));
        Server->shutdown();
    }

    TEST(QosIntegration, APubrecForAnUnknownIdIsAnsweredWithPubrel)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient V311 = session(Port, "v311", true);
        V311.send(ack(PubrecFirst, 77));
        EXPECT_EQ(V311.readAck(PubrelFirst), NoReason(77));
        RawClient V5 = connect5Only(Port, "v5");
        V5.send(ack(PubrecFirst, 77));
        EXPECT_EQ(V5.readAck(PubrelFirst), (Ack{77, 0x92}));
        // unknown PUBACK and PUBCOMP are ignored: the connection goes on
        V5.send(ack(PubackFirst, 78));
        V5.send(ack(PubcompFirst, 79));
        V5.send(pingreq());
        EXPECT_EQ(V5.readPacket().First, 0xD0);
        Server->shutdown();
    }

    TEST(QosIntegration, AnMqtt5PubrecWithAnErrorEndsTheFlowWithoutPubrel)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        auto [Sub, Body] = RawClient::connected5Session(Port, "sub", true, 0, {0x21, 0, 1});
        Sub.subscribe5(1, {{"t", 2}});
        RawClient Publisher = connect5Only(Port, "pub");
        for (std::uint16_t I = 0; I < 2; ++I)
        {
            Publisher.send(publish5WithId("t", "m" + std::to_string(I), 2, I + 1));
            Publisher.readAck(PubrecFirst);
        }
        const Received First = Sub.readAnyPublish(true);
        // 0x80: unspecified error. No PUBREL comes; the window is free for the next message
        Sub.send(ack5(PubrecFirst, First.PacketId, 0x80));
        const Received Second = Sub.readAnyPublish(true);
        EXPECT_EQ(asText(Second.Payload), "m1");
        Server->shutdown();
    }

    TEST(QosIntegration, ATopicBeyondTheLimitsIsNotDeliveredButAcknowledgedPerVersion)
    {
        auto Server = both(limitsOf([](BrokerLimits &L) { L.MaxTopicLength = 8; }));
        const std::uint16_t Port = Server->port();
        RawClient Sub = rawSubscriber(Port, "sub", true, "#", 1);
        const std::string Long = "a/very/long/topic";

        RawClient V5 = connect5Only(Port, "v5");
        V5.send(publish5WithId(Long, "x", 1, 1));
        EXPECT_EQ(V5.readAck(PubackFirst), (Ack{1, 0x97}));
        V5.send(publish5WithId(Long, "x", 2, 2));
        EXPECT_EQ(V5.readAck(PubrecFirst), (Ack{2, 0x97}));
        // no state was kept: PUBREL is unknown
        V5.send(ack(PubrelFirst, 2));
        EXPECT_EQ(V5.readAck(PubcompFirst), (Ack{2, 0x92}));

        RawClient V311 = session(Port, "v311", true);
        V311.send(publishWithId(Long, "x", 1, 1));
        EXPECT_EQ(V311.readAck(PubackFirst), NoReason(1));
        V311.send(publishWithId(Long, "x", 2, 2));
        EXPECT_EQ(V311.readAck(PubrecFirst), NoReason(2));
        // the identifier is remembered until PUBREL: a repeat is just acknowledged
        V311.send(publishWithId(Long, "x", 2, 2, true));
        EXPECT_EQ(V311.readAck(PubrecFirst), NoReason(2));
        V311.send(ack(PubrelFirst, 2));
        EXPECT_EQ(V311.readAck(PubcompFirst), NoReason(2));
        // QoS 0 is dropped
        V311.send(publishPacket(Long, "x"));
        V311.send(pingreq());
        EXPECT_EQ(V311.readPacket().First, 0xD0);
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Server->shutdown();
    }

    TEST(QosIntegration, TooManyQos2IdsAwaitingPubrelDisconnectMqtt5ClientsOnly)
    {
        auto Server = both(limitsOf([](BrokerLimits &L) { L.ReceiveMaximum = 2; }));
        const std::uint16_t Port = Server->port();
        {
            RawClient V5 = connect5Only(Port, "v5");
            for (std::uint16_t Id = 1; Id <= 2; ++Id)
            {
                V5.send(publish5WithId("t", "x", 2, Id));
                V5.readAck(PubrecFirst);
            }
            V5.send(publish5WithId("t", "x", 2, 3));
            // 0x93: receive maximum exceeded
            auto Last = V5.readUntilClosed();
            ASSERT_TRUE(Last.has_value());
            EXPECT_EQ(Last->First, 0xE0);
            EXPECT_EQ(Last->Body, (Buf{0x93, 0}));
        }
        // a repeat of a waiting id is no new one, and a PUBREL makes room
        {
            RawClient V5 = connect5Only(Port, "v5b");
            for (std::uint16_t Id = 1; Id <= 2; ++Id)
            {
                V5.send(publish5WithId("t", "x", 2, Id));
                V5.readAck(PubrecFirst);
            }
            V5.send(publish5WithId("t", "x", 2, 2));
            V5.readAck(PubrecFirst);
            V5.send(ack(PubrelFirst, 1));
            V5.readAck(PubcompFirst);
            V5.send(publish5WithId("t", "x", 2, 3));
            V5.readAck(PubrecFirst);
        }
        // 3.1.1 has no such limit
        RawClient V311 = session(Port, "v311", true);
        for (std::uint16_t Id = 1; Id <= 5; ++Id)
        {
            V311.send(publishWithId("t", "x", 2, Id));
            V311.readAck(PubrecFirst);
        }
        Server->shutdown();
    }

    TEST(QosIntegration, PipelinedPublishesAreAcknowledgedInOrder)
    {
        auto Server = both();
        RawClient Raw = session(Server->port(), "pipe", true);
        Buf Bytes;
        for (std::uint16_t Id = 1; Id <= 50; ++Id)
            append(Bytes, publishWithId("t", "x", static_cast<std::uint8_t>(1 + (Id % 2)), Id));
        Raw.send(Bytes);
        for (std::uint16_t Id = 1; Id <= 50; ++Id)
            EXPECT_EQ(Raw.readAck(Id % 2 == 1 ? PubrecFirst : PubackFirst), NoReason(Id));
        Server->shutdown();
    }

    TEST(QosIntegration, Qos0StillFlowsToTheSubscriberOfAResumedSession)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        {
            RawClient Sub = rawSubscriber(Port, "keeper", false, "t", 1);
        }
        waitForConnections(*Server, 0);
        auto [Sub, Present] = RawClient::connectedSession(Port, "keeper", false);
        EXPECT_TRUE(Present);
        // a client publishes with QoS 0: delivered with QoS 0 to the connected session
        RawClient Publisher = session(Port, "pub", true);
        Publisher.send(publishPacket("t", "from a client"));
        const Received Got = Sub.readAnyPublish(false);
        EXPECT_EQ(Got.Qos, 0);
        EXPECT_EQ(asText(Got.Payload), "from a client");
        Server->shutdown();
    }

    TEST(QosIntegration, TheOldConnectionCannotChangeTheSubscriptionsAfterATakeOver)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient Old = session(Port, "same", false);
        auto [New, Present] = RawClient::connectedSession(Port, "same", false);
        EXPECT_TRUE(Present);
        // whatever the old connection still manages to send is not applied to the session (one write: the broker may
        // have closed the socket already)
        Buf Bytes = subscribeQos(1, {{"stolen", 1}});
        append(Bytes, unsubscribePacket(2, {"mine"}));
        Old.trySend(Bytes);
        EXPECT_FALSE(Old.readUntilClosed().has_value());
        EXPECT_EQ(Server->subscriptionCount(), 0u);
        New.send(subscribeQos(1, {{"mine", 1}}));
        New.readPacket();
        EXPECT_EQ(Server->subscriptionCount(), 1u);
        // and the old connection cannot remove them
        EXPECT_TRUE(New.isSilentFor(Short));
        Server->shutdown();
    }

    // --- identifiers that are stored with the session ---

    TEST(QosIntegration, AnOverlongClientIdOrUserNameIsRefusedBeforeAnythingElseHappens)
    {
        auto Counting = std::make_shared<FakeAuthenticator>();
        BrokerOptions Options;
        Options.Protocol = ProtocolMode::Both;
        Options.Auth = Counting;
        auto Server = startBroker(std::move(Options));
        const std::uint16_t Port = Server->port();
        const std::string Long(1025, 'x');
        const std::string LongestOk(1024, 'y');

        // 3.1.1: client identifier -> 0x02, user name -> 0x04; and MQTT 5: 0x85 / 0x86
        auto Answer = [&](int Level, const std::string &Id, const std::string &User) {
            RawClient Raw = RawClient::open(Port);
            Raw.send(connectAs(Level, Id, User, true));
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            return Read.Body;
        };
        EXPECT_EQ(Answer(4, Long, "user"), (Buf{0, 0x02}));
        EXPECT_EQ(Answer(4, "id", Long), (Buf{0, 0x04}));
        EXPECT_EQ(Answer(5, Long, "user")[1], 0x85);
        EXPECT_EQ(Answer(5, "id", Long)[1], 0x86);
        EXPECT_EQ(Counting->Calls.load(), 0u) << "the backend was not asked";

        // the limit itself is fine
        EXPECT_EQ(Answer(4, LongestOk, LongestOk), (Buf{0, 0}));
        EXPECT_EQ(Counting->Calls.load(), 1u);
        Server->shutdown();
    }

    // --- server publishes ---

    TEST(QosIntegration, AServerPublishIsDeliveredAtQos1AtMost)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient S0 = rawSubscriber(Port, "s0", true, "srv", 0);
        RawClient S1 = rawSubscriber(Port, "s1", true, "srv", 1);
        RawClient S2 = rawSubscriber(Port, "s2", true, "srv", 2);
        hubPublish(Server->hub(), "srv", "hello");

        Received Got = S0.readAnyPublish(false);
        EXPECT_EQ(asText(Got.Payload), "hello");
        EXPECT_EQ(Got.Qos, 0);
        for (RawClient *Raw : {&S1, &S2})
        {
            Got = Raw->readAnyPublish(false);
            EXPECT_EQ(asText(Got.Payload), "hello");
            EXPECT_EQ(Got.Qos, 1);
            EXPECT_NE(Got.PacketId, 0);
            Raw->send(ack(PubackFirst, Got.PacketId));
            // acknowledged: nothing is sent again
            EXPECT_TRUE(Raw->isSilentFor(Short));
        }
        Server->shutdown();
    }

    TEST(QosIntegration, AServerPublishIsNotQueuedForAnOfflineSessionButAClientPublishIs)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        {
            RawClient Sub = rawSubscriber(Port, "sleeper", false, "srv", 1);
        }
        waitForConnections(*Server, 0);
        hubPublish(Server->hub(), "srv", "from the server");
        RawClient Publisher = session(Port, "pub", true);
        Publisher.send(publishWithId("srv", "from a client", 1, 1));
        Publisher.readAck(PubackFirst);

        auto [Sub, Present] = RawClient::connectedSession(Port, "sleeper", false);
        EXPECT_TRUE(Present);
        const Received Got = Sub.readAnyPublish(false);
        EXPECT_EQ(asText(Got.Payload), "from a client") << "only the client's message was kept";
        EXPECT_EQ(Got.Qos, 1);
        Sub.send(ack(PubackFirst, Got.PacketId));
        EXPECT_TRUE(Sub.isSilentFor(Short)) << "nothing from the server";
        // connected again: server messages reach it
        hubPublish(Server->hub(), "srv", "now");
        EXPECT_EQ(asText(Sub.readAnyPublish(false).Payload), "now");
        Server->shutdown();
    }

    // --- Receive Maximum after a resume, No Local with QoS 1, shutdown with open handshakes ---

    TEST(QosIntegration, TheReceiveMaximumOfAResumingClientLimitsTheResentBacklog)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        const Buf Window = {0x21, 0, 2}; // Receive Maximum 2
        Received M0, M1;
        {
            auto [Sub, Body] = RawClient::connected5Session(Port, "resumer", false, 600, Window);
            EXPECT_EQ(Sub.subscribe5(1, {{"t", 1}}), (Buf{1}));
            RawClient Publisher = connect5Only(Port, "pub");
            for (std::uint16_t I = 0; I < 5; ++I)
            {
                Publisher.send(publish5WithId("t", "m" + std::to_string(I), 1, I + 1));
                Publisher.readAck(PubackFirst);
            }
            M0 = Sub.readAnyPublish(true);
            M1 = Sub.readAnyPublish(true);
            EXPECT_EQ(asText(M0.Payload), "m0");
            EXPECT_EQ(asText(M1.Payload), "m1");
            EXPECT_TRUE(Sub.isSilentFor(Short));
            // the connection breaks with two messages in flight and three behind them
        }
        auto [Sub, Body] = RawClient::connected5Session(Port, "resumer", false, 600, Window);
        EXPECT_EQ(Body[0], 1) << "session present";
        // the two that were in flight come first, as repeats, and the window of two is full again
        const Received Again0 = Sub.readAnyPublish(true);
        const Received Again1 = Sub.readAnyPublish(true);
        EXPECT_EQ(asText(Again0.Payload), "m0");
        EXPECT_TRUE(Again0.Dup);
        EXPECT_EQ(Again0.PacketId, M0.PacketId);
        EXPECT_EQ(asText(Again1.Payload), "m1");
        EXPECT_TRUE(Again1.Dup);
        EXPECT_EQ(Again1.PacketId, M1.PacketId);
        EXPECT_TRUE(Sub.isSilentFor(Short)) << "never more than 2 unacknowledged";
        // each acknowledgement lets exactly the next message of the backlog through
        Sub.send(ack(PubackFirst, Again0.PacketId));
        const Received M2 = Sub.readAnyPublish(true);
        EXPECT_EQ(asText(M2.Payload), "m2");
        EXPECT_FALSE(M2.Dup);
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Sub.send(ack(PubackFirst, Again1.PacketId));
        Sub.send(ack(PubackFirst, M2.PacketId));
        EXPECT_EQ(asText(Sub.readAnyPublish(true).Payload), "m3");
        EXPECT_EQ(asText(Sub.readAnyPublish(true).Payload), "m4");
        Server->shutdown();
    }

    TEST(QosIntegration, NoLocalAppliesToQos1AndASecondMatchingSubscriptionStillDelivers)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient Me = connect5Only(Port, "me");
        // QoS 1 (bits 0-1) with No Local (bit 2)
        EXPECT_EQ(Me.subscribe5(1, {{"t", 0b101}}), (Buf{1}));
        RawClient Other = connect5Only(Port, "other");
        EXPECT_EQ(Other.subscribe5(1, {{"t", 1}}), (Buf{1}));

        Me.send(publish5WithId("t", "mine", 1, 1));
        EXPECT_EQ(Me.readAck(PubackFirst), NoReason(1));
        Received Got = Other.readAnyPublish(true);
        EXPECT_EQ(asText(Got.Payload), "mine");
        EXPECT_EQ(Got.Qos, 1);
        Other.send(ack(PubackFirst, Got.PacketId));
        EXPECT_TRUE(Me.isSilentFor(Short)) << "No Local: a session does not get its own message";

        // another matching subscription of the same session without No Local counts: one delivery, at the QoS of that
        // subscription (2), although the No Local subscription of QoS 1 matches as well
        EXPECT_EQ(Me.subscribe5(2, {{"#", 2}}), (Buf{2}));
        Me.send(publish5WithId("t", "twice", 2, 2));
        // the broker delivers while it dispatches and acknowledges afterwards: the PUBLISH comes first
        const Received Own = Me.readAnyPublish(true);
        EXPECT_EQ(asText(Own.Payload), "twice");
        EXPECT_EQ(Own.Qos, 2);
        EXPECT_EQ(Me.readAck(PubrecFirst), NoReason(2));
        EXPECT_TRUE(Me.isSilentFor(Short)) << "delivered once";
        Got = Other.readAnyPublish(true);
        EXPECT_EQ(asText(Got.Payload), "twice");
        EXPECT_EQ(Got.Qos, 1);
        Server->shutdown();
    }

    namespace
    {
        /** A subscriber with every kind of open handshake: a QoS 1 and a QoS 2 PUBLISH nobody acknowledged, and a QoS 2
         *  message that is past its PUBREC. */
        RawClient subscriberWithOpenHandshakes(std::uint16_t Port, RawClient &Publisher)
        {
            auto [Sub, Body] = RawClient::connected5Session(Port, "busy", false, 600);
            EXPECT_EQ(Sub.subscribe5(1, {{"t", 2}}), (Buf{2}));
            const std::vector<std::tuple<std::uint16_t, std::uint8_t, std::uint8_t>> Messages = {
                {1, 1, PubackFirst}, {2, 2, PubrecFirst}, {3, 2, PubrecFirst}};
            for (const auto &[I, Qos, First] : Messages)
            {
                Publisher.send(publish5WithId("t", "m" + std::to_string(I), Qos, I));
                Publisher.readAck(First);
            }
            Sub.readAnyPublish(true);
            Sub.readAnyPublish(true);
            const Received Third = Sub.readAnyPublish(true);
            Sub.send(ack(PubrecFirst, Third.PacketId));
            EXPECT_EQ(Sub.readAck(PubrelFirst).first, Third.PacketId);
            return std::move(Sub);
        }
    }

    TEST(QosIntegration, ShutdownWithUnacknowledgedMessagesStopsInTimeAndDoesNotCrash)
    {
        // Broker::shutdown
        {
            auto Server = both();
            const std::uint16_t Port = Server->port();
            RawClient Publisher = connect5Only(Port, "pub");
            RawClient Sub = subscriberWithOpenHandshakes(Port, Publisher);
            // and an offline session with a queue
            {
                RawClient Off = rawSubscriber(Port, "off", false, "t", 1);
            }
            waitForConnections(*Server, 2);
            Publisher.send(publish5WithId("t", "q", 1, 4));
            Publisher.readAck(PubackFirst);
            const auto Started = std::chrono::steady_clock::now();
            Server->shutdown();
            EXPECT_LT(std::chrono::steady_clock::now() - Started, 3s);
            // the last thing the client sees is DISCONNECT 0x8B, server shutting down
            auto Last = Sub.readUntilClosed();
            ASSERT_TRUE(Last.has_value());
            EXPECT_EQ(Last->First, 0xE0);
            EXPECT_EQ(Last->Body, (Buf{0x8B, 0}));
        }
        // destroying the broker starts the same shutdown
        auto Server = both();
        const std::uint16_t Port = Server->port();
        RawClient Publisher = connect5Only(Port, "pub");
        RawClient Sub = subscriberWithOpenHandshakes(Port, Publisher);
        Server.reset();
        auto Last = Sub.readUntilClosed();
        ASSERT_TRUE(Last.has_value());
        EXPECT_EQ(Last->Body, (Buf{0x8B, 0}));
    }

    TEST(QosIntegration, Qos0MessagesLargerThanTheClientsMaximumPacketSizeAreNotSentEither)
    {
        auto Server = both();
        const std::uint16_t Port = Server->port();
        // Maximum Packet Size 40, subscription at QoS 0
        auto [Sub, Body] = RawClient::connected5Session(Port, "small", true, 0, {0x27, 0, 0, 0, 40});
        EXPECT_EQ(Sub.subscribe5(1, {{"t", 0}}), (Buf{0}));
        RawClient Publisher = connect5Only(Port, "pub");
        Publisher.send(publish5Packet("t", {}, std::string(100, 'x')));
        Publisher.send(publish5Packet("t", {}, "fits"));
        const Received Got = Sub.readAnyPublish(true);
        EXPECT_EQ(asText(Got.Payload), "fits");
        EXPECT_EQ(Got.Qos, 0);
        EXPECT_TRUE(Sub.isSilentFor(Short));
        Server->shutdown();
    }

    TEST(QosIntegration, AReceiveMaximumOfZeroInTheLimitsIsAnnouncedAsOne)
    {
        auto Server = both(limitsOf([](BrokerLimits &L) { L.ReceiveMaximum = 0; }));
        auto [Raw, Body] = RawClient::connected5(Server->port(), "c");
        // the Receive Maximum is the first property of the CONNACK
        EXPECT_EQ(Buf(Body.begin() + 3, Body.begin() + 6), (Buf{0x21, 0, 1}));
        Server->shutdown();
    }
}
