// MQTT sessions that survive a restart of the broker: the whole broker against a real PostgreSQL. Port of
// DTServerRust/tests/session_db.rs (the tests of the individual operations are in tests/Broker/TestPgSessionStore.cpp).
//
// Runs only when DT_TEST_DATABASE_URL is set (a database in which the test user may create schemas); otherwise every test that
// needs the database prints a "SKIPPED ..." line and is reported as skipped. The two tests at the end need no database.
// Each test uses its own schema (`dt_test_<random>`, selected through the search_path), which the broker fills (it applies
// sql/0001_mqtt_session.sql itself) and which is dropped at the end, also when the test fails. The URL is never printed.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "Broker/PgSessionStore.h"
#include "Broker/PgSessionWriter.h"
#include "Server/ServerTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::Testing;
using namespace std::chrono_literals;
using DIGITAL_TWIN_SERVER::ServerTest::environment;

namespace
{
    constexpr std::chrono::milliseconds ShortWait{400};
    const Buf Disconnect{0xE0, 0x00};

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

        /**
         * A broker for both protocol versions on an ephemeral port that keeps its sessions in this schema. The advisory lock
         * of a broker that was shut down a moment ago goes with its connection, and the server may need a few milliseconds
         * to notice that it is closed: try again for a short while.
         */
        std::unique_ptr<Broker> broker(const BrokerLimits &Limits = {}) const
        {
            for (int Attempts = 0;; ++Attempts)
            {
                try
                {
                    const std::int64_t Now =
                        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                            .count();
                    PgSessionStore::Opened Opened = PgSessionStore::connect(database(), Limits, Now);
                    BrokerOptions Options;
                    Options.Limits = Limits;
                    Options.Protocol = ProtocolMode::Both;
                    Options.Store = std::shared_ptr<SessionStore>(std::move(Opened.Store));
                    Options.Initial = std::move(Opened.Sessions);
                    return Broker::start(0, std::move(Options));
                }
                catch (const SessionStoreError &Error)
                {
                    if (Error.kind() != SessionStoreError::Kind::InUse || Attempts >= 50)
                        throw;
                    std::this_thread::sleep_for(100ms);
                }
            }
        }

        template <typename T> T scalar(const std::string &Sql) const
        {
            auto Connection = pgOpenConnection(database(), 10s);
            pqxx::nontransaction Tx(*Connection);
            return Tx.exec(Sql).one_field().as<T>();
        }

        bool isNull(const std::string &Sql) const
        {
            auto Connection = pgOpenConnection(database(), 10s);
            pqxx::nontransaction Tx(*Connection);
            return Tx.exec(Sql).one_field().is_null();
        }

        void execute(const std::string &Sql) const
        {
            auto Connection = pgOpenConnection(database(), 10s);
            pqxx::nontransaction Tx(*Connection);
            (void)Tx.exec(Sql);
        }

        long long rows(const std::string &Table) const { return scalar<long long>("SELECT count(*) FROM " + Table); }

        const std::string Url;
        const std::string Schema;

    private:
        TestDb(std::string Url, std::string Schema) : Url(std::move(Url)), Schema(std::move(Schema)) {}
    };

    /** Ends a connection the way a client does and waits until the broker has handled it. `Others` stay open. */
    void disconnect(RawClient Raw, const Broker &Server, std::size_t Others)
    {
        Raw.send(Disconnect);
        Raw.close();
        EXPECT_TRUE(eventually([&] { return Server.connectionCount() == Others; })) << "the connection to end";
    }

    /** A round trip that tells that everything sent before was handled by the broker. */
    void sync(RawClient &Raw)
    {
        Raw.send(pingreq());
        const PacketRead Read = Raw.readPacket();
        ASSERT_TRUE(Read.isPacket());
        ASSERT_EQ(Read.First, 0xD0);
    }

    using Ack = std::pair<std::uint16_t, std::optional<std::uint8_t>>;
    Ack acked(std::uint16_t Id) { return {Id, std::nullopt}; }
}

#define NEED_DB(Name)                                                                                              \
    auto Db = TestDb::create(Name);                                                                                \
    if (!Db)                                                                                                       \
        GTEST_SKIP() << "SKIPPED " << Name << ": DT_TEST_DATABASE_URL is not set (no PostgreSQL available)"

TEST(SessionDb, A311SessionSurvivesARestartAndDeliversEachMessageOnce)
{
    NEED_DB("A311SessionSurvivesARestartAndDeliversEachMessageOnce");
    auto Server = Db->broker();
    std::uint16_t Port = Server->port();

    // a persistent subscriber with a QoS 1 and a QoS 2 subscription goes offline
    {
        auto [Keeper, Present] = RawClient::connectedSession(Port, "keeper", false);
        EXPECT_FALSE(Present);
        EXPECT_EQ(Keeper.subscribeQosCodes(1, {{"q1", 1}, {"q2", 2}}), (Buf{1, 2}));
        disconnect(std::move(Keeper), *Server, 0);
    }

    // the messages are queued for the offline subscriber; the acknowledgements come after they are stored
    {
        auto [Publisher, Ignored] = RawClient::connectedSession(Port, "pub", true);
        Publisher.send(publishWithId("q1", "m1", 1, 1, false));
        EXPECT_EQ(Publisher.readAck(PubackFirst), acked(1));
        Publisher.send(publishWithId("q2", "m2", 2, 2, false));
        EXPECT_EQ(Publisher.readAck(PubrecFirst), acked(2));
        Publisher.send(ack(PubrelFirst, 2));
        EXPECT_EQ(Publisher.readAck(PubcompFirst), acked(2));
    }

    // a second persistent client sends a QoS 2 PUBLISH and does not finish the handshake
    {
        auto [Pub2, Ignored] = RawClient::connectedSession(Port, "pub2", false);
        Pub2.send(publishWithId("q2", "m3", 2, 9, false));
        EXPECT_EQ(Pub2.readAck(PubrecFirst), acked(9));
        disconnect(std::move(Pub2), *Server, 0);
    }

    Server->shutdown();
    EXPECT_EQ(Db->rows("mqtt_session"), 2) << "keeper and pub2; the clean session left nothing";
    EXPECT_EQ(Db->rows("mqtt_subscription"), 2);
    EXPECT_EQ(Db->rows("mqtt_outbound"), 3);
    EXPECT_EQ(Db->rows("mqtt_inbound_qos2"), 1);

    // the second start
    Server = Db->broker();
    Port = Server->port();
    EXPECT_EQ(Server->subscriptionCount(), 2u) << "the subscriptions are back";

    // pub2 repeats its PUBLISH, which the broker must recognise: no second delivery
    {
        auto [Pub2, Present] = RawClient::connectedSession(Port, "pub2", false);
        EXPECT_TRUE(Present);
        Pub2.send(publishWithId("q2", "m3", 2, 9, true));
        EXPECT_EQ(Pub2.readAck(PubrecFirst), acked(9));
        Pub2.send(ack(PubrelFirst, 9));
        EXPECT_EQ(Pub2.readAck(PubcompFirst), acked(9));
        sync(Pub2);
    }

    // the subscriber comes back without subscribing again and gets each message once, as a repeat
    auto [Keeper, Present] = RawClient::connectedSession(Port, "keeper", false);
    EXPECT_TRUE(Present) << "session present after the restart";
    // a 3.1.1 client has Receive Maximum 65535: all three PUBLISH packets arrive at once, so they are read first and the
    // handshakes follow
    const Received M1 = Keeper.readAnyPublish(false);
    const Received M2 = Keeper.readAnyPublish(false);
    const Received M3 = Keeper.readAnyPublish(false);
    EXPECT_EQ((std::make_tuple(M1.Topic, M1.Payload, M1.Qos, M1.Dup)), (std::make_tuple(std::string("q1"), bytesOf("m1"), 1, true)));
    EXPECT_EQ((std::make_tuple(M2.Topic, M2.Payload, M2.Qos, M2.Dup)), (std::make_tuple(std::string("q2"), bytesOf("m2"), 2, true)));
    EXPECT_EQ((std::make_tuple(M3.Topic, M3.Payload, M3.Qos, M3.Dup)), (std::make_tuple(std::string("q2"), bytesOf("m3"), 2, true)));
    Keeper.send(ack(PubackFirst, M1.PacketId));
    Keeper.send(ack(PubrecFirst, M2.PacketId));
    Keeper.send(ack(PubrecFirst, M3.PacketId));
    std::vector<std::uint16_t> Released{Keeper.readAck(PubrelFirst).first, Keeper.readAck(PubrelFirst).first};
    std::sort(Released.begin(), Released.end());
    std::vector<std::uint16_t> ExpectedIds{M2.PacketId, M3.PacketId};
    std::sort(ExpectedIds.begin(), ExpectedIds.end());
    EXPECT_EQ(Released, ExpectedIds);
    Keeper.send(ack(PubcompFirst, M2.PacketId));
    Keeper.send(ack(PubcompFirst, M3.PacketId));
    EXPECT_TRUE(Keeper.isSilentFor(ShortWait)) << "nothing is delivered twice";
    sync(Keeper);

    // messages published now reach the restored subscription
    {
        auto [Publisher, Ignored] = RawClient::connectedSession(Port, "pub", true);
        Publisher.send(publishWithId("q1", "live", 1, 1, false));
        (void)Publisher.readAck(PubackFirst);
        const Received Live = Keeper.readAnyPublish(false);
        EXPECT_EQ(Live.Payload, bytesOf("live"));
        EXPECT_FALSE(Live.Dup);
        Keeper.send(ack(PubackFirst, Live.PacketId));
        sync(Keeper);
    }

    Server->shutdown();
    EXPECT_EQ(Db->rows("mqtt_outbound"), 0) << "everything was acknowledged";
    EXPECT_EQ(Db->rows("mqtt_inbound_qos2"), 0);
    EXPECT_EQ(Db->rows("mqtt_session"), 2);
}

TEST(SessionDb, AnMqtt5SessionWithASessionExpirySurvivesARestart)
{
    NEED_DB("AnMqtt5SessionWithASessionExpirySurvivesARestart");
    auto Server = Db->broker();
    {
        auto [Keeper, Body] = RawClient::connected5Session(Server->port(), "keeper5", false, 3600);
        EXPECT_EQ(Body[0], 0) << "no session yet";
        EXPECT_EQ(Keeper.subscribe5(1, {{"t1", 1}, {"t2", 2}}), (Buf{1, 2}));
        disconnect(std::move(Keeper), *Server, 0);
    }
    {
        auto [Publisher, Ignored] = RawClient::connected5(Server->port(), "pub5");
        Publisher.send(publish5WithId("t1", "one", 1, 1));
        EXPECT_EQ(Publisher.readAck(PubackFirst), acked(1));
        Publisher.send(publish5WithId("t2", "two", 2, 2));
        EXPECT_EQ(Publisher.readAck(PubrecFirst), acked(2));
        Publisher.send(ack(PubrelFirst, 2));
        EXPECT_EQ(Publisher.readAck(PubcompFirst), acked(2));
    }
    Server->shutdown();
    EXPECT_EQ(Db->rows("mqtt_session"), 1);
    EXPECT_EQ(Db->rows("mqtt_outbound"), 2);
    EXPECT_EQ(Db->scalar<int>("SELECT protocol FROM mqtt_session"), 5);

    Server = Db->broker();
    EXPECT_EQ(Server->subscriptionCount(), 2u);
    {
        auto [Keeper, Body] = RawClient::connected5Session(Server->port(), "keeper5", false, 3600);
        EXPECT_EQ(Body[0], 1) << "session present after the restart";
        const Received One = Keeper.readAnyPublish(true);
        EXPECT_EQ((std::make_tuple(One.Topic, One.Payload, One.Qos, One.Dup)), (std::make_tuple(std::string("t1"), bytesOf("one"), 1, true)));
        Keeper.send(ack(PubackFirst, One.PacketId));
        const Received Two = Keeper.readAnyPublish(true);
        EXPECT_EQ((std::make_tuple(Two.Topic, Two.Payload, Two.Qos, Two.Dup)), (std::make_tuple(std::string("t2"), bytesOf("two"), 2, true)));
        Keeper.send(ack(PubrecFirst, Two.PacketId));
        EXPECT_EQ(Keeper.readAck(PubrelFirst).first, Two.PacketId);
        Keeper.send(ack(PubcompFirst, Two.PacketId));
        EXPECT_TRUE(Keeper.isSilentFor(ShortWait));
        sync(Keeper);
    }
    Server->shutdown();
    EXPECT_EQ(Db->rows("mqtt_outbound"), 0);
}

TEST(SessionDb, AQos2MessageAfterItsPubrecIsNotSentAgainAfterARestart)
{
    NEED_DB("AQos2MessageAfterItsPubrecIsNotSentAgainAfterARestart");
    auto Server = Db->broker();
    std::uint16_t Id = 0;
    {
        auto [Keeper, Ignored] = RawClient::connectedSession(Server->port(), "keeper", false);
        Keeper.send(subscribeQos(1, {{"t", 2}}));
        (void)Keeper.readPacket();
        auto [Publisher, Ignored2] = RawClient::connectedSession(Server->port(), "pub", true);
        Publisher.send(publishWithId("t", "x", 2, 1, false));
        (void)Publisher.readAck(PubrecFirst);
        const Received Got = Keeper.readAnyPublish(false);
        Id = Got.PacketId;
        // the subscriber answers with PUBREC and the connection breaks before PUBCOMP
        Keeper.send(ack(PubrecFirst, Got.PacketId));
        EXPECT_EQ(Keeper.readAck(PubrelFirst).first, Got.PacketId);
        sync(Keeper);
        disconnect(std::move(Keeper), *Server, 1); // the publisher stays
    }
    Server->shutdown();
    EXPECT_TRUE(Db->scalar<bool>("SELECT pubrec_received FROM mqtt_outbound"));

    Server = Db->broker();
    {
        auto [Keeper, Present] = RawClient::connectedSession(Server->port(), "keeper", false);
        EXPECT_TRUE(Present);
        // PUBREL first: the PUBLISH must not be sent again
        EXPECT_EQ(Keeper.readAck(PubrelFirst), acked(Id));
        Keeper.send(ack(PubcompFirst, Id));
        EXPECT_TRUE(Keeper.isSilentFor(ShortWait));
        sync(Keeper);
    }
    Server->shutdown();
    EXPECT_EQ(Db->rows("mqtt_outbound"), 0);
}

TEST(SessionDb, CleanSessionsLeaveNoRows)
{
    NEED_DB("CleanSessionsLeaveNoRows");
    const char *Tables[] = {"mqtt_session", "mqtt_subscription", "mqtt_outbound", "mqtt_inbound_qos2"};
    auto Server = Db->broker();
    {
        // 3.1.1 with clean session, and MQTT 5 with Session Expiry 0
        auto [C311, Ignored1] = RawClient::connectedSession(Server->port(), "clean311", true);
        C311.send(subscribeQos(1, {{"t", 2}}));
        (void)C311.readPacket();
        auto [C5, Ignored2] = RawClient::connected5Session(Server->port(), "clean5", true, 0);
        EXPECT_EQ(C5.subscribe5(1, {{"t", 2}}), (Buf{2}));
        auto [Publisher, Ignored3] = RawClient::connectedSession(Server->port(), "pub", true);
        Publisher.send(publishWithId("t", "x", 2, 1, false));
        (void)Publisher.readAck(PubrecFirst);
        // the tables exist (the broker created them) and stay empty while the clients are connected
        for (const char *Table : Tables)
            EXPECT_EQ(Db->rows(Table), 0) << Table;
        (void)C311.readAnyPublish(false);
        (void)C5.readAnyPublish(true);
        disconnect(std::move(C311), *Server, 2); // C5 and the publisher stay
    }
    EXPECT_TRUE(eventually([&] { return Server->connectionCount() == 0; }));
    Server->shutdown();
    for (const char *Table : Tables)
        EXPECT_EQ(Db->rows(Table), 0) << Table;

    // a persistent session that is replaced by a clean start disappears from the database as well
    Server = Db->broker();
    {
        auto [C, Ignored] = RawClient::connectedSession(Server->port(), "again", false);
        C.send(subscribeQos(1, {{"t", 1}}));
        (void)C.readPacket();
        disconnect(std::move(C), *Server, 0);
    }
    EXPECT_EQ(Db->rows("mqtt_session"), 1);
    {
        auto [C, Present] = RawClient::connectedSession(Server->port(), "again", true);
        EXPECT_FALSE(Present);
    }
    EXPECT_TRUE(eventually([&] { return Server->connectionCount() == 0; })) << "the end of the connection";
    Server->shutdown();
    for (const char *Table : {"mqtt_session", "mqtt_subscription"})
        EXPECT_EQ(Db->rows(Table), 0) << Table;
}

TEST(SessionDb, ASessionThatExpiredWhileTheBrokerWasDownIsGoneAtTheNextStart)
{
    NEED_DB("ASessionThatExpiredWhileTheBrokerWasDownIsGoneAtTheNextStart");
    BrokerLimits Limits;
    Limits.SessionExpiryMaxSeconds = 3;
    auto Server = Db->broker(Limits);
    {
        auto [C, Ignored] = RawClient::connectedSession(Server->port(), "short", false);
        C.send(subscribeQos(1, {{"t", 1}}));
        (void)C.readPacket();
        disconnect(std::move(C), *Server, 0);
    }
    Server->shutdown();
    EXPECT_EQ(Db->rows("mqtt_session"), 1);

    // the expiry is 3 s: the broker is stopped well before the session expires, the next start comes after
    std::this_thread::sleep_for(3400ms);
    Server = Db->broker(Limits);
    EXPECT_EQ(Server->subscriptionCount(), 0u);
    EXPECT_EQ(Db->rows("mqtt_session"), 0) << "removed at the start";
    {
        auto [C, Present] = RawClient::connectedSession(Server->port(), "short", false);
        EXPECT_FALSE(Present);
    }
    Server->shutdown();
}

TEST(SessionDb, ASessionThatWasConnectedWhenTheBrokerStoppedStartsItsExpiryAtTheNextStart)
{
    NEED_DB("ASessionThatWasConnectedWhenTheBrokerStoppedStartsItsExpiryAtTheNextStart");
    auto Server = Db->broker();
    {
        auto [C, Ignored] = RawClient::connectedSession(Server->port(), "cut-off", false);
        C.send(subscribeQos(1, {{"t", 1}}));
        (void)C.readPacket();
        // the row says "connected" (no disconnect time) while the client is there
        EXPECT_TRUE(Db->isNull("SELECT disconnected_at_ms FROM mqtt_session"));
        Server->shutdown();
    }
    // simulate a crash instead of a clean stop: the row still says "connected"
    Db->execute("UPDATE mqtt_session SET disconnected_at_ms = NULL");
    Server = Db->broker();
    EXPECT_FALSE(Db->isNull("SELECT disconnected_at_ms FROM mqtt_session")) << "stamped with the start time";
    EXPECT_EQ(Server->subscriptionCount(), 1u);
    Server->shutdown();
}

// The tests below need no database.

TEST(SessionDbNoDatabase, AnUnreachableSessionDatabaseStopsTheStartWithoutTellingThePassword)
{
    try
    {
        SessionDatabase Database;
        Database.Url = "postgres://dt:secret-pw@127.0.0.1:1/db";
        (void)PgSessionStore::connect(Database, BrokerLimits{}, 0);
        FAIL() << "nothing listens on port 1";
    }
    catch (const std::exception &Error)
    {
        const std::string Shown = Error.what();
        EXPECT_TRUE(ServerTest::contains(Shown, "session database")) << Shown;
        EXPECT_FALSE(ServerTest::contains(Shown, "secret-pw")) << Shown;
        EXPECT_FALSE(ServerTest::contains(Shown, "127.0.0.1")) << Shown;
    }
}

TEST(SessionDbNoDatabase, AnInvalidSessionDatabaseUrlStopsTheStartWithoutEchoingIt)
{
    try
    {
        SessionDatabase Database;
        Database.Url = "this is not a url secret-pw";
        (void)PgSessionStore::connect(Database, BrokerLimits{}, 0);
        FAIL() << "the URL is invalid";
    }
    catch (const SessionStoreError &Error)
    {
        const std::string Shown = Error.what();
        EXPECT_EQ(Error.kind(), SessionStoreError::Kind::InvalidUrl);
        EXPECT_TRUE(ServerTest::contains(Shown, "not a valid")) << Shown;
        EXPECT_FALSE(ServerTest::contains(Shown, "secret-pw")) << Shown;
    }
}
