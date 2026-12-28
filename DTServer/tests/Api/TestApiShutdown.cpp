// The shutdown of the REST API (it has to return within the grace period even when a worker is stuck in the database
// driver) and the connection parameters of the database (merge of the `options` of the URL, keepalives, encoding).

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Api/Database.h"
#include "Api/ApiTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ApiTest;
using namespace std::chrono_literals;

TEST(ApiShutdown, ReturnsWithinTheGraceWhileARequestIsStuckInAWorker)
{
    auto HangingPtr = std::make_unique<HangingListener>();
    HangingListener &Hanging = *HangingPtr;
    // the "database" completes the TCP connection and never answers: libpq waits for its connect_timeout (20 s here)
    ApiServiceOptions Options;
    Options.DatabaseUrl = "postgres://u:p@127.0.0.1:" + std::to_string(Hanging.port()) + "/db?connect_timeout=20";
    Options.ShutdownGrace = 300ms;
    Options.WorkerThreads = 2;
    auto Api = startApi(std::move(Options));
    const auto Port = Api->port();

    std::atomic<bool> ClientEnded{false};
    std::thread Client([&] {
        try
        {
            (void)get(Port, "/projects");
        }
        catch (...)
        {
            // the connection is closed by the shutdown without an answer
        }
        ClientEnded = true;
    });
    EXPECT_TRUE(requestIsInWorker(*Api)) << "the request never reached the worker";
    EXPECT_FALSE(ClientEnded);

    const auto Start = std::chrono::steady_clock::now();
    Api->shutdown();
    const auto Took = std::chrono::steady_clock::now() - Start;
    // the worst case as implemented (ApiService.h): the grace plus the bounded steps after it, plus margin for a loaded machine;
    // the point is that it does not wait for the 20 s of the stuck connect
    EXPECT_LT(Took, 300ms + ApiService::SHUTDOWN_STEPS_LIMIT + 2000ms) << "shutdown must give up after the grace period and the bounded steps";
    EXPECT_GE(Took, 250ms) << "the running request gets its grace period";
    Api->shutdown(); // idempotent
    Client.join();   // the client was disconnected, not left hanging
    EXPECT_TRUE(ClientEnded);

    // destroy the service while the abandoned worker is still stuck, then let it end: it must not touch freed memory
    Api.reset();
    std::this_thread::sleep_for(200ms);
    // closing the listener resets the stuck connect: the abandoned worker ends now, not while the process exits
    HangingPtr.reset();
    std::this_thread::sleep_for(500ms);
}

TEST(ApiShutdown, AnAbandonedWorkerCanEndAfterTheServiceIsGone)
{
    auto Hanging = std::make_unique<HangingListener>();
    ApiServiceOptions Options;
    Options.DatabaseUrl = "postgres://u:p@127.0.0.1:" + std::to_string(Hanging->port()) + "/db?connect_timeout=20";
    Options.ShutdownGrace = 200ms;
    auto Api = startApi(std::move(Options));
    const auto Port = Api->port();
    std::thread Client([&] {
        try
        {
            (void)get(Port, "/projects");
        }
        catch (...)
        {
        }
    });
    EXPECT_TRUE(requestIsInWorker(*Api)) << "the request never reached the worker";
    Api->shutdown();
    Api.reset();
    Client.join();
    Hanging.reset(); // closing the listener resets the pending connection: the stuck connect fails, the worker ends
    std::this_thread::sleep_for(500ms);
}

namespace
{
    /** One request with `Connection: close`; gives up quickly when the connect is refused (Windows takes ~2 s for that). */
    bool quickGet(std::uint16_t Port, const std::string &Target)
    {
        asio::io_context Io;
        asio::ip::tcp::socket Socket(Io);
        bool Connected = false;
        Socket.async_connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Port),
                             [&](const boost::system::error_code &Ec) { Connected = !Ec; });
        Io.run_for(250ms);
        if (!Connected)
            return false;
        try
        {
            http::request<http::string_body> Request{http::verb::get, Target, 11};
            Request.set(http::field::host, "127.0.0.1");
            Request.set(http::field::connection, "close");
            http::write(Socket, Request);
            beast::flat_buffer Buffer;
            http::response<http::string_body> Response;
            bool Done = false;
            http::async_read(Socket, Buffer, Response, [&](const boost::system::error_code &, std::size_t) { Done = true; });
            Io.restart();
            Io.run_for(5s);
            if (!Done)
            {
                ADD_FAILURE() << "a connection was left open without an answer after the shutdown";
                return false;
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    }
}

namespace
{
    /** The round of StartRequestsShutdownOnce (DT_API_ROUND, 0 without it): it only decides the pause before the shutdown. */
    int stressRound()
    {
#ifdef _MSC_VER
        char *Value = nullptr;
        std::size_t Size = 0;
        if (_dupenv_s(&Value, &Size, "DT_API_ROUND") != 0 || Value == nullptr)
            return 0;
        const int Round = std::atoi(Value);
        std::free(Value);
        return Round;
#else
        const char *Text = std::getenv("DT_API_ROUND");
        return Text ? std::atoi(Text) : 0;
#endif
    }

    void setRoundVariable(int Round)
    {
        const std::string Text = std::to_string(Round);
#ifdef _WIN32
        _putenv_s("DT_API_ROUND", Text.c_str());
#else
        setenv("DT_API_ROUND", Text.c_str(), 1);
#endif
    }
}

/**
 * One round of the former 40-round test: a service is started, four clients send requests in a loop, and the shutdown
 * starts at a random moment while requests are in flight. The service starts once per process (Drogon cannot be started
 * again), so the 40 rounds are 40 processes: see StartRequestsShutdownRepeatedly.
 */
TEST(ApiShutdown, StartRequestsShutdownOnce)
{
    const int Round = stressRound();
    std::mt19937 Random(12345); // the pauses of the rounds are the sequence of the former single run
    for (int Skipped = 0; Skipped < Round; ++Skipped)
        (void)Random();
    ApiServiceOptions Options;
    Options.ShutdownGrace = 2000ms;
    Options.WorkerThreads = 4;
    auto Api = startApi(std::move(Options));
    const auto Port = Api->port();
    std::atomic<bool> Stop{false};
    std::vector<std::thread> Clients;
    for (int C = 0; C < 4; ++C)
        Clients.emplace_back([&] {
            while (!Stop)
            {
                if (!quickGet(Port, "/nothing"))
                    return; // closed by the shutdown
            }
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(Random() % 25));
    Stop = true; // the clients stop after their current request; requests are in flight when the shutdown starts
    const auto Start = std::chrono::steady_clock::now();
    Api->shutdown();
    // nothing is stuck here: it ends at once; the bound is the real worst case (grace + the bounded steps) plus margin, so that a
    // loaded machine does not make the test fail, while a hang (a request or a connection that is never ended) still does
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 2000ms + ApiService::SHUTDOWN_STEPS_LIMIT + 2000ms)
        << "round " << Round << ": a connection or a request hung";
    for (auto &T : Clients)
        T.join();
}

TEST(ApiShutdown, StartRequestsShutdownRepeatedly)
{
    // 40 rounds, each one in a process of its own (the service can be started once per process)
    const std::string Exe = testing::internal::GetArgvs().at(0);
    for (int Round = 0; Round < 40; ++Round)
    {
        setRoundVariable(Round);
        const std::string Arguments = " --gtest_filter=ApiShutdown.StartRequestsShutdownOnce --gtest_color=no";
#ifdef _WIN32
        // cmd.exe strips the first and the last quote of a line that starts with a quote: wrap the whole command once more
        const std::string Command = "\"\"" + Exe + "\"" + Arguments + " > NUL 2>&1\"";
#else
        const std::string Command = "\"" + Exe + "\"" + Arguments + " > /dev/null 2>&1";
#endif
        EXPECT_EQ(std::system(Command.c_str()), 0) << "round " << Round << " failed (run it with DT_API_ROUND=" << Round << ")";
    }
}

TEST(ApiShutdown, NewConnectionsAreRefusedWhileARunningRequestFinishes)
{
    // The listener is closed FIRST (a client gets a refused connect, not a 503), idle connections end at once, and a request
    // that is being served gets its answer within the grace period.
    auto Gate = std::make_shared<GatedAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Gate;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    Options.ShutdownGrace = 10s;
    auto Api = startApi(std::move(Options));
    const auto Port = Api->port();
    RawConnection Running(Port);
    ASSERT_TRUE(Running.write(rawRequest("/projects", "Authorization: " + basic("admin", "pw") + "\r\n")));
    ASSERT_TRUE(requestIsInWorker(*Api));
    RawConnection Idle(Port); // connected, nothing sent
    ASSERT_TRUE(eventually([&] { return Api->counters().ConnectionsOpen == 2; }));

    std::thread Stopper([&] { Api->shutdown(); });
    const auto Refused = [&] {
        asio::io_context Io;
        asio::ip::tcp::socket Socket(Io);
        bool Connected = false;
        Socket.async_connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Port),
                             [&](const boost::system::error_code &Ec) { Connected = !Ec; });
        Io.run_for(300ms);
        boost::system::error_code Ignored;
        Socket.close(Ignored);
        return !Connected;
    };
    EXPECT_TRUE(eventually(Refused, 5s)) << "the listener must be closed first";
    EXPECT_TRUE(Idle.waitClosed(3s)) << "an idle connection ends at once";
    bool Closed = false;
    EXPECT_TRUE(Running.read(300ms, Closed).empty());
    EXPECT_FALSE(Closed) << "the request that is being served is not cut off";
    Gate->release();
    const std::string Answer = Running.readResponse(10s, Closed); // the login passed, the database does not exist
    EXPECT_EQ(rawStatus(Answer), 503) << Answer;
    EXPECT_NE(rawBody(Answer).find("history database"), std::string::npos) << Answer;
    Stopper.join();
    EXPECT_FALSE(Api->abandonedThreads());
}

TEST(ApiShutdown, TheServiceStartsOnlyOncePerProcess)
{
    auto Api = startApi();
    const auto Port = Api->port();
    EXPECT_EQ(get(Port, "/nothing").Status, 404);
    // a second service next to the first, and a second one after the first was shut down
    for (const bool ShutDownFirst : {false, true})
    {
        if (ShutDownFirst)
            Api->shutdown();
        ApiServiceOptions Options;
        Options.Listen = "127.0.0.1:0";
        Options.DatabaseUrl = UNREACHABLE_DATABASE;
        try
        {
            ApiService::start(std::move(Options));
            ADD_FAILURE() << "the second start worked";
        }
        catch (const ApiStartError &E)
        {
            EXPECT_EQ(E.kind(), ApiStartError::Kind::AlreadyStarted);
            EXPECT_NE(std::string(E.what()).find("only once per process"), std::string::npos) << E.what();
        }
    }
    // the arguments are checked first
    ApiServiceOptions Bad;
    Bad.Listen = "nonsense";
    Bad.DatabaseUrl = UNREACHABLE_DATABASE;
    try
    {
        ApiService::start(std::move(Bad));
        ADD_FAILURE() << "accepted";
    }
    catch (const ApiStartError &E)
    {
        EXPECT_EQ(E.kind(), ApiStartError::Kind::InvalidListen);
    }
}

TEST(ApiDatabaseParameters, TheOptionsOfTheUrlAreKept)
{
    const auto Parameters = connectionParameters("postgres://u:p@h/db?options=-c%20search_path%3Dhistory", std::nullopt);
    const std::string Options = Parameters.at("options");
    EXPECT_EQ(Options.rfind("-c search_path=history -c statement_timeout=15000", 0), 0u) << Options;
    EXPECT_NE(Options.find("default_transaction_read_only=on"), std::string::npos);
    // ours come after: with a SearchPath of the caller it wins (the last -c wins)
    const auto Own = connectionParameters("postgres://u:p@h/db?options=-c%20search_path%3Dhistory", std::string("test_schema"));
    EXPECT_NE(Own.at("options").find("-c search_path=test_schema"), std::string::npos);
    EXPECT_GT(Own.at("options").find("search_path=test_schema"), Own.at("options").find("search_path=history"));
    // without options in the URL: only ours
    EXPECT_EQ(connectionParameters("postgres://u:p@h/db", std::nullopt).at("options").rfind("-c statement_timeout=", 0), 0u);
}

TEST(ApiDatabaseParameters, MergesOptions)
{
    EXPECT_EQ(mergeConnectionOptions(std::nullopt, "-c a=1"), "-c a=1");
    EXPECT_EQ(mergeConnectionOptions(std::string(), "-c a=1"), "-c a=1");
    EXPECT_EQ(mergeConnectionOptions(std::string("-c x=2"), "-c a=1"), "-c x=2 -c a=1");
}

TEST(ApiDatabaseParameters, EncodingKeepalivesAndTheKeysOfTheUrl)
{
    const auto P = connectionParameters("postgres://u:p@h/db", std::nullopt);
    EXPECT_EQ(P.at("client_encoding"), "UTF8");
    EXPECT_EQ(P.at("keepalives"), "1");
    EXPECT_EQ(P.at("keepalives_idle"), "10");
    EXPECT_EQ(P.at("keepalives_interval"), "5");
    EXPECT_EQ(P.at("keepalives_count"), "3");
    EXPECT_EQ(P.at("connect_timeout"), "5");
    EXPECT_EQ(P.at("application_name"), "digital-twin-api");
#ifdef __linux__
    EXPECT_EQ(P.at("tcp_user_timeout"), "30000");
#else
    EXPECT_EQ(P.count("tcp_user_timeout"), 0u);
#endif
    // what the URL sets stays the URL's (no entry in the map: the URL value is used)
    const auto Own = connectionParameters(
        "postgres://u:p@h/db?keepalives=0&keepalives_idle=99&connect_timeout=2&application_name=x&tcp_user_timeout=7", std::nullopt);
    for (const char *Key : {"keepalives", "keepalives_idle", "connect_timeout", "application_name", "tcp_user_timeout"})
        EXPECT_EQ(Own.count(Key), 0u) << Key;
    EXPECT_EQ(Own.at("keepalives_interval"), "5");
    // also in the key=value form
    EXPECT_EQ(connectionParameters("host=h dbname=d connect_timeout=2", std::nullopt).count("connect_timeout"), 0u);
}

TEST(ApiDatabaseParameters, ParsesWithLibpq)
{
    EXPECT_FALSE(parseConnectionString("").has_value());
    EXPECT_FALSE(parseConnectionString("not a connection string").has_value());
    EXPECT_FALSE(parseConnectionString("postgres://[::1/db").has_value());
    const auto Parsed = parseConnectionString("postgres://user:secret@host:5433/db?sslmode=disable");
    ASSERT_TRUE(Parsed.has_value());
    EXPECT_EQ(Parsed->at("host"), "host");
    EXPECT_EQ(Parsed->at("port"), "5433");
    EXPECT_EQ(Parsed->at("dbname"), "db");
    EXPECT_EQ(Parsed->at("sslmode"), "disable");
    EXPECT_TRUE(parseConnectionString("host=h dbname=d").has_value());
    try
    {
        (void)HistoryDatabase::create("postgres://[::1/secretpassword");
        FAIL() << "expected ApiStartError";
    }
    catch (const ApiStartError &E)
    {
        EXPECT_EQ(std::string(E.what()).find("secretpassword"), std::string::npos);
    }
}










// ---- a failed start (M5): never a destroyed joinable thread ---------------------------------------------------------------------

namespace
{
    /** Starts the service with a fault at `Stage`; the start must fail with an ApiStartError, not end the process. */
    void failAt(const std::string &Stage)
    {
        ApiServiceOptions Options;
        Options.Listen = "127.0.0.1:0";
        Options.DatabaseUrl = UNREACHABLE_DATABASE;
        Options.WorkerThreads = 3;
        Options.StartHookForTests = [&](std::string_view Reached) {
            if (Reached == Stage)
                throw std::runtime_error("injected fault at " + Stage);
        };
        try
        {
            ApiService::start(std::move(Options));
            ADD_FAILURE() << "the start did not fail at " << Stage;
        }
        catch (const ApiStartError &Error)
        {
            EXPECT_EQ(Error.kind(), ApiStartError::Kind::Transport);
            EXPECT_NE(std::string(Error.what()).find("injected fault at " + Stage), std::string::npos) << Error.what();
        }
        // the process is alive; Drogon's one start was used (it cannot be started again), and that is reported as such
        ApiServiceOptions Again;
        Again.Listen = "127.0.0.1:0";
        Again.DatabaseUrl = UNREACHABLE_DATABASE;
        try
        {
            ApiService::start(std::move(Again));
            ADD_FAILURE() << "a second start worked";
        }
        catch (const ApiStartError &Error)
        {
            EXPECT_EQ(Error.kind(), ApiStartError::Kind::AlreadyStarted);
        }
    }
}

TEST(ApiStartFailure, AFaultAfterTheHostStartedIsAnApiStartErrorAndTheHostIsStopped)
{
    failAt("host-started");
}

TEST(ApiStartFailure, AFaultAfterTheWorkersStartedJoinsThemAndIsAnApiStartError)
{
    // (before the fix the started worker threads were destroyed joinable: std::terminate)
    failAt("workers-started");
}

TEST(ApiStartFailure, AFaultWhenTheRelayCannotStartJoinsEverythingAndIsAnApiStartError)
{
    failAt("relay-starting");
}
