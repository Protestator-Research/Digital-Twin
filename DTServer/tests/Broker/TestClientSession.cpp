// Port of the unit tests of DTServerRust/src/broker/client.rs (26 tests).

#include "Broker/ClientSession.h"

#include <boost/asio/io_context.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "Broker/BrokerTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::Testing;
namespace asio = boost::asio;

namespace
{
    class ClientSessionTest : public ::testing::Test
    {
    protected:
        asio::io_context Context;

        std::shared_ptr<ClientSession> session(SessionLimits Limits = SessionLimits(BrokerLimits{}))
        {
            return std::make_shared<ClientSession>(1, "c", std::nullopt, Limits, nullptr);
        }

        TestConnection attach(ClientSession &S, std::uint64_t ConnId, ProtocolVersion Version, std::uint32_t Expiry,
                              std::uint16_t ReceiveMaximum, std::optional<std::uint32_t> MaxPacketSize = std::nullopt)
        {
            TestConnection Conn = makeConnection(Context.get_executor());
            AttachParams Params;
            Params.ConnId = ConnId;
            Params.Out = Conn.Out;
            Params.Version = Version;
            Params.ExpirySeconds = Expiry;
            Params.ReceiveMaximum = ReceiveMaximum;
            Params.MaximumPacketSize = MaxPacketSize;
            S.attach(Params, SubscriptionStore());
            return Conn;
        }

        /** Attaches a new connection and starts it. */
        TestConnection connect(ClientSession &S, std::uint64_t ConnId, ProtocolVersion Version, std::uint32_t Expiry,
                               std::uint16_t ReceiveMaximum)
        {
            TestConnection Conn = attach(S, ConnId, Version, Expiry, ReceiveMaximum);
            EXPECT_TRUE(S.start(ConnId));
            return Conn;
        }

        std::shared_ptr<ClientSession> storedSession(const std::shared_ptr<RecordingSessionStore> &Store)
        {
            return std::make_shared<ClientSession>(1, "c", std::string("u"), SessionLimits(BrokerLimits{}), Store);
        }
    };

    Op enqueueOp(std::uint64_t Seq, std::uint16_t PacketId, QoS Qos, std::string_view Topic)
    {
        StoredEntry Entry;
        Entry.Seq = Seq;
        Entry.PacketId = PacketId;
        Entry.EntryQos = Qos;
        Entry.PubrecReceived = false;
        Entry.EntryOrigin = Origin::Client;
        Entry.Topic = makeTopic(Topic);
        Entry.Payload = Bytes(std::string_view("x"));
        Entry.ReceivedAtMs = 7;
        return Enqueue{1, Entry};
    }

    std::vector<std::uint16_t> idsOf(const ClientSession &S)
    {
        std::vector<std::uint16_t> Ids;
        for (const EntryInfo &E : S.entries())
            Ids.push_back(E.PacketId);
        return Ids;
    }
}

TEST_F(ClientSessionTest, AtMostReceiveMaximumMessagesAreInFlightAndTheRestWaitsInOrder)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 0, 2);
    for (int I = 0; I < 5; ++I)
        S->deliver(message("t" + std::to_string(I), "x"), Q1);
    EXPECT_EQ(C.drain(), (std::vector<Sent>{sentPublish("t0", Q1, 1, false), sentPublish("t1", Q1, 2, false)}));
    EXPECT_EQ(S->inFlight(), 2u);
    EXPECT_EQ(S->queueLen(), 5u);
    // an acknowledgement opens the window by one, the next message in order goes out
    S->onPuback(1, 1);
    EXPECT_EQ(C.drain(), (std::vector<Sent>{sentPublish("t2", Q1, 3, false)}));
    // an unknown id, and an id that is not in flight yet, change nothing
    S->onPuback(1, 99);
    S->onPuback(1, 5);
    EXPECT_TRUE(C.drain().empty());
    S->onPuback(1, 2);
    S->onPuback(1, 3);
    EXPECT_EQ(C.drain(), (std::vector<Sent>{sentPublish("t3", Q1, 4, false), sentPublish("t4", Q1, 5, false)}));
    EXPECT_EQ(S->inFlight(), 2u);
}

TEST_F(ClientSessionTest, PacketIdsAreUniqueNeverZeroAndReusedAfterTheWrap)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 0, 10);
    for (int I = 0; I < 3; ++I)
        S->deliver(message("t" + std::to_string(I), ""), Q1);
    EXPECT_EQ(idsOf(*S), (std::vector<std::uint16_t>{1, 2, 3}));
    S->onPuback(1, 2);
    // ids go on counting up, the freed id 2 is not handed out again right away
    S->deliver(message("t3", ""), Q1);
    EXPECT_EQ(S->entries().back().PacketId, 4);
    C.drain();
    // one at a time through the whole id space: never 0, wraps to 1, skips ids still in use
    for (std::uint16_t Id : std::initializer_list<std::uint16_t>{1, 3, 4})
        S->onPuback(1, Id);
    S->deliver(message("keep", ""), Q1); // stays unacknowledged
    const std::uint16_t Keep = S->entries()[0].PacketId;
    std::uint16_t Last = Keep;
    for (int I = 0; I < 70'000; ++I)
    {
        S->deliver(message("t", ""), Q1);
        const std::uint16_t Id = S->entries().back().PacketId;
        ASSERT_NE(Id, 0);
        ASSERT_NE(Id, Keep);
        Last = Id;
        S->onPuback(1, Id);
    }
    EXPECT_NE(Last, 0);
    EXPECT_EQ(S->queueLen(), 1u);
}

TEST_F(ClientSessionTest, PacketIdsWrapPast65535WithoutCollidingWithIdsStillInFlight)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 0, 65535);
    // 50 messages stay unacknowledged for two full rounds through the identifier space, spread over it; all the
    // others are acknowledged at once
    std::set<std::uint16_t> Held;
    int Wraps = 0;
    std::uint16_t Previous = 0;
    for (std::uint32_t N = 1; N <= 140'000; ++N)
    {
        S->deliver(message("t", ""), Q1);
        const std::uint16_t Id = S->entries().back().PacketId;
        ASSERT_NE(Id, 0) << "delivery " << N;
        ASSERT_FALSE(Held.contains(Id)) << "delivery " << N << " got id " << Id << ", which is still in flight";
        if (Id < Previous)
            ++Wraps;
        Previous = Id;
        if (N <= 65'535 && N % 1'300 == 0)
            Held.insert(Id);
        else
            S->onPuback(1, Id);
        if (N % 10'000 == 0)
            C.drain();
    }
    EXPECT_EQ(Wraps, 2) << "the counter wrapped twice";
    EXPECT_EQ(Held.size(), 50u);
    EXPECT_EQ(S->queueLen(), 50u);
    std::set<std::uint16_t> Unique;
    for (std::uint16_t Id : idsOf(*S))
        Unique.insert(Id);
    EXPECT_EQ(Unique.size(), 50u) << "no identifier is used twice";
}

TEST_F(ClientSessionTest, UnacknowledgedMessagesAreSentAgainWithDupAfterAReconnect)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 60, 2);
    for (int I = 0; I < 3; ++I)
        S->deliver(message("t" + std::to_string(I), "x"), Q1);
    C.drain(); // t0 and t1 sent
    S->onPuback(1, 1);
    C.drain(); // t2 sent
    EXPECT_EQ(S->detach(1, 1000), Detached::Kept);
    EXPECT_EQ(S->entries(), (std::vector<EntryInfo>{{2, EntryState::Queued, true}, {3, EntryState::Queued, true}}));
    S->deliver(message("t3", "x"), Q1);
    auto C2 = connect(*S, 2, V311, 60, 2);
    // the two that were sent before come first with DUP, the new one waits for window space
    EXPECT_EQ(C2.drain(), (std::vector<Sent>{sentPublish("t1", Q1, 2, true), sentPublish("t2", Q1, 3, true)}));
    S->onPuback(2, 2);
    EXPECT_EQ(C2.drain(), (std::vector<Sent>{sentPublish("t3", Q1, 4, false)}));
}

TEST_F(ClientSessionTest, Qos2GoesThroughPublishPubrecPubrelPubcomp)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 0, 10);
    S->deliver(message("t", "x"), Q2);
    EXPECT_EQ(C.drain(), (std::vector<Sent>{sentPublish("t", Q2, 1, false)}));
    EXPECT_EQ(S->onPubrec(1, 1, 0), PubrecAction::release(0, false));
    EXPECT_EQ(S->entries(), (std::vector<EntryInfo>{{1, EntryState::PubrecReceived, false}}));
    // still in flight until PUBCOMP, and a PUBACK does not finish a QoS 2 message
    S->onPuback(1, 1);
    EXPECT_EQ(S->inFlight(), 1u);
    // a repeated PUBREC asks for the PUBREL again
    EXPECT_EQ(S->onPubrec(1, 1, 0), PubrecAction::release(0, false));
    S->onPubcomp(1, 1);
    EXPECT_EQ(S->queueLen(), 0u);
    EXPECT_EQ(S->inFlight(), 0u);
    EXPECT_EQ(S->queuedBytes(), 0u);
}

TEST_F(ClientSessionTest, PubrecForAnUnknownIdIsAnsweredWithPubrelAndMqtt5SaysNotFound)
{
    for (const auto &[Version, Reason] : {std::pair{V311, std::uint8_t{0}}, std::pair{V5, std::uint8_t{0x92}}})
    {
        auto S = session();
        auto C = connect(*S, 1, Version, 0, 10);
        EXPECT_EQ(S->onPubrec(1, 42, 0), PubrecAction::release(Reason, false));
        // unknown PUBCOMP and PUBACK are ignored
        S->onPubcomp(1, 42);
        S->onPuback(1, 42);
    }
}

TEST_F(ClientSessionTest, Mqtt5PubrecWithAnErrorEndsTheFlow)
{
    auto S = session();
    auto C = connect(*S, 1, V5, 0, 1);
    S->deliver(message("a", "x"), Q2);
    S->deliver(message("b", "x"), Q1);
    EXPECT_EQ(C.drain().size(), 1u);
    EXPECT_EQ(S->onPubrec(1, 1, 0x80), PubrecAction::done());
    // the entry is gone without a PUBREL, the window is free for the next message
    EXPECT_EQ(C.drain(), (std::vector<Sent>{sentPublish("b", Q1, 2, false)}));
    EXPECT_EQ(S->queueLen(), 1u);
}

TEST_F(ClientSessionTest, ReconnectSendsPubrelFirstThenTheUnacknowledgedPublishes)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 60, 10);
    S->deliver(message("a", "x"), Q2); // id 1: PUBREC received
    S->deliver(message("b", "x"), Q1); // id 2: unacknowledged
    S->deliver(message("c", "x"), Q2); // id 3: unacknowledged
    C.drain();
    S->onPubrec(1, 1, 0);
    S->detach(1, 5);
    S->deliver(message("d", "x"), Q1); // id 4, queued while offline
    auto C2 = connect(*S, 2, V311, 60, 10);
    EXPECT_EQ(C2.drain(), (std::vector<Sent>{sentRaw({0x62, 2, 0, 1}), sentPublish("b", Q1, 2, true),
                                             sentPublish("c", Q2, 3, true), sentPublish("d", Q1, 4, false)}));
    S->onPubcomp(2, 1);
    EXPECT_EQ(S->queueLen(), 3u);
}

TEST_F(ClientSessionTest, APubrecReceivedEntryCountsAsInFlightAfterAReconnect)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 60, 1);
    S->deliver(message("a", "x"), Q2);
    S->deliver(message("b", "x"), Q1);
    S->onPubrec(1, 1, 0);
    C.drain();
    S->detach(1, 5);
    auto C2 = connect(*S, 2, V311, 60, 1);
    // window 1: only the PUBREL, "b" waits for the PUBCOMP
    EXPECT_EQ(C2.drain(), (std::vector<Sent>{sentRaw({0x62, 2, 0, 1})}));
    S->onPubcomp(2, 1);
    // "b" was never sent before, so it is no repetition
    EXPECT_EQ(C2.drain(), (std::vector<Sent>{sentPublish("b", Q1, 2, false)}));
}

TEST_F(ClientSessionTest, NothingIsDeliveredBeforeStartAndQos0IsNotKeptOffline)
{
    auto S = session();
    auto C = attach(*S, 1, V311, 60, 10);
    S->deliver(message("q0", "x"), Q0);
    S->deliver(message("q1", "x"), Q1);
    EXPECT_TRUE(C.drain().empty());
    EXPECT_TRUE(S->start(1));
    // the QoS 0 message was dropped, the QoS 1 message was waiting
    EXPECT_EQ(C.drain(), (std::vector<Sent>{sentPublish("q1", Q1, 1, false)}));
    S->deliver(message("q0", "x"), Q0);
    EXPECT_EQ(C.drain(), (std::vector<Sent>{sentQos0("q0")}));
    S->detach(1, 5);
    S->deliver(message("q0", "x"), Q0);
    EXPECT_EQ(S->queueLen(), 1u);
}

TEST_F(ClientSessionTest, InboundQos2IsDeliveredOnceUntilThePubrel)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 0, 10);
    // the identifier is remembered by the check itself, before the message is dispatched
    EXPECT_EQ(S->inboundBegin(1, 7, std::nullopt), Inbound::New);
    EXPECT_EQ(S->inboundIds(), (std::vector<std::uint16_t>{7}));
    EXPECT_EQ(S->inboundBegin(1, 7, std::nullopt), Inbound::Duplicate);
    EXPECT_FALSE(S->inboundPersist(7)); // no store, so no op
    EXPECT_EQ(S->inboundRelease(1, 7), (InboundRelease{true, false}));
    EXPECT_EQ(S->inboundBegin(1, 7, std::nullopt), Inbound::New);
    // PUBREL of an unknown id
    EXPECT_EQ(S->inboundRelease(1, 8), (InboundRelease{false, false}));
    // another connection owns the session: the old one is ignored
    EXPECT_EQ(S->inboundBegin(9, 8, std::nullopt), Inbound::Stale);
    EXPECT_EQ(S->inboundIds(), (std::vector<std::uint16_t>{7}));
}

TEST_F(ClientSessionTest, ARepeatAfterATakeOverDuringTheDispatchIsADuplicate)
{
    auto S = session();
    auto Old = connect(*S, 1, V311, 60, 10);
    EXPECT_EQ(S->inboundBegin(1, 7, std::nullopt), Inbound::New);
    // take-over between the check and the end of the dispatch; the client repeats the PUBLISH
    auto New = connect(*S, 2, V311, 60, 10);
    EXPECT_EQ(S->inboundBegin(2, 7, std::nullopt), Inbound::Duplicate);
}

TEST_F(ClientSessionTest, InboundQos2LimitCountsWaitingIdentifiers)
{
    auto S = session();
    auto C = connect(*S, 1, V5, 0, 10);
    for (std::uint16_t Id = 1; Id <= 2; ++Id)
        EXPECT_EQ(S->inboundBegin(1, Id, 2), Inbound::New);
    EXPECT_EQ(S->inboundBegin(1, 3, 2), Inbound::Exceeded);
    EXPECT_EQ(S->inboundIds(), (std::vector<std::uint16_t>{1, 2})) << "a refused id leaves no state";
    // a repeated id is no new one
    EXPECT_EQ(S->inboundBegin(1, 2, 2), Inbound::Duplicate);
    S->inboundRelease(1, 1);
    EXPECT_EQ(S->inboundBegin(1, 3, 2), Inbound::New);
}

TEST_F(ClientSessionTest, InboundIdsSurviveTheConnection)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 60, 10);
    S->inboundBegin(1, 5, std::nullopt);
    S->detach(1, 1);
    auto C2 = connect(*S, 2, V311, 60, 10);
    EXPECT_EQ(S->inboundBegin(2, 5, std::nullopt), Inbound::Duplicate);
}

TEST_F(ClientSessionTest, AFullQueueDropsAndCountsWithoutKickingTheClient)
{
    BrokerLimits L;
    L.MaxPendingSendBytes = 10;
    L.MaxConsecutiveSendOverflows = 3;
    auto S = session(SessionLimits(L));
    auto C = connect(*S, 1, V311, 0, 1);
    S->deliver(message("t", "12345678"), Q1); // 9 bytes
    for (int I = 0; I < 10; ++I)
        S->deliver(message("t", "12345678"), Q1); // would be 18: dropped
    // a full queue says nothing about the socket
    EXPECT_FALSE(C.Out->kicked().has_value());
    EXPECT_EQ(S->queueLen(), 1u);
    EXPECT_EQ(S->queuedBytes(), 9u);
    EXPECT_EQ(C.drain().size(), 1u);
    EXPECT_EQ(S->dropped(), 10u);
    // and the session works on
    S->onPuback(1, 1);
    S->deliver(message("t", "1"), Q1);
    EXPECT_EQ(C.drain().size(), 1u);
}

TEST_F(ClientSessionTest, CountLimitAppliesOnlineAndOfflineAndDropsAreCounted)
{
    BrokerLimits L;
    L.MaxQueuedMessages = 2;
    auto S = session(SessionLimits(L));
    auto C = connect(*S, 1, V311, 60, 10);
    for (int I = 0; I < 3; ++I)
        S->deliver(message("t", "x"), Q1);
    EXPECT_EQ(S->queueLen(), 2u);
    EXPECT_EQ(S->dropped(), 1u);
    EXPECT_TRUE(S->dropWarned()) << "the first drop warns";
    S->deliver(message("t", "x"), Q1);
    EXPECT_EQ(S->dropped(), 2u) << "every drop is counted, the warning is once per episode";
    EXPECT_FALSE(C.Out->kicked().has_value());
    S->detach(1, 1);
    for (int I = 0; I < 4; ++I)
        S->deliver(message("t", "x"), Q2);
    EXPECT_EQ(S->queueLen(), 2u);
    EXPECT_EQ(S->dropped(), 6u);
    // freeing an entry makes room
    auto C2 = connect(*S, 2, V311, 60, 10);
    S->onPuback(2, 1);
    EXPECT_FALSE(S->deliver(message("t", "x"), Q1));
    EXPECT_EQ(S->queueLen(), 2u);
    EXPECT_EQ(S->dropped(), 6u);
    EXPECT_FALSE(S->dropWarned()) << "a message fit again: the episode is over";
}

TEST_F(ClientSessionTest, TheQueueNeverExceedsTheIdentifierSpace)
{
    BrokerLimits L;
    L.MaxQueuedMessages = 1'000'000;
    EXPECT_EQ(SessionLimits(L).MaxQueued, 65'535u);
}

TEST_F(ClientSessionTest, MessagesLargerThanTheClientAcceptsAreNotSent)
{
    auto S = session();
    // 3.1.1 has no limit; MQTT 5 client with maximum packet size 20
    auto C = connect(*S, 1, V311, 60, 10);
    S->deliver(messageOfSize("t", 100), Q1);
    EXPECT_EQ(C.drain().size(), 1u);
    S->detach(1, 1);
    auto C2 = attach(*S, 2, V5, 60, 10, 20);
    S->start(2);
    // the entry waiting from before is dropped for this client, a small one passes
    EXPECT_TRUE(C2.drain().empty());
    EXPECT_EQ(S->queueLen(), 0u);
    S->deliver(messageOfSize("t", 100), Q1);
    S->deliver(message("t", "ok"), Q1);
    EXPECT_EQ(C2.drain(), (std::vector<Sent>{sentPublish("t", Q1, 2, false)}));
    EXPECT_EQ(S->queueLen(), 1u);
}

TEST_F(ClientSessionTest, AClosedSessionAcceptsNothing)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 60, 10);
    S->deliver(message("t", "x"), Q1);
    C.drain();
    S->destroy();
    EXPECT_TRUE(S->isClosed());
    // the connection is told that the session is gone
    EXPECT_EQ(C.Out->kicked(), KickReason::TakenOver);
    EXPECT_EQ(S->queueLen(), 0u);
    const std::uint64_t Dropped = S->dropped();
    const std::size_t InFlight = S->inFlight();
    S->deliver(message("t", "x"), Q1);
    S->deliver(message("t", "x"), Q0);
    // nothing was queued, counted as dropped or sent
    EXPECT_EQ(S->queueLen(), 0u);
    EXPECT_EQ(S->dropped(), Dropped);
    EXPECT_EQ(S->inFlight(), InFlight);
    EXPECT_TRUE(C.drain().empty());
    EXPECT_EQ(S->inboundBegin(1, 1, std::nullopt), Inbound::Stale);
    EXPECT_FALSE(S->start(1));
    EXPECT_EQ(S->detach(1, 5), Detached::Stale);
    EXPECT_FALSE(S->isPersistent());
}

TEST_F(ClientSessionTest, ASecondConnectionTakesTheSessionOver)
{
    auto S = session();
    auto Old = connect(*S, 1, V311, 60, 10);
    S->deliver(message("t", "x"), Q1);
    Old.drain();
    auto New = connect(*S, 2, V311, 60, 10);
    EXPECT_EQ(Old.Out->kicked(), KickReason::TakenOver);
    // what the old connection had in flight goes to the new one, with DUP
    EXPECT_EQ(New.drain(), (std::vector<Sent>{sentPublish("t", Q1, 1, true)}));
    // the old connection can neither acknowledge nor detach
    S->onPuback(1, 1);
    EXPECT_EQ(S->queueLen(), 1u);
    EXPECT_EQ(S->detach(1, 9), Detached::Stale);
    EXPECT_FALSE(New.Out->kicked().has_value());
    S->onPuback(2, 1);
    EXPECT_EQ(S->queueLen(), 0u);
}

TEST_F(ClientSessionTest, ExpiryZeroDestroysTheSessionAtDetachAndOtherwiseItExpiresOffline)
{
    auto S = session();
    auto C = connect(*S, 1, V311, 0, 10);
    EXPECT_EQ(S->detach(1, 5), Detached::Destroyed);
    EXPECT_TRUE(S->isClosed());

    S = session();
    auto C2 = connect(*S, 1, V311, 10, 10);
    EXPECT_FALSE(S->isExpired(std::numeric_limits<std::int64_t>::max())) << "connected sessions do not expire";
    EXPECT_EQ(S->detach(1, 1'000), Detached::Kept);
    EXPECT_FALSE(S->isExpired(10'999));
    EXPECT_TRUE(S->isExpired(11'000));
}

TEST_F(ClientSessionTest, DisconnectExpiryIsCappedAndRaisingZeroIsRefused)
{
    auto S = session();
    auto C = connect(*S, 1, V5, 60, 10);
    EXPECT_TRUE(S->applyDisconnectExpiry(1, 5'000, 1'000));
    EXPECT_EQ(S->expirySeconds(), 1'000u);
    EXPECT_TRUE(S->applyDisconnectExpiry(1, 7, 1'000));
    EXPECT_EQ(S->expirySeconds(), 7u);
    // a stale connection does not change it
    S->applyDisconnectExpiry(2, 1, 1'000);
    EXPECT_EQ(S->expirySeconds(), 7u);
    EXPECT_TRUE(S->applyDisconnectExpiry(1, 0, 1'000));
    EXPECT_EQ(S->detach(1, 1), Detached::Destroyed);

    // protocol error: the caller disconnects with 0x82, the session ends with the connection
    S = session();
    auto C2 = connect(*S, 1, V5, 0, 10);
    EXPECT_FALSE(S->applyDisconnectExpiry(1, 100, 1'000));
    EXPECT_EQ(S->expirySeconds(), 0u);
    EXPECT_EQ(S->detach(1, 1), Detached::Destroyed);
}

// --- ops for the durable copy ---

TEST_F(ClientSessionTest, ADurableSessionMirrorsItsStateChangesInOrder)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    auto S = storedSession(Store);
    auto Conn = makeConnection(Context.get_executor());
    AttachParams Params;
    Params.ConnId = 1;
    Params.Out = Conn.Out;
    Params.Version = V311;
    Params.ExpirySeconds = 60;
    Params.ReceiveMaximum = 10;
    EXPECT_TRUE(S->attach(Params, SubscriptionStore()));
    EXPECT_TRUE(S->start(1));
    auto Ops = Store->takeOps();
    ASSERT_EQ(Ops.size(), 1u);
    const auto *Put = std::get_if<PutSession>(&Ops[0]);
    ASSERT_NE(Put, nullptr);
    EXPECT_EQ(Put->Snapshot.Id, 1u);
    EXPECT_EQ(Put->Snapshot.ClientId, "c");
    EXPECT_EQ(Put->Snapshot.Username, std::optional<std::string>("u"));
    EXPECT_EQ(Put->Snapshot.ExpirySeconds, 60u);
    EXPECT_EQ(Put->Snapshot.DisconnectedAtMs, std::nullopt);

    EXPECT_TRUE(S->deliver(message("a", "x"), Q1));
    EXPECT_TRUE(S->deliver(message("b", "x"), Q2));
    S->onPubrec(1, 2, 0);
    S->onPuback(1, 1);
    EXPECT_EQ(S->inboundBegin(1, 9, std::nullopt), Inbound::New);
    EXPECT_TRUE(S->inboundPersist(9));
    EXPECT_EQ(S->inboundRelease(1, 9), (InboundRelease{true, true}));
    S->onPubcomp(1, 2);
    EXPECT_EQ(Store->takeOps(), (std::vector<Op>{enqueueOp(1, 1, Q1, "a"), enqueueOp(2, 2, Q2, "b"), OutboundPubrec{1, 2},
                                                 DeleteOutbound{1, 1}, AddInbound{1, 9}, RemoveInbound{1, 9},
                                                 DeleteOutbound{1, 2}}));

    S->detach(1, 5'000);
    S->deliver(message("c", "x"), Q1);
    EXPECT_EQ(Store->takeOps(), (std::vector<Op>{UpdateSession{1, 60, 5'000}, enqueueOp(3, 3, Q1, "c")}));

    // reconnecting a stored session only updates it, and the snapshot of a put holds the queue
    auto C2 = connect(*S, 2, V311, 120, 10);
    EXPECT_EQ(Store->takeOps(), (std::vector<Op>{UpdateSession{1, 120, std::nullopt}}));
    S->destroy();
    EXPECT_EQ(Store->takeOps(), (std::vector<Op>{DeleteSession{1}}));
    // a closed session submits nothing any more
    S->deliver(message("d", "x"), Q1);
    EXPECT_TRUE(Store->takeOps().empty());
}

TEST_F(ClientSessionTest, ASessionThatEndsWithItsConnectionNeverTouchesTheStore)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    auto S = storedSession(Store);
    auto C = connect(*S, 1, V311, 0, 10);
    EXPECT_FALSE(S->deliver(message("a", "x"), Q1));
    S->onPuback(1, 1);
    S->inboundBegin(1, 3, std::nullopt);
    EXPECT_FALSE(S->inboundPersist(3));
    S->inboundRelease(1, 3);
    EXPECT_FALSE(S->persistOp(RemoveSubscription{1, "f"}));
    S->detach(1, 5);
    EXPECT_TRUE(Store->ops().empty());
}

TEST_F(ClientSessionTest, ALiveSessionThatBecomesDurableIsPutWithItsStateAndOneThatStopsIsDeleted)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    auto S = storedSession(Store);
    auto C = connect(*S, 1, V311, 0, 10);
    S->deliver(message("a", "x"), Q1);
    S->inboundBegin(1, 4, std::nullopt);
    EXPECT_TRUE(Store->ops().empty());
    SubscriptionStore Subs;
    Subs.addSubscription(1, "f/#", 10, Q2, true);
    // takeover by a connection with expiry
    auto C2 = makeConnection(Context.get_executor());
    AttachParams Params;
    Params.ConnId = 2;
    Params.Out = C2.Out;
    Params.Version = V311;
    Params.ExpirySeconds = 30;
    Params.ReceiveMaximum = 10;
    EXPECT_TRUE(S->attach(Params, Subs));
    auto Ops = Store->takeOps();
    ASSERT_EQ(Ops.size(), 1u);
    const auto *Put = std::get_if<PutSession>(&Ops[0]);
    ASSERT_NE(Put, nullptr);
    EXPECT_EQ(Put->Snapshot.Subscriptions, (std::vector<StoredSubscription>{{"f/#", Q2, true}}));
    ASSERT_EQ(Put->Snapshot.Outbound.size(), 1u);
    EXPECT_EQ(*Put->Snapshot.Outbound[0].Topic, "a");
    EXPECT_EQ(Put->Snapshot.InboundQos2, (std::vector<std::uint16_t>{4}));
    // and back to expiry 0: the stored copy goes away
    auto C3 = makeConnection(Context.get_executor());
    Params.ConnId = 3;
    Params.Out = C3.Out;
    Params.ExpirySeconds = 0;
    EXPECT_TRUE(S->attach(Params, Subs));
    EXPECT_EQ(Store->takeOps(), (std::vector<Op>{DeleteSession{1}}));
    EXPECT_TRUE(S->start(3));
    S->deliver(message("b", "x"), Q1);
    EXPECT_TRUE(Store->takeOps().empty());
}

TEST_F(ClientSessionTest, RestoredSessionsAreOfflineAndResendEverythingWithDup)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    const auto Stored = [](std::uint64_t Seq, std::uint16_t Id, QoS Qos, bool Pubrec) {
        StoredEntry Entry;
        Entry.Seq = Seq;
        Entry.PacketId = Id;
        Entry.EntryQos = Qos;
        Entry.PubrecReceived = Pubrec;
        Entry.EntryOrigin = Origin::Server;
        Entry.Topic = makeTopic("t");
        Entry.Payload = Bytes(std::string_view("xy"));
        Entry.ReceivedAtMs = 3;
        return Entry;
    };
    SessionSnapshot Snapshot;
    Snapshot.Id = 5;
    Snapshot.ClientId = "c";
    Snapshot.Version = V311;
    Snapshot.ExpirySeconds = 100;
    Snapshot.Outbound = {Stored(8, 2, Q2, true), Stored(4, 1, Q1, false), Stored(9, 3, Q1, true)};
    Snapshot.InboundQos2 = {11};
    auto S = ClientSession::restore(Snapshot, SessionLimits(BrokerLimits{}), Store, 50'000);
    // no disconnect time was stored: the expiry runs from the restore
    EXPECT_FALSE(S->isExpired(50'000 + 99'999));
    EXPECT_TRUE(S->isExpired(50'000 + 100'000));
    // a PUBREC flag on a QoS 1 entry is meaningless and ignored
    EXPECT_EQ(S->entries(), (std::vector<EntryInfo>{{1, EntryState::Queued, true},
                                                    {2, EntryState::PubrecReceived, true},
                                                    {3, EntryState::Queued, true}}));
    EXPECT_EQ(S->inboundIds(), (std::vector<std::uint16_t>{11}));
    auto C = connect(*S, 1, V311, 100, 10);
    EXPECT_EQ(C.drain(),
              (std::vector<Sent>{sentRaw({0x62, 2, 0, 2}), sentPublish("t", Q1, 1, true), sentPublish("t", Q1, 3, true)}));
    // loaded sessions are in the store already: an update, not a put
    auto Ops = Store->takeOps();
    ASSERT_EQ(Ops.size(), 1u);
    EXPECT_TRUE(std::holds_alternative<UpdateSession>(Ops[0]));
    // new messages continue behind the loaded ones
    S->deliver(message("n", "x"), Q1);
    EXPECT_EQ(S->entries().back().PacketId, 4);
    Ops = Store->takeOps();
    ASSERT_EQ(Ops.size(), 1u);
    const auto *Enq = std::get_if<Enqueue>(&Ops[0]);
    ASSERT_NE(Enq, nullptr);
    EXPECT_EQ(Enq->Entry.Seq, 10u);
}
