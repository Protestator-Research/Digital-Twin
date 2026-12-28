// Tests of Connection.h / Connection.cpp: port of the unit tests of DTServerRust/src/broker/session.rs that belong to the
// connection (the writer, and whole connections against a store that holds its barriers).

#include <boost/asio/co_spawn.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>

#include <gtest/gtest.h>

#include "Broker/Broker.h"
#include "Broker/Connection.h"
#include "Broker/BrokerTestSupport.h"
#include "Broker/IntegrationSupport.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    namespace asio = boost::asio;

    // --- the writer ---

    /** A writer like a TLS stream: write() accepts the bytes into a buffer, they are only "sent" by flush(). */
    class BufferedWriter
    {
    public:
        struct Shared
        {
            Buf Buffered;
            Buf Sent;
            /** While true write() never completes (a peer that does not read). */
            bool BlockWrites = false;
            /** Queues `RefillsLeft` more packets of this kind, one per write. */
            std::shared_ptr<SessionOut> RefillOut;
            Buf RefillPacket;
            std::size_t RefillsLeft = 0;
            /** A refill was refused by the pending limit. */
            bool Refused = false;
        };

        explicit BufferedWriter(std::shared_ptr<Shared> State) : State(std::move(State)) {}

        asio::awaitable<bool> write(std::span<const std::uint8_t> Data)
        {
            if (State->BlockWrites)
            {
                asio::steady_timer Never(co_await asio::this_coro::executor);
                Never.expires_at(std::chrono::steady_clock::time_point::max());
                boost::system::error_code Ignored;
                co_await Never.async_wait(asio::redirect_error(asio::use_awaitable, Ignored));
                co_return false;
            }
            State->Buffered.insert(State->Buffered.end(), Data.begin(), Data.end());
            if (State->RefillsLeft > 0)
            {
                --State->RefillsLeft;
                if (State->RefillOut)
                    State->Refused |= !State->RefillOut->sendControl(State->RefillPacket);
            }
            co_return true;
        }

        asio::awaitable<bool> flush()
        {
            State->Sent.insert(State->Sent.end(), State->Buffered.begin(), State->Buffered.end());
            State->Buffered.clear();
            co_return true;
        }

        asio::awaitable<void> shutdown()
        {
            (void)co_await flush();
            co_return;
        }

    private:
        std::shared_ptr<Shared> State;
    };

    struct WriterRig
    {
        asio::io_context Ctx;
        std::shared_ptr<WriterQueue> Queue = std::make_shared<WriterQueue>(Ctx.get_executor());
        std::shared_ptr<SessionOut> Out;
        std::shared_ptr<BufferedWriter::Shared> State = std::make_shared<BufferedWriter::Shared>();
        bool Finished = false;

        WriterRig(std::size_t MaxPending, std::size_t MaxOverflows = 3)
        {
            Out = SessionOut::create(std::make_shared<QueueSink>(Queue), MaxPending, MaxOverflows, Ctx.get_executor());
        }

        void startWriter()
        {
            asio::co_spawn(
                Ctx,
                [this]() -> asio::awaitable<void> {
                    BufferedWriter Writer(State);
                    co_await runWriter(Writer, Out, Queue);
                    Finished = true;
                },
                asio::detached);
        }

        /** Runs the io_context until `Condition` holds or the time is up. */
        template <typename Condition>
        bool runUntil(Condition Check, std::chrono::milliseconds Limit = 2000ms)
        {
            const auto Until = std::chrono::steady_clock::now() + Limit;
            Ctx.restart();
            while (!Check())
            {
                if (std::chrono::steady_clock::now() >= Until)
                    return false;
                Ctx.run_for(10ms);
                Ctx.restart();
            }
            return true;
        }
    };

    TEST(ConnectionWriter, FlushesWhatItWroteBeforeItWaits)
    {
        // Without the flush the bytes stay in the buffer of a TLS stream until the next packet is sent
        WriterRig Rig(1000);
        Rig.startWriter();
        const WireBytes Ping = encodePingresp();
        for (int I = 0; I < 3; ++I)
            EXPECT_TRUE(Rig.Out->sendControl(Ping));
        ASSERT_TRUE(Rig.runUntil([&] { return Rig.State->Sent.size() >= 3 * Ping.size(); })) << "the written bytes were not flushed";
        // the writer is still alive and waiting: nothing else triggered the flush
        EXPECT_FALSE(Rig.Finished);
        EXPECT_EQ(Rig.Out->pending(), 0u);
        Rig.Out->close(std::nullopt);
        EXPECT_TRUE(Rig.runUntil([&] { return Rig.Finished; }));
    }

    TEST(ConnectionWriter, PeerThatTakesEveryWriteWithASmallBacklogIsNeverRefused)
    {
        // Every write is accepted at once and one new packet is queued per write, so the queue is never empty and
        // always holds 4 packets. The backlog is small, however many bytes have been written in total.
        WriterRig Rig(64'000);
        const Buf Packet(1000, 7);
        Rig.State->RefillOut = Rig.Out;
        Rig.State->RefillPacket = Packet;
        Rig.State->RefillsLeft = 300;
        for (int I = 0; I < 4; ++I)
            EXPECT_TRUE(Rig.Out->sendControl(Packet));
        Rig.startWriter();
        ASSERT_TRUE(Rig.runUntil([&] { return Rig.State->Sent.size() >= 304 * 1000; }, 5000ms)) << "the writer did not finish the stream";
        EXPECT_FALSE(Rig.State->Refused) << "a healthy client was refused as a slow one";
        EXPECT_FALSE(Rig.Out->kicked().has_value()) << "a healthy client was kicked";
        Rig.Out->close(std::nullopt);
        EXPECT_TRUE(Rig.runUntil([&] { return Rig.Finished; }));
    }

    TEST(ConnectionWriter, PeerWhoseWritesBlockIsRefusedThroughTheQueueLimit)
    {
        // The writer cannot make progress (the first write never completes), so the queue grows until the limit
        // refuses the next packet and kicks the session.
        WriterRig Rig(5000);
        Rig.State->BlockWrites = true;
        Rig.startWriter();
        const Buf Packet(1000, 7);
        int Accepted = 0;
        while (Accepted < 10 && Rig.Out->sendControl(Packet))
            ++Accepted;
        EXPECT_LE(Accepted, 6) << "the queue limit did not apply";
        EXPECT_TRUE(Rig.Out->kicked().has_value());
    }

    TEST(ConnectionWriter, WritesTheGoodbyeAndEnds)
    {
        WriterRig Rig(1000);
        Rig.startWriter();
        EXPECT_TRUE(Rig.Out->sendControl(encodePingresp()));
        Rig.Out->close(encodeDisconnect(DisconnectReason::ServerShuttingDown));
        ASSERT_TRUE(Rig.runUntil([&] { return Rig.Finished; }));
        WireBytes Expected = encodePingresp();
        const WireBytes Bye = encodeDisconnect(DisconnectReason::ServerShuttingDown);
        Expected.insert(Expected.end(), Bye.begin(), Bye.end());
        EXPECT_EQ(Rig.State->Sent, Expected);
        // later sends are refused: the writer is gone
        EXPECT_FALSE(Rig.Out->sendControl(encodePingresp()));
    }

    // --- whole connections against a store that holds its barriers ---
    //
    // The tests run the broker over real sockets with the RecordingSessionStore in hold mode: a barrier (and with it
    // every acknowledgement that has to wait for durable state) stays pending until the test releases it, which makes the
    // interleavings of the store and the connection deterministic.

    struct Server
    {
        std::shared_ptr<RecordingSessionStore> Store = std::make_shared<RecordingSessionStore>();
        std::unique_ptr<Broker> Instance;

        explicit Server(BrokerLimits Limits = {}, bool WithStore = true)
        {
            BrokerOptions Options;
            Options.Limits = Limits;
            Options.Protocol = ProtocolMode::Both;
            if (WithStore)
                Options.Store = Store;
            Instance = Broker::start(0, std::move(Options));
        }

        ~Server()
        {
            // nothing may stay parked in the store when the io_context goes away
            Store->release();
            Instance.reset();
        }

        std::uint16_t port() const { return Instance->port(); }
    };

    /**
     * True if exactly `Count` connections are still alive as objects. Each connection holds two tokens of the alive
     * counter (the task of serveConnection and the Connection object), so the counter reads 2 * Count.
     */
    bool aliveConnectionsAre(const Server &Srv, std::size_t Count)
    {
        return Srv.Instance->aliveConnections() == 2 * Count;
    }

    void expectPacket(RawClient &Peer, std::uint8_t First, const Buf &Body, std::chrono::milliseconds Within = 5000ms)
    {
        PacketRead Read = Peer.readPacketWithin(Within);
        ASSERT_TRUE(Read.isPacket()) << (Read.closed() ? "closed" : "silent");
        EXPECT_EQ(Read.First, First);
        EXPECT_EQ(Read.Body, Body);
    }

    /** QoS and packet identifier of a PUBLISH packet (first byte and body). */
    std::pair<std::uint8_t, std::uint16_t> publishQosAndId(const PacketRead &Read)
    {
        EXPECT_EQ(Read.First & 0xF0, 0x30);
        const std::size_t TopicLen = (Read.Body[0] << 8) | Read.Body[1];
        const std::size_t At = 2 + TopicLen;
        return {static_cast<std::uint8_t>((Read.First >> 1) & 3), static_cast<std::uint16_t>((Read.Body[At] << 8) | Read.Body[At + 1])};
    }

    RawClient connectedPeer(Server &Srv, std::string_view ClientId, bool Clean)
    {
        auto [Peer, Present] = RawClient::connectedSession(Srv.port(), ClientId, Clean);
        (void)Present;
        return std::move(Peer);
    }

    TEST(ConnectionStore, ConnackSubackAndUnsubackWaitForTheBarrierAndAcknowledgementsKeepTheirOrder)
    {
        Server Srv;
        RecordingSessionStore &Store = *Srv.Store;

        // CONNACK: the session is stored first
        Store.hold();
        RawClient C = RawClient::open(Srv.port());
        C.send(connectSession("c", false));
        EXPECT_TRUE(C.readPacketWithin(Short).timedOut()) << "no CONNACK before the store";
        ASSERT_TRUE(eventually([&] { return Store.held() == 1; }));
        Store.release();
        expectPacket(C, 0x20, {0, 0});

        // SUBACK
        Store.hold();
        C.send(subscribeQos(1, {{"t", 2}, {"u", 0}}));
        EXPECT_TRUE(C.readPacketWithin(Short).timedOut()) << "no SUBACK before the store";
        EXPECT_EQ(Store.held(), 1u);
        Store.release();
        expectPacket(C, 0x90, {0, 1, 2, 0});

        // UNSUBACK of a stored subscription waits; one for a filter that was never there needs no durability and nothing
        // waits before it, so it leaves at once, even though the store holds
        Store.hold();
        C.send(unsubscribePacket(2, {"u"}));
        EXPECT_TRUE(C.readPacketWithin(Short).timedOut()) << "no UNSUBACK before the store";
        EXPECT_EQ(Store.held(), 1u);
        Store.release();
        expectPacket(C, 0xB0, {0, 2});
        Store.hold();
        C.send(unsubscribePacket(3, {"never"}));
        expectPacket(C, 0xB0, {0, 3});
        EXPECT_EQ(Store.held(), 0u);

        // The client subscribed to "t" itself, so what it publishes is queued in its own durable session. Its
        // acknowledgements wait, and one that needs no durability (PUBCOMP of an unknown id) must not overtake them
        // [MQTT-4.6.0-2..4].
        C.send(publishWithId("t", "a", 1, 1)); // PUBACK 1 waits
        PacketRead First = C.readPacketWithin(Wait);
        ASSERT_TRUE(First.isPacket()) << "the message for the own subscription";
        auto [Qos1, Id1] = publishQosAndId(First);
        EXPECT_EQ(Qos1, 1);
        C.send(ack(0x62, 9)); // PUBREL 9 (unknown): PUBCOMP needs nothing, but waits behind
        C.send(publishWithId("t", "b", 2, 2)); // PUBREC 2 waits
        PacketRead Second = C.readPacketWithin(Wait);
        ASSERT_TRUE(Second.isPacket()) << "the QoS 2 message for the own subscription";
        auto [Qos2, Id2] = publishQosAndId(Second);
        EXPECT_EQ(Qos2, 2);
        C.send(ack(0x50, Id2)); // PUBREC of the client: the PUBREL waits
        C.send(ack(0x62, 2));   // PUBREL 2: PUBCOMP waits
        C.send(ack(0x40, Id1)); // PUBACK of the client: nothing to answer
        EXPECT_TRUE(C.readPacketWithin(Short).timedOut()) << "all five acknowledgements are held";
        ASSERT_TRUE(eventually([&] { return Store.held() == 5; }));
        Store.release();
        expectPacket(C, 0x40, {0, 1});
        expectPacket(C, 0x70, {0, 9});
        expectPacket(C, 0x50, {0, 2});
        expectPacket(C, 0x62, be16(Id2));
        expectPacket(C, 0x70, {0, 2});
        // nothing waits any more: the next acknowledgement is inline again, whatever the store does
        Store.hold();
        C.send(ack(0x62, 10));
        expectPacket(C, 0x70, {0, 10});
        EXPECT_EQ(Store.held(), 0u);
        Store.release();
    }

    BrokerLimits oneAtATime()
    {
        BrokerLimits Limits;
        Limits.ReceiveMaximum = 1;
        return Limits;
    }

    /**
     * Sends 18 acknowledgements that wait for the store (the limit for Receive Maximum 1 is 18), a PING that is still
     * answered, and one more PUBLISH. Returns the publisher and the subscriber that makes the acknowledgements durable (a
     * persistent session subscribed to "t"); the PING behind the 19th PUBLISH is not read yet.
     */
    std::pair<RawClient, RawClient> backedUpPublisher(Server &Srv, std::string_view ClientId, bool Clean)
    {
        RawClient Sleeper = connectedPeer(Srv, "sleeper", false);
        Sleeper.send(subscribeQos(1, {{"t", 1}}));
        expectPacket(Sleeper, 0x90, {0, 1, 1});
        RawClient Publisher = connectedPeer(Srv, ClientId, Clean);
        Srv.Store->hold();
        Buf Bytes;
        for (std::uint16_t Id = 1; Id <= 18; ++Id)
            append(Bytes, publishWithId("t", "x", 1, Id));
        append(Bytes, pingreq());
        Publisher.send(Bytes);
        // 18 held acknowledgements are not more than the limit: the PING is read and answered
        expectPacket(Publisher, 0xD0, {});
        EXPECT_TRUE(eventually([&] { return Srv.Store->held() == 18; }));
        // the 19th is processed (18 is not above the limit) and the one after it waits
        Bytes = publishWithId("t", "x", 1, 19);
        append(Bytes, pingreq());
        Publisher.send(Bytes);
        EXPECT_TRUE(Publisher.readPacketWithin(Short).timedOut()) << "the reader stopped";
        EXPECT_TRUE(eventually([&] { return Srv.Store->held() == 19; }));
        return {std::move(Publisher), std::move(Sleeper)};
    }

    TEST(ConnectionStore, MoreHeldAcknowledgementsThanTheLimitStopTheReaderUntilTheStoreCatchesUp)
    {
        Server Srv(oneAtATime());
        auto [Publisher, Sleeper] = backedUpPublisher(Srv, "pub", true);
        Srv.Store->release();
        // The acknowledgements leave in the order of their packets. The PING behind them is read as soon as the first
        // barrier is through, and its answer is no acknowledgement: it may leave between the PUBACKs (the barriers are
        // completed by another thread while the reader resumes), so only its presence is checked.
        std::uint16_t NextId = 1;
        bool Pong = false;
        while (NextId <= 19 || !Pong)
        {
            PacketRead Read = Publisher.readPacketWithin(Wait);
            ASSERT_TRUE(Read.isPacket());
            if (Read.First == 0xD0)
            {
                EXPECT_FALSE(Pong);
                Pong = true;
            }
            else
            {
                EXPECT_EQ(Read.First, 0x40);
                EXPECT_EQ(Read.Body, (Buf{0, static_cast<std::uint8_t>(NextId)}));
                ++NextId;
            }
        }
        EXPECT_EQ(Srv.Store->held(), 0u);
    }

    TEST(ConnectionStore, AShutdownEndsAConnectionThatWaitsForTheStore)
    {
        Server Srv(oneAtATime());
        auto [Publisher, Sleeper] = backedUpPublisher(Srv, "pub", true);
        Srv.Instance->shutdown();
        // 3.1.1 has no server DISCONNECT: the connection is closed, with the store still holding
        EXPECT_TRUE(Publisher.readPacketWithin(Wait).closed());
        // the store is part of the shutdown: what it still held was completed with `false` (nothing stays parked outside
        // the io_context), nobody released it
        EXPECT_EQ(Srv.Store->held(), 0u);
        EXPECT_EQ(Srv.Store->shutdownCalls(), 1u);
        EXPECT_EQ(Srv.Instance->connectionCount(), 0u);
    }

    TEST(ConnectionStore, ATakeOverEndsAConnectionThatWaitsForTheStore)
    {
        Server Srv(oneAtATime());
        auto [Old, Sleeper] = backedUpPublisher(Srv, "pub", false);
        // the same client identifier connects: its CONNACK waits for the store too
        RawClient New = RawClient::open(Srv.port());
        New.send(connectSession("pub", false));
        EXPECT_TRUE(Old.readPacketWithin(Wait).closed()) << "the old connection ends while it waits";
        EXPECT_TRUE(New.readPacketWithin(Short).timedOut());
        Srv.Store->release();
        expectPacket(New, 0x20, {1, 0});
        EXPECT_EQ(Srv.Instance->clientCount(), 2u) << "pub and sleeper";
    }

    TEST(ConnectionStore, ATakeOverThatArrivesWhileTheFirstConnectWaitsForTheStore)
    {
        Server Srv;
        Srv.Store->hold();
        RawClient First = RawClient::open(Srv.port());
        First.send(connectSession("same", false));
        ASSERT_TRUE(eventually([&] { return Srv.Store->held() == 1; })) << "the first CONNECT waits for its barrier";
        RawClient Second = RawClient::open(Srv.port());
        Second.send(connectSession("same", false));
        // the first connection was attached already, so the second one takes the session over
        EXPECT_TRUE(First.readPacketWithin(Wait).closed()) << "closed without a CONNACK";
        EXPECT_TRUE(Second.readPacketWithin(Short).timedOut()) << "its CONNACK waits for the store";
        // the end of the first connection did not destroy what the second one owns
        EXPECT_EQ(Srv.Instance->clientCount(), 1u);
        Srv.Store->release();
        expectPacket(Second, 0x20, {1, 0}); // the session of the first connection is resumed
        Second.send(subscribeQos(1, {{"t", 1}}));
        expectPacket(Second, 0x90, {0, 1, 1});
        EXPECT_EQ(Srv.Instance->subscriptionCount(), 1u);
        EXPECT_EQ(Srv.Instance->clientCount(), 1u);
    }

    TEST(ConnectionStore, AStoreThatGivesUpRefusesTheConnectInsteadOfContinuing)
    {
        // Rust drops the barrier closure unrun; here the store completes the barrier with `false`
        Server Srv;
        {
            Srv.Store->hold();
            RawClient C = RawClient::open(Srv.port());
            C.send(connectSession("c", false));
            ASSERT_TRUE(eventually([&] { return Srv.Store->held() == 1; }));
            Srv.Store->fail();
            // MQTT 3.1.1: CONNACK 0x03 (server unavailable), then closed
            expectPacket(C, 0x20, {0, 0x03});
            EXPECT_TRUE(C.readPacketWithin(Wait).closed());
        }
        {
            Srv.Store->hold();
            RawClient C = RawClient::open(Srv.port());
            C.send(connect5Session("c5", false, 60));
            ASSERT_TRUE(eventually([&] { return Srv.Store->held() == 1; }));
            Srv.Store->fail();
            // MQTT 5: reason 0x88 and an empty property block
            expectPacket(C, 0x20, {0, 0x88, 0});
            EXPECT_TRUE(C.readPacketWithin(Wait).closed());
        }
        // a barrier that runs lets the CONNECT go on
        RawClient Ok = RawClient::open(Srv.port());
        Ok.send(connectSession("d", false));
        expectPacket(Ok, 0x20, {0, 0});
    }

    TEST(ConnectionStore, AStoreThatGivesUpOnAnAcknowledgementEndsTheConnection)
    {
        // The acknowledgement is lost; a later one must not overtake it (MQTT-4.6.0-2..4), so the connection ends and the
        // client gets the redelivery after it reconnects.
        Server Srv;
        RawClient Sleeper = connectedPeer(Srv, "sleeper", false);
        Sleeper.send(subscribeQos(1, {{"t", 1}}));
        expectPacket(Sleeper, 0x90, {0, 1, 1});
        RawClient Publisher = connectedPeer(Srv, "pub", true);
        Srv.Store->hold();
        Publisher.send(publishWithId("t", "x", 1, 1));
        ASSERT_TRUE(eventually([&] { return Srv.Store->held() == 1; }));
        Srv.Store->fail();
        EXPECT_TRUE(Publisher.readPacketWithin(Wait).closed());
    }

    TEST(ConnectionStore, AStoreThatGivesUpOnAnAcknowledgementOfAnMqtt5ClientEndsItWithAnUnspecifiedError)
    {
        Server Srv;
        RawClient Sleeper = connectedPeer(Srv, "sleeper", false);
        Sleeper.send(subscribeQos(1, {{"t", 1}}));
        expectPacket(Sleeper, 0x90, {0, 1, 1});
        auto [Publisher, Connack] = RawClient::connected5Session(Srv.port(), "pub5", true, 0);
        Srv.Store->hold();
        Publisher.send(publish5WithId("t", "x", 1, 1));
        ASSERT_TRUE(eventually([&] { return Srv.Store->held() == 1; }));
        Srv.Store->fail();
        // not "slow client": DISCONNECT 0x80 (the broker is not shutting down), then closed
        PacketRead Read = Publisher.readPacketWithin(Wait);
        ASSERT_TRUE(Read.isPacket());
        EXPECT_EQ(Read.First, 0xE0);
        ASSERT_FALSE(Read.Body.empty());
        EXPECT_EQ(Read.Body[0], 0x80);
        EXPECT_TRUE(Publisher.readPacketWithin(Wait).closed());
        EXPECT_TRUE(eventually([&] { return aliveConnectionsAre(Srv, 1); })) << "only the sleeper is left";
    }

    // --- a connection that ends while its reader waits (M1) ---

    /** Limits with a small receive buffer (about 67 KB) and a send queue that a 1000 byte message does not fit into. */
    BrokerLimits smallBuffers()
    {
        BrokerLimits Limits;
        Limits.ReceiveMaximum = 1; // at most 18 held acknowledgements, then the reader waits
        Limits.MaxPacketSize = 2048;
        Limits.MaxPendingSendBytes = 512;
        return Limits;
    }

    /**
     * A persistent client "p" that subscribed to "own" (QoS 0), and a persistent "sleeper" that subscribed to "u" (QoS 1,
     * so every acknowledgement of a PUBLISH to "u" waits for the store). With the store held, "p" pipelines so many
     * PUBLISH packets to "u" that the connection waits for acknowledgements and the read pump fills its buffer to the
     * cap and waits for room. Returns "p" and the sleeper.
     */
    std::pair<RawClient, RawClient> publisherWithFullReadBuffer(Server &Srv)
    {
        RawClient Sleeper = connectedPeer(Srv, "sleeper", false);
        Sleeper.send(subscribeQos(1, {{"u", 1}}));
        expectPacket(Sleeper, 0x90, {0, 1, 1});
        RawClient P = connectedPeer(Srv, "p", false);
        P.send(subscribeQos(1, {{"own", 0}}));
        expectPacket(P, 0x90, {0, 1, 0});
        Srv.Store->hold();
        Buf Bytes;
        const std::string Payload(100, 'x');
        for (std::uint16_t Id = 1; Id <= 1000; ++Id)
            append(Bytes, publishWithId("u", Payload, 1, Id));
        P.send(Bytes); // about 110 KB: more than the read buffer takes
        EXPECT_TRUE(eventually([&] { return Srv.Store->held() >= 18; }));
        // give the pump time to fill the buffer and wait for room
        std::this_thread::sleep_for(Short);
        return {std::move(P), std::move(Sleeper)};
    }

    TEST(ConnectionReadPump, ASlowKickWhileTheReaderWaitsForRoomEndsTheConnectionAndTheShutdownDoesNotHang)
    {
        Server Srv(smallBuffers());
        auto [P, Sleeper] = publisherWithFullReadBuffer(Srv);
        EXPECT_TRUE(aliveConnectionsAre(Srv, 2));
        // another client floods the subscription of "p" with messages its queue does not take: QoS 0 overflow, Slow kick
        RawClient Flood = connectedPeer(Srv, "flood", true);
        EXPECT_TRUE(eventually([&] { return aliveConnectionsAre(Srv, 3); }));
        const std::string Big(1000, 'y');
        for (int I = 0; I < 6; ++I)
            Flood.send(publishPacket("own", Big));
        EXPECT_TRUE(eventually([&] { return aliveConnectionsAre(Srv, 2); }))
            << "the connection of p (reader, writer, buffer) must be gone, alive: " << Srv.Instance->aliveConnections();
        EXPECT_TRUE(P.readPacketWithin(Wait).closed());
        const auto Started = std::chrono::steady_clock::now();
        Srv.Instance->shutdown();
        EXPECT_LT(std::chrono::steady_clock::now() - Started, 3s);
        EXPECT_EQ(Srv.Instance->aliveConnections(), 0u);
    }

    TEST(ConnectionReadPump, ATakeOverWhileTheReaderWaitsForRoomEndsTheOldConnectionEvenIfThePeerDoesNotRead)
    {
        Server Srv(smallBuffers());
        auto [P, Sleeper] = publisherWithFullReadBuffer(Srv);
        EXPECT_TRUE(aliveConnectionsAre(Srv, 2));
        // the same client identifier connects; the old peer never reads again
        RawClient New = RawClient::open(Srv.port());
        New.send(connectSession("p", false));
        EXPECT_TRUE(eventually([&] { return aliveConnectionsAre(Srv, 2); }))
            << "old connection of p gone, new one and sleeper alive: " << Srv.Instance->aliveConnections();
        Srv.Store->release();
        expectPacket(New, 0x20, {1, 0});
        New.send({0xE0, 0});
        EXPECT_TRUE(eventually([&] { return aliveConnectionsAre(Srv, 1); }));
        const auto Started = std::chrono::steady_clock::now();
        Srv.Instance->shutdown();
        EXPECT_LT(std::chrono::steady_clock::now() - Started, 3s);
        EXPECT_EQ(Srv.Instance->aliveConnections(), 0u);
    }

    // --- an exception inside the connection (M2) ---

    TEST(ConnectionFault, AnExceptionInTheConnectionStillCleansItUp)
    {
        Server Srv;
        {
            RawClient C = connectedPeer(Srv, "faulty", false);
            EXPECT_EQ(Srv.Instance->connectionCount(), 1u);
            EXPECT_TRUE(aliveConnectionsAre(Srv, 1));
            // the store throws when the acknowledgement of the (durable) SUBSCRIBE asks for a barrier
            Srv.Store->failBarriersWithAnException(true);
            C.send(subscribeQos(1, {{"t", 1}}));
            // the socket is closed, whatever the exception was
            EXPECT_TRUE(C.readPacketWithin(Wait).closed());
            EXPECT_TRUE(eventually([&] { return Srv.Instance->aliveConnections() == 0u; }));
            EXPECT_TRUE(eventually([&] { return Srv.Instance->connectionCount() == 0u; })) << "the permit is released";
        }
        Srv.Store->failBarriersWithAnException(false);
        // the session was detached: it is offline and resumed by the next connection (no take-over needed)
        EXPECT_EQ(Srv.Instance->clientCount(), 1u);
        auto [Again, Present] = RawClient::connectedSession(Srv.port(), "faulty", false);
        EXPECT_TRUE(Present);
        EXPECT_EQ(Srv.Instance->clientCount(), 1u);
        const auto Started = std::chrono::steady_clock::now();
        Srv.Instance->shutdown();
        EXPECT_LT(std::chrono::steady_clock::now() - Started, 3s);
    }
}

namespace DIGITAL_TWIN_SERVER::Testing
{
    TEST(ConnectionLog, NetworkStringsAreQuotedAndEscaped)
    {
        EXPECT_EQ(quotedForLog("plain"), "\"plain\"");
        EXPECT_EQ(quotedForLog("a\nb"), "\"a\\x0ab\"");
        EXPECT_EQ(quotedForLog("q\"b\\"), "\"q\\\"b\\\\\"");
        EXPECT_EQ(quotedForLog(std::string_view("\0\x7f", 2)), "\"\\x00\\x7f\"");
    }
}
