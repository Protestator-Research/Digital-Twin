// Tests of the PostgreSQL session store that need no database: statements, encodings, backlog, queue, error
// classification. Ports of the `unit_tests` module of DTServerRust/src/broker/persist.rs (plus tests of the batching and
// the barrier completion, which the Rust store has inside its async writer).

#include <gtest/gtest.h>

#include <boost/asio/io_context.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Broker/PgSessionLogic.h"
#include "Broker/PgSessionStore.h"
#include "Broker/PgSessionWriter.h"
#include "Logging/Log.h"

using namespace DIGITAL_TWIN_SERVER;

namespace
{
    Op enqueueOf(std::size_t TotalBytes)
    {
        Enqueue Message;
        Message.Id = 1;
        Message.Entry.Seq = 1;
        Message.Entry.PacketId = 1;
        Message.Entry.EntryQos = QoS::AtLeastOnce;
        Message.Entry.EntryOrigin = Origin::Client;
        Message.Entry.Topic = makeTopic("t");
        Message.Entry.Payload = Bytes(std::vector<std::uint8_t>(TotalBytes - 1, 0));
        return Message;
    }

    SessionSnapshot snapshot()
    {
        SessionSnapshot Session;
        Session.Id = 1;
        Session.ClientId = "c";
        Session.Version = ProtocolVersion::V311;
        Session.ExpirySeconds = 10;
        return Session;
    }

    /** Everything but Enqueue. */
    std::vector<Op> otherOps()
    {
        std::vector<Op> Ops;
        Ops.emplace_back(PutSession{snapshot()});
        Ops.emplace_back(UpdateSession{1, 1, std::nullopt});
        Ops.emplace_back(DeleteSession{1});
        Ops.emplace_back(SetSubscription{1, "f", QoS::AtMostOnce, false});
        Ops.emplace_back(RemoveSubscription{1, "f"});
        Ops.emplace_back(OutboundPubrec{1, 1});
        Ops.emplace_back(DeleteOutbound{1, 1});
        Ops.emplace_back(AddInbound{1, 1});
        Ops.emplace_back(RemoveInbound{1, 1});
        return Ops;
    }

    bool contains(std::string_view Text, std::string_view Needle)
    {
        return Text.find(Needle) != std::string_view::npos;
    }

    std::size_t count(std::string_view Text, std::string_view Needle)
    {
        std::size_t N = 0;
        for (auto At = Text.find(Needle); At != std::string_view::npos; At = Text.find(Needle, At + Needle.size()))
            ++N;
        return N;
    }

    PgBarrier internalBarrier(std::vector<int> &Order, int Number)
    {
        PgBarrier Barrier;
        Barrier.Internal = [&Order, Number](bool) { Order.push_back(Number); };
        return Barrier;
    }
}

// --- statements and schema ---

TEST(PgSessionLogic, StatementsUseContiguousParameterNumbers)
{
    for (const auto &Statement : PgSql::All)
    {
        const std::string Sql = Statement.Text;
        std::size_t Highest = 0;
        for (std::size_t N = 12; N >= 1; --N)
            if (contains(Sql, "$" + std::to_string(N)))
            {
                Highest = N;
                break;
            }
        EXPECT_EQ(Highest, Statement.Parameters) << Sql;
        for (std::size_t I = 1; I <= Statement.Parameters; ++I)
            EXPECT_TRUE(contains(Sql, "$" + std::to_string(I))) << "$" << I << " missing in " << Sql;
    }
}

TEST(PgSessionLogic, InsertsBelowASessionCannotViolateTheForeignKey)
{
    for (const char *Sql : {PgSql::SetSubscription, PgSql::Enqueue, PgSql::AddInbound})
    {
        EXPECT_TRUE(contains(Sql, "WHERE EXISTS (SELECT 1 FROM mqtt_session WHERE session_id = $1)")) << Sql;
        EXPECT_TRUE(contains(Sql, "ON CONFLICT")) << Sql;
    }
}

TEST(PgSessionLogic, TheSchemaIsIdempotentAndUnqualified)
{
    const std::string_view Schema = PgSql::schema();
    const std::size_t Creates = count(Schema, "CREATE TABLE");
    EXPECT_EQ(Creates, 4u);
    EXPECT_EQ(count(Schema, "CREATE TABLE IF NOT EXISTS mqtt_"), Creates);
    EXPECT_FALSE(contains(Schema, "public."));
}

TEST(PgSessionLogic, TheSchemaIsSplitIntoItsFourStatements)
{
    const auto Statements = pgSplitSql(PgSql::schema());
    ASSERT_EQ(Statements.size(), 4u);
    for (const auto &Statement : Statements)
    {
        EXPECT_TRUE(Statement.starts_with("CREATE TABLE IF NOT EXISTS mqtt_")) << Statement;
        EXPECT_FALSE(contains(Statement, "--")) << "comments are removed: " << Statement;
        EXPECT_FALSE(contains(Statement, ";"));
    }
    const auto Quoted = pgSplitSql("SELECT 'a;b'; -- c; d\nSELECT \"x;\"\"y\" ;;  ");
    ASSERT_EQ(Quoted.size(), 2u);
    EXPECT_EQ(Quoted[0], "SELECT 'a;b'");
    EXPECT_EQ(Quoted[1], "SELECT \"x;\"\"y\"");
}

#ifdef DT_PG_RUST_SCHEMA_PATH
TEST(PgSessionLogic, TheEmbeddedSchemaEqualsTheTextOfTheRustServer)
{
    std::ifstream File(DT_PG_RUST_SCHEMA_PATH, std::ios::binary);
    if (!File)
        GTEST_SKIP() << "SKIPPED: " << DT_PG_RUST_SCHEMA_PATH << " does not exist";
    std::ostringstream Text;
    Text << File.rdbuf();
    // CMake's file(READ) keeps the bytes; line ends may differ on a checkout with CRLF.
    auto Normalized = [](std::string Value) {
        std::string Result;
        for (char C : Value)
            if (C != '\r')
                Result += C;
        return Result;
    };
    EXPECT_EQ(Normalized(std::string(PgSql::schema())), Normalized(Text.str()));
}
#endif

// --- encodings and rows ---

TEST(PgSessionLogic, EncodingsRoundTrip)
{
    for (auto Version : {ProtocolVersion::V311, ProtocolVersion::V5})
        EXPECT_EQ(pgProtocolFromDb(pgProtocolToDb(Version)), Version);
    EXPECT_EQ(pgProtocolToDb(ProtocolVersion::V311), 4);
    EXPECT_EQ(pgProtocolToDb(ProtocolVersion::V5), 5);
    for (std::uint8_t Bits = 0; Bits <= 2; ++Bits)
    {
        const QoS Level = *qosFromBits(Bits);
        EXPECT_EQ(pgQosToDb(Level), static_cast<std::int16_t>(Bits));
        EXPECT_EQ(pgQosFromDb(pgQosToDb(Level)), Level);
    }
    for (auto Value : {Origin::Client, Origin::Server})
        EXPECT_EQ(pgOriginFromDb(pgOriginToDb(Value)), Value);
    EXPECT_EQ(pgOriginToDb(Origin::Client), 0);
    EXPECT_EQ(pgOriginToDb(Origin::Server), 1);
    for (int Bad : {-1, 3, 6, 255, static_cast<int>(INT16_MAX), static_cast<int>(INT16_MIN)})
        EXPECT_FALSE(pgQosFromDb(static_cast<std::int16_t>(Bad)).has_value()) << Bad;
    EXPECT_FALSE(pgProtocolFromDb(3).has_value());
    EXPECT_FALSE(pgProtocolFromDb(0).has_value());
    EXPECT_FALSE(pgOriginFromDb(2).has_value());
    EXPECT_EQ(pgIdFromDb(pgIdToDb(42)), SessionId{42});
    EXPECT_FALSE(pgIdFromDb(-1).has_value());
    EXPECT_EQ(pgPacketIdFromDb(1), std::uint16_t{1});
    EXPECT_EQ(pgPacketIdFromDb(65535), std::uint16_t{65535});
    for (std::int32_t Bad : {0, -1, 65536})
        EXPECT_FALSE(pgPacketIdFromDb(Bad).has_value()) << Bad;
}

TEST(PgSessionLogic, RowsThatCannotBeUnderstoodAreRejected)
{
    auto Session = [](std::int16_t Protocol, std::int64_t Expiry) {
        return pgSessionFromDb(1, "c", std::nullopt, Protocol, Expiry, std::nullopt);
    };
    EXPECT_TRUE(Session(4, 10).has_value());
    EXPECT_TRUE(Session(5, static_cast<std::int64_t>(UINT32_MAX)).has_value());
    EXPECT_FALSE(Session(6, 10).has_value());
    EXPECT_FALSE(Session(4, -1).has_value());
    EXPECT_FALSE(Session(4, static_cast<std::int64_t>(UINT32_MAX) + 1).has_value());
    EXPECT_FALSE(pgSessionFromDb(-1, "c", std::nullopt, 4, 1, std::nullopt).has_value());

    auto Subscription = pgSubscriptionFromDb("a/#", 2, true);
    ASSERT_TRUE(Subscription.has_value());
    EXPECT_EQ(*Subscription, (StoredSubscription{"a/#", QoS::ExactlyOnce, true}));
    EXPECT_FALSE(pgSubscriptionFromDb("a", 3, false).has_value());

    auto Entry = [](std::int64_t Seq, std::int32_t PacketId, std::int16_t Qos, std::int16_t Origin) {
        return pgEntryFromDb(Seq, PacketId, Qos, true, Origin, "t", {1, 2}, 7);
    };
    auto Ok = Entry(5, 9, 2, 1);
    ASSERT_TRUE(Ok.has_value());
    EXPECT_EQ(Ok->Seq, 5u);
    EXPECT_EQ(Ok->PacketId, 9u);
    EXPECT_EQ(Ok->EntryQos, QoS::ExactlyOnce);
    EXPECT_TRUE(Ok->PubrecReceived);
    EXPECT_EQ(Ok->EntryOrigin, Origin::Server);
    EXPECT_EQ(*Ok->Topic, "t");
    EXPECT_EQ(Ok->Payload, Bytes(std::vector<std::uint8_t>{1, 2}));
    EXPECT_EQ(Ok->ReceivedAtMs, 7);
    EXPECT_FALSE(Entry(-1, 9, 1, 0).has_value());
    EXPECT_FALSE(Entry(1, 0, 1, 0).has_value()) << "packet identifier 0";
    EXPECT_FALSE(Entry(1, 70000, 1, 0).has_value());
    EXPECT_FALSE(Entry(1, 9, 0, 0).has_value()) << "QoS 0 is never queued";
    EXPECT_FALSE(Entry(1, 9, 3, 0).has_value());
    EXPECT_FALSE(Entry(1, 9, 1, 2).has_value());
}

TEST(PgSessionLogic, APacketIdentifierIsKeptOnceWithTheLowestSeq)
{
    auto Entry = [](std::uint64_t Seq, std::uint16_t PacketId) {
        StoredEntry Stored;
        Stored.Seq = Seq;
        Stored.PacketId = PacketId;
        Stored.Topic = makeTopic("t");
        return Stored;
    };
    auto [Kept, Dropped] = pgDedupeByPacketId({Entry(1, 5), Entry(2, 6), Entry(3, 5), Entry(4, 5), Entry(9, 7)});
    std::vector<std::uint64_t> Seqs;
    for (const auto &E : Kept)
        Seqs.push_back(E.Seq);
    EXPECT_EQ(Seqs, (std::vector<std::uint64_t>{1, 2, 9}));
    EXPECT_EQ(Dropped, 2u);
}

TEST(PgSessionLogic, TheExpiryComparisonHasNoSumThatCanOverflow)
{
    EXPECT_TRUE(contains(PgSql::DeleteExpired, "disconnected_at_ms <= $1::bigint - LEAST("));
    EXPECT_FALSE(contains(PgSql::DeleteExpired, "disconnected_at_ms +"));
}

// --- backlog ---

TEST(PgSessionLogic, AFullBacklogDropsOnlyQueuedMessages)
{
    PgBacklog Backlog(3, 1000);
    EXPECT_TRUE(Backlog.admit(enqueueOf(10)));
    EXPECT_TRUE(Backlog.admit(enqueueOf(10)));
    EXPECT_TRUE(Backlog.admit(Op{DeleteSession{1}}));
    EXPECT_EQ(Backlog.queued(), 3u);
    // full: no more messages ...
    EXPECT_FALSE(Backlog.admit(enqueueOf(10)));
    EXPECT_FALSE(Backlog.admit(enqueueOf(10)));
    EXPECT_EQ(Backlog.dropped(), 2u);
    EXPECT_EQ(Backlog.queued(), 3u) << "a dropped op is not counted as queued";
    // ... but everything else still goes in, and so do barriers
    for (const Op &Change : otherOps())
        EXPECT_TRUE(Backlog.admit(Change)) << pgOpName(Change);
    Backlog.admitBarrier();
    EXPECT_EQ(Backlog.queued(), 3 + otherOps().size() + 1);
    EXPECT_EQ(Backlog.dropped(), 2u);
}

TEST(PgSessionLogic, TheBytesOfQueuedMessagesAreLimitedToo)
{
    PgBacklog Backlog(100, 50);
    EXPECT_TRUE(Backlog.admit(enqueueOf(30)));
    EXPECT_FALSE(Backlog.admit(enqueueOf(30))) << "30 + 30 > 50";
    EXPECT_TRUE(Backlog.admit(enqueueOf(20)));
    EXPECT_FALSE(Backlog.admit(enqueueOf(1)));
    // other ops weigh nothing
    EXPECT_TRUE(Backlog.admit(Op{OutboundPubrec{1, 1}}));
    // the writer takes the two messages: there is room again
    Backlog.release(2, 50);
    EXPECT_TRUE(Backlog.admit(enqueueOf(50)));
}

TEST(PgSessionLogic, DroppingStartsAnEpisodeThatEndsWhenTheBacklogIsHalfEmpty)
{
    PgBacklog Backlog(4, 1000);
    for (int I = 0; I < 4; ++I)
        EXPECT_TRUE(Backlog.admit(enqueueOf(1)));
    EXPECT_FALSE(Backlog.admit(enqueueOf(1)));
    EXPECT_TRUE(Backlog.warned());
    Backlog.release(1, 1); // 3 left: above half
    EXPECT_TRUE(Backlog.warned());
    EXPECT_TRUE(Backlog.admit(enqueueOf(1))) << "below the limit again";
    Backlog.release(2, 2); // 2 left: half
    EXPECT_FALSE(Backlog.warned());
    EXPECT_EQ(Backlog.droppedInEpisode(), 0u);
    EXPECT_EQ(Backlog.dropped(), 1u);
}

TEST(PgSessionLogic, OnlyThePayloadBearingOpIsEverDroppable)
{
    PgBacklog Full(0, 0);
    for (const Op &Change : otherOps())
        EXPECT_TRUE(Full.admit(Change)) << pgOpName(Change);
    EXPECT_FALSE(Full.admit(enqueueOf(1)));
}

TEST(PgSessionLogic, TheDropIsLoggedOncePerEpisodeAndTheEndIsLogged)
{
    ScopedLogCapture Log;
    PgBacklog Backlog(2, 1000);
    EXPECT_TRUE(Backlog.admit(enqueueOf(1)));
    EXPECT_TRUE(Backlog.admit(enqueueOf(1)));
    EXPECT_FALSE(Backlog.admit(enqueueOf(1)));
    EXPECT_FALSE(Backlog.admit(enqueueOf(1)));
    std::size_t Warnings = 0;
    for (const auto &Line : Log.lines())
        if (contains(Line, "too far behind"))
            ++Warnings;
    EXPECT_EQ(Warnings, 1u);
    Backlog.release(2, 2);
    EXPECT_TRUE(Log.contains("caught up"));
}

// --- the queue of the writer ---

TEST(PgSessionLogic, TheWriterTakesBatchesOfAtMost500ItemsInOrder)
{
    PgWriterQueue Queue;
    std::vector<int> Completed;
    // 1200 ops, a barrier after every 300th
    for (int I = 1; I <= 1200; ++I)
    {
        Queue.submit(Op{DeleteOutbound{1, static_cast<std::uint64_t>(I)}});
        if (I % 300 == 0)
        {
            PgBarrier Barrier = internalBarrier(Completed, I / 300);
            ASSERT_TRUE(Queue.addBarrier(Barrier));
        }
    }
    EXPECT_EQ(Queue.queued(), 1204u);
    std::vector<std::uint64_t> Seqs;
    std::vector<std::size_t> Sizes;
    std::vector<int> BarrierOrder;
    while (Queue.queued() > 0)
    {
        auto Batch = Queue.waitBatch();
        ASSERT_TRUE(Batch.has_value());
        EXPECT_LE(Batch->Items, 500u);
        EXPECT_EQ(Batch->Items, Batch->Ops.size() + Batch->Barriers.size());
        Sizes.push_back(Batch->Items);
        for (const Op &Change : Batch->Ops)
            Seqs.push_back(std::get<DeleteOutbound>(Change).Seq);
        for (auto &Barrier : Batch->Barriers)
            std::move(Barrier).complete(true);
    }
    EXPECT_EQ(Sizes, (std::vector<std::size_t>{500, 500, 204}));
    ASSERT_EQ(Seqs.size(), 1200u);
    for (std::size_t I = 0; I < Seqs.size(); ++I)
        EXPECT_EQ(Seqs[I], I + 1) << "ops stay in the order of their submission";
    EXPECT_EQ(Completed, (std::vector<int>{1, 2, 3, 4})) << "barriers complete in submission order";
    EXPECT_EQ(Queue.queued(), 0u);
}

TEST(PgSessionLogic, ABarrierIsNeverInABatchBeforeTheOpsSubmittedBeforeIt)
{
    PgWriterQueue Queue(100, 1000, 3);
    std::vector<int> Order;
    Queue.submit(Op{DeleteOutbound{1, 1}});
    Queue.submit(Op{DeleteOutbound{1, 2}});
    PgBarrier First = internalBarrier(Order, 1);
    ASSERT_TRUE(Queue.addBarrier(First));
    Queue.submit(Op{DeleteOutbound{1, 3}});
    PgBarrier Second = internalBarrier(Order, 2);
    ASSERT_TRUE(Queue.addBarrier(Second));
    auto One = Queue.waitBatch();
    ASSERT_TRUE(One.has_value());
    // 3 items per batch: ops 1 and 2 and the first barrier
    EXPECT_EQ(One->Ops.size(), 2u);
    EXPECT_EQ(One->Barriers.size(), 1u);
    auto Two = Queue.waitBatch();
    ASSERT_TRUE(Two.has_value());
    EXPECT_EQ(Two->Ops.size(), 1u);
    EXPECT_EQ(Two->Barriers.size(), 1u);
}

TEST(PgSessionLogic, TheQueueDropsOnlyMessagesAndNeverABarrier)
{
    PgWriterQueue Queue(2, 1000);
    EXPECT_TRUE(Queue.submit(enqueueOf(5)));
    EXPECT_TRUE(Queue.submit(enqueueOf(5)));
    EXPECT_FALSE(Queue.submit(enqueueOf(5)));
    EXPECT_EQ(Queue.backlog().dropped(), 1u);
    EXPECT_TRUE(Queue.submit(Op{UpdateSession{1, 1, 5}}));
    std::vector<int> Order;
    PgBarrier Barrier = internalBarrier(Order, 1);
    EXPECT_TRUE(Queue.addBarrier(Barrier));
    EXPECT_EQ(Queue.queued(), 4u);
    auto Batch = Queue.waitBatch();
    ASSERT_TRUE(Batch.has_value());
    EXPECT_EQ(Batch->Ops.size(), 3u);
    EXPECT_EQ(Batch->Barriers.size(), 1u);
    EXPECT_EQ(Queue.queued(), 0u);
}

TEST(PgSessionLogic, ACompletedBarrierIsPostedToItsExecutorAndNeverRunInline)
{
    boost::asio::io_context Context;
    std::vector<int> Order;
    std::atomic<bool> OnWriterThread{false};
    const auto Caller = std::this_thread::get_id();
    for (int I = 1; I <= 3; ++I)
    {
        PgBarrier Barrier;
        Barrier.Executor = Context.get_executor();
        Barrier.Handler = BarrierHandler([&Order, I, &Caller, &OnWriterThread](bool Durable) {
            EXPECT_EQ(Durable, I != 3);
            if (std::this_thread::get_id() != Caller)
                OnWriterThread = true;
            Order.push_back(I);
        });
        std::move(Barrier).complete(I != 3);
        EXPECT_TRUE(Order.empty()) << "not run inline";
    }
    Context.run();
    EXPECT_EQ(Order, (std::vector<int>{1, 2, 3})) << "posted in the order of the completion";
    EXPECT_FALSE(OnWriterThread);
}

TEST(PgSessionLogic, AClosedQueueAcceptsNothingAndLeavesTheBarrierToTheCaller)
{
    PgWriterQueue Queue;
    EXPECT_TRUE(Queue.submit(Op{DeleteSession{1}}));
    Queue.close();
    EXPECT_FALSE(Queue.submit(Op{DeleteSession{2}}));
    std::vector<int> Order;
    PgBarrier Barrier = internalBarrier(Order, 1);
    EXPECT_FALSE(Queue.addBarrier(Barrier));
    EXPECT_TRUE(Barrier.Internal) << "the barrier was not taken";
    EXPECT_EQ(Queue.queued(), 1u);
}

TEST(PgSessionLogic, AbortWakesTheWriterAndTheRemainingBarriersAreHandedBack)
{
    PgWriterQueue Queue;
    std::thread Waiter([&Queue] { EXPECT_FALSE(Queue.waitBatch().has_value()); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Queue.abort();
    Waiter.join();
    EXPECT_TRUE(Queue.aborted());
    EXPECT_TRUE(Queue.sleepUnlessAborted(std::chrono::seconds(10))) << "an aborted queue does not sleep";

    std::vector<int> Order;
    Queue.submit(Op{DeleteSession{1}});
    PgBarrier A = internalBarrier(Order, 1);
    PgBarrier B = internalBarrier(Order, 2);
    Queue.addBarrier(A);
    Queue.submit(Op{DeleteSession{2}});
    Queue.addBarrier(B);
    auto Remaining = Queue.takeRemainingBarriers();
    ASSERT_EQ(Remaining.size(), 2u);
    for (auto &Barrier : Remaining)
        std::move(Barrier).complete(false);
    EXPECT_EQ(Order, (std::vector<int>{1, 2}));
    EXPECT_EQ(Queue.queued(), 0u);
}

TEST(PgSessionLogic, TheBackoffSleepEndsEarlyWhenAborted)
{
    PgWriterQueue Queue;
    std::thread Aborter([&Queue] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        Queue.abort();
    });
    const auto Start = std::chrono::steady_clock::now();
    EXPECT_TRUE(Queue.sleepUnlessAborted(std::chrono::seconds(30)));
    EXPECT_LT(std::chrono::steady_clock::now() - Start, std::chrono::seconds(10));
    Aborter.join();
}

// --- errors and secrets ---

TEST(PgSessionLogic, DebugOutputNeverShowsTheUrl)
{
    SessionDatabase Db;
    Db.Url = "postgres://user:secret-pw@host/db";
    Db.Schema = "s";
    const std::string Shown = Db.describe();
    EXPECT_FALSE(contains(Shown, "secret-pw") || contains(Shown, "host")) << Shown;
    EXPECT_TRUE(contains(Shown, "<redacted>") && contains(Shown, "s")) << Shown;
    SessionDatabase Empty;
    EXPECT_FALSE(contains(Empty.describe(), "redacted"));
}

TEST(PgSessionLogic, ErrorsNeverContainTheUrlOrThePassword)
{
    SessionDatabase Db;
    Db.Url = "not a url with secret-pw";
    try
    {
        auto Connection = pgOpenConnection(Db, std::chrono::seconds(1));
        FAIL() << "an invalid URL must not connect";
    }
    catch (const std::exception &Failure)
    {
        // whatever libpqxx throws, the store reports InvalidUrl or an error without the secret
        const SessionStoreError Error = pgToStoreError(Failure);
        const std::string Shown = std::string(Error.what()) + " " + pgDescribeError(Failure, false);
        EXPECT_FALSE(contains(Shown, "secret-pw")) << Shown;
        EXPECT_EQ(Error.kind(), SessionStoreError::Kind::InvalidUrl) << Shown;
    }

    // a connection failure: the message of libpq names host, user and password
    const PgConnectFailure Refused =
        pgClassifyConnectFailure("connection to server at \"10.0.0.1\", port 5432 failed: Connection refused (secret-pw)");
    EXPECT_EQ(Refused.Kind, SessionStoreError::Kind::Unreachable);
    const std::string Shown = SessionStoreError(Refused.Kind, Refused.Detail).what() + std::string(" ") + Refused.Detail;
    EXPECT_FALSE(contains(Shown, "secret-pw") || contains(Shown, "10.0.0.1")) << Shown;
    EXPECT_TRUE(contains(Shown, "connection refused")) << Shown;
    EXPECT_STREQ(SessionStoreError(SessionStoreError::Kind::Timeout).what(), "the session database did not answer within 10 seconds");
}

TEST(PgSessionLogic, ConnectFailuresAreClassifiedWithoutTheServersWords)
{
    using Kind = SessionStoreError::Kind;
    auto Classified = [](const char *Message) { return pgClassifyConnectFailure(Message); };
    EXPECT_EQ(Classified("connection to server at \"h\" (1.2.3.4), port 5432 failed: FATAL:  password authentication failed for user \"u\"").Detail,
              "SQLSTATE 28P01");
    EXPECT_EQ(Classified("FATAL:  no pg_hba.conf entry for host \"1.2.3.4\", user \"u\", database \"d\"").Detail, "SQLSTATE 28000");
    EXPECT_EQ(Classified("FATAL:  database \"d\" does not exist").Detail, "SQLSTATE 3D000");
    EXPECT_EQ(Classified("FATAL:  role \"u\" does not exist").Detail, "SQLSTATE 28000");
    EXPECT_EQ(Classified("connection to server at \"h\", port 5432 failed: timeout expired").Kind, Kind::Timeout);
    EXPECT_EQ(Classified("could not translate host name \"h\" to address: Unknown host").Detail, "I/O error: host not found");
    EXPECT_EQ(Classified("Error in connection string: missing \"=\" after \"secret\" in connection info string").Kind, Kind::InvalidUrl);
    EXPECT_EQ(Classified("invalid URI query parameter: \"secret\"").Kind, Kind::InvalidUrl);
    EXPECT_EQ(Classified("something unexpected with secret-pw").Kind, Kind::Unreachable);
    EXPECT_FALSE(contains(Classified("something unexpected with secret-pw").Detail, "secret-pw"));
    for (const char *Message : {"password authentication failed for user \"secret-user\"", "no pg_hba.conf entry for host \"secret-host\""})
        EXPECT_FALSE(contains(Classified(Message).Detail, "secret"));
}

TEST(PgSessionLogic, OnlyDataErrorsAreSkippedEverythingElseIsRetried)
{
    // driver and connection errors are never skipped
    EXPECT_FALSE(pgIsDataError(std::runtime_error("x")));
    EXPECT_FALSE(pgIsDataError(pqxx::broken_connection("x")));
    EXPECT_FALSE(pgIsDataError(pqxx::in_doubt_error("x")));
    EXPECT_FALSE(pgIsDataError(pqxx::argument_error("x")));
    EXPECT_FALSE(pgIsDataError(pqxx::unexpected_null("x")));
    // a value that cannot be sent is about the change itself
    EXPECT_TRUE(pgIsDataError(PgDataError("x")));
    // by SQLSTATE: data exception, integrity constraint, program limit
    for (const char *Code : {"22021", "22P02", "22001", "23503", "23505", "23502", "54000", "54001"})
    {
        EXPECT_TRUE(pgIsDataSqlstate(Code)) << Code;
        EXPECT_TRUE(pgIsDataError(pqxx::sql_error("x", "", Code))) << Code;
    }
    // missing privilege or table, schema or catalog, class 58, internal error, locks, connection and authorization,
    // serialization, resources, operator intervention, read-only: all retried
    for (const char *Code : {"42501", "42P01", "3F000", "3D000", "58000", "58P01", "XX000", "55P03", "55006", "08006", "28P01",
                             "40001", "40P01", "53300", "57P01", "57014", "25006", "25P02", "42601"})
    {
        EXPECT_FALSE(pgIsDataSqlstate(Code)) << Code;
        EXPECT_FALSE(pgIsDataError(pqxx::sql_error("x", "", Code))) << Code;
    }
}

TEST(PgSessionLogic, DescriptionsOfDatabaseErrorsHideConnectionAndAuthorizationDetails)
{
    EXPECT_EQ(pgDescribeError(pqxx::sql_error("relation missing", "", "42P01"), false), "SQLSTATE 42P01");
    EXPECT_EQ(pgDescribeError(pqxx::sql_error("relation missing", "", "42P01"), true), "SQLSTATE 42P01: relation missing");
    EXPECT_EQ(pgDescribeError(pqxx::sql_error("role secret-user", "", "28P01"), true), "SQLSTATE 28P01");
    EXPECT_EQ(pgDescribeError(pqxx::sql_error("host secret-host", "", "08006"), true), "SQLSTATE 08006");
    EXPECT_EQ(pgDescribeError(std::runtime_error("secret-pw"), true), "unexpected driver error");
    EXPECT_EQ(pgToStoreError(pqxx::sql_error("x", "", "42501")).kind(), SessionStoreError::Kind::Database);
}

TEST(PgSessionLogic, MissingTablesAndASecondBrokerHaveClearErrors)
{
    EXPECT_TRUE(contains(SessionStoreError(SessionStoreError::Kind::MissingTables).what(), "apply sql/0001_mqtt_session.sql"));
    EXPECT_TRUE(contains(SessionStoreError(SessionStoreError::Kind::InUse).what(), "another broker uses this MQTT session database"));
}

TEST(PgSessionLogic, ADatabaseThatCannotBeReachedIsAnErrorWithoutSecrets)
{
    SessionDatabase Db;
    Db.Url = "postgres://dt:secret-pw@127.0.0.1:1/db";
    const auto Started = std::chrono::steady_clock::now();
    try
    {
        auto Opened = PgSessionStore::connect(Db, BrokerLimits{}, 0);
        FAIL() << "nothing listens on port 1";
    }
    catch (const SessionStoreError &Error)
    {
        const std::string Shown = Error.what();
        EXPECT_FALSE(contains(Shown, "secret-pw") || contains(Shown, "127.0.0.1")) << Shown;
    }
    EXPECT_LT(std::chrono::steady_clock::now() - Started, std::chrono::seconds(12));
}

TEST(PgSessionLogic, AnInvalidUrlIsReportedAsSuch)
{
    SessionDatabase Db;
    Db.Url = "not a url with secret-pw";
    try
    {
        auto Opened = PgSessionStore::connect(Db, BrokerLimits{}, 0);
        FAIL() << "an invalid URL must not connect";
    }
    catch (const SessionStoreError &Error)
    {
        EXPECT_EQ(Error.kind(), SessionStoreError::Kind::InvalidUrl) << Error.what();
        EXPECT_FALSE(contains(Error.what(), "secret-pw"));
    }
}

// --- the writer without a database ---

TEST(PgSessionLogic, TheWriterRetriesWithBackoffWhileTheDatabaseIsDownAndStopsWhenAborted)
{
    ScopedLogCapture Log;
    PgWriterQueue Queue;
    std::atomic<int> Attempts{0};
    PgBatchWriter Writer(Queue, [&Attempts]() -> std::unique_ptr<pqxx::connection> {
        ++Attempts;
        throw pqxx::broken_connection("connection to server at \"10.0.0.1\" failed: Connection refused secret-pw");
    });
    const std::vector<Op> Ops{Op{DeleteSession{1}}};
    std::atomic<bool> Applied{true};
    std::thread Thread([&] { Applied = Writer.apply(Ops); });
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    // attempts at 0, 200, 600 ms (the delay doubles: 200, 400, 800, ...)
    const int Seen = Attempts.load();
    EXPECT_GE(Seen, 3);
    EXPECT_LE(Seen, 4);
    Queue.abort();
    Thread.join();
    EXPECT_FALSE(Applied) << "an aborted writer reports that the batch was not applied";
    EXPECT_TRUE(Writer.failing());
    std::size_t Stalls = 0;
    for (const auto &Line : Log.lines())
    {
        if (contains(Line, "does not take the changes"))
            ++Stalls;
        EXPECT_FALSE(contains(Line, "secret-pw") || contains(Line, "10.0.0.1")) << Line;
    }
    EXPECT_EQ(Stalls, 1u) << "the stall is logged once per minute, not per attempt";
}

// --- review fixes ---

TEST(PgSessionLogic, ALocalizedFatalIsARefusalOfTheDatabase)
{
    using Kind = SessionStoreError::Kind;
    const PgConnectFailure German = pgClassifyConnectFailure(
        "connection to server at \"db\" (10.0.0.1), port 5432 failed: FATAL:  Passwort-Authentifizierung f\303\274r Benutzer \"secret-user\" fehlgeschlagen");
    EXPECT_EQ(German.Kind, Kind::Database);
    EXPECT_EQ(German.Detail, "SQLSTATE ?");
    const PgConnectFailure Other = pgClassifyConnectFailure("FATAL:  la base de donn\303\251es \"secret-db\" n'existe pas");
    EXPECT_EQ(Other.Kind, Kind::Database);
    EXPECT_FALSE(contains(Other.Detail, "secret"));
    // a server that shuts down is still a lost connection
    EXPECT_EQ(pgClassifyConnectFailure("FATAL:  terminating connection due to administrator command").Detail,
              "I/O error: connection closed");
}

TEST(PgSessionLogic, ATlsErrorIsRecognizedAfterTheSpecificOnes)
{
    using Kind = SessionStoreError::Kind;
    const PgConnectFailure Refused =
        pgClassifyConnectFailure("connection to server at \"pg-ssl.example\" (1.2.3.4), port 5432 failed: Connection refused");
    EXPECT_EQ(Refused.Detail, "I/O error: connection refused");
    EXPECT_EQ(pgClassifyConnectFailure("could not translate host name \"pg-tls.example\" to address: Unknown host").Detail,
              "I/O error: host not found");
    EXPECT_EQ(pgClassifyConnectFailure("connection to server at \"pg-ssl.example\", port 5432 failed: timeout expired").Kind,
              Kind::Timeout);
    EXPECT_EQ(pgClassifyConnectFailure("SSL error: certificate verify failed").Detail, "TLS error");
}

TEST(PgSessionLogic, TheLogOfAnErrorHasThePrimaryMessageOnly)
{
    EXPECT_EQ(pgPrimaryMessage("ERROR:  value too long for type character varying(10)\nDETAIL:  Key (client_id)=(secret-client)\n"),
              "value too long for type character varying(10)");
    EXPECT_EQ(pgPrimaryMessage("FEHLER:  ung\303\274ltiger Wert\nDETAIL:  secret"), "ung\303\274ltiger Wert");
    EXPECT_EQ(pgPrimaryMessage("no prefix: here\r\nsecond"), "no prefix: here");
    const pqxx::sql_error Error("ERROR:  duplicate key value violates unique constraint \"k\"\nDETAIL:  Key (client_id)=(secret-client) exists.\n",
                                "", "23505");
    const std::string Shown = pgDescribeError(Error, true);
    EXPECT_EQ(Shown, "SQLSTATE 23505: duplicate key value violates unique constraint \"k\"");
    EXPECT_FALSE(contains(Shown, "secret-client"));
}

TEST(PgSessionLogic, MalformedUrlsAreInvalidWithoutTheirTextInTheError)
{
    for (const char *Url : {"", "not a url with secret-pw", "postgres://user:secret-pw@host/db?bad%zzparam=1", "postgresql://user:secret-pw@[::1/db",
                            "host=h user=u password='secret-pw"})
    {
        SessionDatabase Db;
        Db.Url = Url;
        try
        {
            auto Connection = pgOpenConnection(Db, std::chrono::seconds(1));
            FAIL() << "must not connect: " << Url;
        }
        catch (const SessionStoreError &Error)
        {
            EXPECT_EQ(Error.kind(), SessionStoreError::Kind::InvalidUrl) << Url;
            EXPECT_FALSE(contains(Error.what(), "secret-pw")) << Error.what();
            EXPECT_EQ(std::string(Error.what()), "the session database URL is not a valid PostgreSQL URL");
        }
        catch (const std::exception &Error)
        {
            ADD_FAILURE() << "unexpected exception for " << Url << ": " << pgDescribeError(Error, false);
        }
    }
}

TEST(PgSessionLogic, TheKeywordsOfAUrlAreFoundByTheirNameNotBySubstring)
{
    const auto Keys = pgUrlKeys("postgres://u:pw@keepalives.example:5432/tcp_user_timeout?keepalives_idle=5&application_name=x");
    EXPECT_TRUE(Keys.contains("keepalives_idle"));
    EXPECT_TRUE(Keys.contains("application_name"));
    EXPECT_TRUE(Keys.contains("host"));
    EXPECT_FALSE(Keys.contains("keepalives")) << "the host name and the database name are not parameters";
    EXPECT_FALSE(Keys.contains("tcp_user_timeout"));
    EXPECT_TRUE(pgUrlKeys("host=h keepalives=0").contains("keepalives"));
}

TEST(PgSessionLogic, AClass22ErrorOfOpeningAConnectionIsRetriedNotSkipped)
{
    ScopedLogCapture Log;
    PgWriterQueue Queue;
    std::atomic<int> Attempts{0};
    PgBatchWriter Writer(Queue, [&Attempts]() -> std::unique_ptr<pqxx::connection> {
        ++Attempts;
        throw pqxx::sql_error("ERROR:  invalid byte sequence\nDETAIL:  secret-detail\n", "", "22021");
    });
    const std::vector<Op> Ops{Op{DeleteSession{1}}};
    std::atomic<bool> Applied{true};
    std::thread Thread([&] { Applied = Writer.apply(Ops); });
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_GE(Attempts.load(), 2) << "opening is retried";
    Queue.abort();
    Thread.join();
    EXPECT_FALSE(Applied) << "not skipped as a data error";
    for (const auto &Line : Log.lines())
    {
        EXPECT_FALSE(contains(Line, "refused a batch")) << Line;
        EXPECT_FALSE(contains(Line, "secret-detail")) << Line;
    }
}
