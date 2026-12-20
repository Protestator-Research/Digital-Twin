// The REST API as main() wires it (port of the API part of main.rs): disabled by default, needs a database URL, shares the
// authenticator and the login throttle of the broker, warns when it is open on a non-local address.

#include "Server/ServerTestSupport.h"

#include <cstdint>
#include <exception>
#include <string>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ServerTest;

namespace
{
    Json apiConfig()
    {
        Json Config = baseConfig();
        Config["run"]["api"]["listen"] = "127.0.0.1:0";
        Config["run"]["api"]["database_url"] = ApiTest::UNREACHABLE_DATABASE;
        return Config;
    }
}

TEST(ServerApi, WithoutADatabaseTheProjectsAre503AndTheDocumentsAreServed)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("api");
    auto App = startApp(Dir, apiConfig());
    ASSERT_TRUE(App->apiPort().has_value());
    EXPECT_TRUE(Capture.contains("REST API listening (read-only, no authentication, local access only) addr=127.0.0.1:"));
    EXPECT_FALSE(Capture.contains("the REST API is disabled"));
    EXPECT_EQ(ApiTest::get(*App->apiPort(), "/projects").Status, 503);
    EXPECT_EQ(ApiTest::get(*App->apiPort(), "/openapi.yaml").Status, 200);
    EXPECT_EQ(ApiTest::get(*App->apiPort(), "/nothing-here").Status, 404);
    App->shutdown();
    // the API is gone
    EXPECT_THROW(ApiTest::get(*App->apiPort(), "/projects"), std::exception);
}

TEST(ServerApi, TheApiCanBeStartedOnlyOncePerProcess)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apionce");
    {
        auto App = startApp(Dir, apiConfig());
        ASSERT_TRUE(App->apiPort().has_value());
        App->shutdown();
    }
    // Drogon cannot be restarted: a second server with the API fails at the API, which starts after the broker and the
    // history store: they are stopped again, the MQTT port is free for the next server
    const std::uint16_t Port = freePort();
    Json Config = apiConfig();
    Config["run"]["mqtt"]["port"] = Port;
    const std::string Message = startError(Dir, Config);
    EXPECT_TRUE(contains(Message, "cannot start the REST API: ")) << Message;
    EXPECT_TRUE(contains(Message, "only once per process")) << Message;
    Json Plain = baseConfig();
    Plain["run"]["mqtt"]["port"] = Port;
    auto Again = startApp(Dir, Plain); // without the API any number of servers can follow
    EXPECT_EQ(Again->mqttPort(), Port);
    Again->shutdown();
}

TEST(ServerApi, TheHistoryDatabaseIsUsedWhenTheApiHasNoneOfItsOwn)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apihist");
    Json Config = baseConfig();
    Config["run"]["api"]["listen"] = "127.0.0.1:0";
    Config["run"]["history"]["database_url"] = ApiTest::UNREACHABLE_DATABASE;
    auto App = startApp(Dir, Config);
    ASSERT_TRUE(App->apiPort().has_value());
    EXPECT_EQ(ApiTest::get(*App->apiPort(), "/projects").Status, 503);
    App->shutdown();
}

TEST(ServerApi, WithoutAnyDatabaseUrlTheStartFailsAndEverythingIsStopped)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apinodb");
    const std::uint16_t Port = freePort();
    Json Config = baseConfig();
    Config["run"]["mqtt"]["port"] = Port;
    Config["run"]["api"]["listen"] = "127.0.0.1:0";
    const std::string Message = startError(Dir, Config);
    EXPECT_EQ(Message, "the REST API needs a database: set run.api.database_url or run.history.database_url (or "
                       "DT_API_DATABASE_URL / DT_HISTORY_DATABASE_URL), or clear run.api.listen");
    EXPECT_TRUE(Capture.contains(Message));
    // the API starts after the broker: the broker ran, was stopped again, and the port can be used
    EXPECT_TRUE(Capture.contains("MQTT broker listening")) << Capture.text();
    Json Plain = baseConfig();
    Plain["run"]["mqtt"]["port"] = Port;
    auto Again = startApp(Dir, Plain);
    EXPECT_EQ(Again->mqttPort(), Port);
    Again->shutdown();
}

TEST(ServerApi, TheApiStartsAfterTheBrokerAndTheSessionStore)
{
    // the order of main.rs: broker (with its session store), history store, REST API, twin service
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apiorder");
    auto App = startApp(Dir, apiConfig());
    const std::string Text = Capture.text();
    const auto Api = Text.find("REST API listening");
    const auto Broker = Text.find("MQTT broker listening");
    const auto Sessions = Text.find("MQTT sessions are kept in memory only");
    const auto History = Text.find("history is disabled");
    ASSERT_NE(Api, std::string::npos) << Text;
    ASSERT_NE(Broker, std::string::npos) << Text;
    ASSERT_NE(Sessions, std::string::npos) << Text;
    ASSERT_NE(History, std::string::npos) << Text;
    EXPECT_LT(Sessions, Broker) << Text;
    EXPECT_LT(Broker, History) << Text;
    EXPECT_LT(History, Api) << Text;
    App->shutdown();
}

TEST(ServerApi, ATakenApiPortStopsTheStartCleanlyAndTheApiCanStartElsewhereInTheProcess)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apitaken");
    // a listener that does not share its port (no SO_REUSEADDR: on Windows that would let the relay bind the same port)
    boost::asio::io_context Io;
    boost::asio::ip::tcp::acceptor Taken(Io);
    Taken.open(boost::asio::ip::tcp::v4());
    Taken.bind(boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
    Taken.listen();
    const std::uint16_t ApiPort = Taken.local_endpoint().port();
    const std::uint16_t MqttPort = freePort();
    Json Config = apiConfig();
    Config["run"]["mqtt"]["port"] = MqttPort;
    Config["run"]["api"]["listen"] = "127.0.0.1:" + std::to_string(ApiPort);
    const std::string Message = startError(Dir, Config);
    EXPECT_TRUE(contains(Message, "cannot start the REST API: cannot listen on 127.0.0.1:" + std::to_string(ApiPort))) << Message;
    EXPECT_TRUE(Capture.contains("MQTT broker listening")) << "the broker had started";
    // everything was stopped again, nothing of the API runs, and the one start of the HTTP server was not used up
    Json Again = apiConfig();
    Again["run"]["mqtt"]["port"] = MqttPort;
    auto App = startApp(Dir, Again);
    ASSERT_TRUE(App->apiPort().has_value());
    EXPECT_EQ(ApiTest::get(*App->apiPort(), "/openapi.yaml").Status, 200);
    EXPECT_EQ(App->mqttPort(), MqttPort);
    App->shutdown();
}

TEST(ServerApi, AnAddressThatIsNoAddressStopsTheStart)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apibad");
    Json Config = apiConfig();
    Config["run"]["api"]["listen"] = "not an address";
    const std::string Message = startError(Dir, Config);
    EXPECT_TRUE(contains(Message, "cannot start the REST API: ")) << Message;
    EXPECT_TRUE(Capture.contains("cannot start the REST API: "));
    EXPECT_FALSE(contains(Message, "127.0.0.1:1"));
}

TEST(ServerApi, OpenOnANonLocalAddressIsWarnedAbout)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apiopen");
    Json Config = apiConfig();
    Config["run"]["api"]["listen"] = "0.0.0.0:0";
    auto App = startApp(Dir, Config);
    EXPECT_TRUE(Capture.contains("REST API listening WITHOUT authentication on a non-local address"));
    EXPECT_FALSE(Capture.contains("local access only"));
    App->shutdown();
}

TEST(ServerApi, BehindAProxyIsAnnounced)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apiproxy");
    Json Config = apiConfig();
    Config["run"]["api"]["behind_proxy"] = true;
    auto App = startApp(Dir, Config);
    EXPECT_TRUE(Capture.contains("REST API: the client address is taken from the last X-Forwarded-For entry (run.api.behind_proxy)"));
    EXPECT_FALSE(Capture.contains("MUST send exactly ONE")) << "duplicate lines are folded by the relay: nothing to ask of the proxy";
    App->shutdown();
}

TEST(ServerApi, WithAuthenticationTheApiAsksForTheCredentialsOfTheMqttClients)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apiauth");
    TestSupport::FakeLoginServer Login(TestSupport::jsonReply("200 OK", R"({"bearer":"tok-1"})"));
    Json Config = apiConfig();
    Config["run"]["mqtt"]["authentication"] = "sysml";
    Config["sysml"]["url"] = "127.0.0.1";
    Config["sysml"]["port"] = Login.port();
    auto App = startApp(Dir, Config);
    const std::uint16_t Api = *App->apiPort();
    EXPECT_TRUE(Capture.contains("REST API listening (read-only, HTTP Basic authentication as for MQTT) addr="));
    EXPECT_EQ(ApiTest::get(Api, "/projects").Status, 401) << "no credentials";
    EXPECT_EQ(Login.hits(), 0u) << "nothing to check";
    // with credentials the login passes and the missing database answers
    EXPECT_EQ(ApiTest::get(Api, "/projects", ApiTest::basic("alice", "pw")).Status, 503);
    EXPECT_GE(Login.hits(), 1u);
    App->shutdown();
}

TEST(ServerApi, TheApiAndTheBrokerShareTheLoginThrottle)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("apithrottle");
    // the backend refuses every login
    TestSupport::FakeLoginServer Login(TestSupport::jsonReply("401 Unauthorized", R"({"message":"no"})"));
    Json Config = apiConfig();
    Config["run"]["mqtt"]["authentication"] = "sysml";
    Config["run"]["mqtt"]["auth_max_failures"] = 2;
    Config["sysml"]["url"] = "127.0.0.1";
    Config["sysml"]["port"] = Login.port();
    auto App = startApp(Dir, Config);
    const std::uint16_t Api = *App->apiPort();

    // two failures over HTTP use up the budget ...
    for (int I = 0; I < 2; ++I)
        EXPECT_EQ(ApiTest::get(Api, "/projects", ApiTest::basic("mallory", "wrong")).Status, 401);
    EXPECT_EQ(Login.hits(), 2u);
    // ... so the next attempt, over HTTP or MQTT, does not even reach the backend
    EXPECT_EQ(ApiTest::get(Api, "/projects", ApiTest::basic("mallory", "wrong")).Status, 401);
    std::string Error;
    auto Client = Testing::PahoClient::tryConnect(App->mqttPort(), "mallory-mqtt", withCredentials("mallory", "wrong"), Error);
    EXPECT_EQ(Client, nullptr);
    EXPECT_EQ(Login.hits(), 2u) << "the throttle of the broker is the one of the API";
    App->shutdown();
}
