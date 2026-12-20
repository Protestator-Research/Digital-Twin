// Port of the unit tests of DTServerRust/src/broker/core.rs (18 tests), plus tests of the C++ specific parts
// (sweeper timer, subscribe/unsubscribe handling, receive maximum clamp, shutdown).
// Differences to Rust: the tests that slept for 1.1 s use an injected clock (BrokerCoreOptions::Clock); hub publishes are
// posted to the io_context, so the tests drive it with runReady().

#include "Broker/BrokerCore.h"

#include <boost/asio/io_context.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "Broker/BrokerTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::Testing;
namespace asio = boost::asio;

namespace
{
    constexpr std::int64_t Start = 1'000'000'000;

    class BrokerCoreTest : public ::testing::Test
    {
    protected:
        asio::io_context Context;
        /** The clock of the cores of this test. */
        std::int64_t Now = Start;

        BrokerCoreOptions options(const std::function<void(BrokerLimits &)> &Change = {})
        {
            BrokerCoreOptions Options;
            if (Change)
                Change(Options.Limits);
            Options.Protocol = ProtocolMode::Both;
            Options.Clock = [this] { return Now; };
            return Options;
        }

        std::shared_ptr<BrokerCore> core(const std::function<void(BrokerLimits &)> &Change = {})
        {
            return BrokerCore::create(Context.get_executor(), options(Change));
        }

        std::shared_ptr<BrokerCore> coreWith(BrokerCoreOptions Options)
        {
            return BrokerCore::create(Context.get_executor(), std::move(Options));
        }

        void runReady()
        {
            Context.restart();
            Context.poll();
        }

        struct Conn
        {
            TestConnection Test;
            std::uint64_t ConnId = 0;
            std::shared_ptr<ClientSession> Session;
            bool Present = false;
            std::optional<AttachError> Error;

            bool ok() const { return !Error.has_value(); }
            std::shared_ptr<SessionOut> &out() { return Test.Out; }
        };

        AttachRequest request(BrokerCore &Core, std::string_view ClientId, bool Clean, std::uint32_t Expiry,
                              const std::shared_ptr<SessionOut> &Out)
        {
            AttachRequest Request;
            Request.ClientId = ClientId;
            Request.Clean = Clean;
            Request.Version = V311;
            Request.ExpirySeconds = Expiry;
            Request.ReceiveMaximum = 100;
            Request.ConnId = Core.nextConnId();
            Request.Out = Out;
            return Request;
        }

        /** Attaches and starts a connection; Error is set if the attach was refused. */
        Conn connect(BrokerCore &Core, std::string_view ClientId, bool Clean, std::uint32_t Expiry)
        {
            Conn C;
            C.Test = makeConnection(Context.get_executor());
            AttachRequest Request = request(Core, ClientId, Clean, Expiry, C.Test.Out);
            C.ConnId = Request.ConnId;
            AttachResult Result = Core.attach(std::move(Request));
            if (!Result.ok())
            {
                C.Error = Result.Error;
                return C;
            }
            EXPECT_TRUE(Result.Value->Session->start(C.ConnId));
            C.Session = Result.Value->Session;
            C.Present = Result.Value->SessionPresent;
            return C;
        }

        static void subscribe(BrokerCore &Core, const Conn &C, std::string_view Filter, QoS Qos)
        {
            Core.subscriptions().addSubscription(C.Session->Id, Filter, 100, Qos, false);
        }

        /** (qos bits, packet id) of every PUBLISH waiting for the connection; QoS 0 shows as (0, 0). */
        static std::vector<std::pair<int, int>> publishes(Conn &C)
        {
            std::vector<std::pair<int, int>> Result;
            for (Outgoing &Item : C.Test.Sink->take())
            {
                if (const auto *Q = std::get_if<OutPublishQos>(&Item))
                    Result.emplace_back(qosBits(Q->Qos), Q->PacketId);
                else if (std::holds_alternative<OutPublishQos0>(Item))
                    Result.emplace_back(0, 0);
            }
            return Result;
        }
    };

    using Pairs = std::vector<std::pair<int, int>>;
}

TEST_F(BrokerCoreTest, DeliveryUsesTheLowerOfMessageAndSubscriptionQos)
{
    auto Core = core();
    auto C = connect(*Core, "c", true, 0);
    subscribe(*Core, C, "t", Q1);
    for (QoS Qos : {Q0, Q1, Q2})
        Core->dispatch(message("t", "x"), std::nullopt, Qos);
    EXPECT_EQ(publishes(C), (Pairs{{0, 0}, {1, 1}, {1, 2}}));
}

TEST_F(BrokerCoreTest, SeveralMatchingFiltersGiveOneDeliveryWithTheHighestGrantedQos)
{
    auto Core = core();
    auto C = connect(*Core, "c", true, 0);
    subscribe(*Core, C, "a/b", Q0);
    subscribe(*Core, C, "a/+", Q2);
    subscribe(*Core, C, "#", Q1);
    Core->dispatch(message("a/b", "x"), std::nullopt, Q2);
    EXPECT_EQ(publishes(C), (Pairs{{2, 1}}));
}

TEST_F(BrokerCoreTest, ACleanStartDestroysTheOldSessionAndAResumeKeepsIt)
{
    auto Core = core();
    auto A = connect(*Core, "c", false, 60);
    ASSERT_TRUE(A.ok());
    EXPECT_FALSE(A.Present);
    subscribe(*Core, A, "t", Q1);
    Core->detach(A.Session, A.ConnId); // the session stays in the registry
    // resume: same session, subscription still there
    auto B = connect(*Core, "c", false, 60);
    ASSERT_TRUE(B.ok());
    EXPECT_TRUE(B.Present);
    EXPECT_EQ(B.Session->Id, A.Session->Id);
    Core->dispatch(message("t", "x"), std::nullopt, Q1);
    EXPECT_EQ(publishes(B), (Pairs{{1, 1}}));
    // clean start: new session, no subscriptions, the old connection is told
    auto C = connect(*Core, "c", true, 60);
    ASSERT_TRUE(C.ok());
    EXPECT_FALSE(C.Present);
    EXPECT_NE(C.Session->Id, A.Session->Id);
    EXPECT_EQ(B.out()->kicked(), KickReason::TakenOver);
    EXPECT_TRUE(A.Session->isClosed());
    EXPECT_EQ(Core->subscriptionCount(), 0u);
    EXPECT_EQ(Core->clientCount(), 1u);
}

TEST_F(BrokerCoreTest, ASecondConnectionTakesTheSessionOverAndTheOldDetachIsHarmless)
{
    auto Core = core();
    auto Old = connect(*Core, "c", false, 60);
    subscribe(*Core, Old, "t", Q1);
    auto New = connect(*Core, "c", false, 60);
    EXPECT_TRUE(New.Present);
    EXPECT_EQ(Old.out()->kicked(), KickReason::TakenOver);
    // the old connection's task cleans up after the new one has attached
    Core->detach(Old.Session, Old.ConnId);
    EXPECT_FALSE(New.Session->isClosed());
    Core->dispatch(message("t", "x"), std::nullopt, Q1);
    EXPECT_EQ(publishes(New), (Pairs{{1, 1}}));
    EXPECT_EQ(Core->clientCount(), 1u);
}

TEST_F(BrokerCoreTest, ASessionWithExpiryZeroDisappearsWithItsConnection)
{
    auto Core = core();
    auto C = connect(*Core, "c", true, 0);
    subscribe(*Core, C, "t", Q1);
    Core->detach(C.Session, C.ConnId);
    EXPECT_TRUE(C.Session->isClosed());
    EXPECT_EQ(Core->clientCount(), 0u);
    EXPECT_EQ(Core->subscriptionCount(), 0u);
    // a stale detach finds nothing to do
    Core->detach(C.Session, C.ConnId);
}

TEST_F(BrokerCoreTest, OfflineSessionsQueueAndTheSweeperRemovesExpiredOnes)
{
    auto Core = core();
    auto C = connect(*Core, "c", false, 10);
    subscribe(*Core, C, "t", Q1);
    Core->detach(C.Session, C.ConnId);
    Core->dispatch(message("t", "x"), std::nullopt, Q1);
    Core->dispatch(message("t", "x"), std::nullopt, Q0);
    EXPECT_EQ(C.Session->queueLen(), 1u);
    EXPECT_EQ(Core->sweepExpired(Now + 5'000), 0u);
    EXPECT_EQ(Core->sweepExpired(Now + 11'000), 1u);
    EXPECT_TRUE(C.Session->isClosed());
    EXPECT_EQ(Core->clientCount(), 0u);
    EXPECT_EQ(Core->subscriptionCount(), 0u);
    // connected sessions never expire
    auto D = connect(*Core, "d", false, 1);
    EXPECT_EQ(Core->sweepExpired(Now + 1'000'000), 0u);
}

TEST_F(BrokerCoreTest, AnExpiredSessionIsNotResumedEvenBeforeTheSweeperRan)
{
    auto Core = core();
    auto C = connect(*Core, "c", false, 1);
    Core->detach(C.Session, C.ConnId);
    Now += 1'100; // Rust sleeps 1.1 s
    auto D = connect(*Core, "c", false, 1);
    ASSERT_TRUE(D.ok());
    EXPECT_FALSE(D.Present);
    EXPECT_TRUE(C.Session->isClosed());
}

TEST_F(BrokerCoreTest, PersistentSessionsAreLimited)
{
    auto Core = core([](BrokerLimits &L) { L.MaxPersistentSessions = 2; });
    auto A = connect(*Core, "a", false, 60);
    auto B = connect(*Core, "b", false, 60);
    // sessions that end with their connection do not count
    auto Z = connect(*Core, "z", true, 0);
    EXPECT_EQ(connect(*Core, "c", false, 60).Error, AttachError::QuotaExceeded);
    EXPECT_EQ(connect(*Core, "c", true, 60).Error, AttachError::QuotaExceeded);
    // an existing one can be resumed or replaced, and the refusal destroyed nothing
    {
        auto Resumed = connect(*Core, "a", false, 60);
        ASSERT_TRUE(Resumed.ok());
        EXPECT_TRUE(Resumed.Present);
    }
    {
        auto Replaced = connect(*Core, "a", true, 60);
        ASSERT_TRUE(Replaced.ok());
        EXPECT_FALSE(Replaced.Present);
    }
    EXPECT_TRUE(A.Session->isClosed());
    // ending one makes room
    Core->detach(B.Session, B.ConnId);
    EXPECT_EQ(Core->sweepExpired(Now + 61'000), 1u);
    EXPECT_TRUE(connect(*Core, "c", false, 60).ok());
}

TEST_F(BrokerCoreTest, WithAuthenticationASessionBelongsToItsUser)
{
    BrokerCoreOptions Options = options();
    Options.EnforceSessionOwner = true;
    auto Core = coreWith(std::move(Options));
    std::vector<TestConnection> Keep;
    const auto Attach = [&](std::string_view User, bool Clean) {
        Keep.push_back(makeConnection(Context.get_executor()));
        AttachRequest Request = request(*Core, "c", Clean, 60, Keep.back().Out);
        Request.Username = User;
        return Core->attach(std::move(Request));
    };
    auto First = Attach("alice", false);
    ASSERT_TRUE(First.ok());
    EXPECT_FALSE(First.Value->SessionPresent);
    // the same user resumes, another user is refused whatever the clean flag says
    auto Again = Attach("alice", false);
    ASSERT_TRUE(Again.ok());
    EXPECT_TRUE(Again.Value->SessionPresent);
    EXPECT_EQ(Attach("bob", false).Error, AttachError::IdentifierRejected);
    EXPECT_EQ(Attach("bob", true).Error, AttachError::IdentifierRejected);
    // and the refused clean start did not destroy anything
    EXPECT_FALSE(First.Value->Session->isClosed());
    // alice can still start clean
    auto Clean = Attach("alice", true);
    ASSERT_TRUE(Clean.ok());
    EXPECT_FALSE(Clean.Value->SessionPresent);
    EXPECT_TRUE(First.Value->Session->isClosed());
}

TEST_F(BrokerCoreTest, WithoutAuthenticationTheUserNameDoesNotMatter)
{
    auto Core = core();
    auto C1 = makeConnection(Context.get_executor());
    AttachRequest First = request(*Core, "c", false, 60, C1.Out);
    First.Username = "alice";
    EXPECT_TRUE(Core->attach(std::move(First)).ok());
    auto C2 = makeConnection(Context.get_executor());
    AttachRequest Second = request(*Core, "c", false, 60, C2.Out);
    Second.Username = "bob";
    auto Result = Core->attach(std::move(Second));
    ASSERT_TRUE(Result.ok());
    EXPECT_TRUE(Result.Value->SessionPresent);
}

TEST_F(BrokerCoreTest, DispatchTellsWhetherAMessageWasQueuedDurably)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    BrokerCoreOptions Options = options();
    Options.Store = Store;
    auto Core = coreWith(std::move(Options));
    auto Durable = connect(*Core, "d", false, 60);
    auto Plain = connect(*Core, "p", true, 0);
    subscribe(*Core, Durable, "t", Q2);
    subscribe(*Core, Plain, "u", Q2);
    Store->takeOps();
    // only a session that is mirrored counts, and QoS 0 never does
    EXPECT_FALSE(Core->dispatch(message("u", "x"), std::nullopt, Q1));
    EXPECT_FALSE(Core->dispatch(message("t", "x"), std::nullopt, Q0));
    EXPECT_TRUE(Store->ops().empty());
    EXPECT_TRUE(Core->dispatch(message("t", "x"), std::nullopt, Q1));
    const auto Ops = Store->ops();
    ASSERT_EQ(Ops.size(), 1u);
    const auto *Enq = std::get_if<Enqueue>(&Ops[0]);
    ASSERT_NE(Enq, nullptr);
    EXPECT_EQ(Enq->Id, Durable.Session->Id);
}

TEST_F(BrokerCoreTest, HubPublishEnqueuesForADurableSessionWithoutWaitingForTheStore)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    Store->hold();
    BrokerCoreOptions Options = options();
    Options.Store = Store;
    auto Core = coreWith(std::move(Options));
    auto Durable = connect(*Core, "d", false, 60);
    subscribe(*Core, Durable, "t", Q2);
    Store->takeOps();
    const Hub H = Core->hub();
    EXPECT_FALSE(H.publish("t", Bytes(std::string_view("x"))).has_value());
    runReady();
    // queued write-behind: an Enqueue at QoS 1, no barrier, and the (held) store never committed
    const auto Ops = Store->ops();
    ASSERT_EQ(Ops.size(), 1u);
    const auto *Enq = std::get_if<Enqueue>(&Ops[0]);
    ASSERT_NE(Enq, nullptr);
    EXPECT_EQ(Enq->Id, Durable.Session->Id);
    EXPECT_EQ(Enq->Entry.EntryQos, Q1);
    EXPECT_EQ(Store->held(), 0u);
}

TEST_F(BrokerCoreTest, ServerMessagesAreNotQueuedForAnOfflineSessionButStayOnceQueued)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    BrokerCoreOptions Options = options();
    Options.Store = Store;
    auto Core = coreWith(std::move(Options));
    auto Durable = connect(*Core, "d", false, 60);
    subscribe(*Core, Durable, "t", Q2);
    const Hub H = Core->hub();
    H.publish("t", Bytes(std::string_view("online")));
    runReady();
    EXPECT_EQ(publishes(Durable), (Pairs{{1, 1}}));
    // the client goes away with the message unacknowledged: it stays for the resume
    Core->detach(Durable.Session, Durable.ConnId);
    Store->takeOps();
    H.publish("t", Bytes(std::string_view("offline")));
    runReady();
    EXPECT_EQ(Durable.Session->queueLen(), 1u);
    EXPECT_EQ(Durable.Session->dropped(), 0u) << "no drop, no warning";
    EXPECT_TRUE(Store->ops().empty()) << "no Enqueue for an offline session";
    // a client publish is queued as before
    EXPECT_TRUE(Core->dispatch(message("t", "x"), std::nullopt, Q1));
    EXPECT_EQ(Durable.Session->queueLen(), 2u);
    auto Again = connect(*Core, "d", false, 60);
    EXPECT_EQ(publishes(Again), (Pairs{{1, 1}, {1, 2}}));
    // attached but not started (waiting for its CONNACK): queued, and sent at start
    auto Pending = makeConnection(Context.get_executor());
    AttachRequest Request = request(*Core, "d", false, 60, Pending.Out);
    const std::uint64_t ConnId = Request.ConnId;
    auto Attached = Core->attach(std::move(Request));
    ASSERT_TRUE(Attached.ok());
    const std::size_t Before = Attached.Value->Session->queueLen();
    H.publish("t", Bytes(std::string_view("early")));
    runReady();
    EXPECT_EQ(Attached.Value->Session->queueLen(), Before + 1);
    EXPECT_TRUE(Pending.Sink->Items.empty()) << "nothing is sent before the start";
    EXPECT_TRUE(Attached.Value->Session->start(ConnId));
    EXPECT_EQ(Pending.Sink->take().size(), Before + 1);
}

TEST_F(BrokerCoreTest, LoadedSessionsAreOfflineWithTheirSubscriptionsAndIdsContinueAbove)
{
    const auto Snapshot = [this](SessionId Id, const std::string &Name) {
        SessionSnapshot S;
        S.Id = Id;
        S.ClientId = Name;
        S.Version = V311;
        S.ExpirySeconds = 1000;
        S.DisconnectedAtMs = Now;
        S.Subscriptions = {{"t/#", Q1, false}};
        StoredEntry Entry;
        Entry.Seq = 1;
        Entry.PacketId = 1;
        Entry.EntryQos = Q1;
        Entry.EntryOrigin = Origin::Client;
        Entry.Topic = makeTopic("t/a");
        Entry.Payload = Bytes(std::string_view("x"));
        Entry.ReceivedAtMs = 1;
        S.Outbound = {Entry};
        return S;
    };
    auto Store = std::make_shared<RecordingSessionStore>();
    BrokerCoreOptions Options = options();
    Options.Store = Store;
    Options.Initial = {Snapshot(7, "seven"), Snapshot(3, "three")};
    auto Core = coreWith(std::move(Options));
    EXPECT_EQ(Core->nextSessionId(), 8u);
    EXPECT_EQ(Core->subscriptionCount(), 2u);
    // a message for a loaded offline session is queued behind the loaded one
    EXPECT_TRUE(Core->dispatch(message("t/b", "x"), std::nullopt, Q1));
    auto C = connect(*Core, "seven", false, 1000);
    ASSERT_TRUE(C.ok());
    EXPECT_TRUE(C.Present);
    EXPECT_EQ(C.Session->Id, 7u);
    EXPECT_EQ(publishes(C), (Pairs{{1, 1}, {1, 2}}));
    // restoring submitted nothing by itself
    for (const Op &O : Store->ops())
        EXPECT_TRUE(std::holds_alternative<Enqueue>(O) || std::holds_alternative<UpdateSession>(O));
}

TEST_F(BrokerCoreTest, CleanConnectsWithGeneratedIdsLeaveNothingBehind)
{
    auto Core = core();
    auto A = connect(*Core, "dt-1", true, 0);
    auto B = connect(*Core, "dt-2", true, 0);
    EXPECT_NE(A.Session->Id, B.Session->Id);
    EXPECT_NE(A.ConnId, B.ConnId);
    EXPECT_EQ(Core->clientCount(), 2u);
    Core->detach(A.Session, A.ConnId);
    Core->detach(B.Session, B.ConnId);
    EXPECT_EQ(Core->clientCount(), 0u);
}

TEST_F(BrokerCoreTest, ASessionThatEndsWithItsConnectionIsNeverResumed)
{
    auto Core = core([](BrokerLimits &L) { L.MaxPersistentSessions = 1; });
    auto A = connect(*Core, "a", false, 60);
    auto Z = connect(*Core, "z", false, 0);
    subscribe(*Core, Z, "t", Q1);
    // "z" comes back with a persistent session while the old connection is not cleaned up yet: the quota applies and
    // nothing is resumed
    EXPECT_EQ(connect(*Core, "z", false, 60).Error, AttachError::QuotaExceeded);
    EXPECT_FALSE(Z.Session->isClosed()) << "a refused CONNECT destroys nothing";
    // with room for it, the old session is destroyed, its connection told, and the new one is empty
    auto Core2 = core();
    auto Z2 = connect(*Core2, "z", false, 0);
    subscribe(*Core2, Z2, "t", Q1);
    auto New = connect(*Core2, "z", false, 60);
    ASSERT_TRUE(New.ok());
    EXPECT_FALSE(New.Present);
    EXPECT_TRUE(Z2.Session->isClosed());
    EXPECT_EQ(Z2.out()->kicked(), KickReason::TakenOver);
    EXPECT_NE(New.Session->Id, Z2.Session->Id);
    EXPECT_EQ(Core2->subscriptionCount(), 0u);
    // the old connection's detach is harmless
    Core2->detach(Z2.Session, Z2.ConnId);
    EXPECT_FALSE(New.Session->isClosed());
}

TEST_F(BrokerCoreTest, AnExpiredSessionOfAnotherUserIsReplacedNotRejected)
{
    BrokerCoreOptions Options = options();
    Options.EnforceSessionOwner = true;
    auto Core = coreWith(std::move(Options));
    auto C1 = makeConnection(Context.get_executor());
    AttachRequest AliceRequest = request(*Core, "c", false, 1, C1.Out);
    AliceRequest.Username = "alice";
    const std::uint64_t ConnId = AliceRequest.ConnId;
    auto Alice = Core->attach(std::move(AliceRequest));
    ASSERT_TRUE(Alice.ok());
    Core->detach(Alice.Value->Session, ConnId);
    // not expired yet: bob is refused
    auto C2 = makeConnection(Context.get_executor());
    AttachRequest BobRequest = request(*Core, "c", false, 1, C2.Out);
    BobRequest.Username = "bob";
    EXPECT_EQ(Core->attach(std::move(BobRequest)).Error, AttachError::IdentifierRejected);
    Now += 1'100; // Rust sleeps 1.1 s
    auto C3 = makeConnection(Context.get_executor());
    AttachRequest BobAgain = request(*Core, "c", false, 1, C3.Out);
    BobAgain.Username = "bob";
    auto Bob = Core->attach(std::move(BobAgain));
    ASSERT_TRUE(Bob.ok());
    EXPECT_FALSE(Bob.Value->SessionPresent);
    EXPECT_EQ(Bob.Value->Session->Username, std::optional<std::string>("bob"));
    EXPECT_TRUE(Alice.Value->Session->isClosed());
}

TEST_F(BrokerCoreTest, RestoredSessionsExpireNoLaterThanTheCurrentMaximum)
{
    SessionSnapshot Snapshot;
    Snapshot.Id = 4;
    Snapshot.ClientId = "old";
    Snapshot.Version = V311;
    Snapshot.ExpirySeconds = 1'000'000;
    Snapshot.DisconnectedAtMs = Now;
    BrokerCoreOptions Options = options([](BrokerLimits &L) { L.SessionExpiryMaxSeconds = 100; });
    Options.Initial = {Snapshot};
    auto Core = coreWith(std::move(Options));
    auto Session = Core->findSession(4);
    ASSERT_NE(Session, nullptr);
    EXPECT_EQ(Session->expirySeconds(), 100u);
    EXPECT_EQ(Core->sweepExpired(Now + 101'000), 1u);
}

// --- C++ specific parts (no Rust counterpart) ---

TEST_F(BrokerCoreTest, NoLocalSubscriptionsDoNotGetTheirOwnPublishes)
{
    auto Core = core();
    auto C = connect(*Core, "c", true, 0);
    auto D = connect(*Core, "d", true, 0);
    Core->subscriptions().addSubscription(C.Session->Id, "t", 100, Q1, true);
    Core->subscriptions().addSubscription(D.Session->Id, "t", 100, Q1, true);
    Core->dispatch(message("t", "x"), C.Session->Id, Q1);
    EXPECT_TRUE(publishes(C).empty());
    EXPECT_EQ(publishes(D), (Pairs{{1, 1}}));
}

TEST_F(BrokerCoreTest, SubscribeHandlesEveryKindOfEntry)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    BrokerCoreOptions Options = options([](BrokerLimits &L) { L.MaxSubscriptionsPerSession = 2; });
    Options.Store = Store;
    auto Core = coreWith(std::move(Options));
    auto C = connect(*Core, "c", false, 60);
    Store->takeOps();
    const std::vector<SubscribeEntry> Entries{{"a/b", false, Q1},       {"$share/g/t", false, Q1}, {"a/#/b", false, Q0},
                                              {"x/y", true, Q2},        {"over/limit", false, Q0}};
    const auto Outcome = Core->subscribe(*C.Session, C.ConnId, V5, Entries);
    EXPECT_FALSE(Outcome.TakenOver);
    EXPECT_EQ(Outcome.ReasonCodes, (std::vector<std::uint8_t>{1, 0x9E, 0x8F, 2, 0x97}));
    EXPECT_TRUE(Outcome.Durable);
    EXPECT_EQ(Store->takeOps(), (std::vector<Op>{SetSubscription{C.Session->Id, "a/b", Q1, false},
                                                 SetSubscription{C.Session->Id, "x/y", Q2, true}}));
    // 3.1.1: the generic failure code
    const auto Old = Core->subscribe(*C.Session, C.ConnId, V311, {{"$share/g/t", false, Q1}, {"a/#/b", false, Q0}, {"z", false, Q0}});
    EXPECT_EQ(Old.ReasonCodes, (std::vector<std::uint8_t>{0x80, 0x80, 0x80}));
    EXPECT_FALSE(Old.Durable);
    // a stale connection changes nothing
    const auto Stale = Core->subscribe(*C.Session, C.ConnId + 100, V311, {{"s", false, Q0}});
    EXPECT_TRUE(Stale.TakenOver);
    EXPECT_TRUE(Stale.ReasonCodes.empty());
    EXPECT_EQ(Core->subscriptionCount(), 2u);
}

TEST_F(BrokerCoreTest, UnsubscribeReportsWhichFiltersExisted)
{
    auto Store = std::make_shared<RecordingSessionStore>();
    BrokerCoreOptions Options = options();
    Options.Store = Store;
    auto Core = coreWith(std::move(Options));
    auto C = connect(*Core, "c", false, 60);
    Core->subscribe(*C.Session, C.ConnId, V5, {{"a", false, Q1}});
    Store->takeOps();
    const auto Outcome = Core->unsubscribe(*C.Session, C.ConnId, {"a", "b"});
    EXPECT_FALSE(Outcome.TakenOver);
    EXPECT_EQ(Outcome.ReasonCodes, (std::vector<std::uint8_t>{UnsubackCode::Success, UnsubackCode::NoSubscriptionExisted}));
    EXPECT_TRUE(Outcome.Durable);
    EXPECT_EQ(Store->takeOps(), (std::vector<Op>{RemoveSubscription{C.Session->Id, "a"}}));
    EXPECT_EQ(Core->subscriptionCount(), 0u);
    EXPECT_TRUE(Core->unsubscribe(*C.Session, C.ConnId + 5, {"a"}).TakenOver);
    // a session that ends with its connection has nothing to wait for
    auto Plain = connect(*Core, "p", true, 0);
    Core->subscribe(*Plain.Session, Plain.ConnId, V311, {{"q", false, Q1}});
    EXPECT_FALSE(Core->unsubscribe(*Plain.Session, Plain.ConnId, {"q"}).Durable);
}

TEST_F(BrokerCoreTest, TheSweeperTimerRemovesExpiredSessionsUntilItIsStopped)
{
    BrokerCoreOptions Options = options();
    Options.SweepInterval = std::chrono::milliseconds(5);
    auto Core = coreWith(std::move(Options));
    auto C = connect(*Core, "c", false, 10);
    Core->detach(C.Session, C.ConnId);
    Core->startSweeper();
    Core->startSweeper(); // idempotent
    Context.restart();
    Context.run_for(std::chrono::milliseconds(30));
    EXPECT_EQ(Core->clientCount(), 1u) << "not expired yet";
    Now += 11'000;
    Context.restart();
    Context.run_for(std::chrono::milliseconds(30));
    EXPECT_EQ(Core->clientCount(), 0u);
    EXPECT_TRUE(C.Session->isClosed());
    // stopped: the next expired session stays
    auto D = connect(*Core, "d", false, 10);
    Core->detach(D.Session, D.ConnId);
    Core->stopSweeper();
    Now += 11'000;
    Context.restart();
    Context.run_for(std::chrono::milliseconds(30));
    EXPECT_EQ(Core->clientCount(), 1u);
}

TEST_F(BrokerCoreTest, ReceiveMaximumZeroIsRaisedToOneAndShutdownClosesTheHub)
{
    auto Core = core([](BrokerLimits &L) { L.ReceiveMaximum = 0; });
    EXPECT_EQ(Core->limits().ReceiveMaximum, 1);
    EXPECT_FALSE(Core->isClosed());
    auto Sub = Core->hub().subscribe("#", 4);
    ASSERT_TRUE(Sub);
    Core->shutdown();
    EXPECT_TRUE(Core->isClosed());
    EXPECT_EQ(Core->hub().subscribe("#", 1).Error, HubError::Closed);
    EXPECT_EQ(Core->hub().publish("t", Bytes()), HubError::Closed);
    Message Out;
    EXPECT_EQ(Sub.Subscription->recv(Out, std::chrono::milliseconds(0)), HubChannel::RecvStatus::Closed);
}

TEST_F(BrokerCoreTest, HubSubscribersSeeTheEndWhenTheCoreIsDestroyedWithoutClose)
{
    // Rust drops the senders with the Core (hub.rs): a subscriber blocked in recv must not wait forever
    auto Core = core();
    auto Sub = Core->hub().subscribe("#", 4);
    ASSERT_TRUE(Sub);
    std::promise<HubChannel::RecvStatus> Result;
    std::thread Receiver([&] {
        Message Out;
        Result.set_value(Sub.Subscription->recv(Out, std::chrono::seconds(10)));
    });
    Core.reset();
    auto Future = Result.get_future();
    EXPECT_EQ(Future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    if (Future.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        EXPECT_EQ(Future.get(), HubChannel::RecvStatus::Closed);
    Receiver.join();
}

TEST_F(BrokerCoreTest, RemovingASessionWorksWhenTheRegistryHoldsTheLastReference)
{
    // removeLocked used to read Session->ClientId after erasing the registry entry (which may hold the last reference)
    auto Core = core();
    auto C = connect(*Core, "last", true, 0);
    const SessionId Id = C.Session->Id;
    std::weak_ptr<ClientSession> Weak = C.Session;
    Core->detach(C.Session, C.ConnId); // expiry 0: the session is destroyed and removed
    C.Session.reset();
    EXPECT_EQ(Core->findSession(Id), nullptr);
    EXPECT_EQ(Core->clientCount(), 0u);
    EXPECT_TRUE(Weak.expired());
}
