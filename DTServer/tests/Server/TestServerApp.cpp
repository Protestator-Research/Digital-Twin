// The start-up and shutdown sequence of the server (src/Server/ServerApp.cpp, port of DTServerRust/src/main.rs): what
// starts, what stops the start, what is only logged, and that no secret reaches the log.

#include <chrono>
#include <csignal>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "Server/ServerTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ServerTest;

namespace
{
    const std::string Secrets[] = {"pw-secret-123", "key-secret-456", "hist-secret-789", "sess-secret-abc", "api-secret-def"};

    void expectNoSecrets(const std::string &Text, const std::string &Where)
    {
        for (const std::string &Secret : Secrets)
            EXPECT_FALSE(contains(Text, Secret)) << Where << " contains " << Secret;
    }
}

TEST(ServerApp, PlainStartAndShutdownOnAnEphemeralPort)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("plain");
    auto Backend = std::make_shared<TT::FakeTwinBackend>();
    auto App = startApp(Dir, baseConfig(), Backend);
    ASSERT_NE(App->mqttPort(), 0);
    EXPECT_FALSE(App->apiPort().has_value());
    EXPECT_FALSE(App->historyRunning());

    // the log of the start, in the wording of the Rust server
    EXPECT_TRUE(Capture.contains("configuration loaded"));
    EXPECT_TRUE(Capture.contains("MQTT broker runs in plain text (no TLS)"));
    EXPECT_TRUE(Capture.contains("MQTT authentication is disabled (run.mqtt.authentication = \"none\"): every client is accepted"));
    EXPECT_TRUE(Capture.contains("MQTT sessions are kept in memory only and are lost when the server restarts"));
    EXPECT_TRUE(Capture.contains("the session at the SysMLv2 server uses user name and password"));
    EXPECT_TRUE(Capture.contains("history is disabled: no run.history.database_url or DT_HISTORY_DATABASE_URL"));
    EXPECT_TRUE(Capture.contains("the REST API is disabled (no run.api.listen or DT_API_LISTEN)"));
    // the login to the Structura server runs in the background
    EXPECT_TRUE(logEventually(Capture, "logged in to the Structura server"));

    // a real client: publish / subscribe at QoS 0, 1 and 2 in both protocol versions
    for (const bool V5 : {false, true})
    {
        auto Sub = Testing::PahoClient::connect(App->mqttPort(), V5 ? "sub5" : "sub311", plainSettings(V5));
        auto Pub = Testing::PahoClient::connect(App->mqttPort(), V5 ? "pub5" : "pub311", plainSettings(V5));
        ASSERT_EQ(Sub->subscribe("t/#", 2), std::vector<int>{2});
        for (int Qos = 0; Qos <= 2; ++Qos)
        {
            Pub->publish("t/q" + std::to_string(Qos), "payload" + std::to_string(Qos), Qos);
            const Testing::PahoMessage Got = Sub->nextPublish();
            EXPECT_EQ(Got.Topic, "t/q" + std::to_string(Qos));
            EXPECT_EQ(Got.Payload, "payload" + std::to_string(Qos));
            EXPECT_EQ(Got.Qos, Qos);
        }
    }

    App->shutdown();
    EXPECT_TRUE(Capture.contains("shutting down"));
    EXPECT_FALSE(App->abandonedThreads());
    // the twin service released everything (nothing was loaded) and the broker is closed
    EXPECT_EQ(Backend->snapshot().Released.size(), 0u);
    App->shutdown(); // idempotent
}

TEST(ServerApp, AnInvalidConfigurationStopsTheStart)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("badconfig");
    // a file that does not exist
    try
    {
        ServerApp::startFromArgs({"dt-server", "instance.config", (Dir.Path / "missing.json").string()},
                                 std::make_shared<TT::FakeTwinBackend>(), noEnvironment());
        FAIL() << "started without a configuration file";
    }
    catch (const ServerStartError &Error)
    {
        EXPECT_TRUE(contains(Error.what(), "cannot read configuration file")) << Error.what();
        EXPECT_TRUE(Capture.contains("cannot read configuration file"));
    }
    // a file that is not JSON
    const auto Broken = Dir.write("broken.json", "{ this is not json");
    EXPECT_THROW(ServerApp::startFromArgs({"dt-server", "instance.config", Broken.string()},
                                          std::make_shared<TT::FakeTwinBackend>(), noEnvironment()),
                 ServerStartError);
    // a value that is not allowed
    Json Config = baseConfig();
    Config["run"]["mqtt"]["protocol_version"] = "4";
    const std::string Message = startError(Dir, Config);
    EXPECT_TRUE(contains(Message, "run.mqtt.protocol_version")) << Message;
    // the error is logged as the Rust server does, nothing was started
    EXPECT_TRUE(Capture.contains("run.mqtt.protocol_version"));
}

TEST(ServerApp, TlsOptionErrorsStopTheStartBeforeAnythingElse)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("tlserr");
    const auto Cert = Testing::generateCert("localhost");
    const auto CertFile = Dir.write("cert.pem", Cert.CertPem);
    const auto KeyFile = Dir.write("key.pem", Cert.KeyPem);
    const auto Garbage = Dir.write("garbage.pem", "this is not a pem file");

    // only one of the two options
    Json Config = baseConfig();
    Config["run"]["mqtt"]["cert_chain"] = CertFile.string();
    std::string Message = startError(Dir, Config);
    EXPECT_TRUE(contains(Message, "cannot set up TLS for the MQTT broker: ")) << Message;

    // a file that does not exist
    Config["run"]["mqtt"]["cert_private_key"] = (Dir.Path / "nokey.pem").string();
    Message = startError(Dir, Config);
    EXPECT_TRUE(contains(Message, "cannot set up TLS for the MQTT broker: ")) << Message;

    // a key file without a key
    Config["run"]["mqtt"]["cert_private_key"] = Garbage.string();
    Message = startError(Dir, Config);
    EXPECT_TRUE(contains(Message, "cannot set up TLS for the MQTT broker: ")) << Message;

    // the TLS error comes first: no authentication warning, no broker
    EXPECT_FALSE(Capture.contains("MQTT authentication is disabled"));
    EXPECT_FALSE(Capture.contains("MQTT broker runs with TLS"));
}

TEST(ServerApp, TlsStartServesOverTls)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("tls");
    const auto Cert = Testing::generateCert("localhost");
    const auto CertFile = Dir.write("cert.pem", Cert.CertPem);
    const auto KeyFile = Dir.write("key.pem", Cert.KeyPem);
    Json Config = baseConfig();
    Config["run"]["mqtt"]["cert_chain"] = CertFile.string();
    Config["run"]["mqtt"]["cert_private_key"] = KeyFile.string();
    auto App = startApp(Dir, Config);
    EXPECT_TRUE(Capture.contains("MQTT broker runs with TLS"));
    EXPECT_FALSE(Capture.contains("runs in plain text"));

    Testing::PahoClient::Settings Settings;
    Settings.Scheme = "ssl";
    Settings.Host = "localhost";
    const std::string TrustStore = CertFile.string();
    Settings.Customize = [&](mqtt::connect_options_builder &Builder) {
        Builder.ssl(mqtt::ssl_options_builder().trust_store(TrustStore).enable_server_cert_auth(true).verify(true).finalize());
    };
    auto Sub = Testing::PahoClient::connect(App->mqttPort(), "tls-sub", Settings);
    auto Pub = Testing::PahoClient::connect(App->mqttPort(), "tls-pub", Settings);
    ASSERT_EQ(Sub->subscribe("tls/#", 1), std::vector<int>{1});
    Pub->publish("tls/x", "over tls", 1);
    EXPECT_EQ(Sub->nextPublish().Payload, "over tls");

    // a plain text client does not get through
    std::string Error;
    auto Plain = Testing::PahoClient::tryConnect(App->mqttPort(), "plain", plainSettings(), Error);
    EXPECT_EQ(Plain, nullptr);
    App->shutdown();
}

TEST(ServerApp, SysmlAuthenticationNeedsAUrl)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("sysmlurl");
    Json Config = baseConfig();
    Config["run"]["mqtt"]["authentication"] = "sysml";
    Config["sysml"]["url"] = "   ";
    const std::string Message = startError(Dir, Config);
    EXPECT_EQ(Message, "MQTT authentication needs the SysML backend: sysml.url is empty (or set run.mqtt.authentication to \"none\")");
    EXPECT_TRUE(Capture.contains(Message));
}

TEST(ServerApp, SysmlAuthenticationChecksTheClientsAtTheBackend)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("sysmlauth");
    TestSupport::FakeLoginServer Login(TestSupport::jsonReply("200 OK", R"({"bearer":"tok-1"})"));
    Json Config = baseConfig();
    Config["run"]["mqtt"]["authentication"] = "sysml";
    Config["sysml"]["url"] = "127.0.0.1";
    Config["sysml"]["port"] = Login.port();
    auto App = startApp(Dir, Config);
    EXPECT_TRUE(Capture.contains("MQTT clients are authenticated against the SysML backend login_url=http://127.0.0.1:" +
                                 std::to_string(Login.port()) + "/login"));
    EXPECT_FALSE(Capture.contains("sysml.url contains a scheme"));
    auto Client = Testing::PahoClient::connect(App->mqttPort(), "authed", withCredentials("alice", "pw"));
    EXPECT_TRUE(Client->isConnected());
    EXPECT_GE(Login.hits(), 1u);
    App->shutdown();
}

TEST(ServerApp, ASchemeInTheSysmlUrlIsWarnedAboutAndTheCredentialsInItAreHidden)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("sysmlscheme");
    Json Config = baseConfig();
    Config["run"]["mqtt"]["authentication"] = "sysml";
    Config["sysml"]["url"] = "http://login-user:pw-in-url@127.0.0.1:9";
    Config["sysml"]["port"] = 8089;
    auto App = startApp(Dir, Config);
    EXPECT_TRUE(Capture.contains("sysml.url contains a scheme, so sysml.port is ignored for the login URL"));
    EXPECT_TRUE(Capture.contains("login_url=http://***@127.0.0.1:9/login"));
    EXPECT_FALSE(Capture.contains("pw-in-url"));
    EXPECT_FALSE(Capture.contains("login-user"));
    App->shutdown();

    // no warning for port 80 and 443
    ScopedLogCapture Second;
    Config["sysml"]["port"] = 443;
    auto Again = startApp(Dir, Config);
    EXPECT_FALSE(Second.contains("sysml.url contains a scheme"));
    Again->shutdown();
}

TEST(ServerApp, TheApplicationKeyIsAnnouncedAndNeverLogged)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("appkey");
    Json Config = baseConfig();
    Config["sysml"]["application_key"] = "key-secret-456";
    Config["sysml"]["port"] = 8089;
    auto Backend = std::make_shared<TT::FakeTwinBackend>();
    auto App = startApp(Dir, Config, Backend);
    EXPECT_TRUE(Capture.contains("the session at the SysMLv2 server uses the application key (sysml.application_key) instead of user name and password"));
    EXPECT_TRUE(Capture.contains("the application key is sent with EVERY request to the SysMLv2 server, and this connection is plain HTTP"));
    EXPECT_FALSE(Capture.contains("uses user name and password;"));
    // the backend got the key, not the password
    EXPECT_TRUE(Testing::eventually([&] { return !Backend->snapshot().Logins.empty(); }));
    const auto Logins = Backend->snapshot().Logins;
    ASSERT_FALSE(Logins.empty());
    EXPECT_TRUE(Logins.front().isApplicationKey());
    EXPECT_EQ(Logins.front().ApplicationKey, "key-secret-456");
    App->shutdown();
    EXPECT_FALSE(Capture.contains("key-secret-456"));

    // on port 443 the key is sent over TLS: no warning
    ScopedLogCapture Second;
    Config["sysml"]["port"] = 443;
    auto Again = startApp(Dir, Config);
    EXPECT_TRUE(Second.contains("uses the application key"));
    EXPECT_FALSE(Second.contains("is plain HTTP"));
    Again->shutdown();
}

TEST(ServerApp, AnUnreachableSessionDatabaseStopsTheStartWithoutTheUrl)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("sessdb");
    Json Config = baseConfig();
    Config["run"]["mqtt"]["session_database_url"] = "postgres://dt:sess-secret-abc@127.0.0.1:1/db";
    const std::string Message = startError(Dir, Config);
    EXPECT_TRUE(contains(Message, "cannot start MQTT broker on port ")) << Message;
    EXPECT_TRUE(contains(Message, "cannot open the MQTT session database: ")) << Message;
    EXPECT_TRUE(contains(Message, "session database")) << Message;
    EXPECT_FALSE(contains(Message, "sess-secret-abc")) << Message;
    EXPECT_FALSE(contains(Message, "127.0.0.1")) << Message;
    EXPECT_TRUE(Capture.contains("MQTT sessions are stored in PostgreSQL (the URL is not logged)"));
    EXPECT_FALSE(Capture.contains("sess-secret-abc"));

    // an invalid URL is named as such and not echoed
    Config["run"]["mqtt"]["session_database_url"] = "this is not a url sess-secret-abc";
    const std::string Invalid = startError(Dir, Config);
    EXPECT_TRUE(contains(Invalid, "not a valid")) << Invalid;
    EXPECT_FALSE(contains(Invalid, "sess-secret-abc")) << Invalid;
    EXPECT_FALSE(Capture.contains("sess-secret-abc"));
}

TEST(ServerApp, WithSessionExpiryZeroThePersistenceIsOffAndTheStoreIsNotOpened)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("sessoff");
    Json Config = baseConfig();
    // would stop the start if it were opened
    Config["run"]["mqtt"]["session_database_url"] = "postgres://dt:sess-secret-abc@127.0.0.1:1/db";
    Config["run"]["mqtt"]["limits"]["session_expiry_max_s"] = 0;
    auto App = startApp(Dir, Config);
    EXPECT_TRUE(Capture.contains("MQTT session persistence is off because run.mqtt.limits.session_expiry_max_s is 0"));
    EXPECT_FALSE(Capture.contains("MQTT sessions are stored in PostgreSQL"));
    EXPECT_FALSE(Capture.contains("kept in memory only"));
    App->shutdown();
}

TEST(ServerApp, TheHistoryStoreIsConfiguredAndStoppedWithTheTimeLimit)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("history");
    auto Backend = std::make_shared<TT::FakeTwinBackend>();
    Json Config = baseConfig();
    Config["run"]["history"]["database_url"] = "postgres://dt:hist-secret-789@127.0.0.1:1/db";
    auto App = startApp(Dir, Config, Backend);
    EXPECT_TRUE(App->historyRunning());
    EXPECT_EQ(Backend->snapshot().ConfigureCalls, 1);
    EXPECT_TRUE(Capture.contains("history store configured"));
    EXPECT_FALSE(Capture.contains("history is disabled"));
    App->shutdown();
    EXPECT_EQ(Backend->snapshot().ShutdownStoreCalls, 1);
    EXPECT_TRUE(Capture.contains("history store stopped"));
    EXPECT_FALSE(Capture.contains("hist-secret-789"));
}

TEST(ServerApp, AHistoryStoreThatCannotBeConfiguredIsOnlyLogged)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("historyfail");
    auto Backend = std::make_shared<TT::FakeTwinBackend>();
    Backend->ConfigureResult = BackendStatus::fail({BackendError::Kind::Failed, "no way"});
    Json Config = baseConfig();
    Config["run"]["history"]["database_url"] = "postgres://dt:hist-secret-789@127.0.0.1:1/db";
    auto App = startApp(Dir, Config, Backend);
    EXPECT_FALSE(App->historyRunning());
    EXPECT_TRUE(Capture.contains("history is NOT recorded: cannot start the history store: no way"));
    // the server runs
    auto Client = Testing::PahoClient::connect(App->mqttPort(), "c", plainSettings());
    EXPECT_TRUE(Client->isConnected());
    App->shutdown();
    EXPECT_EQ(Backend->snapshot().ShutdownStoreCalls, 0);
    EXPECT_FALSE(Capture.contains("hist-secret-789"));
}

TEST(ServerApp, AFailedLoginToTheStructuraServerIsNeverFatal)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("loginfail");
    auto Backend = std::make_shared<TT::FakeTwinBackend>();
    Backend->configure([](TT::FakeTwinBackend &B) { B.failFirstLogins(1); });
    auto App = startApp(Dir, baseConfig(), Backend);
    EXPECT_TRUE(logEventually(Capture, "login to the Structura server failed"));
    EXPECT_TRUE(Capture.contains("connectToTwin requests will retry the login"));
    auto Client = Testing::PahoClient::connect(App->mqttPort(), "c", plainSettings());
    EXPECT_TRUE(Client->isConnected());
    App->shutdown();
}

TEST(ServerApp, ATwinIsLoadedThroughTheWholeStack)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("twin");
    auto Backend = TT::FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"level"});
    auto App = startApp(Dir, baseConfig(), Backend);
    auto Sub = Testing::PahoClient::connect(App->mqttPort(), "sub", plainSettings());
    auto Requester = Testing::PahoClient::connect(App->mqttPort(), "req", plainSettings());
    ASSERT_EQ(Sub->subscribe("Pump/#", 1), std::vector<int>{1});
    Requester->publish("connectToTwin", TT::connectRequest(TT::twinId(1)), 1);
    EXPECT_EQ(Sub->nextPublish().Topic, "Pump/level");
    EXPECT_EQ(Sub->nextPublish().Topic, "Pump/registerFunction");
    App->shutdown();
    // shutdown released the twin
    EXPECT_EQ(Backend->snapshot().Released, std::vector<std::string>{TT::twinId(1)});
    EXPECT_FALSE(App->abandonedThreads());
}

TEST(ServerApp, NoSecretReachesTheLogOrAnError)
{
    ScopedLogCapture Capture;
    Testing::TempDir Dir("secrets");
    Json Config = baseConfig();
    Config["sysml"]["password"] = "pw-secret-123";
    Config["sysml"]["application_key"] = "key-secret-456";
    Config["sysml"]["port"] = 8089;
    Config["run"]["history"]["database_url"] = "postgres://h:hist-secret-789@127.0.0.1:1/db";
    Config["run"]["mqtt"]["session_database_url"] = "postgres://s:sess-secret-abc@127.0.0.1:1/db";
    Config["run"]["mqtt"]["limits"]["session_expiry_max_s"] = 0;
    Config["run"]["api"]["listen"] = "127.0.0.1:0";
    Config["run"]["api"]["database_url"] = "postgres://a:api-secret-def@127.0.0.1:1/db";
    auto Backend = std::make_shared<TT::FakeTwinBackend>();
    auto App = startApp(Dir, Config, Backend);
    ASSERT_TRUE(App->apiPort().has_value());
    // the API reaches for the database that does not exist: its error must not quote the URL either
    const auto Reply = ApiTest::get(*App->apiPort(), "/projects");
    EXPECT_EQ(Reply.Status, 503);
    expectNoSecrets(Reply.Body, "the body of the API answer");
    App->shutdown();
    expectNoSecrets(Capture.text(), "the log");

    // and the failing starts
    Json Failing = baseConfig();
    Failing["sysml"]["password"] = "pw-secret-123";
    Failing["run"]["mqtt"]["session_database_url"] = "postgres://s:sess-secret-abc@127.0.0.1:1/db";
    expectNoSecrets(startError(Dir, Failing), "the start error");
    expectNoSecrets(Capture.text(), "the log after the failing start");
    // the redacted configuration shows that the keys are there
    EXPECT_TRUE(Capture.contains("<redacted>"));
}

TEST(ServerApp, WaitForSignalReturnsWhenTheProcessIsAskedToStop)
{
    std::promise<void> Ready;
    std::future<void> IsReady = Ready.get_future();
    std::thread Waiter([&] { waitForSignal([&] { Ready.set_value(); }); });
    ASSERT_EQ(IsReady.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    std::raise(SIGTERM);
    // returns: the handler was installed before the signal, so the process is still here
    Waiter.join();
}

TEST(ServerApp, ASecondSignalDuringTheShutdownIsIgnoredAndTheHandlersStayInstalled)
{
    ScopedLogCapture Capture;
    std::promise<void> Ready;
    std::future<void> IsReady = Ready.get_future();
    std::optional<ShutdownSignals> Signals;
    std::thread Installer([&] { Signals.emplace([&] { Ready.set_value(); }); });
    ASSERT_EQ(IsReady.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    Installer.join();

    std::raise(SIGTERM);
    ASSERT_TRUE(Signals->waitFor(std::chrono::seconds(10)));
    // the "shutdown" runs: more signals neither end the process nor start anything
    std::raise(SIGINT);
    std::raise(SIGTERM);
    EXPECT_TRUE(logEventually(Capture, "shutdown already in progress"));
    Signals->markFinished();
    // still installed: the process is here after another signal
    std::raise(SIGTERM);
    Signals.reset();
}

#ifdef _WIN32
TEST(ServerApp, AClosedConsoleRequestsTheStopAndWaitsForTheShutdown)
{
    ShutdownSignals Signals;
    // other events are not handled here (Ctrl-C and Ctrl-Break are signals)
    EXPECT_FALSE(ShutdownSignals::handleConsoleEvent(0 /* CTRL_C_EVENT */));

    std::promise<bool> Handled;
    std::future<bool> Result = Handled.get_future();
    std::thread Handler([&] { Handled.set_value(ShutdownSignals::handleConsoleEvent(2 /* CTRL_CLOSE_EVENT */, std::chrono::seconds(30))); });
    ASSERT_TRUE(Signals.waitFor(std::chrono::seconds(10)));
    // the handler blocks until the shutdown is finished
    EXPECT_EQ(Result.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout);
    Signals.markFinished();
    ASSERT_EQ(Result.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_TRUE(Result.get());
    Handler.join();

    // a shutdown that never finishes releases the handler after its time limit
    ShutdownSignals Second;
    const auto Start = std::chrono::steady_clock::now();
    EXPECT_TRUE(ShutdownSignals::handleConsoleEvent(5 /* CTRL_LOGOFF_EVENT */, std::chrono::milliseconds(300)));
    EXPECT_GE(std::chrono::steady_clock::now() - Start, std::chrono::milliseconds(250));
    EXPECT_TRUE(Second.waitFor(std::chrono::seconds(1)));
}
#endif
