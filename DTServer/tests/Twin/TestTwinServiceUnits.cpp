// Unit tests of the helpers of the twin service (the `mod tests` of DTServerRust/src/twin/mod.rs), of the store monitor
// (the tests of DTServerRust/src/main.rs) and of the start/stop contract of the service.

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "Logging/Log.h"
#include "Twin/TwinTestSupport.h"

using namespace TwinTest;

namespace
{
    const std::string SomeValue = R"({"time_point":"2026-11-19T10:00:00Z","value":1})";

    std::unordered_set<std::string> setOf(std::initializer_list<const char *> Paths)
    {
        std::unordered_set<std::string> Result;
        for (const char *Path : Paths)
            Result.insert(Path);
        return Result;
    }

    std::vector<std::string> pathsOf(const std::vector<TwinElement> &Elements)
    {
        std::vector<std::string> Result;
        for (const TwinElement &Item : Elements)
            Result.push_back(Item.Path);
        return Result;
    }
}

// --- DTServerRust/src/twin/mod.rs `mod tests` ---------------------------------------------------------------------

TEST(TwinServiceUnitTest, DerivedValuesGoToTheListedTopic)
{
    const auto Paths = setOf({"a/x", "a/f/return", "a/f/add"});
    DerivedTopics Result = derivedTopics(
        {element("a/x", SomeValue), element("a/f", SomeValue), element("a/unknown", SomeValue), element("a/x", "{value=0}")}, Paths);
    EXPECT_EQ(pathsOf(Result.Topics), (std::vector<std::string>{"a/x", "a/f/return"}));
    EXPECT_EQ(Result.Dropped, 2u);
}

TEST(TwinServiceUnitTest, AfterARuntimeRegistrationTheReturnTopicWins)
{
    // the variable was listed as `a/v` at the load; the registration added `a/v/return` (and kept `a/v`)
    DerivedTopics Result = derivedTopics({element("a/v", SomeValue)}, setOf({"a/v", "a/v/return", "a/v/add"}));
    EXPECT_EQ(Result.Dropped, 0u);
    ASSERT_EQ(Result.Topics.size(), 1u);
    EXPECT_EQ(Result.Topics[0].Path, "a/v/return");
    // before the registration the plain topic is used
    Result = derivedTopics({element("a/v", SomeValue)}, setOf({"a/v"}));
    ASSERT_EQ(Result.Topics.size(), 1u);
    EXPECT_EQ(Result.Topics[0].Path, "a/v");
}

TEST(TwinServiceUnitTest, FunctionPayloadsAreRecognizedByShape)
{
    // valid and invalid (NaN dumped as null) function payloads are both never forwardable
    EXPECT_TRUE(isFunctionPayload(R"({"time_point":"2026-11-19T10:00:00Z","parameters":[{"name":"p","value":1.0}]})"));
    EXPECT_TRUE(isFunctionPayload(R"({"time_point":"2026-11-19T10:00:00Z","parameters":[{"name":"p","value":null}]})"));
    EXPECT_FALSE(isFunctionPayload(R"({"time_point":"2026-11-19T10:00:00Z","value":1.0})"));
    EXPECT_FALSE(isFunctionPayload(""));
    EXPECT_FALSE(isFunctionPayload("[]"));
}

TEST(TwinServiceUnitTest, ARejectedApplicationKeyIsNamedInTheError)
{
    const BackendError Error = applicationKeyRejected("Unauthorized");
    EXPECT_EQ(Error.ErrorKind, BackendError::Kind::Unauthorized);
    const std::string Text = Error.what();
    EXPECT_NE(Text.find("rejected the application key"), std::string::npos) << Text;
    EXPECT_NE(Text.find("HTTP 401"), std::string::npos) << Text;
    EXPECT_NE(Text.find("Detail: Unauthorized"), std::string::npos) << Text;
    // never the advice for an expired session
    EXPECT_EQ(Text.find("log in again"), std::string::npos) << Text;
    EXPECT_EQ(Text.find("expired"), std::string::npos) << Text;
}

TEST(TwinServiceUnitTest, TwinNames)
{
    EXPECT_FALSE(checkTwinName("Pump"));
    EXPECT_FALSE(checkTwinName("My Pump 2"));
    EXPECT_FALSE(checkTwinName("Pumpe-\xC3\x84"));
    EXPECT_FALSE(checkTwinName("a$b"));
    for (const std::string_view Bad : {std::string_view(""), std::string_view("+"), std::string_view("#"),
                                       std::string_view("a+b"), std::string_view("a#"), std::string_view("a/b"),
                                       std::string_view("/a"), std::string_view("a\0b", 3), std::string_view("$SYS"),
                                       std::string_view("$x")})
        EXPECT_TRUE(checkTwinName(Bad).has_value()) << Bad;
}

TEST(TwinServiceUnitTest, ElementPaths)
{
    EXPECT_TRUE(validElementPath("speed"));
    EXPECT_TRUE(validElementPath("Motor/Rotor/speed"));
    for (const std::string_view Bad : {std::string_view(""), std::string_view("/"), std::string_view("a//b"),
                                       std::string_view("/a"), std::string_view("a/"), std::string_view("a/+"),
                                       std::string_view("+"), std::string_view("a/#"), std::string_view("#"),
                                       std::string_view("a\0", 2)})
        EXPECT_FALSE(validElementPath(Bad)) << Bad;
}

// --- extras for what the Rust tests cover inside other tests -----------------------------------------------------

TEST(TwinServiceUnitTest, ForwardablePathsExcludeFunctionPayloadsEvenWhenInvalid)
{
    const std::string Invalid = R"({"time_point":"2026-11-19T10:00:00Z","parameters":[{"name":"p","value":null}]})";
    const auto Paths = forwardablePaths({element("a/x", SomeValue), element("a/f/add", FunctionPayload), element("a/g/add", Invalid),
                                         element("a/broken", "{value=0}")});
    EXPECT_EQ(Paths, setOf({"a/x", "a/broken"}));
}

TEST(TwinServiceUnitTest, CredentialsFromTheConfiguration)
{
    EXPECT_EQ(makeCredentials("bob", "hunter2", ""), Credentials::password("bob", "hunter2"));
    // the key replaces user name and password
    const Credentials Key = makeCredentials("bob", "hunter2", "sysml_ak_topsecret");
    EXPECT_EQ(Key, Credentials::applicationKey("sysml_ak_topsecret"));
    EXPECT_TRUE(Key.isApplicationKey());
    EXPECT_EQ(Key.describe().find("topsecret"), std::string::npos);
}

TEST(TwinServiceUnitTest, ShutdownTimeoutIsLongerThanBothPhases)
{
    EXPECT_EQ(TwinOptions().shutdownTimeout(), std::chrono::seconds(15));
}

// --- DTServerRust/src/main.rs tests -------------------------------------------------------------------------------

TEST(StoreMonitorTest, ASlowStartIsNotWarnedAbout)
{
    ConnectionWatch Watch;
    const auto Secs = [](int N) { return std::chrono::seconds(N); };
    // disconnected in the first moments: nothing
    EXPECT_EQ(Watch.observe(false, Secs(0)), std::nullopt);
    EXPECT_EQ(Watch.observe(false, Secs(2)), std::nullopt);
    // the connection comes up: said once
    EXPECT_EQ(Watch.observe(true, Secs(4)), ConnectionEvent::Connected);
    EXPECT_EQ(Watch.observe(true, Secs(6)), std::nullopt);
    // lost later: warned at once, once
    EXPECT_EQ(Watch.observe(false, Secs(8)), ConnectionEvent::Lost);
    EXPECT_EQ(Watch.observe(false, Secs(10)), std::nullopt);
    EXPECT_EQ(Watch.observe(true, Secs(12)), ConnectionEvent::Connected);
}

TEST(StoreMonitorTest, AStoreThatNeverConnectsIsWarnedAboutOnceAfterTheGracePeriod)
{
    ConnectionWatch Watch;
    const auto Secs = [](int N) { return std::chrono::seconds(N); };
    EXPECT_EQ(Watch.observe(false, Secs(29)), std::nullopt);
    EXPECT_EQ(Watch.observe(false, StoreConnectGrace), ConnectionEvent::StillNotConnected);
    EXPECT_EQ(Watch.observe(false, Secs(40)), std::nullopt);
    // and still says so when it connects in the end
    EXPECT_EQ(Watch.observe(true, Secs(50)), ConnectionEvent::Connected);
}

namespace
{
    StoreSettings settingsWithSecret()
    {
        StoreSettings Settings;
        Settings.DatabaseUrl = "postgres://user:topsecretpw@db/history";
        return Settings;
    }
}

TEST(StoreMonitorTest, NoDatabaseUrlMeansNoHistory)
{
    ScopedLogCapture Log;
    auto Backend = std::make_shared<FakeTwinBackend>();
    EXPECT_EQ(StoreMonitor::start(Backend, StoreSettings{}), nullptr);
    EXPECT_EQ(Backend->snapshot().ConfigureCalls, 0);
    EXPECT_TRUE(Log.contains("history is disabled"));
}

TEST(StoreMonitorTest, AStoreThatCannotStartIsLoggedAndTheServerGoesOn)
{
    ScopedLogCapture Log;
    auto Backend = std::make_shared<FakeTwinBackend>();
    Backend->ConfigureResult = BackendStatus::fail(failed("second configuration"));
    EXPECT_EQ(StoreMonitor::start(Backend, settingsWithSecret()), nullptr);
    EXPECT_TRUE(Log.contains("history is NOT recorded: cannot start the history store: second configuration")) << Log.text();
    EXPECT_EQ(Log.text().find("topsecretpw"), std::string::npos);
}

TEST(StoreMonitorTest, LogsTheConnectionAndTheCountersAndShutsTheStoreDown)
{
    ScopedLogCapture Log;
    auto Backend = std::make_shared<FakeTwinBackend>();
    Backend->Stats.Enabled = true;
    Backend->Stats.Connected = true;
    Backend->Stats.Written = 42;
    {
        auto Monitor = StoreMonitor::start(Backend, settingsWithSecret(), std::chrono::milliseconds(5));
        ASSERT_NE(Monitor, nullptr);
        // the first check is immediate, the counters come with the fifth
        waitUntil("connected logged", [&] { return Log.contains("history database connected"); });
        waitUntil("counters logged", [&] { return Log.contains("written_rows=42"); });
        Monitor->stop();
        EXPECT_EQ(Backend->snapshot().ShutdownStoreCalls, 1);
        Monitor->stop(); // idempotent
        EXPECT_EQ(Backend->snapshot().ShutdownStoreCalls, 1);
    }
    EXPECT_TRUE(Log.contains("history store stopped")) << Log.text();
    EXPECT_EQ(Log.text().find("topsecretpw"), std::string::npos) << "the database URL is never logged";
}

TEST(StoreMonitorTest, TheDestructorStopsTheStore)
{
    auto Backend = std::make_shared<FakeTwinBackend>();
    {
        auto Monitor = StoreMonitor::start(Backend, settingsWithSecret(), std::chrono::milliseconds(5));
        ASSERT_NE(Monitor, nullptr);
    }
    EXPECT_EQ(Backend->snapshot().ShutdownStoreCalls, 1);
}

// --- start and stop of the service -------------------------------------------------------------------------------

TEST(TwinServiceStartTest, ADefaultHubIsClosedAndStartFails)
{
    TwinStartResult Started = TwinService::start(Hub(), std::make_shared<UnavailableBackend>(), defaultOptions());
    EXPECT_FALSE(Started);
    ASSERT_TRUE(Started.Error.has_value());
    EXPECT_EQ(*Started.Error, HubError::Closed);
}

TEST(TwinServiceStartTest, TheServiceConfiguresAndShutsDownTheStoreLast)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    TwinOptions Options = defaultOptions();
    Options.Store = settingsWithSecret();
    Options.StoreStatsInterval = std::chrono::milliseconds(10);
    {
        Fixture F(Backend, Options);
        EXPECT_EQ(Backend->snapshot().ConfigureCalls, 1);
        Client Requester(F.Broker);
        Requester.publish("connectToTwin", connectRequest(twinId(1)));
        waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
        F.shutdown();
        const FakeState State = Backend->snapshot();
        EXPECT_EQ(State.Released, std::vector<std::string>{twinId(1)});
        EXPECT_EQ(State.ShutdownStoreCalls, 1);
    }
}

TEST(TwinServiceStartTest, StopIsIdempotentAndTheDestructorStops)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    Fixture F(Backend);
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    F.Service->stop(); // before the broker was closed: the service also stops by itself
    F.Service->stop();
    EXPECT_EQ(Backend->snapshot().Released, std::vector<std::string>{twinId(1)});
    F.Service.reset();
    EXPECT_EQ(Backend->snapshot().Released.size(), 1u);
}

/** A backend call that hangs must not make stop() hang: after the limits the thread is abandoned and a warning logged. */
TEST(TwinServiceStartTest, AHangingBackendCallDoesNotHoldBackStopBeyondTheLimits)
{
    ScopedLogCapture Log;
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    TwinOptions Options = defaultOptions();
    Options.ForwarderDrainTimeout = std::chrono::milliseconds(300);
    Options.ReleaseTimeout = std::chrono::milliseconds(300);
    Options.ShutdownMargin = std::chrono::milliseconds(1000);
    LatchPtr Hang = makeLatch();
    Backend->blockUpdates({Hang});
    {
        LoadedPump Pump(Backend, Options);
        Pump.Requester.publish("Pump/x", integerNow(1));
        waitUntil("the call hangs", [&] { return Backend->updates().size() == 1; });
        const auto Started = std::chrono::steady_clock::now();
        Pump.F.shutdown();
        const auto Took = std::chrono::steady_clock::now() - Started;
        EXPECT_LT(Took, std::chrono::seconds(10));
        EXPECT_TRUE(Log.contains("did not end in time and is abandoned")) << Log.text();
        // the twin is released although the call never returned
        EXPECT_EQ(Backend->snapshot().Released, std::vector<std::string>{twinId(1)});
        // the abandoned thread ends when its call returns and publishes nothing any more
        Hang->open();
        waitUntil("the call returned", [&] { return Backend->snapshot().UpdatesFinished == 1; });
    }
}
