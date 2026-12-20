// The PostgreSQL session store against a real database. Port of DTServerRust/src/broker/persist/db_tests.rs.
//
// Runs only when DT_TEST_DATABASE_URL is set (a database in which the test user may create schemas); otherwise every
// test prints a "SKIPPED ..." line and is reported as skipped. Each test uses its own schema (`dt_test_<random>`,
// selected through the search_path of the connections), which is dropped at the end, also when the test fails. The URL
// is never printed.
//
// NOTE: written without a PostgreSQL available (the author could not run these tests): the statements and the checks
// were reviewed by reading only.

#include <gtest/gtest.h>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Broker/PgSessionLogic.h"
#include "Broker/PgSessionStore.h"
#include "Broker/PgSessionWriter.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace std::chrono_literals;

namespace
{
    std::string environment(const char *Name)
    {
#ifdef _WIN32
        char *Value = nullptr;
        std::size_t Length = 0;
        if (_dupenv_s(&Value, &Length, Name) != 0 || Value == nullptr)
            return {};
        std::string Result(Value);
        std::free(Value);
        return Result;
#else
        const char *Value = std::getenv(Name);
        return Value == nullptr ? std::string() : std::string(Value);
#endif
    }

    /** One schema of the test database, dropped in the destructor. */
    class TestDb
    {
    public:
        /** nullptr (and a message) when DT_TEST_DATABASE_URL is not set. */
        static std::unique_ptr<TestDb> create(const std::string &Test)
        {
            const std::string Url = environment("DT_TEST_DATABASE_URL");
            if (Url.empty())
            {
                std::cerr << "SKIPPED " << Test << ": DT_TEST_DATABASE_URL is not set (no PostgreSQL available)" << std::endl;
                return nullptr;
            }
            std::random_device Random;
            std::ostringstream Name;
            Name << "dt_test_" << std::hex << std::setfill('0');
            for (int I = 0; I < 4; ++I)
                Name << std::setw(8) << Random();
            std::unique_ptr<TestDb> Db(new TestDb(Url, Name.str()));
            // the name consists of a fixed prefix and hex digits only
            pqxx::connection Admin{Db->Url};
            pqxx::nontransaction Tx(Admin);
            (void)Tx.exec("CREATE SCHEMA " + Db->Schema);
            return Db;
        }

        ~TestDb()
        {
            try
            {
                pqxx::connection Admin{Url};
                pqxx::nontransaction Tx(Admin);
                (void)Tx.exec("DROP SCHEMA IF EXISTS " + Schema + " CASCADE");
            }
            catch (...)
            {
            }
        }

        TestDb(const TestDb &) = delete;
        TestDb &operator=(const TestDb &) = delete;

        SessionDatabase database() const
        {
            SessionDatabase Db;
            Db.Url = Url;
            Db.Schema = Schema;
            return Db;
        }

        /** A connection of the test itself (another connection than the ones of the store). */
        std::unique_ptr<pqxx::connection> connection() const { return pgOpenConnection(database(), 10s); }

        /**
         * Opens the store. The advisory lock of a store that was shut down a moment ago goes with its connection, and the
         * server may need a few milliseconds to notice that it is closed: try again for a short while.
         */
        PgSessionStore::Opened openAt(std::int64_t NowMs, const BrokerLimits &Limits) const
        {
            for (int Attempts = 0;; ++Attempts)
            {
                try
                {
                    return PgSessionStore::connect(database(), Limits, NowMs);
                }
                catch (const SessionStoreError &Error)
                {
                    if (Error.kind() != SessionStoreError::Kind::InUse || Attempts >= 50)
                        throw;
                    std::this_thread::sleep_for(100ms);
                }
            }
        }

        std::unique_ptr<PgSessionStore> open() const { return openAt(0, BrokerLimits{}).Store; }

        const std::string Url;
        const std::string Schema;

    private:
        TestDb(std::string Url, std::string Schema) : Url(std::move(Url)), Schema(std::move(Schema)) {}
    };

    /** An io_context that runs on a thread of its own (the executor of the barriers). Declare it before the store. */
    struct IoThread
    {
        boost::asio::io_context Context;
        boost::asio::executor_work_guard<boost::asio::io_context::executor_type> Guard{Context.get_executor()};
        std::thread Thread{[this] { Context.run(); }};

        ~IoThread()
        {
            Guard.reset();
            Thread.join();
        }

        boost::asio::any_io_executor executor() { return Context.get_executor(); }
    };

    /** Waits until everything submitted so far is stored. */
    void flush(PgSessionStore &Store, IoThread &Io)
    {
        auto Result = std::make_shared<std::promise<bool>>();
        auto Future = Result->get_future();
        Store.barrier(Io.executor(), BarrierHandler([Result](bool Durable) { Result->set_value(Durable); }));
        ASSERT_EQ(Future.wait_for(10s), std::future_status::ready) << "the barrier ran in time";
        EXPECT_TRUE(Future.get()) << "the barrier was durable";
    }

    pqxx::result query(pqxx::connection &Connection, const std::string &Sql, const pqxx::params &Parameters = {})
    {
        pqxx::nontransaction Tx(Connection);
        return Tx.exec(Sql, Parameters);
    }

    template <typename T> T scalar(pqxx::connection &Connection, const std::string &Sql, const pqxx::params &Parameters = {})
    {
        return query(Connection, Sql, Parameters).one_field().as<T>();
    }

    std::int64_t count(pqxx::connection &Connection, const std::string &Table, std::int64_t Session)
    {
        return scalar<std::int64_t>(Connection, "SELECT count(*) FROM " + Table + " WHERE session_id = $1", pqxx::params{Session});
    }

    std::int64_t countAll(pqxx::connection &Connection, const std::string &Table)
    {
        return scalar<std::int64_t>(Connection, "SELECT count(*) FROM " + Table);
    }

    void execute(pqxx::connection &Connection, const std::string &Sql)
    {
        (void)query(Connection, Sql);
    }

    const char *const Tables[] = {"mqtt_session", "mqtt_subscription", "mqtt_outbound", "mqtt_inbound_qos2"};

    StoredEntry entry(std::uint64_t Seq, std::uint16_t PacketId, QoS Level, bool Pubrec, Origin From,
                      std::vector<std::uint8_t> Payload)
    {
        StoredEntry Stored;
        Stored.Seq = Seq;
        Stored.PacketId = PacketId;
        Stored.EntryQos = Level;
        Stored.PubrecReceived = Pubrec;
        Stored.EntryOrigin = From;
        Stored.Topic = makeTopic("t/" + std::to_string(Seq));
        Stored.Payload = Bytes(std::move(Payload));
        Stored.ReceivedAtMs = 1000 + static_cast<std::int64_t>(Seq);
        return Stored;
    }

    SessionSnapshot session(SessionId Id, const std::string &ClientId)
    {
        SessionSnapshot Session;
        Session.Id = Id;
        Session.ClientId = ClientId;
        Session.Username = "user";
        Session.Version = ProtocolVersion::V5;
        Session.ExpirySeconds = 100;
        Session.Subscriptions = {StoredSubscription{"a/#", QoS::AtLeastOnce, false}, StoredSubscription{"b", QoS::ExactlyOnce, true}};
        Session.Outbound = {entry(1, 1, QoS::AtLeastOnce, false, Origin::Client, {'o', 'n', 'e'}),
                            entry(2, 2, QoS::ExactlyOnce, true, Origin::Server, {0, 255, 0})};
        Session.InboundQos2 = {7};
        return Session;
    }

    SessionSnapshot bare(SessionId Id, const std::string &ClientId)
    {
        SessionSnapshot Session = session(Id, ClientId);
        Session.Subscriptions.clear();
        Session.Outbound.clear();
        Session.InboundQos2.clear();
        return Session;
    }

    std::vector<std::uint8_t> octets(const pqxx::bytes &Bytes)
    {
        std::vector<std::uint8_t> Result;
        for (std::byte Byte : Bytes)
            Result.push_back(static_cast<std::uint8_t>(Byte));
        return Result;
    }

    /** Values handed from the io thread to the test thread. */
    template <typename T> class Channel
    {
    public:
        void send(T Value)
        {
            {
                std::lock_guard Lock(Mutex);
                Values.push_back(std::move(Value));
            }
            Cv.notify_all();
        }

        std::optional<T> receive(std::chrono::seconds Timeout)
        {
            std::unique_lock Lock(Mutex);
            if (!Cv.wait_for(Lock, Timeout, [this] { return !Values.empty(); }))
                return std::nullopt;
            T Value = std::move(Values.front());
            Values.pop_front();
            return Value;
        }

    private:
        std::mutex Mutex;
        std::condition_variable Cv;
        std::deque<T> Values;
    };
}

/** Starts a test that needs a database: `Db` is the schema of the test, or the test is skipped. */
#define REQUIRE_DATABASE(Db, Name)                                                          \
    auto Db = TestDb::create(Name);                                                         \
    if (!Db)                                                                                \
        GTEST_SKIP() << "SKIPPED " << Name << ": DT_TEST_DATABASE_URL is not set";

TEST(PgSessionStoreDb, EveryOpKindIsAppliedAndReadBack)
{
    REQUIRE_DATABASE(Db, "EveryOpKindIsAppliedAndReadBack");
    IoThread Io;
    auto Check = Db->connection();
    auto Store = Db->open();
    const SessionSnapshot Full = session(1, "c1");

    Store->submit(PutSession{Full});
    flush(*Store, Io);
    auto Rows = query(*Check, "SELECT session_id, client_id, username, protocol, expiry_s, disconnected_at_ms FROM mqtt_session");
    ASSERT_EQ(Rows.size(), 1u);
    EXPECT_EQ(Rows[0][0].as<std::int64_t>(), 1);
    EXPECT_EQ(Rows[0][1].as<std::string>(), "c1");
    EXPECT_EQ(Rows[0][2].as<std::optional<std::string>>(), std::optional<std::string>("user"));
    EXPECT_EQ(Rows[0][3].as<std::int16_t>(), 5);
    EXPECT_EQ(Rows[0][4].as<std::int64_t>(), 100);
    EXPECT_EQ(Rows[0][5].as<std::optional<std::int64_t>>(), std::nullopt);
    EXPECT_EQ(count(*Check, "mqtt_subscription", 1), 2);
    EXPECT_EQ(count(*Check, "mqtt_outbound", 1), 2);
    EXPECT_EQ(count(*Check, "mqtt_inbound_qos2", 1), 1);
    auto Out = query(*Check,
                     "SELECT packet_id, qos, pubrec_received, origin, topic, payload, received_at_ms "
                     "FROM mqtt_outbound WHERE seq = 2");
    ASSERT_EQ(Out.size(), 1u);
    EXPECT_EQ(Out[0][0].as<std::int32_t>(), 2);
    EXPECT_EQ(Out[0][1].as<std::int16_t>(), 2);
    EXPECT_TRUE(Out[0][2].as<bool>());
    EXPECT_EQ(Out[0][3].as<std::int16_t>(), 1);
    EXPECT_EQ(Out[0][4].as<std::string>(), "t/2");
    EXPECT_EQ(octets(Out[0][5].as<pqxx::bytes>()), (std::vector<std::uint8_t>{0, 255, 0}));
    EXPECT_EQ(Out[0][6].as<std::int64_t>(), 1002);

    Store->submit(UpdateSession{1, 50, 123});
    Store->submit(SetSubscription{1, "a/#", QoS::ExactlyOnce, true});
    Store->submit(SetSubscription{1, "c", QoS::AtMostOnce, false});
    Store->submit(RemoveSubscription{1, "b"});
    Store->submit(Enqueue{1, entry(3, 3, QoS::AtLeastOnce, false, Origin::Client, {'t', 'h', 'r', 'e', 'e'})});
    Store->submit(OutboundPubrec{1, 1});
    Store->submit(DeleteOutbound{1, 2});
    Store->submit(AddInbound{1, 8});
    Store->submit(RemoveInbound{1, 7});
    flush(*Store, Io);

    auto Updated = query(*Check, "SELECT expiry_s, disconnected_at_ms FROM mqtt_session");
    ASSERT_EQ(Updated.size(), 1u);
    EXPECT_EQ(Updated[0][0].as<std::int64_t>(), 50);
    EXPECT_EQ(Updated[0][1].as<std::optional<std::int64_t>>(), std::optional<std::int64_t>(123));
    auto Subs = query(*Check, "SELECT filter, qos, no_local FROM mqtt_subscription ORDER BY filter");
    ASSERT_EQ(Subs.size(), 2u);
    EXPECT_EQ(Subs[0][0].as<std::string>(), "a/#");
    EXPECT_EQ(Subs[0][1].as<std::int16_t>(), 2);
    EXPECT_TRUE(Subs[0][2].as<bool>());
    EXPECT_EQ(Subs[1][0].as<std::string>(), "c");
    EXPECT_EQ(Subs[1][1].as<std::int16_t>(), 0);
    EXPECT_FALSE(Subs[1][2].as<bool>());
    auto Queue = query(*Check, "SELECT seq, pubrec_received FROM mqtt_outbound ORDER BY seq");
    ASSERT_EQ(Queue.size(), 2u);
    EXPECT_EQ(Queue[0][0].as<std::int64_t>(), 1);
    EXPECT_TRUE(Queue[0][1].as<bool>());
    EXPECT_EQ(Queue[1][0].as<std::int64_t>(), 3);
    EXPECT_FALSE(Queue[1][1].as<bool>());
    auto Inbound = query(*Check, "SELECT packet_id FROM mqtt_inbound_qos2");
    ASSERT_EQ(Inbound.size(), 1u);
    EXPECT_EQ(Inbound[0][0].as<std::int32_t>(), 8);

    // what is stored comes back as the same snapshot (the broker stamps the connect time)
    Store->shutdown(5s);
    auto Reopened = Db->openAt(500, BrokerLimits{});
    ASSERT_EQ(Reopened.Sessions.size(), 1u);
    const SessionSnapshot &Loaded = Reopened.Sessions[0];
    EXPECT_EQ(Loaded.Id, 1u);
    EXPECT_EQ(Loaded.ClientId, "c1");
    EXPECT_EQ(Loaded.Version, ProtocolVersion::V5);
    EXPECT_EQ(Loaded.ExpirySeconds, 50u);
    EXPECT_EQ(Loaded.DisconnectedAtMs, std::optional<std::int64_t>(123));
    EXPECT_EQ(Loaded.Subscriptions, (std::vector<StoredSubscription>{{"a/#", QoS::ExactlyOnce, true}, {"c", QoS::AtMostOnce, false}}));
    ASSERT_EQ(Loaded.Outbound.size(), 2u);
    EXPECT_EQ(Loaded.Outbound[0].Seq, 1u);
    EXPECT_EQ(Loaded.Outbound[1].Seq, 3u);
    EXPECT_TRUE(Loaded.Outbound[0].PubrecReceived);
    EXPECT_EQ(Loaded.Outbound[1].Payload.view(), "three");
    EXPECT_EQ(Loaded.InboundQos2, (std::vector<std::uint16_t>{8}));

    Store = std::move(Reopened.Store);
    Store->submit(DeleteSession{1});
    flush(*Store, Io);
    for (const char *Table : Tables)
        EXPECT_EQ(countAll(*Check, Table), 0) << Table << " (the children go with the session)";
    Store->shutdown(5s);
}

TEST(PgSessionStoreDb, OpsForAMissingSessionAreHarmless)
{
    REQUIRE_DATABASE(Db, "OpsForAMissingSessionAreHarmless");
    IoThread Io;
    auto Check = Db->connection();
    auto Store = Db->open();
    // the batch must succeed as a whole: no foreign key violation, no error from an update that matches nothing
    const SessionId Gone = 99;
    std::vector<Op> Ops;
    Ops.emplace_back(UpdateSession{Gone, 1, 1});
    Ops.emplace_back(SetSubscription{Gone, "f", QoS::AtLeastOnce, false});
    Ops.emplace_back(RemoveSubscription{Gone, "f"});
    Ops.emplace_back(Enqueue{Gone, entry(1, 1, QoS::AtLeastOnce, false, Origin::Client, {'x'})});
    Ops.emplace_back(OutboundPubrec{Gone, 1});
    Ops.emplace_back(DeleteOutbound{Gone, 1});
    Ops.emplace_back(AddInbound{Gone, 1});
    Ops.emplace_back(RemoveInbound{Gone, 1});
    Ops.emplace_back(DeleteSession{Gone});
    EXPECT_NO_THROW(pgRunBatch(*Check, Ops)) << "ops for a missing session do not fail";
    for (const char *Table : Tables)
        EXPECT_EQ(countAll(*Check, Table), 0) << Table;
    // the same through the store, with a real session in the same batch
    for (const Op &Change : Ops)
        Store->submit(Change);
    Store->submit(PutSession{session(1, "c1")});
    Store->submit(DeleteOutbound{1, 77});
    flush(*Store, Io);
    EXPECT_EQ(count(*Check, "mqtt_session", 1), 1);
    EXPECT_EQ(count(*Check, "mqtt_outbound", 1), 2);
    // a dropped Enqueue followed by its DeleteOutbound is harmless: the delete finds nothing
    Store->submit(DeleteOutbound{1, 5});
    flush(*Store, Io);
    EXPECT_EQ(count(*Check, "mqtt_outbound", 1), 2);
    Store->shutdown(5s);
}

TEST(PgSessionStoreDb, APutSessionReplacesAnOlderSessionWithTheSameClientIdOrId)
{
    REQUIRE_DATABASE(Db, "APutSessionReplacesAnOlderSession");
    IoThread Io;
    auto Check = Db->connection();
    auto Store = Db->open();
    Store->submit(PutSession{session(1, "same")});
    Store->submit(PutSession{session(2, "other")});
    flush(*Store, Io);
    // same client id, new session id: the old session and its children are gone
    SessionSnapshot Newer = session(3, "same");
    Newer.Subscriptions = {StoredSubscription{"x", QoS::AtMostOnce, false}};
    Newer.Outbound.clear();
    Newer.InboundQos2.clear();
    Store->submit(PutSession{Newer});
    flush(*Store, Io);
    EXPECT_EQ(count(*Check, "mqtt_session", 1), 0);
    EXPECT_EQ(count(*Check, "mqtt_subscription", 1), 0);
    EXPECT_EQ(count(*Check, "mqtt_outbound", 1), 0);
    EXPECT_EQ(count(*Check, "mqtt_subscription", 3), 1);
    EXPECT_EQ(count(*Check, "mqtt_outbound", 3), 0);
    EXPECT_EQ(count(*Check, "mqtt_session", 2), 1);
    // same session id, new client id
    SessionSnapshot Again = session(2, "renamed");
    Again.Subscriptions.resize(1);
    Store->submit(PutSession{Again});
    flush(*Store, Io);
    EXPECT_EQ(scalar<std::string>(*Check, "SELECT client_id FROM mqtt_session WHERE session_id = 2"), "renamed");
    EXPECT_EQ(count(*Check, "mqtt_subscription", 2), 1);
    Store->shutdown(5s);
}

TEST(PgSessionStoreDb, BarriersRunInOrderAndOnlyAfterTheEarlierOpsAreVisible)
{
    REQUIRE_DATABASE(Db, "BarriersRunInOrder");
    IoThread Io;
    auto Check = Db->connection();
    auto Store = Db->open();
    Channel<std::int64_t> Done;
    // more than one batch (BatchSize items)
    const std::int64_t N = 400;
    for (std::int64_t I = 1; I <= N; ++I)
    {
        Store->submit(PutSession{bare(static_cast<SessionId>(I), "c" + std::to_string(I))});
        Store->barrier(Io.executor(), BarrierHandler([&Done, I](bool Durable) {
                           if (Durable)
                               Done.send(I);
                           else
                               Done.send(-I);
                       }));
    }
    for (std::int64_t Expected = 1; Expected <= N; ++Expected)
    {
        auto Got = Done.receive(20s);
        ASSERT_TRUE(Got.has_value()) << "barrier in time";
        ASSERT_EQ(*Got, Expected) << "barriers run in the order of their submission";
        // another connection sees the session: it is committed
        ASSERT_EQ(count(*Check, "mqtt_session", Expected), 1) << "session " << Expected;
    }
    // a barrier without ops runs as well
    flush(*Store, Io);
    Store->shutdown(5s);
}

TEST(PgSessionStoreDb, ConnectLoadsWhatWasStoredDropsExpiredSessionsAndStampsTheRest)
{
    REQUIRE_DATABASE(Db, "ConnectLoadsExpiresAndStamps");
    IoThread Io;
    auto Check = Db->connection();
    BrokerLimits Limits;
    Limits.SessionExpiryMaxSeconds = 100;
    const std::int64_t Now = 100'000;
    auto Store = Db->open();
    auto With = [](SessionId Id, const std::string &Name, std::uint32_t ExpirySeconds, std::optional<std::int64_t> DisconnectedAtMs) {
        SessionSnapshot Session = session(Id, Name);
        Session.ExpirySeconds = ExpirySeconds;
        Session.DisconnectedAtMs = DisconnectedAtMs;
        return Session;
    };
    Store->submit(PutSession{With(1, "connected", 100, std::nullopt)});
    // expired: 1_000 + 10 s <= now
    Store->submit(PutSession{With(2, "expired", 10, 1'000)});
    // not expired: 99_000 + 100 s > now; its queue is stored out of order and has to come back ordered
    SessionSnapshot Offline = With(3, "offline", 100, 99'000);
    Offline.Outbound = {entry(5, 5, QoS::AtLeastOnce, false, Origin::Client, {'b'}),
                        entry(2, 2, QoS::ExactlyOnce, true, Origin::Server, {'a'})};
    Store->submit(PutSession{Offline});
    // stored with a longer expiry than the limit allows: counted with the limit, so exactly due now
    Store->submit(PutSession{With(4, "capped", 1'000'000, 0)});
    flush(*Store, Io);
    Store->shutdown(5s);

    auto Opened = Db->openAt(Now, Limits);
    auto &Loaded = Opened.Sessions;
    std::vector<SessionId> Ids;
    for (const auto &Session : Loaded)
        Ids.push_back(Session.Id);
    ASSERT_EQ(Ids, (std::vector<SessionId>{1, 3}));
    EXPECT_EQ(Loaded[0].DisconnectedAtMs, std::optional<std::int64_t>(Now)) << "stamped at the start";
    EXPECT_EQ(Loaded[1].DisconnectedAtMs, std::optional<std::int64_t>(99'000));
    EXPECT_EQ(Loaded[1].Subscriptions.size(), 2u);
    std::vector<std::uint64_t> Seqs;
    for (const auto &Stored : Loaded[1].Outbound)
        Seqs.push_back(Stored.Seq);
    EXPECT_EQ(Seqs, (std::vector<std::uint64_t>{2, 5})) << "in queue order";
    EXPECT_EQ(Loaded[1].InboundQos2, (std::vector<std::uint16_t>{7}));
    // loaded sessions are not cut back: the expiry stays as stored
    EXPECT_EQ(Loaded[0].ExpirySeconds, 100u);
    EXPECT_EQ(count(*Check, "mqtt_session", 2), 0);
    EXPECT_EQ(count(*Check, "mqtt_subscription", 2), 0);
    EXPECT_EQ(scalar<std::optional<std::int64_t>>(*Check, "SELECT disconnected_at_ms FROM mqtt_session WHERE session_id = 1"),
              std::optional<std::int64_t>(Now));
    Opened.Store->shutdown(5s);

    // opening again is idempotent (the schema exists) and finds the same two
    auto Again = Db->openAt(Now, Limits);
    EXPECT_EQ(Again.Sessions.size(), 2u);
    Again.Store->shutdown(5s);
}

TEST(PgSessionStoreDb, RowsThatCannotBeUnderstoodDoNotKeepTheStoreFromStarting)
{
    REQUIRE_DATABASE(Db, "RowsThatCannotBeUnderstood");
    IoThread Io;
    auto Check = Db->connection();
    auto Store = Db->open();
    Store->submit(PutSession{session(1, "good")});
    Store->submit(PutSession{session(2, "bad-protocol")});
    flush(*Store, Io);
    Store->shutdown(5s);
    execute(*Check, "UPDATE mqtt_session SET protocol = 9 WHERE session_id = 2");
    execute(*Check, "UPDATE mqtt_outbound SET qos = 7 WHERE session_id = 1 AND seq = 1");
    execute(*Check, "UPDATE mqtt_subscription SET qos = 5 WHERE session_id = 1 AND filter = 'b'");
    auto Opened = Db->openAt(0, BrokerLimits{});
    ASSERT_EQ(Opened.Sessions.size(), 1u);
    EXPECT_EQ(Opened.Sessions[0].Subscriptions.size(), 1u);
    EXPECT_EQ(Opened.Sessions[0].Outbound.size(), 1u);
    Opened.Store->shutdown(5s);
}

TEST(PgSessionStoreDb, AChangeTheDatabaseRefusesIsSkippedAndTheRestIsApplied)
{
    REQUIRE_DATABASE(Db, "AChangeTheDatabaseRefusesIsSkipped");
    IoThread Io;
    auto Check = Db->connection();
    auto Store = Db->open();
    // a writer of the test, so that the ops are guaranteed to form one batch
    PgWriterQueue Queue;
    PgBatchWriter Writer(Queue, [&Db] { return Db->connection(); });
    StoredEntry Bad = entry(1, 1, QoS::AtLeastOnce, false, Origin::Client, {'x'});
    // PostgreSQL text cannot hold a NUL: the change is refused (here before it is sent, with the SQLSTATE of the server)
    Bad.Topic = makeTopic(std::string_view("a\0b", 3));
    SessionSnapshot First = session(1, "c1");
    First.Outbound.clear();
    SessionSnapshot Second = session(2, "c2");
    Second.Outbound.clear();
    std::vector<Op> Ops;
    Ops.emplace_back(PutSession{First});
    Ops.emplace_back(Enqueue{1, Bad});
    Ops.emplace_back(Enqueue{1, entry(2, 2, QoS::AtLeastOnce, false, Origin::Client, {'f', 'i', 'n', 'e'})});
    Ops.emplace_back(PutSession{Second});
    EXPECT_ANY_THROW(pgRunBatch(*Check, Ops)) << "the batch as a whole is refused";
    EXPECT_EQ(count(*Check, "mqtt_session", 1), 0) << "and rolled back";
    EXPECT_TRUE(Writer.apply(Ops));
    EXPECT_EQ(count(*Check, "mqtt_session", 1), 1);
    EXPECT_EQ(count(*Check, "mqtt_session", 2), 1);
    auto Seqs = query(*Check, "SELECT seq FROM mqtt_outbound");
    ASSERT_EQ(Seqs.size(), 1u);
    EXPECT_EQ(Seqs[0][0].as<std::int64_t>(), 2);
    EXPECT_FALSE(Writer.failing()) << "a refused change is not a connection problem";

    // through the store: the barrier behind the bad op still runs
    StoredEntry Bad2 = entry(9, 9, QoS::AtLeastOnce, false, Origin::Client, {'x'});
    Bad2.Topic = makeTopic(std::string_view("x\0y", 3));
    Store->submit(Enqueue{1, Bad2});
    Store->submit(PutSession{session(3, "c3")});
    flush(*Store, Io);
    EXPECT_EQ(count(*Check, "mqtt_session", 3), 1);
    Store->shutdown(5s);
}

TEST(PgSessionStoreDb, ShutdownStoresWhatWasSubmittedAndTheStoreThenDoesNothing)
{
    REQUIRE_DATABASE(Db, "ShutdownStoresWhatWasSubmitted");
    IoThread Io;
    auto Check = Db->connection();
    auto Store = Db->open();
    for (SessionId Id = 1; Id <= 50; ++Id)
        Store->submit(PutSession{session(Id, "c" + std::to_string(Id))});
    Store->shutdown(10s);
    EXPECT_EQ(countAll(*Check, "mqtt_session"), 50);
    EXPECT_EQ(Store->queued(), 0u);

    // afterwards nothing is accepted: no op, and a barrier completes with false (Rust drops it unrun)
    auto Result = std::make_shared<std::promise<bool>>();
    auto Future = Result->get_future();
    Store->submit(DeleteSession{1});
    Store->barrier(Io.executor(), BarrierHandler([Result](bool Durable) { Result->set_value(Durable); }));
    ASSERT_EQ(Future.wait_for(5s), std::future_status::ready);
    EXPECT_FALSE(Future.get());
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(count(*Check, "mqtt_session", 1), 1);
    // and a second shutdown returns at once
    const auto Start = std::chrono::steady_clock::now();
    Store->shutdown(1s);
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 500ms);
}

TEST(PgSessionStoreDb, OnlyOneBrokerCanUseASchemaAtATime)
{
    REQUIRE_DATABASE(Db, "OnlyOneBrokerCanUseASchemaAtATime");
    auto Other = TestDb::create("OnlyOneBrokerCanUseASchemaAtATime (other schema)");
    ASSERT_NE(Other, nullptr);
    IoThread Io;
    auto First = Db->open();
    try
    {
        auto Second = PgSessionStore::connect(Db->database(), BrokerLimits{}, 0);
        FAIL() << "a second store got the same schema";
    }
    catch (const SessionStoreError &Error)
    {
        EXPECT_EQ(Error.kind(), SessionStoreError::Kind::InUse) << Error.what();
    }
    // the failed attempt left nothing behind that blocks the first one
    flush(*First, Io);
    // another schema is another database for the broker
    auto Elsewhere = Other->open();
    Elsewhere->shutdown(5s);
    // the lock goes with the store
    First->shutdown(5s);
    auto Again = Db->open();
    Again->shutdown(5s);
}

TEST(PgSessionStoreDb, ExistingTablesAreNotCreatedAgain)
{
    REQUIRE_DATABASE(Db, "ExistingTablesAreNotCreatedAgain");
    auto Check = Db->connection();
    auto Store = Db->open();
    Store->shutdown(5s);
    // with all tables in place the start runs no DDL (so a role without CREATE can start the broker). The DDL path takes
    // the advisory lock SchemaLock first: while another session holds that lock, a start that would create something
    // blocks, and one that finds everything in place does not.
    EXPECT_TRUE(scalar<bool>(*Check, PgSql::TablesExist));
    auto Blocker = Db->connection();
    execute(*Blocker, "SELECT pg_advisory_lock(" + std::to_string(PgSql::SchemaLockKey) + ")");
    const auto Start = std::chrono::steady_clock::now();
    auto Opened = Db->open();
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 10s) << "a start that has nothing to create does not wait for the schema lock";
    Opened->shutdown(5s);
    execute(*Blocker, "SELECT pg_advisory_unlock(" + std::to_string(PgSql::SchemaLockKey) + ")");
    Blocker.reset();
    execute(*Check, "DROP TABLE mqtt_inbound_qos2");
    EXPECT_FALSE(scalar<bool>(*Check, PgSql::TablesExist));
    // one missing table: the next start creates it (the others stay as they are)
    auto Again = Db->open();
    EXPECT_TRUE(scalar<bool>(*Check, PgSql::TablesExist));
    Again->shutdown(5s);
}

/**
 * A wrong password is refused with the SQLSTATE only (needs a server that checks passwords and a URL of the form
 * `postgres://user:password@host/db`; otherwise the test says so and is skipped).
 */
TEST(PgSessionStoreDb, ARefusedLoginIsReportedByItsSqlstateWithoutSecrets)
{
    REQUIRE_DATABASE(Db, "ARefusedLoginIsReportedByItsSqlstate");
    const auto SchemeEnd = Db->Url.find("://");
    const auto At = SchemeEnd == std::string::npos ? std::string::npos : Db->Url.find('@', SchemeEnd + 3);
    const auto Colon = SchemeEnd == std::string::npos ? std::string::npos : Db->Url.find(':', SchemeEnd + 3);
    if (At == std::string::npos || Colon == std::string::npos || Colon > At)
        GTEST_SKIP() << "SKIPPED ARefusedLoginIsReportedByItsSqlstate: DT_TEST_DATABASE_URL has no user:password@ part";
    SessionDatabase Database;
    Database.Url = Db->Url.substr(0, Colon) + ":wrong-secret-pw" + Db->Url.substr(At);
    Database.Schema = Db->Schema;
    try
    {
        auto Opened = PgSessionStore::connect(Database, BrokerLimits{}, 0);
        // trust authentication: every password is accepted, nothing to check
        Opened.Store->shutdown(5s);
        GTEST_SKIP() << "SKIPPED ARefusedLoginIsReportedByItsSqlstate: the server does not check passwords (trust authentication)";
    }
    catch (const SessionStoreError &Error)
    {
        const std::string Text = Error.what();
        EXPECT_EQ(Error.kind(), SessionStoreError::Kind::Database) << Text;
        EXPECT_TRUE(Text.find("28P01") != std::string::npos || Text.find("28000") != std::string::npos) << Text;
        EXPECT_EQ(Text.find("wrong-secret-pw"), std::string::npos) << Text;
    }
}

// Not in the Rust tests: values the other tests do not cover.
TEST(PgSessionStoreDb, AnEmptyPayloadAndUtf8TextRoundTrip)
{
    REQUIRE_DATABASE(Db, "AnEmptyPayloadAndUtf8TextRoundTrip");
    IoThread Io;
    auto Store = Db->open();
    SessionSnapshot Session = bare(1, "c\xC3\xA4\xC3\xB6-client");
    StoredEntry Empty = entry(1, 1, QoS::AtLeastOnce, false, Origin::Client, {});
    Empty.Topic = makeTopic("t/\xC3\xBC/\xE2\x82\xAC");
    StoredEntry Binary = entry(2, 2, QoS::AtLeastOnce, false, Origin::Server, std::vector<std::uint8_t>(100'000, 0));
    Session.Outbound = {Empty, Binary};
    Session.Username = std::nullopt;
    Store->submit(PutSession{Session});
    flush(*Store, Io);
    Store->shutdown(5s);
    auto Opened = Db->openAt(0, BrokerLimits{});
    ASSERT_EQ(Opened.Sessions.size(), 1u);
    EXPECT_EQ(Opened.Sessions[0].ClientId, Session.ClientId);
    EXPECT_FALSE(Opened.Sessions[0].Username.has_value());
    ASSERT_EQ(Opened.Sessions[0].Outbound.size(), 2u);
    EXPECT_EQ(Opened.Sessions[0].Outbound[0], Empty);
    EXPECT_EQ(Opened.Sessions[0].Outbound[1], Binary);
    Opened.Store->shutdown(5s);
}
