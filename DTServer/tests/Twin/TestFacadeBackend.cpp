// Tests of the real backend (FacadeBackend). Port of DTServerRust/tests/ffi_backend.rs.
//
// The error path tests need no Structura server. The live test is opt-in: it needs DT_TEST_SERVER_URL (e.g.
// http://127.0.0.1:18090), DT_TEST_USER, DT_TEST_PASSWORD, DT_TEST_PROJECT_ID and DT_TEST_TWIN_ID (a project with a
// digital twin on that server); without them it is skipped. This test never starts a server.
//
// The facade has ONE session per process; a successful login replaces it. The tests of this file rely on "no session
// yet" until the live test (the last one, only if enabled) logs in. The tests that install sessions are in
// TestFacadeApplicationKey.cpp (own executable).

#include "Twin/FakeHttpServer.h"

#include "Payload/Values.h"
#include "Twin/FacadeBackend.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace DIGITAL_TWIN_SERVER;
using DIGITAL_TWIN_SERVER::TestSupport::closedPort;
using DIGITAL_TWIN_SERVER::TestSupport::FakeHttpServer;

namespace
{
    const Uuid RandomLooking1 = "5d9a3c1e-0b7f-4c52-9a41-7e2d6f8b3a10";
    const Uuid RandomLooking2 = "a1b2c3d4-e5f6-4789-8abc-def012345678";
    const Uuid RandomLooking3 = "0f1e2d3c-4b5a-4968-8776-655443322110";

    std::string messageOf(const BackendError &Error)
    {
        EXPECT_TRUE(Error.ErrorKind == BackendError::Kind::Failed ||
                    Error.ErrorKind == BackendError::Kind::Unauthorized)
            << "unexpected error kind " << static_cast<int>(Error.ErrorKind);
        return Error.Message;
    }

    bool contains(const std::string &Text, const std::string &Needle)
    {
        return Text.find(Needle) != std::string::npos;
    }

    /** The value of an environment variable; `Present` tells whether it is set (it may be empty). */
    std::string envValue(const char *Name, bool &Present)
    {
#ifdef _WIN32
        char *Buffer = nullptr;
        std::size_t Size = 0;
        Present = _dupenv_s(&Buffer, &Size, Name) == 0 && Buffer != nullptr;
        std::string Value = Present ? std::string(Buffer) : std::string();
        std::free(Buffer);
        return Value;
#else
        const char *Value = std::getenv(Name);
        Present = Value != nullptr;
        return Present ? std::string(Value) : std::string();
#endif
    }

    /** Set and not empty, else nullopt. */
    std::optional<std::string> envOrNull(const char *Name)
    {
        bool Present = false;
        std::string Value = envValue(Name, Present);
        if (!Present || Value.empty())
            return std::nullopt;
        return Value;
    }

    /** `http://host:port` -> (`http://host`, port) */
    std::pair<std::string, std::uint16_t> splitUrl(const std::string &Url)
    {
        const auto SchemeEnd = Url.find("://");
        const std::string Scheme = SchemeEnd == std::string::npos ? "http" : Url.substr(0, SchemeEnd);
        const std::string Rest = SchemeEnd == std::string::npos ? Url : Url.substr(SchemeEnd + 3);
        const auto Colon = Rest.rfind(':');
        EXPECT_NE(Colon, std::string::npos) << "URL with port expected";
        std::string PortText = Rest.substr(Colon + 1);
        while (!PortText.empty() && PortText.back() == '/')
            PortText.pop_back();
        return {Scheme + "://" + Rest.substr(0, Colon), static_cast<std::uint16_t>(std::stoi(PortText))};
    }

    StoreSettings storeSettings(const std::string &Url)
    {
        StoreSettings Settings;
        Settings.DatabaseUrl = Url;
        Settings.RetentionDays = 30;
        Settings.CheckpointIntervalSeconds = 3600;
        return Settings;
    }
}

TEST(FacadeBackendTest, CallsWithoutLoginReturnErrors)
{
    FacadeBackend Backend;
    auto Load = Backend.loadTwin(RandomLooking1, RandomLooking2);
    ASSERT_FALSE(Load.ok()) << "no session";
    EXPECT_TRUE(contains(messageOf(Load.error()), "not logged in"));
    // not logged in is the session error: the twin logic logs in again
    EXPECT_EQ(Load.error().ErrorKind, BackendError::Kind::Unauthorized);

    // unknown twin: no model loaded
    auto Register = Backend.registerFunction(
        RandomLooking3, R"({"qualified_name":"a::b","linked_variables":[],"linked_variable_return":""})");
    ASSERT_FALSE(Register.ok()) << "unknown twin";
    EXPECT_TRUE(contains(messageOf(Register.error()), "no model"));

    // releasing an unknown twin is fine
    EXPECT_TRUE(Backend.releaseTwin(RandomLooking3).ok());
}

// Without a loaded model connectTwin loads in the modes Auto and Reload, so it fails like loadTwin does; Republish
// never loads and says "not loaded". (Republishing the state of a loaded model, the check of the commit and the retry
// after HTTP 401 need a loaded model, which needs a Structura server; that is covered by the opt-in live test.)
TEST(FacadeBackendTest, ConnectTwinWithoutAModelLoadsOrSaysNotLoaded)
{
    FacadeBackend Backend;
    for (const ConnectMode Mode : {ConnectMode::Auto, ConnectMode::Reload})
    {
        auto Connect = Backend.connectTwin(RandomLooking1, RandomLooking2, Mode);
        ASSERT_FALSE(Connect.ok()) << "no session, mode " << static_cast<int>(Mode);
        EXPECT_TRUE(contains(messageOf(Connect.error()), "not logged in")) << static_cast<int>(Mode);
    }
    auto Connect = Backend.connectTwin(RandomLooking1, RandomLooking2, ConnectMode::Republish);
    ASSERT_TRUE(Connect.ok()) << "nothing to do is not an error";
    EXPECT_EQ(Connect.value().Outcome.OutcomeKind, ConnectOutcome::Kind::NotLoaded);
    EXPECT_TRUE(Connect.value().Info.Elements.empty());
}

TEST(FacadeBackendTest, LoginToAnUnreachableServerIsAnErrorNotAnAbort)
{
    // a port that was just free: nothing listens there
    const std::uint16_t Port = closedPort();
    FacadeBackend Backend;
    auto Login = Backend.login("127.0.0.1", Port, Credentials::password("user", "secret-password"));
    ASSERT_FALSE(Login.ok()) << "connection refused";
    const std::string Text = messageOf(Login.error());
    EXPECT_FALSE(Text.empty());
    EXPECT_FALSE(contains(Text, "secret-password")) << "message leaks the password";
    // still no session
    EXPECT_FALSE(Backend.loadTwin(RandomLooking1, RandomLooking2).ok());
}

TEST(FacadeBackendTest, HttpErrorOfTheServerIsAnError)
{
    // a server that answers every request with 500
    FakeHttpServer Server(500);
    FacadeBackend Backend;
    auto Login = Backend.login("127.0.0.1", Server.port(), Credentials::password("user", "secret-password"));
    ASSERT_FALSE(Login.ok()) << "HTTP 500";
    EXPECT_FALSE(contains(messageOf(Login.error()), "secret-password"));
}

TEST(FacadeBackendTest, UnusableApplicationKeysAreRejectedWithoutEchoingThem)
{
    FacadeBackend Backend;
    for (const std::string Bad : {std::string(), std::string("secret key"), std::string("secret\r\nX-Injected: 1"),
                                  std::string("secr\xC3\xA9t")})
    {
        auto Login = Backend.login("127.0.0.1", 1, Credentials::applicationKey(Bad));
        ASSERT_FALSE(Login.ok()) << "rejected: " << Bad.size() << " bytes";
        EXPECT_FALSE(contains(messageOf(Login.error()), "secr")) << "the message echoes the key";
    }
}

TEST(FacadeBackendTest, UpdateVariableForAnUnknownTwinIsAnError)
{
    FacadeBackend Backend;
    auto Update = Backend.updateVariable(RandomLooking1, "a/b", "1.5", 1'700'000'000'000, true);
    ASSERT_FALSE(Update.ok()) << "no model loaded";
    EXPECT_TRUE(contains(messageOf(Update.error()), "no model"));
}

TEST(FacadeBackendTest, MalformedIdsAreErrorsNotExceptions)
{
    FacadeBackend Backend;
    EXPECT_FALSE(Backend.loadTwin("not a uuid", RandomLooking1).ok());
    EXPECT_FALSE(Backend.connectTwin("x", "y", ConnectMode::Republish).ok());
    EXPECT_FALSE(Backend.registerFunction("nope", "{}").ok());
    EXPECT_FALSE(Backend.releaseTwin("nope").ok());
    EXPECT_FALSE(Backend.updateVariable("nope", "a", "1", 0, false).ok());
}

// Offline contract test (no Structura server): the getJson() of every C++ value entity type passes classify with the
// expected kind. Guards against the C++ and server-side wire formats drifting apart.
TEST(FacadeBackendTest, CppGetJsonMatchesClassify)
{
    const auto Samples = facadeSampleInitialValues();
    ASSERT_EQ(Samples.size(), 9u) << "one sample per type";
    auto valueOf = [&](const std::string &Path) {
        for (const auto &Sample : Samples)
        {
            if (Sample.Path != Path)
                continue;
            auto Payload = classify(Sample.InitialJson);
            EXPECT_TRUE(Payload.ok()) << Path << ": " << Sample.InitialJson << " is rejected";
            return Payload.ok() ? Payload.value().Content : Value{};
        }
        ADD_FAILURE() << "no sample " << Path;
        return Value{};
    };
    EXPECT_EQ(valueOf("real"), Value::real(1.5));
    EXPECT_EQ(valueOf("real_zero"), Value::real(0.0));
    EXPECT_EQ(valueOf("integer"), Value::integer(-7));
    EXPECT_EQ(valueOf("boolean"), Value::boolean(true));
    EXPECT_EQ(valueOf("complex"), Value::complex(1.0, -2.5));
    EXPECT_EQ(valueOf("rational"), Value::rational(*Rational::create(1, 3)));
    EXPECT_EQ(valueOf("positive"), Value::integer(3));
    EXPECT_EQ(valueOf("string"), Value::text("hello"));
    EXPECT_EQ(valueOf("string_empty"), Value::text(""));
}

// What the facade makes of the changes of an update: the addressed variable is left out, the payloads are valid value
// payloads (or are rejected by classify where the value cannot be one) and carry the trigger's time_point, or the
// arrival time if the update has none. (A real update needs a loaded model, which needs a Structura server; this runs
// the same helper over a hand-built update result.)
TEST(FacadeBackendTest, DerivedValuePayloadsMatchClassifyAndCarryTheTimePoint)
{
    constexpr std::int64_t Arrival = 1'795'082'400'000; // 2026-11-19T10:00:00Z
    constexpr std::int64_t Trigger = 1'795'082'460'000; // one minute later

    for (const auto &[TriggerMs, ExpectedMs] : {std::pair{Trigger, Trigger}, std::pair<std::int64_t, std::int64_t>{0, Arrival}})
    {
        SCOPED_TRACE("trigger " + std::to_string(TriggerMs));
        const auto Samples = facadeSampleDerivedPayloads(Arrival, TriggerMs);
        std::vector<std::string> Paths;
        for (const auto &Sample : Samples)
            Paths.push_back(Sample.Path);
        const std::vector<std::string> Expected = {
            "real",     "integer",           "integer_text",        "boolean",         "complex",
            "rational", "rational_negative", "string",              "string_invalid_utf8", "string_fraction",
            "string_fraction_zero"};
        EXPECT_EQ(Paths, Expected) << "the addressed variable and an integer beyond int are left out";
        if (Paths != Expected)
            continue;

        auto payloadOf = [&](const std::string &Path) {
            for (const auto &Sample : Samples)
                if (Sample.Path == Path)
                    return classify(Sample.InitialJson);
            ADD_FAILURE() << "no sample " << Path;
            return classify("");
        };
        for (const auto &Sample : Samples)
        {
            // a fraction with the denominator 0 is no valid payload: the twin logic skips it
            if (Sample.Path == "string_fraction_zero")
            {
                EXPECT_FALSE(payloadOf(Sample.Path).ok()) << Sample.InitialJson;
                continue;
            }
            auto Payload = payloadOf(Sample.Path);
            ASSERT_TRUE(Payload.ok()) << Sample.Path << ": " << Sample.InitialJson << " is rejected";
            EXPECT_EQ(toUnixMillis(Payload.value().Time), ExpectedMs)
                << Sample.Path << ": the time_point of the trigger, or else of the arrival";
        }
        auto valueOf = [&](const std::string &Path) { return payloadOf(Path).value().Content; };
        EXPECT_EQ(valueOf("real"), Value::real(1.5));
        EXPECT_EQ(valueOf("integer"), Value::integer(-7));
        EXPECT_EQ(valueOf("integer_text"), Value::integer(123'456));
        EXPECT_EQ(valueOf("boolean"), Value::boolean(true));
        EXPECT_EQ(valueOf("complex"), Value::complex(1.0, -2.5));
        EXPECT_EQ(valueOf("rational"), Value::rational(*Rational::create(1, 3)));
        EXPECT_EQ(valueOf("rational_negative"), Value::rational(*Rational::create(-3, 4)));
        EXPECT_EQ(valueOf("string"), Value::text("hello"));
        // invalid UTF-8 is replaced, not dropped
        EXPECT_EQ(valueOf("string_invalid_utf8"), Value::text("bad\xEF\xBF\xBD!"));
        // a String that looks like a fraction is taken for a Rational (a known limit of the payload format)
        EXPECT_EQ(valueOf("string_fraction"), Value::rational(*Rational::create(1, 2)));
    }
}

TEST(FacadeBackendTest, StoreConfigureWithAnEmptyUrlIsAnError)
{
    // Rejected before the once-only state of the process is touched, so this test is independent of the lifecycle
    // test below.
    FacadeBackend Backend;
    auto Configure = Backend.configureStore(storeSettings(""));
    ASSERT_FALSE(Configure.ok()) << "empty url";
    EXPECT_TRUE(contains(messageOf(Configure.error()), "url"));
}

// The whole lifecycle of the history store in one test: it can be configured once per process, so the steps that
// depend on the order (stats before and after configure, second configure, shutdown) must not be split. Nothing here
// needs a database: the store connects in the background and keeps retrying; it must not leak the URL or fail the
// configuration.
TEST(FacadeBackendTest, StoreLifecycleWithoutADatabase)
{
    FacadeBackend Backend;

    // not configured: disabled, all counters zero; shutdown without a store is not an error
    EXPECT_EQ(Backend.storeStats(), StoreStats{});
    EXPECT_TRUE(Backend.shutdownStore(std::chrono::milliseconds(100)).ok()) << "shutdown without a store";

    // a port that was just free: no database there
    const std::string Url =
        "postgres://dt_user:secret-db-password@127.0.0.1:" + std::to_string(closedPort()) + "/dt";
    const StoreSettings Settings = storeSettings(Url);
    auto Configure = Backend.configureStore(Settings);
    if (!Configure.ok())
    {
        const std::string Text = Configure.error().what();
        EXPECT_FALSE(contains(Text, "secret-db-password")) << "message leaks the password: " << Text;
        FAIL() << "configure must not fail because the database is down: " << Text;
    }

    auto Stats = Backend.storeStats();
    EXPECT_TRUE(Stats.Enabled);
    EXPECT_FALSE(Stats.Connected) << "there is no database";
    EXPECT_EQ(Stats.Written, 0u);

    // a second configuration is refused, also without leaking
    auto Second = Backend.configureStore(Settings);
    ASSERT_FALSE(Second.ok()) << "second configure";
    const std::string Text = messageOf(Second.error());
    EXPECT_TRUE(contains(Text, "already")) << Text;
    EXPECT_FALSE(contains(Text, "secret-db-password")) << Text;
    EXPECT_FALSE(contains(Settings.describe(), "secret-db-password"));

    // an unknown twin is still an error with a store configured
    EXPECT_FALSE(Backend.updateVariable(RandomLooking1, "a/b", "1.5", 0, true).ok());

    // shutdown returns within the timeout (plus slack) and is idempotent
    const auto Started = std::chrono::steady_clock::now();
    EXPECT_TRUE(Backend.shutdownStore(std::chrono::milliseconds(500)).ok());
    EXPECT_LT(std::chrono::steady_clock::now() - Started, std::chrono::seconds(10)) << "shutdown took too long";
    EXPECT_TRUE(Backend.shutdownStore(std::chrono::milliseconds(500)).ok()) << "second shutdown is not an error";
}

// Opt-in: against a real Structura server. Last in this file: it installs a session.
TEST(FacadeBackendLiveTest, LoadTwinAgainstStructura)
{
    const auto UrlText = envOrNull("DT_TEST_SERVER_URL");
    if (!UrlText)
        GTEST_SKIP() << "DT_TEST_SERVER_URL is not set";
    const auto Project = envOrNull("DT_TEST_PROJECT_ID");
    const auto Twin = envOrNull("DT_TEST_TWIN_ID");
    if (!Project || !Twin)
        GTEST_SKIP() << "DT_TEST_PROJECT_ID / DT_TEST_TWIN_ID not set";
    const std::string User = envOrNull("DT_TEST_USER").value_or("admin");
    bool PasswordPresent = false;
    const std::string Password = envValue("DT_TEST_PASSWORD", PasswordPresent);
    const auto [Host, Port] = splitUrl(*UrlText);

    FacadeBackend Backend;
    auto Login = Backend.login(Host, Port, Credentials::password(User, Password));
    ASSERT_TRUE(Login.ok()) << Login.error().what();
    auto Load = Backend.loadTwin(*Project, *Twin);
    ASSERT_TRUE(Load.ok()) << Load.error().what();
    const TwinInfo &Info = Load.value();
    EXPECT_FALSE(Info.Name.empty());
    EXPECT_FALSE(Info.Elements.empty()) << "the twin has no variables";
    std::cerr << "loaded twin \"" << Info.Name << "\" with " << Info.Elements.size() << " elements\n";
    for (const auto &Element : Info.Elements)
    {
        auto Payload = classify(Element.InitialJson);
        EXPECT_TRUE(Payload.ok()) << "initial value of " << Element.Path << ": "
                                  << (Payload.ok() ? "" : Payload.error().message());
    }

    // the connect modes against a loaded model
    auto Republish = Backend.connectTwin(*Project, *Twin, ConnectMode::Republish);
    ASSERT_TRUE(Republish.ok()) << Republish.error().what();
    EXPECT_EQ(Republish.value().Outcome.OutcomeKind, ConnectOutcome::Kind::Republished);
    EXPECT_EQ(Republish.value().Info.Name, Info.Name);
    auto Auto = Backend.connectTwin(*Project, *Twin, ConnectMode::Auto);
    ASSERT_TRUE(Auto.ok()) << Auto.error().what();
    EXPECT_NE(Auto.value().Outcome.OutcomeKind, ConnectOutcome::Kind::NotLoaded);

    EXPECT_TRUE(Backend.releaseTwin(*Twin).ok());
    auto AfterRelease = Backend.connectTwin(*Project, *Twin, ConnectMode::Republish);
    ASSERT_TRUE(AfterRelease.ok());
    EXPECT_EQ(AfterRelease.value().Outcome.OutcomeKind, ConnectOutcome::Kind::NotLoaded);
}
