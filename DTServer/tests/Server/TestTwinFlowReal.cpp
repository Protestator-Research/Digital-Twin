// The twin flow against the REAL broker: the scenarios of DTServerRust/tests/twin_integration.rs that depend on real MQTT
// clients. The tests of the twin module (tests/Twin) drive the service through an in-process hub; here the broker, the
// twin service and the fake backend run together and Paho clients publish and subscribe over TCP.
//
// Ordering without sleeps: a client publish at QoS 1 returns after the broker has stamped and delivered the message
// (PUBACK), the latches of the fake backend hold a backend call until the test lets it end.

#include "Server/ServerTestSupport.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ServerTest;
using TT::FakeTwinBackend;
using TT::Published;
using Testing::PahoClient;

namespace
{
    /** The broker (both versions) and the twin service on top of it. */
    struct RealFixture
    {
        std::shared_ptr<FakeTwinBackend> Backend;
        std::unique_ptr<Broker> Server;
        std::unique_ptr<TwinService> Service;

        explicit RealFixture(std::shared_ptr<FakeTwinBackend> TheBackend, TwinOptions Options = TT::defaultOptions())
            : Backend(std::move(TheBackend))
        {
            BrokerOptions BrokerSettings;
            BrokerSettings.Protocol = ProtocolMode::Both;
            Server = Broker::start(0, std::move(BrokerSettings));
            TwinStartResult Started = TwinService::start(Server->hub(), Backend, std::move(Options));
            if (!Started)
                throw std::runtime_error("the twin service did not start");
            Service = std::move(Started.Service);
        }

        std::uint16_t port() const { return Server->port(); }
        const TwinStats &stats() const { return Service->stats(); }

        std::unique_ptr<PahoClient> client(const std::string &Id) const
        {
            return PahoClient::connect(port(), Id, plainSettings());
        }

        /** The broker is closed first, then the service is stopped (the order of main.rs). */
        void shutdown()
        {
            Server->shutdown();
            Service->stop();
        }

        ~RealFixture() { shutdown(); }
    };

    Published received(PahoClient &Client)
    {
        const Testing::PahoMessage Message = Client.nextPublish();
        return {Message.Topic, Message.Payload};
    }

    /** The next message of the client that is not on `Skipped` (the writes of the other clients). */
    Published receivedExcept(PahoClient &Client, const std::string &Skipped)
    {
        for (;;)
        {
            Published Item = received(Client);
            if (Item.Topic != Skipped)
                return Item;
        }
    }

    std::string nextOn(PahoClient &Client, const std::string &Topic)
    {
        for (;;)
        {
            Published Item = received(Client);
            if (Item.Topic == Topic)
                return Item.Payload;
        }
    }

    /** A loaded twin `Pump`: the subscriber has seen the interface, the clock has moved on. */
    struct LoadedPump
    {
        RealFixture F;
        std::unique_ptr<PahoClient> Watcher;
        std::unique_ptr<PahoClient> Requester;
        std::unique_ptr<PahoClient> Other;

        explicit LoadedPump(std::shared_ptr<FakeTwinBackend> Backend, TwinOptions Options = TT::defaultOptions())
            : F(std::move(Backend), std::move(Options))
        {
            Watcher = F.client("watcher");
            Requester = F.client("requester");
            Other = F.client("other");
            if (Watcher->subscribe("Pump/#", 1) != std::vector<int>{1})
                throw std::runtime_error("the subscription was not granted");
            Requester->publish("connectToTwin", TT::connectRequest(TT::twinId(1)), 1);
            while (received(*Watcher).Topic != "Pump/registerFunction")
            {
            }
            TT::waitUntil("loaded", [&] { return TT::get(F.stats().Loaded) == 1; });
            TT::advanceClock();
        }
    };
}

TEST(TwinFlowReal, ConnectToTwinPublishesTheInterfaceAndTheEmptyRegistrationRequestToARealSubscriber)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"Motor/speed", "Motor/temp", "level"});
    RealFixture F(Backend);
    auto Watcher = F.client("watcher");
    auto Requester = F.client("requester");
    ASSERT_EQ(Watcher->subscribe("Pump/#", 1), std::vector<int>{1});
    Requester->publish("connectToTwin", TT::connectRequest(TT::twinId(1)), 1);

    // one typed initial value per element, then the empty registration request
    std::vector<std::string> Topics;
    for (int I = 0; I < 3; ++I)
    {
        const Published Item = received(*Watcher);
        const PayloadResult<ValuePayload> Valued = classify(Item.Payload);
        ASSERT_TRUE(Valued.ok()) << "the initial value is a valid payload: " << Item.Payload;
        EXPECT_EQ(Valued.value().Content, Value::integer(0)) << Item.Topic;
        EXPECT_LT(std::abs(nowUnixMs() - toUnixMillis(Valued.value().Time)), 60000) << "time_point is now-ish";
        Topics.push_back(Item.Topic);
    }
    std::sort(Topics.begin(), Topics.end());
    EXPECT_EQ(Topics, (std::vector<std::string>{"Pump/Motor/speed", "Pump/Motor/temp", "Pump/level"}));
    const Published Marker = received(*Watcher);
    EXPECT_EQ(Marker.Topic, "Pump/registerFunction");
    const auto Request = FunctionRegistrationRequest::fromJson(Marker.Payload);
    ASSERT_TRUE(Request.ok());
    EXPECT_EQ(Request.value(), FunctionRegistrationRequest::empty());
    EXPECT_EQ(Backend->loads(), (std::vector<std::pair<std::string, std::string>>{{TT::Project, TT::twinId(1)}}));
    // the server's own empty request reaches the forwarder but is not forwarded to the backend
    TT::waitUntil("own request seen", [&] { return TT::get(F.stats().RegistrationMessages) == 1; });
    EXPECT_EQ(TT::get(F.stats().RegistrationsIgnored), 1u);
    EXPECT_TRUE(Backend->registered().empty());
}

TEST(TwinFlowReal, ARegistrationFromARealClientIsForwardedAndItsElementsArePublished)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"Motor/speed"});
    const std::string Created = TT::integerNow(3);
    Backend->queueRegistration(BackendResult<std::vector<TwinElement>>::ok(
        {TT::element("Motor/out", Created), TT::element("Motor/add", TT::FunctionPayload)}));
    LoadedPump P(Backend);

    const std::string Registration = TT::registrationRequest();
    P.Requester->publish("Pump/registerFunction", Registration, 1);
    // the subscriber sees the request itself, then the function payload and the new variable (the order of the backend)
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/registerFunction", Registration}));
    std::vector<Published> Seen{received(*P.Watcher), received(*P.Watcher)};
    std::sort(Seen.begin(), Seen.end());
    EXPECT_EQ(Seen, (std::vector<Published>{{"Pump/Motor/add", TT::FunctionPayload}, {"Pump/Motor/out", Created}}));
    EXPECT_EQ(Backend->registered(), (std::vector<std::pair<std::string, std::string>>{{TT::twinId(1), Registration}}));

    // garbage and nameless requests are ignored (counted)
    P.Requester->publish("Pump/registerFunction", "not json", 1);
    FunctionRegistrationRequest Nameless;
    Nameless.QualifiedName = "  ";
    P.Requester->publish("Pump/registerFunction", Nameless.toJson(), 1);
    TT::waitUntil("both bad requests seen", [&] { return TT::get(P.F.stats().RegistrationsIgnored) == 3; });
    EXPECT_EQ(Backend->registered().size(), 1u);
    // the variable the registration created accepts client writes now; the function topic does not
    const std::string Update = TT::integerNow(9);
    P.Requester->publish("Pump/Motor/add", Update, 1);
    P.Requester->publish("Pump/Motor/out", Update, 1);
    TT::waitUntil("the new variable is forwarded", [&] { return Backend->updates().size() == 1; });
    EXPECT_EQ(Backend->updates()[0].Path, "Motor/out");
    EXPECT_EQ(Backend->updates()[0].Payload, Update);
}

TEST(TwinFlowReal, AClientUpdateGivesDerivedValuesAndFunctionPayloadsToARealSubscriber)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"Motor/speed", "Motor/rpm", "Tank/level"});
    const std::string Rpm = TT::intPayload(240, "2026-11-19T10:00:00Z");
    const std::string Level = TT::intPayload(7, "2026-11-19T10:00:00Z");
    UpdateOutcome Outcome;
    Outcome.Derived = {TT::element("Motor/rpm", Rpm), TT::element("Unlisted/x", Rpm), TT::element("Motor/speed", "{value=0}"),
                       TT::element("Tank/level", Level)};
    Outcome.FunctionCalls = {TT::element("Motor/add", TT::FunctionPayload)};
    Backend->queueOutcome(std::move(Outcome));
    LoadedPump P(Backend);

    const std::string Update = TT::integerNow(4);
    P.Requester->publish("Pump/Motor/speed", Update, 1);
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/Motor/speed", Update}));
    // derived values in the order of the backend (the ones that are no variable of the twin are skipped), then the function payloads
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/Motor/rpm", Rpm}));
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/Tank/level", Level}));
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/Motor/add", TT::FunctionPayload}));
    TT::waitUntil("the derived values are counted", [&] { return TT::get(P.F.stats().DerivedPublished) == 2; });
    EXPECT_EQ(TT::get(P.F.stats().DerivedSkipped), 2u);
    EXPECT_EQ(TT::get(P.F.stats().DerivedEchoes), 0u);
    EXPECT_EQ(Backend->snapshot().DeriveFlags, std::vector<bool>{true});

    // what the server published is not handed back to the backend (a loop would show as more updates)
    P.Requester->publish("Pump/Motor/speed", Update, 1);
    TT::waitUntil("second update", [&] { return Backend->updates().size() >= 2; });
    EXPECT_TRUE(P.Watcher->nextMessage(std::chrono::milliseconds(150)).has_value()) << "the client's own write is seen";
    EXPECT_FALSE(P.Watcher->nextMessage(std::chrono::milliseconds(300)).has_value()) << "and nothing else";
    EXPECT_EQ(Backend->updates().size(), 2u);
}

/**
 * "Order on a topic" with two linked variables. Client A sets `x`; while that update is still running in the backend
 * client B sets `y`. The derived `y` of the first update reaches the subscribers after B's message, so without a
 * correction a real subscriber would hold the old `y`: the service publishes B's value again.
 */
TEST(TwinFlowReal, ADerivedValueThatOvertookANewerClientValueIsCorrectedForARealSubscriber)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"x", "y"});
    TT::LatchPtr FirstUpdate = TT::makeLatch();
    Backend->blockUpdates({FirstUpdate});
    const std::string DerivedY = TT::intPayload(1, "2026-11-19T10:00:00Z");
    const std::string DerivedX = TT::intPayload(2, "2026-11-19T10:00:01Z");
    UpdateOutcome First;
    First.Derived = {TT::element("y", DerivedY)};
    Backend->queueOutcome(std::move(First));
    UpdateOutcome Second;
    Second.Derived = {TT::element("x", DerivedX)};
    Backend->queueOutcome(std::move(Second));
    LoadedPump P(Backend);

    const std::string X = TT::intPayload(1, "2026-11-19T10:00:00Z");
    const std::string Y = TT::intPayload(2, "2026-11-19T10:00:01Z");
    P.Requester->publish("Pump/x", X, 1);
    TT::waitUntil("the first update runs", [&] { return Backend->updates().size() == 1; });
    P.Other->publish("Pump/y", Y, 1); // acknowledged: the broker has stamped and delivered it
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/x", X}));
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/y", Y}));
    FirstUpdate->open();
    // derived y=1 (older than B's value), then the correction y=2, then derived x=2 of the second update
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/y", DerivedY}));
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/y", Y}));
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/x", DerivedX}));
    TT::waitUntil("the correction is counted", [&] { return TT::get(P.F.stats().DerivedEchoes) == 1; });
    // the correction is the server's own message: the backend saw the two client updates only
    TT::waitUntil("both updates handled", [&] { return Backend->snapshot().UpdatesFinished == 2; });
    EXPECT_EQ(Backend->updates().size(), 2u);
    EXPECT_FALSE(P.Watcher->nextMessage(std::chrono::milliseconds(300)).has_value());
}

/** The correction is itself a server publication on the topic: a later client value needs a correction of its own. */
TEST(TwinFlowReal, ACorrectionIsRecordedSoThatALaterClientValueIsCorrectedToo)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"x", "y"});
    TT::LatchPtr First = TT::makeLatch();
    TT::LatchPtr SecondUpdate = TT::makeLatch();
    Backend->blockUpdates({First, SecondUpdate});
    const std::string Y3 = TT::intPayload(3, "2026-11-19T10:00:02Z");
    UpdateOutcome One;
    One.Derived = {TT::element("y", TT::intPayload(1, "2026-11-19T10:00:00Z"))};
    Backend->queueOutcome(std::move(One));
    for (const auto &Entry : {std::make_pair(2, "2026-11-19T10:00:01Z"), std::make_pair(3, "2026-11-19T10:00:02Z")})
    {
        UpdateOutcome Outcome;
        Outcome.Derived = {TT::element("x", TT::intPayload(Entry.first, Entry.second))};
        Backend->queueOutcome(std::move(Outcome));
    }
    LoadedPump P(Backend);

    P.Requester->publish("Pump/x", TT::intPayload(1, "2026-11-19T10:00:00Z"), 1);
    TT::waitUntil("first runs", [&] { return Backend->updates().size() == 1; });
    P.Other->publish("Pump/y", TT::intPayload(2, "2026-11-19T10:00:01Z"), 1);
    First->open();
    TT::waitUntil("second runs", [&] { return Backend->updates().size() == 2; });
    P.Other->publish("Pump/y", Y3, 1);
    SecondUpdate->open();
    TT::waitUntil("third runs", [&] { return Backend->updates().size() == 3; });
    // collect until the topic is quiet, then check the LAST `y` the real subscriber holds
    std::vector<Published> Seen;
    while (std::optional<Testing::PahoMessage> Message = P.Watcher->nextMessage(std::chrono::milliseconds(400)))
        Seen.push_back({Message->Topic, Message->Payload});
    ASSERT_EQ(Backend->snapshot().UpdatesFinished, 3u);
    const auto LastY = std::find_if(Seen.rbegin(), Seen.rend(), [](const Published &Item) { return Item.Topic == "Pump/y"; });
    ASSERT_NE(LastY, Seen.rend());
    EXPECT_EQ(LastY->Payload, Y3) << "the last value on y is the model's";
    TT::waitUntil("both corrections counted", [&] { return TT::get(P.F.stats().DerivedEchoes) == 2; });
}

TEST(TwinFlowReal, WithoutAnOverlapNothingIsCorrected)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"x", "y"});
    const std::string DerivedY = TT::intPayload(1, "2026-11-19T10:00:00Z");
    UpdateOutcome One;
    One.Derived = {TT::element("y", DerivedY)};
    Backend->queueOutcome(std::move(One));
    const std::string DerivedX = TT::intPayload(3, "2026-11-19T10:00:05Z");
    UpdateOutcome Two;
    Two.Derived = {TT::element("x", DerivedX)};
    Backend->queueOutcome(std::move(Two));
    LoadedPump P(Backend);

    const std::string X = TT::intPayload(1, "2026-11-19T10:00:00Z");
    P.Requester->publish("Pump/x", X, 1);
    EXPECT_EQ(nextOn(*P.Watcher, "Pump/y"), DerivedY);
    TT::waitUntil("the derived value is recorded", [&] { return TT::get(P.F.stats().DerivedPublished) == 1; });
    TT::advanceClock();
    const std::string Y = TT::intPayload(3, "2026-11-19T10:00:05Z");
    P.Requester->publish("Pump/y", Y, 1);
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/y", Y}));
    EXPECT_EQ(received(*P.Watcher), (Published{"Pump/x", DerivedX}));
    EXPECT_FALSE(P.Watcher->nextMessage(std::chrono::milliseconds(300)).has_value());
    EXPECT_EQ(TT::get(P.F.stats().DerivedEchoes), 0u);
}

TEST(TwinFlowReal, ASecondConnectRepublishesTheCurrentStateToARealSubscriber)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"Motor/speed", "Motor/rpm"});
    const std::string Zero = TT::intPayload(0, "2026-11-19T10:00:00Z");
    Backend->queueRegistration(BackendResult<std::vector<TwinElement>>::ok({TT::element("Motor/out", Zero)}));
    LoadedPump P(Backend);
    P.Requester->publish("Pump/registerFunction", TT::registrationRequest(), 1);
    EXPECT_EQ(nextOn(*P.Watcher, "Pump/Motor/out"), Zero);

    const std::vector<TwinElement> Current = {TT::element("Motor/speed", TT::intPayload(7, "2026-11-19T11:00:00Z")),
                                              TT::element("Motor/rpm", TT::intPayload(70, "2026-11-19T11:00:00Z")),
                                              TT::element("Motor/out", TT::intPayload(5, "2026-11-19T11:00:00Z")),
                                              TT::element("Motor/add", TT::FunctionPayload)};
    Backend->configure([&](FakeTwinBackend &B) { B.Current[TT::twinId(1)] = Current; });
    TT::waitUntil("no request pending", [&] { return P.F.Service->pendingDownloads() == 0; });
    P.Requester->publish("connectToTwin", TT::connectRequest(TT::twinId(1)), 1);

    // the state, then the marker
    std::vector<Published> Seen;
    for (;;)
    {
        Seen.push_back(received(*P.Watcher));
        if (Seen.back().Topic == "Pump/registerFunction" && Seen.size() > Current.size())
            break;
    }
    std::vector<Published> Expected;
    for (const TwinElement &Item : Current)
        Expected.push_back({"Pump/" + Item.Path, Item.InitialJson});
    Expected.push_back({"Pump/registerFunction", FunctionRegistrationRequest::empty().toJson()});
    ASSERT_GE(Seen.size(), Expected.size());
    EXPECT_EQ(std::vector<Published>(Seen.end() - static_cast<std::ptrdiff_t>(Expected.size()), Seen.end()), Expected);
    EXPECT_EQ(Backend->loads().size(), 1u) << "no second load";
    EXPECT_EQ(TT::get(P.F.stats().Loaded), 1u);
    EXPECT_EQ(TT::get(P.F.stats().Republished), 1u);

    // the forwarders are the old ones: one update reaches the backend exactly once, also for the registered variable
    P.Requester->publish("Pump/Motor/speed", TT::intPayload(8, "2026-11-19T11:00:01Z"), 1);
    P.Requester->publish("Pump/Motor/out", TT::intPayload(9, "2026-11-19T11:00:02Z"), 1);
    TT::waitUntil("both updates", [&] { return Backend->updates().size() == 2; });
    EXPECT_FALSE(Backend->updates().empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(Backend->updates().size(), 2u);
    EXPECT_TRUE(Backend->snapshot().Released.empty());
}

TEST(TwinFlowReal, ShutdownReleasesTheTwinsAndEndsTheClients)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"x"});
    Backend->addTwin(TT::twinId(2), "Tank", {"level"});
    LoadedPump P(Backend);
    P.Requester->publish("connectToTwin", TT::connectRequest(TT::twinId(2)), 1);
    TT::waitUntil("second twin loaded", [&] { return TT::get(P.F.stats().Loaded) == 2; });
    P.F.shutdown();
    std::vector<std::string> Released = Backend->snapshot().Released;
    std::sort(Released.begin(), Released.end());
    EXPECT_EQ(Released, (std::vector<std::string>{TT::twinId(1), TT::twinId(2)}));
    EXPECT_TRUE(P.Watcher->waitDisconnected());
    EXPECT_FALSE(P.F.Service->abandonedThreads());
}

TEST(TwinFlowReal, AMalformedConnectRequestFromARealClientIsIgnored)
{
    auto Backend = FakeTwinBackend::withTwin(TT::twinId(1), "Pump", {"x"});
    RealFixture F(Backend);
    auto Requester = F.client("requester");
    Requester->publish("connectToTwin", "not json", 1);
    Requester->publish("connectToTwin", R"({"project_id":"x","twin_id":"y"})", 1);
    TT::waitUntil("both requests seen", [&] { return TT::get(F.stats().Malformed) == 2; });
    EXPECT_TRUE(Backend->loads().empty());
    // and the service still works
    auto Watcher = F.client("watcher");
    ASSERT_EQ(Watcher->subscribe("Pump/#", 1), std::vector<int>{1});
    TT::waitUntil("no request pending", [&] { return F.Service->pendingDownloads() == 0; });
    Requester->publish("connectToTwin", TT::connectRequest(TT::twinId(1)), 1);
    EXPECT_EQ(received(*Watcher).Topic, "Pump/x");
}
