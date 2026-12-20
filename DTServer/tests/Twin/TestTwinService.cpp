// Port of DTServerRust/tests/twin_integration.rs: the twin logic with a fake backend. The Rust tests drive a real broker
// with MQTT clients; here "a client publishes X" is a publish with Origin::Client into an in-process hub (FakeBroker)
// and "a subscriber receives Y" is a hub subscription (Watcher). Test names and assertions follow the Rust tests.
// Where the Rust tests slept to order events, these tests use latches of the fake backend (FakeTwinBackend::blockUpdates,
// blockNextLoad, blockChecks) and counters; negative checks ("nothing else is published") can only be bounded by time.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Twin/TwinTestSupport.h"

using namespace TwinTest;

namespace
{
    constexpr milliseconds Quiet{150};

    using Pairs = std::vector<std::pair<std::string, std::string>>;

    FunctionRegistrationRequest emptyRegistration()
    {
        return FunctionRegistrationRequest::empty();
    }

    const std::string RegistrationJson =
        R"({"linked_variable_return":"","linked_variables":[],"qualified_name":"Pump::f"})";

    /** The updates the backend has seen, as paths. */
    std::vector<std::string> updatePaths(const FakeTwinBackend &Backend)
    {
        std::vector<std::string> Paths;
        for (const UpdateCall &Call : Backend.updates())
            Paths.push_back(Call.Path);
        return Paths;
    }
}

TEST(TwinServiceTest, ConnectPublishesTheInterfaceAndForwardsRegistrations)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed", "Motor/temp", "level"});
    Fixture F(Backend);

    Watcher W(F.Broker, "Pump/#");
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));

    // one initial value per element, then the empty registration request
    std::vector<std::string> Topics;
    for (int I = 0; I < 3; ++I)
    {
        const Published Item = W.next();
        const PayloadResult<ValuePayload> Valued = classify(Item.Payload);
        ASSERT_TRUE(Valued.ok()) << "the initial value is a valid payload: " << Item.Payload;
        EXPECT_EQ(Valued.value().Content, Value::integer(0)) << Item.Topic;
        const std::int64_t Age = nowUnixMs() - toUnixMillis(Valued.value().Time);
        EXPECT_LT(std::abs(Age), 60000) << "time_point is now-ish";
        Topics.push_back(Item.Topic);
    }
    std::sort(Topics.begin(), Topics.end());
    EXPECT_EQ(Topics, (std::vector<std::string>{"Pump/Motor/speed", "Pump/Motor/temp", "Pump/level"}));
    const Published Marker = W.next();
    EXPECT_EQ(Marker.Topic, "Pump/registerFunction");
    const auto Request = FunctionRegistrationRequest::fromJson(Marker.Payload);
    ASSERT_TRUE(Request.ok());
    EXPECT_EQ(Request.value(), emptyRegistration());
    EXPECT_EQ(Backend->loads(), (Pairs{{Project, twinId(1)}}));
    // the server's own empty request reaches the forwarder but is not forwarded to the backend
    const TwinStats &Stats = F.stats();
    waitUntil("own request seen", [&] { return get(Stats.RegistrationMessages) == 1; });
    EXPECT_EQ(get(Stats.RegistrationsIgnored), 1u);
    EXPECT_TRUE(Backend->registered().empty());

    // a client registers a function: forwarded as it came
    const std::string Registration = registrationRequest();
    Requester.publish("Pump/registerFunction", Registration);
    waitUntil("registration forwarded", [&] { return !Backend->registered().empty(); });
    EXPECT_EQ(Backend->registered(), (Pairs{{twinId(1), Registration}}));

    // garbage and nameless requests are ignored
    Requester.publish("Pump/registerFunction", "not json");
    FunctionRegistrationRequest Nameless;
    Nameless.QualifiedName = "  ";
    Requester.publish("Pump/registerFunction", Nameless.toJson());
    waitUntil("both bad requests seen", [&] { return get(Stats.RegistrationsIgnored) == 3; });
    EXPECT_EQ(get(Stats.RegistrationMessages), 4u);
    EXPECT_EQ(get(Stats.RegistrationsForwarded), 1u);
    EXPECT_EQ(Backend->registered().size(), 1u);

    // clean shutdown: the hub closes, the twin is released
    F.shutdown();
    EXPECT_EQ(Backend->snapshot().Released, std::vector<std::string>{twinId(1)});
}

/** Rust `str::trim` removes Unicode white space: a name of NBSP / U+3000 only is no name. */
TEST(TwinServiceTest, ANameOfUnicodeWhiteSpaceOnlyIsIgnored)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LoadedPump P(Backend);
    for (const char *Name : {"\xC2\xA0", "\xE3\x80\x80", " \xC2\xA0\xE3\x80\x80\t"})
    {
        FunctionRegistrationRequest Nameless;
        Nameless.QualifiedName = Name;
        P.Requester.publish("Pump/registerFunction", Nameless.toJson());
    }
    waitUntil("all three seen", [&] { return get(P.F.stats().RegistrationsIgnored) >= 3; });
    // the server's own empty request of the load is ignored as well
    EXPECT_EQ(get(P.F.stats().RegistrationsForwarded), 0u);
    EXPECT_TRUE(Backend->registered().empty());
    P.F.shutdown();
}

TEST(TwinServiceTest, DuplicateRequestWhileADownloadRunsIsSkipped)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LatchPtr Gate = makeLatch();
    Backend->blockNextLoad(Gate);
    Fixture F(Backend, withReload());
    Watcher W(F.Broker, "Pump/#");
    Client Requester(F.Broker);

    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("download started", [&] { return Backend->loads().size() == 1; });
    // the same twin again, twice, while the first download is blocked
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("duplicates seen", [&] { return get(F.stats().Skipped) == 2; });
    EXPECT_EQ(Backend->loads().size(), 1u) << "no second download";

    Gate->open();
    EXPECT_EQ(W.next().Topic, "Pump/x");
    EXPECT_EQ(W.next().Topic, "Pump/registerFunction");
    // exactly one interface was published: there was exactly one download
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    EXPECT_EQ(Backend->loads().size(), 1u);

    // after the download a new request is accepted again (reload)
    requestTwin(F, Requester, twinId(1));
    waitUntil("second download", [&] { return Backend->loads().size() == 2; });
    EXPECT_EQ(W.next().Topic, "Pump/x");
    F.shutdown();
}

TEST(TwinServiceTest, ReloadKeepsASingleRegistrationForwarder)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    Fixture F(Backend, withReload());
    Client Requester(F.Broker);
    for (std::uint64_t Expected = 1; Expected <= 2; ++Expected)
    {
        requestTwin(F, Requester, twinId(1));
        waitUntil("loaded", [&] { return get(F.stats().Loaded) == Expected; });
    }
    Requester.publish("Pump/registerFunction", RegistrationJson);
    const TwinStats &Stats = F.stats();
    waitUntil("forwarded", [&] { return !Backend->registered().empty(); });
    // two own requests (one per load) and the client's: a second forwarder would see the client's message too
    waitUntil("messages seen", [&] { return get(Stats.RegistrationMessages) >= 3; });
    EXPECT_EQ(get(Stats.RegistrationMessages), 3u);
    EXPECT_EQ(Backend->registered().size(), 1u) << "forwarded exactly once";
    F.shutdown();
}

/**
 * Both forwarding threads of a twin (function registrations and variable updates) must stay alive after the load. They
 * used to be stored under the same key, so the second one aborted the first.
 */
TEST(TwinServiceTest, RegistrationsAndVariableUpdatesBothReachTheBackend)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    Fixture F(Backend);
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });

    Requester.publish("Pump/registerFunction", RegistrationJson);
    const std::string Update = integerNow(7);
    const std::int64_t BeforeMs = nowUnixMs();
    Requester.publish("Pump/Motor/speed", Update);

    waitUntil("registration and update forwarded", [&] { return !Backend->registered().empty() && !Backend->updates().empty(); });
    EXPECT_EQ(Backend->registered(), (Pairs{{twinId(1), RegistrationJson}}));
    const std::vector<UpdateCall> Updates = Backend->updates();
    ASSERT_EQ(Updates.size(), 1u);
    EXPECT_EQ(Updates[0].Twin, twinId(1));
    EXPECT_EQ(Updates[0].Path, "Motor/speed");
    EXPECT_EQ(Updates[0].Payload, Update);
    // the arrival time is the time the hub accepted the message
    const std::int64_t AfterMs = nowUnixMs();
    EXPECT_GE(Updates[0].ReceivedAtMs, BeforeMs);
    EXPECT_LE(Updates[0].ReceivedAtMs, AfterMs);
    F.shutdown();
}

/**
 * The arrival time is stamped where the broker accepts the PUBLISH, not when the forwarder gets to the message: the first
 * update is slow in the backend, so the second waits in the queue, and its stamp must be the one the hub gave it (here set
 * explicitly in the past, so that a re-stamping forwarder would be caught at once).
 */
TEST(TwinServiceTest, TheArrivalTimeIsTakenAtTheBrokerNotInTheForwarder)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LatchPtr Slow = makeLatch();
    Backend->blockUpdates({Slow});
    Fixture F(Backend);
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    const std::string Update = integerNow(1);
    const std::int64_t Now = nowUnixMs();
    Requester.publishAt("Pump/x", Update, Now - 5000);
    Requester.publishAt("Pump/x", Update, Now - 4000);
    waitUntil("the first update runs", [&] { return Backend->updates().size() == 1; });
    Slow->open();
    waitUntil("both updates arrived", [&] { return Backend->updates().size() == 2; });
    const std::vector<UpdateCall> Updates = Backend->updates();
    const std::vector<std::int64_t> Calls = Backend->snapshot().UpdateCallsMs;
    EXPECT_EQ(Updates[0].ReceivedAtMs, Now - 5000);
    EXPECT_EQ(Updates[1].ReceivedAtMs, Now - 4000);
    // forwarder stamping would give ~0 here
    EXPECT_GE(Calls[1] - Updates[1].ReceivedAtMs, 3000);
    F.shutdown();
}

/** At shutdown the forwarders work off what is queued and a running backend call ends before the twins are released. */
TEST(TwinServiceTest, ShutdownDrainsQueuedUpdatesBeforeReleasing)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LatchPtr Slow = makeLatch();
    Backend->blockUpdates({Slow});
    Fixture F(Backend);
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    const std::string Update = integerNow(1);
    for (int I = 0; I < 3; ++I)
        Requester.publish("Pump/x", Update);
    // the first call is running, the other two are queued
    waitUntil("first call started", [&] { return !Backend->updates().empty(); });
    F.Broker.close();
    std::future<void> Stopping = std::async(std::launch::async, [&] { F.Service->stop(); });
    // the stop waits for the running call (a negative check, bounded by time)
    EXPECT_EQ(Stopping.wait_for(Quiet), std::future_status::timeout);
    Slow->open();
    Stopping.get();
    const FakeState State = Backend->snapshot();
    EXPECT_EQ(State.Updates.size(), 3u) << "queued updates are not lost";
    EXPECT_EQ(State.UpdatesFinished, 3u) << "no call is left running";
    EXPECT_EQ(State.Released, std::vector<std::string>{twinId(1)});
    EXPECT_FALSE(F.Service->abandonedThreads());
}

/**
 * A download that is blocked in the backend when stop() is called does not eat the drain time of the forwarders: the
 * queued client updates are applied. The download is abandoned afterwards (abandonedThreads()).
 */
TEST(TwinServiceTest, ABlockedDownloadDoesNotPreventQueuedUpdatesFromBeingApplied)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    Backend->addTwin(twinId(2), "Valve", {"open"});
    LatchPtr Slow = makeLatch();
    Backend->blockUpdates({Slow});
    TwinOptions Options = defaultOptions();
    Options.ForwarderDrainTimeout = milliseconds(2000);
    Options.ReleaseTimeout = milliseconds(1000);
    Fixture F(Backend, Options);
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    LatchPtr Download = makeLatch();
    Backend->blockNextLoad(Download);
    Requester.publish("connectToTwin", connectRequest(twinId(2)));
    waitUntil("the download of twin 2 is blocked", [&] { return Backend->snapshot().Loads.size() == 2; });
    const std::string Update = integerNow(1);
    for (int I = 0; I < 3; ++I)
        Requester.publish("Pump/x", Update);
    waitUntil("first call started", [&] { return !Backend->updates().empty(); });
    std::future<void> Stopping = std::async(std::launch::async, [&] { F.Service->stop(); });
    EXPECT_EQ(Stopping.wait_for(Quiet), std::future_status::timeout);
    Slow->open();
    // the forwarders drain first; the blocked download gets what is left and is then abandoned
    waitUntil("all updates applied", [&] { return Backend->snapshot().UpdatesFinished == 3; });
    EXPECT_EQ(Backend->snapshot().Updates.size(), 3u) << "queued updates are not lost";
    Stopping.get();
    EXPECT_TRUE(F.Service->abandonedThreads());
    Download->open(); // the abandoned thread ends; it publishes nothing and never touches the hub
    waitUntil("the abandoned download ended", [&] { return F.Service->pendingDownloads() == 0; });
    EXPECT_EQ(get(F.stats().Loaded), 1u);
}

/** A reload waits for a backend call of the old forwarders before it goes on. */
TEST(TwinServiceTest, ReloadWaitsForARunningUpdateCall)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LatchPtr Slow = makeLatch();
    Backend->blockUpdates({Slow});
    Fixture F(Backend, withReload());
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    Requester.publish("Pump/x", integerNow(1));
    waitUntil("call running", [&] { return !Backend->updates().empty(); });
    requestTwin(F, Requester, twinId(1));
    waitUntil("the reload is loaded and waits for the gate", [&] { return Backend->loads().size() == 2 && F.Service->gateWaiters(twinId(1)) == 1; });
    EXPECT_EQ(get(F.stats().Loaded), 1u) << "the reload waits for the running call";
    Slow->open();
    waitUntil("reloaded", [&] { return get(F.stats().Loaded) == 2; });
    EXPECT_EQ(Backend->snapshot().UpdatesFinished, 1u) << "the reload went on only after the call of the old forwarder ended";
    F.shutdown();
}

/**
 * A backend call of the old forwarder that does not return must not stall the reloaded twin for good: after the reload gave
 * up waiting, the new forwarders work with a new gate.
 */
TEST(TwinServiceTest, AHungCallOfTheOldLoadDoesNotStallTheReloadedTwin)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    // "hangs" until the end of the test; the reload gives up after 150 ms
    LatchPtr Hang = makeLatch();
    Backend->blockUpdates({Hang});
    TwinOptions Options = withReload();
    Options.ReloadGateTimeout = milliseconds(150);
    Fixture F(Backend, Options);
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    const std::string Update = integerNow(1);
    Requester.publish("Pump/x", Update);
    waitUntil("call running", [&] { return !Backend->updates().empty(); });
    requestTwin(F, Requester, twinId(1));
    waitUntil("reloaded", [&] { return get(F.stats().Loaded) == 2; });
    const auto Reloaded = std::chrono::steady_clock::now();
    EXPECT_EQ(Backend->snapshot().UpdatesFinished, 0u) << "the old call is still running";
    Requester.publish("Pump/x", Update);
    waitUntil("update of the new load", [&] { return Backend->updates().size() == 2; });
    EXPECT_LT(std::chrono::steady_clock::now() - Reloaded, milliseconds(1500)) << "the new forwarder waited for the old call";
    F.Broker.close();
    std::future<void> Stopping = std::async(std::launch::async, [&] { F.Service->stop(); });
    // shutdown waits for the old call
    EXPECT_EQ(Stopping.wait_for(Quiet), std::future_status::timeout);
    Hang->open();
    Stopping.get();
    EXPECT_EQ(Backend->snapshot().UpdatesFinished, 2u);
}

/** After a reload only the new forwarders run: an update reaches the backend once, not once per load. */
TEST(TwinServiceTest, ReloadKeepsASingleVariableForwarder)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    Fixture F(Backend, withReload());
    Client Requester(F.Broker);
    for (std::uint64_t Expected = 1; Expected <= 2; ++Expected)
    {
        requestTwin(F, Requester, twinId(1));
        waitUntil("loaded", [&] { return get(F.stats().Loaded) == Expected; });
    }
    Requester.publish("Pump/x", integerNow(1));
    waitUntil("update forwarded", [&] { return !Backend->updates().empty(); });
    // give a second (wrong) forwarder time to deliver as well
    std::this_thread::sleep_for(Quiet);
    EXPECT_EQ(Backend->updates().size(), 1u) << "forwarded exactly once";
    F.shutdown();
}

TEST(TwinServiceTest, BackendErrorDoesNotStopTheService)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(2), "Valve", {"open"});
    Backend->configure([](FakeTwinBackend &B) { B.Failing.insert(twinId(1)); });
    Fixture F(Backend);
    Watcher W(F.Broker, "#");
    Client Requester(F.Broker);

    // an HTTP error of the backend, and a twin the backend does not know
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    Requester.publish("connectToTwin", connectRequest(twinId(3)));
    waitUntil("both failed", [&] { return get(F.stats().Failed) == 2; });
    // the service is still there: a good twin loads
    Requester.publish("connectToTwin", connectRequest(twinId(2)));
    while (W.next().Topic != "Valve/open")
    {
    }
    // counted after the publication has been delivered (the service flushes the hub first)
    waitUntil("counted", [&] { return get(F.stats().Loaded) == 1; });
    EXPECT_EQ(get(F.stats().Loaded), 1u);
    // a failed twin can be requested again (the in-progress mark was removed)
    Backend->configure([](FakeTwinBackend &B) { B.Failing.erase(twinId(1)); });
    Backend->addTwin(twinId(1), "Pump", {"x"});
    requestTwin(F, Requester, twinId(1));
    while (W.next().Topic != "Pump/x")
    {
    }
    F.shutdown();
}

TEST(TwinServiceTest, MalformedConnectPayloadsAreIgnored)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    Fixture F(Backend);
    Watcher W(F.Broker, "Pump/#");
    Client Requester(F.Broker);
    const auto Text = [](const std::string &Content) { return std::vector<std::uint8_t>(Content.begin(), Content.end()); };
    const std::vector<std::vector<std::uint8_t>> Payloads = {
        Text("garbage"),
        {},
        Text(R"({"twin_id":"not-a-uuid","project_id":"also-not"})"),
        Text(R"({"twin_id":"123e4567-e89b-12d3-a456-426614174000"})"),
        {0xff, 0xfe, 0x00},
        Text("[]")};
    for (const auto &Payload : Payloads)
        Requester.publishBytes("connectToTwin", Payload);
    waitUntil("malformed counted", [&] { return get(F.stats().Malformed) == 6; });
    EXPECT_TRUE(Backend->loads().empty());
    EXPECT_EQ(get(F.stats().Requests), 0u);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    EXPECT_EQ(W.next().Topic, "Pump/x");
    F.shutdown();
}

TEST(TwinServiceTest, FailedLoginIsRetriedWithTheNextRequest)
{
    auto Scripted = std::make_shared<FakeTwinBackend>();
    Scripted->addTwin(twinId(1), "Pump", {"x"});
    Scripted->configure([](FakeTwinBackend &B) { B.failFirstLogins(1); });
    Fixture F(Scripted);
    // the login at startup fails, the server keeps running
    waitUntil("startup login", [&] { return Scripted->snapshot().LoginCalls == 1; });
    Watcher W(F.Broker, "Pump/#");
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    EXPECT_EQ(W.next().Topic, "Pump/x");
    EXPECT_EQ(Scripted->snapshot().LoginCalls, 2);
    // logged in now: no further login for the next twin
    Scripted->addTwin(twinId(2), "Valve", {"y"});
    Watcher Valve(F.Broker, "Valve/#");
    requestTwin(F, Requester, twinId(2));
    while (Valve.next().Topic != "Valve/y")
    {
    }
    EXPECT_EQ(Scripted->snapshot().LoginCalls, 2);
    F.shutdown();
}

TEST(TwinServiceTest, UnavailableBackendAnswersEveryRequestWithAnErrorAndKeepsRunning)
{
    Fixture F(std::make_shared<UnavailableBackend>());
    Watcher W(F.Broker, "#");
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    Requester.publish("connectToTwin", connectRequest(twinId(2)));
    waitUntil("both failed", [&] { return get(F.stats().Failed) == 2; });
    EXPECT_EQ(get(F.stats().Loaded), 0u);
    // nothing but the two requests themselves were published, and the broker still works
    EXPECT_EQ(W.next().Topic, "connectToTwin");
    EXPECT_EQ(W.next().Topic, "connectToTwin");
    Requester.publish("plain/topic", "x");
    EXPECT_EQ(W.next().Topic, "plain/topic");
    F.shutdown();
}

TEST(TwinServiceTest, DownloadsRunOnABoundedPool)
{
    auto Backend = std::make_shared<FakeTwinBackend>();
    for (unsigned N = 1; N <= 6; ++N)
        Backend->addTwin(twinId(N), "T" + std::to_string(N), {"x"});
    // two loads wait for each other, so that the overlap is certain; a pool of 1 would stall them for a second
    Backend->configure([](FakeTwinBackend &B) { B.LoadOverlap = 2; });
    TwinOptions Options = defaultOptions();
    Options.PoolSize = 2;
    Fixture F(Backend, Options);
    Client Requester(F.Broker);
    for (unsigned N = 1; N <= 6; ++N)
        Requester.publish("connectToTwin", connectRequest(twinId(N)));
    waitUntil("all loaded", [&] { return get(F.stats().Loaded) == 6; });
    EXPECT_EQ(Backend->maxRunning(), 2u);
    F.shutdown();
}

TEST(TwinServiceTest, TooManyPendingTwinsAreSkippedNotQueuedForever)
{
    auto Backend = std::make_shared<FakeTwinBackend>();
    LatchPtr Gate = makeLatch();
    Backend->blockNextLoad(Gate);
    TwinOptions Options = defaultOptions();
    Options.PoolSize = 1;
    Options.MaxPending = 3;
    Fixture F(Backend, Options);
    Client Requester(F.Broker);
    for (unsigned N = 1; N <= 10; ++N)
        Requester.publish("connectToTwin", connectRequest(twinId(N)));
    waitUntil("limit reached", [&] { return get(F.stats().Skipped) == 7; });
    Gate->open();
    F.shutdown();
}

TEST(TwinServiceTest, ServiceEndsWhenTheHubCloses)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    Fixture F(Backend);
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    F.Broker.close();
    // no explicit stop call: the end of the hub ends the service (and releases the twin)
    EXPECT_TRUE(F.Service->waitUntilEnded(std::chrono::seconds(10))) << "the twin logic ends with the hub";
    EXPECT_EQ(Backend->snapshot().Released, std::vector<std::string>{twinId(1)});
}

TEST(TwinServiceTest, TwinNamesThatWouldBecomeWildcardsAreRejected)
{
    auto Backend = std::make_shared<FakeTwinBackend>();
    const std::pair<unsigned, const char *> Names[] = {{1, "+"}, {2, "#"}, {3, "a/b"}, {4, ""}, {5, "$SYS"}};
    for (const auto &Entry : Names)
        Backend->addTwin(twinId(Entry.first), Entry.second, {"x"});
    Backend->addTwin(twinId(6), "Pump", {"x"});
    Fixture F(Backend);
    // an innocent twin whose registrations a wildcard name would intercept
    Client Requester(F.Broker);
    for (unsigned N = 1; N <= 5; ++N)
        Requester.publish("connectToTwin", connectRequest(twinId(N)));
    waitUntil("all rejected", [&] { return get(F.stats().Failed) == 5; });
    EXPECT_EQ(get(F.stats().Loaded), 0u);
    // nothing was subscribed for them (only the connectToTwin subscription exists)
    EXPECT_EQ(F.Broker.backend().filters(), std::vector<std::string>{"connectToTwin"});
    requestTwin(F, Requester, twinId(6));
    waitUntil("good twin loaded", [&] { return get(F.stats().Loaded) == 1; });
    // a registration for Pump reaches the backend exactly once, with the id of Pump
    Requester.publish("Pump/registerFunction", RegistrationJson);
    waitUntil("forwarded", [&] { return !Backend->registered().empty(); });
    EXPECT_EQ(Backend->registered(), (Pairs{{twinId(6), RegistrationJson}}));
    F.shutdown();
}

TEST(TwinServiceTest, InvalidElementPathsAreSkippedAndCountedOncePerLoad)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"ok", "bad/+", "#", "a//b", "", "Motor/speed", "x/#"});
    Fixture F(Backend);
    Watcher W(F.Broker, "Pump/#");
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    std::vector<std::string> Topics;
    for (;;)
    {
        const Published Item = W.next();
        if (Item.Topic == "Pump/registerFunction")
            break;
        Topics.push_back(Item.Topic);
    }
    std::sort(Topics.begin(), Topics.end());
    EXPECT_EQ(Topics, (std::vector<std::string>{"Pump/Motor/speed", "Pump/ok"}));
    EXPECT_EQ(get(F.stats().ElementsSkipped), 5u);
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    F.shutdown();
}

TEST(TwinServiceTest, TypedInitialValuesArePublishedAsGivenAndInvalidOnesSkipped)
{
    const std::string Tp = R"("time_point":"2026-11-17T09:40:12.345Z")";
    const std::string Real = "{" + Tp + R"(,"value":0.0})";
    const std::string Flag = "{" + Tp + R"(,"value":false})";
    auto Backend = std::make_shared<FakeTwinBackend>();
    Backend->addTwinWithValues(twinId(1), "Pump",
                               {{"speed", Real},
                                {"on", Flag},
                                // C++ placeholder of the old interface: neither a valid payload nor accepted
                                {"broken", "{value=0, timepoint=\"\"}"}});
    Fixture F(Backend);
    Watcher W(F.Broker, "Pump/#");
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    std::vector<Published> Seen;
    for (;;)
    {
        Published Item = W.next();
        if (Item.Topic == "Pump/registerFunction")
            break;
        Seen.push_back(std::move(Item));
    }
    std::sort(Seen.begin(), Seen.end());
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/on", Flag}, {"Pump/speed", Real}}));
    EXPECT_EQ(get(F.stats().ElementsSkipped), 1u);
    F.shutdown();
}

TEST(TwinServiceTest, ARegistrationPublishesTheElementsItCreated)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    const std::string Created = integerNow(3);
    Backend->queueRegistration(BackendResult<std::vector<TwinElement>>::ok(
        {element("Motor/out", Created), element("Motor/add", FunctionPayload)}));
    LoadedPump P(Backend);

    P.Requester.publish("Pump/registerFunction", registrationRequest());
    const std::vector<Published> Seen = nextElements(P.W, 2);
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/Motor/add", FunctionPayload}, {"Pump/Motor/out", Created}}));
    EXPECT_EQ(Backend->registered().size(), 1u);
    EXPECT_EQ(get(P.F.stats().ElementsSkipped), 0u);
    P.F.shutdown();
}

TEST(TwinServiceTest, WritesToNewVariablesAreForwardedButNotToFunctionTopics)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    const std::string Created = integerNow(3);
    Backend->queueRegistration(BackendResult<std::vector<TwinElement>>::ok(
        {element("Motor/out", Created), element("Motor/add", FunctionPayload)}));
    LoadedPump P(Backend);

    // before the registration the new path is unknown
    P.Requester.publish("Pump/Motor/out", integerNow(1));
    P.Requester.publish("Pump/Motor/speed", Created);
    waitUntil("the known variable is forwarded", [&] { return !Backend->updates().empty(); });
    EXPECT_EQ(Backend->updates().size(), 1u);
    // the watcher sees the two writes of the requester as well; they are not the elements of the registration
    nextElements(P.W, 2);

    P.Requester.publish("Pump/registerFunction", registrationRequest());
    nextElements(P.W, 2);

    // a plain value payload on the function topic must not reach the backend either (same connection, so the order is
    // kept: when the update below arrived, the one before has been handled)
    const std::string Update = integerNow(9);
    P.Requester.publish("Pump/Motor/add", Update);
    P.Requester.publish("Pump/Motor/out", Update);
    waitUntil("the new variable is forwarded", [&] { return Backend->updates().size() == 2; });
    const std::vector<UpdateCall> Updates = Backend->updates();
    EXPECT_EQ(Updates[1].Twin, twinId(1));
    EXPECT_EQ(Updates[1].Path, "Motor/out");
    EXPECT_EQ(Updates[1].Payload, Update);
    for (const UpdateCall &Call : Updates)
        EXPECT_NE(Call.Path, "Motor/add");
    P.F.shutdown();
}

TEST(TwinServiceTest, InvalidElementsOfARegistrationAreSkippedAndCounted)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    const std::string Created = integerNow(3);
    Backend->queueRegistration(BackendResult<std::vector<TwinElement>>::ok({element("Motor/out", Created),
                                                                            element("bad/+", Created),
                                                                            element("Motor/broken", "{value=0, timepoint=\"\"}"),
                                                                            element("Motor/add", FunctionPayload)}));
    LoadedPump P(Backend);

    P.Requester.publish("Pump/registerFunction", registrationRequest());
    const std::vector<Published> Seen = nextElements(P.W, 2);
    ASSERT_EQ(Seen.size(), 2u);
    EXPECT_EQ(Seen[0].Topic, "Pump/Motor/add");
    EXPECT_EQ(Seen[1].Topic, "Pump/Motor/out");
    waitUntil("the skipped elements are counted", [&] { return get(P.F.stats().ElementsSkipped) == 2; });
    P.F.shutdown();
}

TEST(TwinServiceTest, FunctionPayloadsReturnedByAnUpdateArePublished)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    const std::string Other = R"({"time_point":"2026-11-19T10:00:05Z","parameters":[{"name":"p","value":2.5}]})";
    Backend->queueUpdateResult(
        BackendResult<std::vector<TwinElement>>::ok({element("Motor/add", FunctionPayload), element("Other/mul", Other)}));
    LoadedPump P(Backend);

    P.Requester.publish("Pump/Motor/speed", integerNow(4));
    std::vector<Published> Seen;
    while (Seen.size() < 2)
    {
        Published Item = P.W.next();
        if (Item.Topic != "Pump/Motor/speed")
            Seen.push_back(std::move(Item));
    }
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/Motor/add", FunctionPayload}, {"Pump/Other/mul", Other}}));
    EXPECT_EQ(Backend->updates().size(), 1u);
    P.F.shutdown();
}

TEST(TwinServiceTest, DerivedValuesArePublishedBeforeTheFunctionPayloads)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed", "Motor/rpm", "Tank/level"});
    const std::string Rpm = intPayload(240, "2026-11-19T10:00:00Z");
    const std::string Level = intPayload(7, "2026-11-19T10:00:00Z");
    UpdateOutcome Outcome;
    Outcome.Derived = {element("Motor/rpm", Rpm),
                       // not part of the interface: skipped
                       element("Unlisted/x", Rpm),
                       // no valid value payload: skipped
                       element("Motor/speed", "{value=0}"), element("Tank/level", Level)};
    Outcome.FunctionCalls = {element("Motor/add", FunctionPayload)};
    Backend->queueOutcome(std::move(Outcome));
    LoadedPump P(Backend);

    const std::string Update = integerNow(4);
    P.Requester.publish("Pump/Motor/speed", Update);
    const std::vector<Published> Seen = nextButWritten(P.W, "Pump/Motor/speed", 3);
    // derived values in the order of the backend, then the function payloads
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/Motor/rpm", Rpm}, {"Pump/Tank/level", Level}, {"Pump/Motor/add", FunctionPayload}}));
    const TwinStats &Stats = P.F.stats();
    waitUntil("the derived values are counted", [&] { return get(Stats.DerivedPublished) == 2; });
    EXPECT_EQ(get(Stats.DerivedSkipped), 2u);
    // an invalid derived payload is counted once, as a skipped derived value
    EXPECT_EQ(get(Stats.ElementsSkipped), 0u);
    EXPECT_EQ(get(Stats.DerivedEchoes), 0u);
    EXPECT_EQ(Backend->snapshot().DeriveFlags, std::vector<bool>{true});

    // The published values are server-origin: they are not handed back to the backend, although `Motor/rpm` and
    // `Tank/level` are forwardable paths. A second update that arrives after them would show a looped call as a third
    // update.
    P.Requester.publish("Pump/Motor/speed", Update);
    waitUntil("second update", [&] { return Backend->updates().size() >= 2; });
    std::this_thread::sleep_for(Quiet);
    const std::vector<UpdateCall> Updates = Backend->updates();
    EXPECT_EQ(Updates.size(), 2u);
    for (const UpdateCall &Call : Updates)
        EXPECT_EQ(Call.Path, "Motor/speed");
    P.F.shutdown();
}

/**
 * `x` and `y` are linked both ways. Client A sets `x`, and while that update is still running in the backend client B sets
 * `y`. The derived `y` of the first update reaches the subscribers after B's message, so without a correction they would
 * end with the old `y`.
 */
TEST(TwinServiceTest, ADerivedValueThatOvertookANewerClientValueIsCorrected)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x", "y"});
    LatchPtr FirstUpdate = makeLatch();
    Backend->blockUpdates({FirstUpdate});
    const std::string DerivedY = intPayload(1, "2026-11-19T10:00:00Z");
    const std::string DerivedX = intPayload(2, "2026-11-19T10:00:01Z");
    UpdateOutcome First;
    First.Derived = {element("y", DerivedY)};
    Backend->queueOutcome(std::move(First));
    UpdateOutcome Second;
    Second.Derived = {element("x", DerivedX)};
    Backend->queueOutcome(std::move(Second));
    LoadedPump P(Backend);

    const std::string X = intPayload(1, "2026-11-19T10:00:00Z");
    const std::string Y = intPayload(2, "2026-11-19T10:00:01Z");
    P.Requester.publish("Pump/x", X);
    waitUntil("the first update runs", [&] { return Backend->updates().size() == 1; });
    P.Other.publish("Pump/y", Y);
    FirstUpdate->open();
    // x=1 and y=2 (clients), derived y=1, then the correction y=2, then derived x=2
    const std::vector<Published> Seen = nextButWritten(P.W, "", 5);
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/x", X}, {"Pump/y", Y}, {"Pump/y", DerivedY}, {"Pump/y", Y}, {"Pump/x", DerivedX}}));
    waitUntil("the correction is counted", [&] { return get(P.F.stats().DerivedEchoes) == 1; });
    // the correction is the server's own message: the backend saw the two client updates only
    waitUntil("both updates handled", [&] { return Backend->snapshot().UpdatesFinished == 2; });
    EXPECT_EQ(Backend->updates().size(), 2u);
    EXPECT_TRUE(P.W.noPublishWithin(Quiet));
    P.F.shutdown();
}

/**
 * The correction is a server publication on the topic as well: a client value that arrives after the derived value but
 * before the correction was published needs a correction of its own, or the topic would end with the older value. `x=1`
 * (derived `y=1`), `y=2` while `x=1` runs, `y=3` after the derived `y=1` but while `y=2` runs.
 */
TEST(TwinServiceTest, ACorrectionIsRecordedSoThatALaterClientValueIsCorrectedToo)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x", "y"});
    LatchPtr First = makeLatch();
    LatchPtr SecondUpdate = makeLatch();
    Backend->blockUpdates({First, SecondUpdate});
    const std::string Y3 = intPayload(3, "2026-11-19T10:00:02Z");
    UpdateOutcome One;
    One.Derived = {element("y", intPayload(1, "2026-11-19T10:00:00Z"))};
    Backend->queueOutcome(std::move(One));
    for (const auto &Entry : {std::make_pair(2, "2026-11-19T10:00:01Z"), std::make_pair(3, "2026-11-19T10:00:02Z")})
    {
        UpdateOutcome Outcome;
        Outcome.Derived = {element("x", intPayload(Entry.first, Entry.second))};
        Backend->queueOutcome(std::move(Outcome));
    }
    LoadedPump P(Backend);

    P.Requester.publish("Pump/x", intPayload(1, "2026-11-19T10:00:00Z"));
    waitUntil("first runs", [&] { return Backend->updates().size() == 1; });
    P.Other.publish("Pump/y", intPayload(2, "2026-11-19T10:00:01Z"));
    First->open();
    waitUntil("second runs", [&] { return Backend->updates().size() == 2; });
    P.Other.publish("Pump/y", Y3);
    SecondUpdate->open();
    waitUntil("third runs", [&] { return Backend->updates().size() == 3; });
    // Like the Rust test: collect until the topic is quiet, then check the LAST `y`. (The derived x of the third update is
    // published after the correction, so after it nothing more arrives on y.)
    std::vector<Published> Seen;
    for (;;)
    {
        if (std::optional<Published> Item = P.W.nextWithin(Quiet))
            Seen.push_back(std::move(*Item));
        else if (Backend->snapshot().UpdatesFinished == 3)
            break;
    }
    const auto LastY = std::find_if(Seen.rbegin(), Seen.rend(), [](const Published &Item) { return Item.Topic == "Pump/y"; });
    ASSERT_NE(LastY, Seen.rend());
    EXPECT_EQ(LastY->Payload, Y3) << "the last value on y is the model's";
    waitUntil("both corrections counted", [&] { return get(P.F.stats().DerivedEchoes) == 2; });
    P.F.shutdown();
}

/**
 * "Order on a topic" with the asynchronous hub: the derived `y` of the update is posted but not delivered yet when client B
 * publishes `y` (the broker stamps and delivers it at once, before the posted value). The service must record the time of
 * its publication after the delivery (Hub::flush), so that B's value is seen as older and published again.
 */
TEST(TwinServiceTest, AClientValueThatOvertookAPostedServerValueIsCorrected)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x", "y"});
    LatchPtr Update = makeLatch();
    Backend->blockUpdates({Update});
    const std::string DerivedY = intPayload(1, "2026-11-19T10:00:00Z");
    UpdateOutcome Outcome;
    Outcome.Derived = {element("y", DerivedY)};
    Backend->queueOutcome(std::move(Outcome));
    LoadedPump P(Backend);

    const std::string X = intPayload(1, "2026-11-19T10:00:00Z");
    const std::string Y = intPayload(2, "2026-11-19T10:00:01Z");
    P.Requester.publish("Pump/x", X);
    waitUntil("the update runs", [&] { return Backend->updates().size() == 1; });
    FakeHubBackend &Hub = P.F.Broker.backend();
    Hub.pauseDelivery();
    Update->open();
    waitUntil("the derived value is posted", [&] { return Hub.undeliveredServerMessages() >= 1; });
    advanceClock(); // the client's stamp is later than anything the service recorded before the delivery
    P.Other.publish("Pump/y", Y); // stamped and delivered inline, before the posted derived value
    Hub.resumeDelivery();
    // x (client), y=2 (client, first), the derived y=1, then the correction y=2
    const std::vector<Published> Seen = nextButWritten(P.W, "", 4);
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/x", X}, {"Pump/y", Y}, {"Pump/y", DerivedY}, {"Pump/y", Y}}));
    waitUntil("the correction is counted", [&] { return get(P.F.stats().DerivedEchoes) == 1; });
    EXPECT_TRUE(P.W.noPublishWithin(Quiet));
    P.F.shutdown();
}

/** Without an overlap the addressed variable is not published again. */
TEST(TwinServiceTest, NoCorrectionWithoutAnOverlap)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x", "y"});
    const std::string DerivedY = intPayload(1, "2026-11-19T10:00:00Z");
    UpdateOutcome One;
    One.Derived = {element("y", DerivedY)};
    Backend->queueOutcome(std::move(One));
    const std::string DerivedX = intPayload(3, "2026-11-19T10:00:05Z");
    UpdateOutcome Two;
    Two.Derived = {element("x", DerivedX)};
    Backend->queueOutcome(std::move(Two));
    LoadedPump P(Backend);

    const std::string X = intPayload(1, "2026-11-19T10:00:00Z");
    P.Requester.publish("Pump/x", X);
    EXPECT_EQ(nextOnTopic(P.W, "Pump/y"), DerivedY);
    // later than the derived value (the comparison is in milliseconds)
    waitUntil("the derived value is recorded", [&] { return get(P.F.stats().DerivedPublished) == 1; });
    advanceClock();
    const std::string Y = intPayload(3, "2026-11-19T10:00:05Z");
    P.Requester.publish("Pump/y", Y);
    const std::vector<Published> Seen = nextButWritten(P.W, "", 2);
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/y", Y}, {"Pump/x", DerivedX}}));
    EXPECT_TRUE(P.W.noPublishWithin(Quiet));
    EXPECT_EQ(get(P.F.stats().DerivedEchoes), 0u);
    P.F.shutdown();
}

TEST(TwinServiceTest, ADerivedVariableWithAFunctionIsPublishedOnItsReturnTopic)
{
    const std::string Zero = integerNow(0);
    auto Backend = std::make_shared<FakeTwinBackend>();
    Backend->addTwinWithValues(twinId(1), "Pump",
                               {{"Motor/speed", Zero},
                                // a variable with a function is listed as <variable>/return and <variable>/<function>
                                {"Motor/out/return", Zero},
                                {"Motor/out/add", FunctionPayload}});
    const std::string Out = intPayload(9, "2026-11-19T10:00:00Z");
    UpdateOutcome Outcome;
    Outcome.Derived = {element("Motor/out", Out)};
    Backend->queueOutcome(std::move(Outcome));
    LoadedPump P(Backend);

    P.Requester.publish("Pump/Motor/speed", Zero);
    EXPECT_EQ(nextOnTopic(P.W, "Pump/Motor/out/return"), Out);
    waitUntil("counted", [&] { return get(P.F.stats().DerivedPublished) == 1; });
    // nothing on the plain variable path, which is not part of the interface
    EXPECT_TRUE(P.W.noPublishWithin(Quiet));
    P.F.shutdown();
}

TEST(TwinServiceTest, WithTheSettingOffOnlyTheFunctionPayloadsArePublished)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed", "Motor/rpm"});
    UpdateOutcome Outcome;
    Outcome.Derived = {element("Motor/rpm", intPayload(240, "2026-11-19T10:00:00Z"))};
    Outcome.FunctionCalls = {element("Motor/add", FunctionPayload)};
    Backend->queueOutcome(std::move(Outcome));
    TwinOptions Options = defaultOptions();
    Options.PublishDerivedValues = false;
    LoadedPump P(Backend, Options);

    P.Requester.publish("Pump/Motor/speed", integerNow(4));
    const std::vector<Published> Seen = nextButWritten(P.W, "Pump/Motor/speed", 1);
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/Motor/add", FunctionPayload}}));
    EXPECT_TRUE(P.W.noPublishWithin(Quiet));
    const TwinStats &Stats = P.F.stats();
    EXPECT_EQ(get(Stats.DerivedPublished), 0u);
    EXPECT_EQ(get(Stats.DerivedSkipped), 0u);
    // the backend is told not to build them
    EXPECT_EQ(Backend->snapshot().DeriveFlags, std::vector<bool>{false});
    P.F.shutdown();
}

TEST(TwinServiceTest, InvalidFunctionElementsOfAnUpdateAreSkipped)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    Backend->queueUpdateResult(BackendResult<std::vector<TwinElement>>::ok(
        {element("bad/+", FunctionPayload), element("Motor/broken", "{value=0, timepoint=\"\"}"),
         element("Motor/add", FunctionPayload)}));
    LoadedPump P(Backend);

    P.Requester.publish("Pump/Motor/speed", integerNow(3));
    EXPECT_EQ(nextOnTopic(P.W, "Pump/Motor/add"), FunctionPayload);
    waitUntil("the skipped elements are counted", [&] { return get(P.F.stats().ElementsSkipped) == 2; });
    // nothing but the valid element was published
    EXPECT_TRUE(P.W.noPublishWithin(Quiet));
    P.F.shutdown();
}

TEST(TwinServiceTest, TheForwarderKeepsWorkingAfterAFailedUpdate)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    Backend->queueUpdateResult(BackendResult<std::vector<TwinElement>>::fail(failed("bad value")));
    Backend->queueUpdateResult(BackendResult<std::vector<TwinElement>>::ok({element("Motor/add", FunctionPayload)}));
    LoadedPump P(Backend);

    const std::string Value = integerNow(3);
    P.Requester.publish("Pump/Motor/speed", Value);
    waitUntil("first update handled", [&] { return Backend->updates().size() == 1; });
    P.Requester.publish("Pump/Motor/speed", Value);
    // the forwarder still works: the second update is handled and its payload published
    EXPECT_EQ(nextOnTopic(P.W, "Pump/Motor/add"), FunctionPayload);
    P.F.shutdown();
}

TEST(TwinServiceTest, TheServersOwnFunctionPublicationIsNotHandedBackToTheBackend)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    Backend->queueUpdateResult(BackendResult<std::vector<TwinElement>>::ok({element("Motor/add", FunctionPayload)}));
    LoadedPump P(Backend);

    const std::string Value = integerNow(3);
    P.Requester.publish("Pump/Motor/speed", Value);
    EXPECT_EQ(nextOnTopic(P.W, "Pump/Motor/add"), FunctionPayload);
    // same hub path for the forwarder: a second update arrives after the own publication has been seen, so a looped call
    // would already be visible as a second update before it
    P.Requester.publish("Pump/Motor/speed", Value);
    waitUntil("second update", [&] { return Backend->updates().size() >= 2; });
    std::this_thread::sleep_for(Quiet);
    const std::vector<UpdateCall> Updates = Backend->updates();
    EXPECT_EQ(Updates.size(), 2u);
    for (const UpdateCall &Call : Updates)
        EXPECT_EQ(Call.Path, "Motor/speed");
    P.F.shutdown();
}

TEST(TwinServiceTest, AFailedRegistrationPublishesNothing)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed"});
    Backend->queueRegistration(BackendResult<std::vector<TwinElement>>::fail(failed("unknown variable")));
    LoadedPump P(Backend);

    P.Requester.publish("Pump/registerFunction", registrationRequest());
    waitUntil("registration handed to the backend", [&] { return Backend->registered().size() == 1; });
    // a later successful registration is the next thing that is published: nothing came before it
    const std::string Created = integerNow(3);
    Backend->queueRegistration(BackendResult<std::vector<TwinElement>>::ok({element("Motor/out", Created)}));
    P.Requester.publish("Pump/registerFunction", registrationRequest());
    const std::vector<Published> Seen = nextElements(P.W, 1);
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/Motor/out", Created}}));
    EXPECT_EQ(Backend->registered().size(), 2u);
    EXPECT_EQ(get(P.F.stats().ElementsSkipped), 0u);
    P.F.shutdown();
}

TEST(TwinServiceTest, AnExpiredSessionIsRefreshedOnceAndTheDownloadRetried)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    Backend->configure([](FakeTwinBackend &B) { B.UnauthorizedOnce.insert(twinId(1)); });
    Fixture F(Backend);
    waitUntil("startup login", [&] { return Backend->snapshot().LoginCalls == 1; });
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    EXPECT_EQ(Backend->snapshot().LoginCalls, 2) << "logged in again";
    EXPECT_EQ(Backend->loads().size(), 2u) << "one refused, one successful load";
    EXPECT_EQ(get(F.stats().Relogins), 1u);
    EXPECT_EQ(get(F.stats().Failed), 0u);
    F.shutdown();
}

TEST(TwinServiceTest, UserNameAndPasswordAreUsedWithoutAnApplicationKey)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    TwinOptions Options = defaultOptions();
    Options.Login = makeCredentials("bob", "hunter2", "");
    Fixture F(Backend, Options);
    waitUntil("startup login", [&] { return Backend->snapshot().LoginCalls == 1; });
    EXPECT_EQ(Backend->snapshot().Logins, std::vector<Credentials>{Credentials::password("bob", "hunter2")});
    F.shutdown();
}

TEST(TwinServiceTest, TheApplicationKeyIsUsedInsteadOfUserNameAndPassword)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    TwinOptions Options = defaultOptions();
    Options.Login = makeCredentials("user", "secret", "sysml_ak_test");
    Fixture F(Backend, Options);
    waitUntil("startup login", [&] { return Backend->snapshot().LoginCalls == 1; });
    EXPECT_EQ(Backend->snapshot().Logins, std::vector<Credentials>{Credentials::applicationKey("sysml_ak_test")});
    // the twin loads with it
    Client Requester(F.Broker);
    Requester.publish("connectToTwin", connectRequest(twinId(1)));
    waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
    EXPECT_EQ(Backend->snapshot().LoginCalls, 1);
    F.shutdown();
}

/**
 * With an application key a refused session means the key is rejected: logging in again would change nothing, so there is
 * no second login and no second load.
 */
TEST(TwinServiceTest, ARejectedApplicationKeyIsNotRetried)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    Backend->configure([](FakeTwinBackend &B) { B.UnauthorizedAlways.insert(twinId(1)); });
    TwinOptions Options = defaultOptions();
    Options.Login = makeCredentials("", "", "sysml_ak_wrong");
    Fixture F(Backend, Options);
    waitUntil("startup login", [&] { return Backend->snapshot().LoginCalls == 1; });
    Client Requester(F.Broker);
    for (std::uint64_t Attempt = 1; Attempt <= 2; ++Attempt)
    {
        requestTwin(F, Requester, twinId(1));
        waitUntil("failed", [&] { return get(F.stats().Failed) == Attempt; });
    }
    EXPECT_EQ(Backend->snapshot().LoginCalls, 1) << "no login after the refusal";
    EXPECT_EQ(Backend->loads().size(), 2u) << "one load per request, no retry";
    EXPECT_EQ(get(F.stats().Relogins), 0u);
    EXPECT_EQ(get(F.stats().KeyRejected), 2u);
    EXPECT_EQ(get(F.stats().Loaded), 0u);
    F.shutdown();
}

// ---------------------------------------------------------------------------------------------------------------------
// connectToTwin for a twin that is loaded already
// ---------------------------------------------------------------------------------------------------------------------

TEST(TwinServiceTest, ASecondConnectPublishesTheCurrentStateAndKeepsTheForwarders)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"Motor/speed", "Motor/rpm"});
    // a function registered at run time creates `Motor/out`
    const std::string Zero = intPayload(0, "2026-11-19T10:00:00Z");
    Backend->queueRegistration(BackendResult<std::vector<TwinElement>>::ok({element("Motor/out", Zero)}));
    LoadedPump P(Backend);
    P.Requester.publish("Pump/registerFunction", registrationRequest());
    EXPECT_EQ(nextOnTopic(P.W, "Pump/Motor/out"), Zero);

    // what the model holds now, including the registered variable and a function payload
    const std::vector<TwinElement> Current = {element("Motor/speed", intPayload(7, "2026-11-19T11:00:00Z")),
                                              element("Motor/rpm", intPayload(70, "2026-11-19T11:00:00Z")),
                                              element("Motor/out", intPayload(5, "2026-11-19T11:00:00Z")),
                                              element("Motor/add", FunctionPayload)};
    Backend->configure([&](FakeTwinBackend &B) { B.Current[twinId(1)] = Current; });
    requestTwin(P.F, P.Requester, twinId(1));
    std::vector<Published> Seen;
    for (;;)
    {
        Seen = untilRegistrationRequest(P.W);
        const bool HasFunction = std::any_of(Seen.begin(), Seen.end(), [](const Published &Item) { return Item.Topic == "Pump/Motor/add"; });
        if (HasFunction)
            break;
    }
    std::vector<Published> Expected;
    for (const TwinElement &Item : Current)
        Expected.push_back({"Pump/" + Item.Path, Item.InitialJson});
    Expected.push_back({"Pump/registerFunction", emptyRegistration().toJson()});
    // the client's own registration request is not part of it: the state, then the marker
    ASSERT_GE(Seen.size(), Expected.size());
    EXPECT_EQ(std::vector<Published>(Seen.end() - static_cast<std::ptrdiff_t>(Expected.size()), Seen.end()), Expected);
    const TwinStats &Stats = P.F.stats();
    EXPECT_EQ(Backend->loads().size(), 1u) << "no second load";
    EXPECT_EQ(get(Stats.Loaded), 1u);
    EXPECT_EQ(get(Stats.Republished), 1u);
    EXPECT_EQ(get(Stats.RepublishedUnchecked), 0u);
    // the decision (Auto) and the read of the state (Republish), after the load
    EXPECT_EQ(Backend->snapshot().Connects.size(), 3u);

    // the forwarders and the forwardable paths are the old ones: one update reaches the backend exactly once, also for
    // the variable that the registration created
    P.Requester.publish("Pump/Motor/speed", intPayload(8, "2026-11-19T11:00:01Z"));
    P.Requester.publish("Pump/Motor/out", intPayload(9, "2026-11-19T11:00:02Z"));
    waitUntil("both updates", [&] { return Backend->updates().size() == 2; });
    std::this_thread::sleep_for(Quiet);
    EXPECT_EQ(updatePaths(*Backend), (std::vector<std::string>{"Motor/speed", "Motor/out"}));
    EXPECT_TRUE(Backend->snapshot().Released.empty());
    P.F.shutdown();
}

TEST(TwinServiceTest, AChangedCommitLoadsAgain)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LoadedPump P(Backend);
    Backend->configure([](FakeTwinBackend &B) { B.CommitChanged.insert(twinId(1)); });
    requestTwin(P.F, P.Requester, twinId(1));
    waitUntil("loaded again", [&] { return get(P.F.stats().Loaded) == 2; });
    EXPECT_EQ(Backend->loads().size(), 2u);
    EXPECT_EQ(get(P.F.stats().Republished), 0u);
    untilRegistrationRequest(P.W);
    P.F.shutdown();
}

TEST(TwinServiceTest, AFailingCheckRepublishesAndCounts)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LoadedPump P(Backend);
    Backend->configure([](FakeTwinBackend &B) { B.CheckFailure.insert(twinId(1)); });
    requestTwin(P.F, P.Requester, twinId(1));
    const std::vector<Published> Seen = untilRegistrationRequest(P.W);
    EXPECT_EQ(Seen[0].Topic, "Pump/x");
    const TwinStats &Stats = P.F.stats();
    EXPECT_EQ(get(Stats.RepublishedUnchecked), 1u);
    EXPECT_EQ(get(Stats.Republished), 0u);
    EXPECT_EQ(get(Stats.Failed), 0u);
    EXPECT_EQ(Backend->loads().size(), 1u);

    // a refused session: one new login, then the model is kept as well
    Backend->configure([](FakeTwinBackend &B) {
        B.CheckFailure.clear();
        B.CheckUnauthorized.insert(twinId(1));
    });
    requestTwin(P.F, P.Requester, twinId(1));
    untilRegistrationRequest(P.W);
    EXPECT_EQ(get(Stats.RepublishedUnchecked), 2u);
    EXPECT_EQ(get(Stats.Relogins), 1u);
    EXPECT_EQ(get(Stats.Failed), 0u);
    EXPECT_EQ(Backend->loads().size(), 1u);
    std::vector<ConnectMode> Modes;
    for (const auto &Call : Backend->snapshot().Connects)
        Modes.push_back(Call.second);
    EXPECT_EQ(Modes, (std::vector<ConnectMode>{ConnectMode::Auto, ConnectMode::Auto, ConnectMode::Republish, ConnectMode::Auto,
                                               ConnectMode::Auto, ConnectMode::Republish}));
    P.F.shutdown();
}

TEST(TwinServiceTest, WithReloadOnConnectEveryRequestLoads)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LoadedPump P(Backend, withReload());
    requestTwin(P.F, P.Requester, twinId(1));
    untilRegistrationRequest(P.W);
    waitUntil("second load", [&] { return get(P.F.stats().Loaded) == 2; });
    EXPECT_EQ(Backend->loads().size(), 2u);
    EXPECT_EQ(get(P.F.stats().Republished), 0u);
    for (const auto &Call : Backend->snapshot().Connects)
        EXPECT_EQ(Call.second, ConnectMode::Reload);
    P.F.shutdown();
}

/**
 * A client value that was accepted before the republication but is applied after it would leave the subscribers on the
 * older republished value, so it is published again.
 */
TEST(TwinServiceTest, AClientValueOvertakenByARepublicationIsCorrected)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x", "y"});
    LoadedPump P(Backend);
    // the update of x runs and holds the gate; the connect request waits for it, and y is queued behind it
    LatchPtr Running = makeLatch();
    Backend->blockUpdates({Running});
    const std::string X = intPayload(1, "2026-11-19T10:00:00Z");
    const std::string Y = intPayload(2, "2026-11-19T10:00:01Z");
    P.Requester.publish("Pump/x", X);
    waitUntil("the update runs", [&] { return Backend->updates().size() == 1; });
    requestTwin(P.F, P.Requester, twinId(1));
    waitUntil("the republication waits for the gate", [&] { return P.F.Service->gateWaiters(twinId(1)) == 1; });
    P.Other.publish("Pump/y", Y);
    Running->open();

    // x=1 and y=2 (clients); the republished state (still the old y); the marker; then the correction y=2
    const std::vector<Published> Seen = nextButWritten(P.W, "", 6);
    std::vector<std::string> Topics;
    for (const Published &Item : Seen)
        Topics.push_back(Item.Topic);
    EXPECT_EQ(Topics, (std::vector<std::string>{"Pump/x", "Pump/y", "Pump/x", "Pump/y", "Pump/registerFunction", "Pump/y"}));
    ASSERT_EQ(Seen.size(), 6u);
    const PayloadResult<ValuePayload> Republished = classify(Seen[3].Payload);
    ASSERT_TRUE(Republished.ok());
    EXPECT_EQ(Republished.value().Content, Value::integer(0)) << "the republished, older y";
    EXPECT_EQ(Seen[5].Payload, Y) << "the correction is the client's value";
    waitUntil("the correction is counted", [&] { return get(P.F.stats().DerivedEchoes) == 1; });
    P.F.shutdown();
}

/**
 * The check of the commit is a request to the server; the gate is not held meanwhile, so the forwarders keep applying the
 * updates of the twin (with a small subscription, none is lost).
 */
TEST(TwinServiceTest, ASlowCommitCheckDoesNotStallTheTwin)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    TwinOptions Options = defaultOptions();
    Options.SubscriptionCapacity = 4;
    LoadedPump P(Backend, Options);
    LatchPtr Check = makeLatch();
    Backend->blockChecks(Check);
    requestTwin(P.F, P.Requester, twinId(1));
    waitUntil("the check runs", [&] { return Backend->snapshot().Connects.size() == 2; });
    for (int I = 0; I < 10; ++I)
    {
        P.Requester.publish("Pump/x", intPayload(I, "2026-11-19T10:00:00Z"));
        // one at a time: the subscription holds only 4
        waitUntil("the update is applied", [&] { return Backend->updates().size() == static_cast<std::size_t>(I) + 1; });
    }
    EXPECT_EQ(get(P.F.stats().Republished), 0u) << "the check is still running";
    Check->open();
    waitUntil("republished", [&] { return get(P.F.stats().Republished) == 1; });
    P.F.shutdown();
}

/**
 * A commit change loads while the old model and its forwarders keep working; afterwards there is one set of forwarders (this
 * is the reload of the default mode).
 */
TEST(TwinServiceTest, UpdatesDuringACommitChangeLoadReachTheOldModelAndTheForwardersAreReplacedOnce)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LoadedPump P(Backend);
    LatchPtr Load = makeLatch();
    Backend->configure([](FakeTwinBackend &B) { B.CommitChanged.insert(twinId(1)); });
    Backend->blockNextLoad(Load);
    requestTwin(P.F, P.Requester, twinId(1));
    waitUntil("the load runs", [&] { return Backend->loads().size() == 2; });
    for (int I = 0; I < 3; ++I)
        P.Requester.publish("Pump/x", intPayload(I, "2026-11-19T10:00:00Z"));
    waitUntil("applied during the load", [&] { return Backend->updates().size() == 3; });
    EXPECT_EQ(get(P.F.stats().Loaded), 1u) << "still loading";
    Load->open();
    waitUntil("loaded again", [&] { return get(P.F.stats().Loaded) == 2; });
    untilRegistrationRequest(P.W);
    // one set of forwarders: one more update is applied exactly once
    P.Requester.publish("Pump/x", intPayload(9, "2026-11-19T10:00:00Z"));
    waitUntil("the update after the load", [&] { return Backend->updates().size() == 4; });
    std::this_thread::sleep_for(Quiet);
    EXPECT_EQ(Backend->updates().size(), 4u);
    EXPECT_EQ(get(P.F.stats().Republished), 0u);
    P.F.shutdown();
}

/** The model is gone between the decision and the republication: the twin is loaded. */
TEST(TwinServiceTest, AModelThatDisappearsBeforeTheRepublicationIsLoaded)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LoadedPump P(Backend);
    Backend->configure([](FakeTwinBackend &B) { B.VanishAfterDecision.insert(twinId(1)); });
    requestTwin(P.F, P.Requester, twinId(1));
    waitUntil("loaded again", [&] { return get(P.F.stats().Loaded) == 2; });
    untilRegistrationRequest(P.W);
    const TwinStats &Stats = P.F.stats();
    EXPECT_EQ(Backend->loads().size(), 2u);
    EXPECT_EQ(get(Stats.Republished), 0u);
    EXPECT_EQ(get(Stats.RepublishedUnchecked), 0u);
    EXPECT_EQ(get(Stats.Failed), 0u);
    P.F.shutdown();
}

/** A republication never retires the gate: if a forwarder's backend call holds it too long, it is skipped. */
TEST(TwinServiceTest, ARepublicationIsSkippedWhileABackendCallHoldsTheGate)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    TwinOptions Options = defaultOptions();
    Options.ReloadGateTimeout = milliseconds(100);
    LoadedPump P(Backend, Options);
    LatchPtr Slow = makeLatch();
    Backend->blockUpdates({Slow});
    P.Requester.publish("Pump/x", intPayload(1, "2026-11-19T10:00:00Z"));
    waitUntil("the update runs", [&] { return Backend->updates().size() == 1; });
    requestTwin(P.F, P.Requester, twinId(1));
    waitUntil("skipped", [&] { return get(P.F.stats().RepublishSkipped) == 1; });
    const TwinStats &Stats = P.F.stats();
    EXPECT_EQ(get(Stats.Republished), 0u);
    // only the client's own message was published; nothing of the republication
    EXPECT_EQ(nextButWritten(P.W, "", 1)[0].Topic, "Pump/x");
    EXPECT_TRUE(P.W.noPublishWithin(Quiet));
    // later it works, with the same gate and forwarders
    Slow->open();
    waitUntil("the call ended", [&] { return Backend->snapshot().UpdatesFinished == 1; });
    requestTwin(P.F, P.Requester, twinId(1));
    untilRegistrationRequest(P.W);
    EXPECT_EQ(get(Stats.Republished), 1u);
    P.F.shutdown();
}

/** The listing works but has no such twin: nothing is published, the model stays. */
TEST(TwinServiceTest, ATwinThatIsNotInTheProjectIsNotRepublished)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LoadedPump P(Backend);
    Backend->configure([](FakeTwinBackend &B) { B.Absent.insert(twinId(1)); });
    requestTwin(P.F, P.Requester, twinId(1));
    waitUntil("failed", [&] { return get(P.F.stats().Failed) == 1; });
    const TwinStats &Stats = P.F.stats();
    EXPECT_EQ(get(Stats.Republished), 0u);
    EXPECT_EQ(get(Stats.RepublishedUnchecked), 0u);
    EXPECT_EQ(Backend->loads().size(), 1u);
    EXPECT_TRUE(P.W.noPublishWithin(Quiet));
    EXPECT_TRUE(Backend->snapshot().Released.empty());
    P.F.shutdown();
}

/** The twin has a new commit but loading it fails: the old model stays and its state is published. */
TEST(TwinServiceTest, AFailingLoadOfANewCommitKeepsAndRepublishesTheOldModel)
{
    auto Backend = FakeTwinBackend::withTwin(twinId(1), "Pump", {"x"});
    LoadedPump P(Backend);
    Backend->configure([](FakeTwinBackend &B) {
        B.CommitChanged.insert(twinId(1));
        B.Failing.insert(twinId(1));
    });
    requestTwin(P.F, P.Requester, twinId(1));
    const std::vector<Published> Seen = untilRegistrationRequest(P.W);
    EXPECT_EQ(Seen[0].Topic, "Pump/x");
    const TwinStats &Stats = P.F.stats();
    // counted once, as a republication
    EXPECT_EQ(get(Stats.RepublishedUnchecked), 1u);
    EXPECT_EQ(get(Stats.Loaded), 1u);
    EXPECT_EQ(get(Stats.Failed), 0u);
    P.F.shutdown();
}
