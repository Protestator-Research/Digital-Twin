// Port of DTServerRust/tests/api_auth.rs: the REST API without a database: authentication, routing and the validation that
// happens before any query. The database URL points at a port nobody listens on; a request that reaches the database
// answers 503. Most tests talk HTTP to the real service on 127.0.0.1; the ones that need a chosen peer address call the
// router directly (RouterFixture).

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Api/Docs.h"
#include "Api/ApiTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ApiTest;
using nlohmann::json;
using namespace std::chrono_literals;

namespace
{
    const char *TWIN = "6f9619ff-8b86-d011-b42d-00c04fc964ff";

    ThrottleConfig defaultThrottle()
    {
        return ThrottleConfig{};
    }

    /** The API with authentication: `Stub` and a throttle (the real one). */
    std::unique_ptr<ApiService> protectedApi(std::shared_ptr<Authenticator> Auth, std::shared_ptr<LoginThrottle> Throttle = nullptr,
                                             bool BehindProxy = false)
    {
        ApiServiceOptions Options;
        Options.Authenticator = std::move(Auth);
        Options.Throttle = Throttle ? std::move(Throttle) : LoginThrottle::create(defaultThrottle());
        Options.BehindProxy = BehindProxy;
        return startApi(std::move(Options));
    }

    RouterFixture protectedRouter(std::shared_ptr<Authenticator> Auth, std::shared_ptr<LoginThrottle> Throttle,
                                  bool BehindProxy = false, const std::string &Url = UNREACHABLE_DATABASE)
    {
        return RouterFixture(BasicAuth(std::move(Auth), std::move(Throttle), BehindProxy), Url);
    }

    json parse(const ApiResponse &Response)
    {
        return json::parse(Response.Body);
    }
}

TEST(ApiAuth, BadRequestsAreAnsweredAsJsonBeforeAnyQuery)
{
    auto Api = startApi();
    const std::string T = TWIN;
    for (const std::string &Uri : std::vector<std::string>{
             "/twins/not-a-uuid/versions",
             "/projects/xyz/twins",
             "/twins/" + T + "/elements?commit=1",
             "/twins/" + T + "/elements?unknown=1",
             "/twins/" + T + "/state?at=yesterday",
             "/twins/" + T + "/state?path=a%00b",
             "/twins/" + T + "/series",
             "/twins/" + T + "/series?path=a&limit=0",
             "/twins/" + T + "/series?path=a&limit=10001",
             "/twins/" + T + "/series?path=a&from=2026-01-02T00:00:00Z&to=2026-01-01T00:00:00Z",
         })
    {
        const Reply R = get(Api->port(), Uri);
        EXPECT_EQ(R.Status, 400) << Uri;
        EXPECT_EQ(R.header("content-type"), "application/json") << Uri;
        const json Body = R.json();
        EXPECT_TRUE(Body["error"].is_string() && !Body["error"].get<std::string>().empty()) << Uri;
    }
}

TEST(ApiAuth, UnknownRoutesAndMethodsAreJsonErrors)
{
    auto Api = startApi();
    const Reply NotFound = get(Api->port(), "/nothing");
    EXPECT_EQ(NotFound.Status, 404);
    EXPECT_EQ(NotFound.json()["error"], "no such route");
    for (const char *Method : {"POST", "PUT", "DELETE", "PATCH"})
    {
        const Reply R = httpRequest(Api->port(), Method, "/projects");
        EXPECT_EQ(R.Status, 405) << Method;
        EXPECT_EQ(R.json()["error"], "the API is read-only: only GET is allowed") << Method;
    }
    // an unknown route stays a 404 whatever the method
    EXPECT_EQ(httpRequest(Api->port(), "POST", "/nothing").Status, 404);
    // a trailing slash is another route, and unknown files below /docs are the usual JSON 404
    EXPECT_EQ(get(Api->port(), "/projects/").Status, 404);
    EXPECT_EQ(get(Api->port(), "/").Status, 404);
    EXPECT_EQ(get(Api->port(), "/projects//twins").Status, 404);
    EXPECT_EQ(get(Api->port(), "/twins//versions").Status, 404);
    EXPECT_EQ(get(Api->port(), "/twins/x/nothing").Status, 404);
}

TEST(ApiAuth, AnUnreachableDatabaseIs503WithoutDetails)
{
    auto Api = startApi();
    const Reply R = get(Api->port(), "/projects");
    EXPECT_EQ(R.Status, 503);
    EXPECT_EQ(R.json()["error"], "the history database is not available");
    for (const char *Secret : {"secret", "nobody", "127.0.0.1", "postgres://"})
        EXPECT_EQ(R.Body.find(Secret), std::string::npos) << R.Body;
}

TEST(ApiAuth, RequestsNeedCredentialsWhenAuthenticationIsOn)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    auto Api = protectedApi(Stub);
    const auto Port = Api->port();

    // missing, malformed and wrong credentials: 401 with a challenge, and nothing behind it is reached
    const std::vector<std::optional<std::string>> Headers = {std::nullopt, std::string("Bearer token"), std::string("Basic !!!"),
                                                             basic("admin", "wrong"), basic("nobody", "pw")};
    for (const auto &Header : Headers)
    {
        const Reply R = get(Port, "/projects", Header);
        EXPECT_EQ(R.Status, 401) << Header.value_or("(none)");
        EXPECT_EQ(R.header("www-authenticate").rfind("Basic", 0), 0u);
        EXPECT_EQ(R.header("www-authenticate"), R"(Basic realm="dt-history", charset="UTF-8")");
        EXPECT_TRUE(R.json()["error"].is_string());
    }
    // unknown routes and other methods are protected as well
    EXPECT_EQ(get(Port, "/nothing").Status, 401);
    EXPECT_EQ(httpRequest(Port, "POST", "/projects").Status, 401);

    // valid credentials get through: to the validation (400) and to the database (503 here)
    const std::string Good = basic("admin", "pw");
    EXPECT_EQ(get(Port, "/twins/x/versions", Good).Status, 400);
    EXPECT_EQ(get(Port, "/projects", Good).Status, 503);

    // an authentication service that cannot decide is 503, not 401
    const Reply Down = get(Port, "/projects", basic("down", "x"));
    EXPECT_EQ(Down.Status, 503);
    EXPECT_NE(Down.json()["error"].get<std::string>().find("authentication"), std::string::npos);
}

TEST(ApiAuth, RepeatedFailuresAreThrottledLikeForMqtt)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    auto Api = protectedApi(Stub);
    const auto Max = defaultThrottle().MaxFailures;
    ASSERT_GT(Max, 0u);
    for (std::uint32_t I = 0; I < Max; ++I)
        EXPECT_EQ(get(Api->port(), "/projects", basic("mallory", "x")).Status, 401);
    const int Checks = Stub->Checks;
    EXPECT_EQ(Checks, static_cast<int>(Max));
    // blocked now: answered without asking the backend again
    EXPECT_EQ(get(Api->port(), "/projects", basic("mallory", "x")).Status, 401);
    EXPECT_EQ(Stub->Checks.load(), Checks);
}

/** The throttle is the one of the broker: a user name blocked there (over MQTT) is blocked for the API. */
TEST(ApiAuth, AUserBlockedOverMqttIsBlockedForTheApi)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    auto Throttle = LoginThrottle::create(defaultThrottle());
    for (std::uint32_t I = 0; I < defaultThrottle().MaxFailures; ++I)
        Throttle->recordFailure("admin", boost::asio::ip::make_address("10.0.0.1"));
    auto Api = protectedApi(Stub, Throttle);
    EXPECT_EQ(get(Api->port(), "/twins/x/versions", basic("admin", "pw")).Status, 401) << "even with the right password";
    EXPECT_EQ(Stub->Checks.load(), 0);
}

/** Errors that do not come from a handler are JSON too: a path segment that is not UTF-8 is a 400. */
TEST(ApiAuth, ErrorsOfTheFrameworkAreJsonToo)
{
    auto Api = startApi();
    const Reply R = get(Api->port(), "/twins/%ff%fe/versions");
    EXPECT_EQ(R.Status, 400);
    EXPECT_EQ(R.header("content-type").rfind("application/json", 0), 0u);
    EXPECT_TRUE(R.json()["error"].is_string());
}

/** Like on the MQTT side an address is blocked after too many failures, whatever the user names. */
TEST(ApiAuth, OneAddressCannotSprayManyUserNames)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    const auto Max = defaultThrottle().MaxFailures;
    const RouterFixture Fixture = protectedRouter(Stub, LoginThrottle::create(defaultThrottle()));
    for (std::uint32_t N = 0; N < Max; ++N)
        EXPECT_EQ(Fixture.loginStatus("victim" + std::to_string(N), "pw", "10.0.0.9"), 401);
    const int Checks = Stub->Checks;
    EXPECT_EQ(Checks, static_cast<int>(Max));
    // blocked now, also with a right password and without a check
    EXPECT_EQ(Fixture.loginStatus("admin", "pw", "10.0.0.9"), 401);
    EXPECT_EQ(Stub->Checks.load(), Checks);
    // another address is not affected (400: past the login, the id is invalid)
    EXPECT_EQ(Fixture.loginStatus("admin", "pw", "10.0.0.10"), 400);
    // requests without credentials count nowhere
    for (std::uint32_t I = 0; I < 3 * Max; ++I)
        EXPECT_EQ(Fixture.call("/projects", std::nullopt, "10.0.0.11").Status, 401);
    EXPECT_EQ(Fixture.loginStatus("admin", "pw", "10.0.0.11"), 400);
}

/** With `behind_proxy` the last `X-Forwarded-For` entry is the client; without it the header means nothing. */
TEST(ApiAuth, TheForwardedHeaderIsOnlyUsedBehindAProxy)
{
    const auto Max = defaultThrottle().MaxFailures;

    // behind a proxy: the attacker behind the proxy is blocked, the other client behind the same proxy is not
    {
        auto Stub = std::make_shared<StubAuthenticator>();
        const RouterFixture Proxied = protectedRouter(Stub, LoginThrottle::create(defaultThrottle()), true);
        for (std::uint32_t N = 0; N < Max; ++N)
            EXPECT_EQ(Proxied.loginStatus("victim" + std::to_string(N), "pw", "10.0.0.1", std::string("1.1.1.1, 203.0.113.66")), 401);
        EXPECT_EQ(Proxied.loginStatus("admin", "pw", "10.0.0.1", std::string("1.1.1.1, 203.0.113.66")), 401);
        EXPECT_EQ(Proxied.loginStatus("admin", "pw", "10.0.0.1", std::string("203.0.113.66, 203.0.113.7")), 400)
            << "another client, even if it claims the attacker's address to the left";
        // a missing or unusable header falls back to the proxy's own address, which nobody was blocked on
        EXPECT_EQ(Proxied.loginStatus("admin", "pw", "10.0.0.1"), 400);
    }

    // not behind a proxy: the header is ignored, so a changing header does not help the attacker
    {
        auto Stub = std::make_shared<StubAuthenticator>();
        const RouterFixture Direct = protectedRouter(Stub, LoginThrottle::create(defaultThrottle()), false);
        for (std::uint32_t N = 0; N < Max; ++N)
            EXPECT_EQ(Direct.loginStatus("victim" + std::to_string(N), "pw", "10.0.0.1", "198.51.100." + std::to_string(N)), 401);
        EXPECT_EQ(Direct.loginStatus("admin", "pw", "10.0.0.1", std::string("203.0.113.7")), 401) << "still the same peer";
    }
}

/** Over real sockets, behind a proxy: the last entry of the header is what is throttled. */
TEST(ApiAuth, TheForwardedHeaderWorksOverHttp)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    auto Api = protectedApi(Stub, nullptr, true);
    const auto Max = defaultThrottle().MaxFailures;
    for (std::uint32_t N = 0; N < Max; ++N)
        EXPECT_EQ(httpRequest(Api->port(), "GET", "/twins/x/versions", basic("victim" + std::to_string(N), "pw"),
                              {{"X-Forwarded-For", "1.1.1.1, 203.0.113.66"}})
                      .Status,
                  401);
    EXPECT_EQ(httpRequest(Api->port(), "GET", "/twins/x/versions", basic("admin", "pw"), {{"X-Forwarded-For", "203.0.113.66"}}).Status, 401);
    EXPECT_EQ(httpRequest(Api->port(), "GET", "/twins/x/versions", basic("admin", "pw"), {{"X-Forwarded-For", "203.0.113.7"}}).Status, 400);
}

/** Only a few checks of one address run at the same time, and the slot is only held while verifying. */
TEST(ApiAuth, PendingChecksAreLimitedPerAddressAndOnlyWhileVerifying)
{
    ThrottleConfig Config;
    Config.MaxPendingPerIp = 1;

    // (a) while a verification of an address is running, another one of the same address is refused with 503
    {
        auto Gated = std::make_shared<GatedAuthenticator>();
        const RouterFixture Fixture = protectedRouter(Gated, LoginThrottle::create(Config));
        int FirstStatus = 0;
        std::thread First([&] { FirstStatus = Fixture.loginStatus("a", "p", "10.0.0.1"); });
        std::this_thread::sleep_for(200ms);
        EXPECT_EQ(Fixture.loginStatus("b", "p", "10.0.0.1"), 503);
        Gated->release();
        First.join();
        EXPECT_EQ(FirstStatus, 400);
    }

    // (b) a request that passed the login and is now served (here: waiting for a database that does not answer) does not
    // count: the next login of the same address is checked at once
    {
        HangingListener Hanging;
        const std::string Url = "postgres://u:p@127.0.0.1:" + std::to_string(Hanging.port()) + "/db?connect_timeout=1";
        auto Stub = std::make_shared<StubAuthenticator>();
        const RouterFixture Fixture = protectedRouter(Stub, LoginThrottle::create(Config), false, Url);
        std::atomic<bool> SlowFinished{false};
        int SlowStatus = 0;
        std::thread Slow([&] {
            SlowStatus = Fixture.call("/projects", basic("admin", "pw"), "10.0.0.1").Status;
            SlowFinished = true;
        });
        std::this_thread::sleep_for(300ms);
        EXPECT_FALSE(SlowFinished) << "the first request is still being served";
        EXPECT_EQ(Fixture.loginStatus("admin", "pw", "10.0.0.1"), 400);
        Slow.join();
        EXPECT_EQ(SlowStatus, 503);
    }
}

namespace
{
    struct DocsRoute
    {
        const char *Uri;
        const char *ContentType;
        const char *Mark;
    };

    /** The documentation routes and the content type and a mark of the body of each. */
    const DocsRoute DOCS[] = {
        {"/docs/", "text/html; charset=utf-8", "swagger"},
        {"/docs/swagger-ui/swagger-ui.css", "text/css; charset=utf-8", ".swagger-ui"},
        {"/docs/swagger-ui/swagger-ui-bundle.js", "text/javascript; charset=utf-8", "SwaggerUIBundle"},
        {"/openapi.yaml", "application/yaml", "openapi: 3.1"},
        {"/docs/openapi.yaml", "application/yaml", "openapi: 3.1"},
    };
}

TEST(ApiAuth, TheDocumentationIsServed)
{
    auto Api = startApi();
    for (const DocsRoute &Route : DOCS)
    {
        const Reply R = get(Api->port(), Route.Uri);
        EXPECT_EQ(R.Status, 200) << Route.Uri;
        EXPECT_EQ(R.header("content-type"), Route.ContentType) << Route.Uri;
        EXPECT_NE(R.Body.find(Route.Mark), std::string::npos) << Route.Uri;
    }
    // the page is the one for the relative references, the spec is the same at both addresses
    const std::string Page = get(Api->port(), "/docs/").Body;
    EXPECT_TRUE(Page.find("swagger-ui/swagger-ui-bundle.js") != std::string::npos && Page.find("openapi.yaml") != std::string::npos);
    EXPECT_TRUE(Page.find("http://") == std::string::npos && Page.find("https://") == std::string::npos) << "no external request";
    const std::string A = get(Api->port(), "/openapi.yaml").Body;
    const std::string B = get(Api->port(), "/docs/openapi.yaml").Body;
    EXPECT_EQ(A.rfind("openapi: 3.1", 0), 0u);
    EXPECT_EQ(A, B);
    // the served bytes are the embedded files, also for the big JavaScript bundle
    EXPECT_EQ(get(Api->port(), "/docs/swagger-ui/swagger-ui-bundle.js").Body, embeddedApiDoc("swagger-ui/swagger-ui-bundle.js"));
    EXPECT_EQ(get(Api->port(), "/docs/").Body, embeddedApiDoc("index.html"));
    // /docs leads to /docs/, where the relative references work
    const Reply Redirect = get(Api->port(), "/docs");
    EXPECT_EQ(Redirect.Status, 307);
    EXPECT_EQ(Redirect.header("location"), "docs/");
    // the default validator of the bundle would be an external request
    EXPECT_NE(Page.find("validatorUrl: null"), std::string::npos);
    // still read-only, and unknown files below /docs are the usual JSON 404
    const Reply Post = httpRequest(Api->port(), "POST", "/docs/");
    EXPECT_EQ(Post.Status, 405);
    EXPECT_TRUE(Post.json()["error"].is_string());
    const Reply Nothing = get(Api->port(), "/docs/nothing");
    EXPECT_EQ(Nothing.Status, 404);
    EXPECT_TRUE(Nothing.json()["error"].is_string());
}

TEST(ApiAuth, TheDocumentationNeedsCredentialsWhenAuthenticationIsOn)
{
    auto Api = protectedApi(std::make_shared<StubAuthenticator>());
    const std::string Good = basic("admin", "pw");
    std::vector<DocsRoute> Routes(std::begin(DOCS), std::end(DOCS));
    Routes.push_back({"/docs", "", ""});
    for (const DocsRoute &Route : Routes)
    {
        const Reply Denied = get(Api->port(), Route.Uri);
        EXPECT_EQ(Denied.Status, 401) << Route.Uri;
        EXPECT_TRUE(Denied.has("www-authenticate")) << Route.Uri;
        const Reply Allowed = get(Api->port(), Route.Uri, Good);
        if (std::string(Route.ContentType).empty())
            EXPECT_TRUE(Allowed.Status >= 300 && Allowed.Status < 400) << Route.Uri;
        else
        {
            EXPECT_EQ(Allowed.Status, 200) << Route.Uri;
            EXPECT_EQ(Allowed.header("content-type"), Route.ContentType) << Route.Uri;
        }
    }
}

namespace
{
    std::vector<std::string> documentedPaths()
    {
        std::vector<std::string> Paths;
        const std::string Spec(openApiYaml());
        std::size_t Start = 0;
        while (Start < Spec.size())
        {
            std::size_t End = Spec.find('\n', Start);
            if (End == std::string::npos)
                End = Spec.size();
            std::string Line = Spec.substr(Start, End - Start);
            Start = End + 1;
            if (!Line.empty() && Line.back() == '\r')
                Line.pop_back();
            if (Line.rfind("  /", 0) != 0)
                continue;
            // trim, then remove the colon at the end
            while (!Line.empty() && Line.front() == ' ')
                Line.erase(Line.begin());
            while (!Line.empty() && (Line.back() == ' ' || Line.back() == ':'))
                Line.pop_back();
            Paths.push_back(Line);
        }
        return Paths;
    }
}

/** The OpenAPI document describes the routes of the API: all of them, and no others. */
TEST(ApiAuth, TheOpenApiDocumentMatchesTheRoutes)
{
    // the routes of ApiRouter
    const std::vector<std::string> Routes = {"/projects",
                                             "/projects/{project_id}/twins",
                                             "/twins/{twin_id}/versions",
                                             "/twins/{twin_id}/elements",
                                             "/twins/{twin_id}/state",
                                             "/twins/{twin_id}/series"};
    const std::string Spec(openApiYaml());
    EXPECT_EQ(Spec.rfind("openapi: 3.1", 0), 0u);
    const auto Documented = documentedPaths();
    for (const std::string &Route : Routes)
        EXPECT_NE(std::find(Documented.begin(), Documented.end(), Route), Documented.end()) << Route << " is not documented";
    EXPECT_EQ(Documented.size(), Routes.size());
    for (const std::string &Path : Documented)
        EXPECT_TRUE(Path.rfind("/projects", 0) == 0 || Path.rfind("/twins", 0) == 0) << Path;
}

/**
 * Every documented path is a route of the router: with a nil id it is not "no such route" (it reaches the database, which is
 * unreachable here, and answers 503).
 */
TEST(ApiAuth, EveryDocumentedPathIsARoute)
{
    auto Api = startApi();
    const auto Documented = documentedPaths();
    ASSERT_FALSE(Documented.empty());
    std::vector<std::string> Uris;
    for (const std::string &Path : Documented)
    {
        std::string Uri, Rest = Path;
        for (auto Start = Rest.find('{'); Start != std::string::npos; Start = Rest.find('{'))
        {
            const auto End = Rest.find('}');
            ASSERT_NE(End, std::string::npos) << "closing brace";
            Uri += Rest.substr(0, Start) + "00000000-0000-0000-0000-000000000000";
            Rest = Rest.substr(End + 1);
        }
        Uri += Rest;
        if (Uri.size() >= 7 && Uri.compare(Uri.size() - 7, 7, "/series") == 0)
            Uri += "?path=a";
        Uris.push_back(Uri);
    }
    std::vector<Reply> Replies(Uris.size());
    std::vector<std::thread> Threads;
    for (std::size_t I = 0; I < Uris.size(); ++I)
        Threads.emplace_back([&, I] { Replies[I] = get(Api->port(), Uris[I]); });
    for (auto &T : Threads)
        T.join();
    for (std::size_t I = 0; I < Uris.size(); ++I)
    {
        EXPECT_FALSE(Replies[I].Status == 404 && Replies[I].json()["error"] == "no such route") << Uris[I] << " is documented but not a route";
        EXPECT_EQ(Replies[I].Status, 503) << Uris[I];
    }
}

// ---- what the Rust tests get from axum and hyper: the HTTP behaviour of the server ---------------------------------------

TEST(ApiAuth, ConnectionsAreKeptAliveAndHeadHasNoBody)
{
    auto Api = startApi();
    asio::io_context Io;
    asio::ip::tcp::socket Socket(Io);
    Socket.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Api->port()));
    beast::flat_buffer Buffer;
    for (int I = 0; I < 3; ++I)
    {
        http::request<http::empty_body> Request{http::verb::get, "/nothing", 11};
        Request.set(http::field::host, "127.0.0.1");
        http::write(Socket, Request);
        http::response<http::string_body> Response;
        http::read(Socket, Buffer, Response);
        EXPECT_EQ(Response.result_int(), 404u);
        EXPECT_TRUE(Response.keep_alive());
    }
    // HEAD: the headers of the GET, no body, and the connection stays usable
    http::request<http::empty_body> Head{http::verb::head, "/docs/", 11};
    Head.set(http::field::host, "127.0.0.1");
    http::write(Socket, Head);
    http::response_parser<http::string_body> HeadParser;
    HeadParser.skip(true);
    http::read(Socket, Buffer, HeadParser);
    EXPECT_EQ(HeadParser.get().result_int(), 200u);
    EXPECT_EQ(HeadParser.get()[http::field::content_length], std::to_string(embeddedApiDoc("index.html").size()));
    http::request<http::empty_body> Next{http::verb::get, "/docs/", 11};
    Next.set(http::field::host, "127.0.0.1");
    http::write(Socket, Next);
    http::response<http::string_body> Response;
    http::read(Socket, Buffer, Response);
    EXPECT_EQ(Response.result_int(), 200u);
    EXPECT_EQ(Response.body(), embeddedApiDoc("index.html"));
}

TEST(ApiAuth, TheRouterNamesADocsFileInsteadOfCopyingItAndNothingElseDoes)
{
    // Called directly the router returns what it returns: an EMPTY 200 with the key of the embedded file (and the content type).
    const RouterFixture Direct;
    for (const DocsRoute &Route : DOCS)
    {
        const ApiResponse R = Direct.call(Route.Uri);
        EXPECT_EQ(R.Status, 200) << Route.Uri;
        EXPECT_TRUE(R.isStatic()) << Route.Uri;
        EXPECT_TRUE(R.Body.empty()) << Route.Uri << ": no copy of the embedded bytes";
        EXPECT_EQ(R.ContentType, Route.ContentType) << Route.Uri;
        EXPECT_TRUE(R.Headers.empty()) << Route.Uri;
        EXPECT_TRUE(findEmbeddedApiDoc(R.StaticAsset).has_value()) << Route.Uri << " -> " << R.StaticAsset;
        // the resolved answer is the file
        const ApiResponse Resolved = resolveStaticAsset(R);
        EXPECT_FALSE(Resolved.isStatic());
        EXPECT_FALSE(Resolved.Body.empty()) << Route.Uri;
        EXPECT_NE(Resolved.Body.find(Route.Mark), std::string::npos) << Route.Uri;
        EXPECT_EQ(Resolved.Body, std::string(embeddedApiDoc(R.StaticAsset)));
    }
    EXPECT_EQ(std::string(embeddedApiDoc(Direct.call("/docs/swagger-ui/swagger-ui-bundle.js").StaticAsset)).size(), 1'452'753u);
    // everything else is an ordinary answer, never a static one: redirects, errors, the other methods, a request header that
    // tries to be the marker
    for (const char *Target : {"/docs", "/docs/nothing", "/nothing", "/projects", "/twins/not-a-uuid/state"})
    {
        const ApiResponse R = Direct.call(Target);
        EXPECT_FALSE(R.isStatic()) << Target;
        for (const auto &[Name, Value] : R.Headers)
            EXPECT_FALSE(equalsIgnoreCase(Name, "X-DT-Static")) << Target;
    }
    EXPECT_FALSE(Direct.call("/docs/", std::nullopt, "0.0.0.0", std::nullopt, "POST").isStatic()) << "405";
    ApiRequest Forged;
    Forged.Target = "/projects";
    Forged.Headers.emplace_back("X-DT-Static", "index.html");
    const ApiResponse ForgedAnswer = Direct.Router.handle(Forged, asio::ip::make_address("0.0.0.0"));
    EXPECT_FALSE(ForgedAnswer.isStatic()) << "a request header of the marker's name means nothing to the router";
}

TEST(ApiAuth, TheAnswersCarryStatusHeadersAndBodyOfTheRouter)
{
    // the transport (Drogon) must not change what the router decided: status, Content-Type, Location, Allow, the body bytes
    auto Api = startApi();
    const RouterFixture Direct;
    for (const char *Target : {"/projects", "/openapi.yaml", "/docs", "/docs/", "/docs/openapi.yaml", "/docs/swagger-ui/swagger-ui.css",
                               "/docs/swagger-ui/swagger-ui-bundle.js", "/nothing-here", "/twins/not-a-uuid/state"})
    {
        // (the router names a docs file instead of carrying its bytes: the bytes are resolved here, nothing else is changed)
        const ApiResponse Expected = Direct.callResolved(Target);
        const Reply Actual = get(Api->port(), Target);
        EXPECT_EQ(Actual.Status, Expected.Status) << Target;
        EXPECT_EQ(Actual.Body, Expected.Body) << Target;
        EXPECT_EQ(Actual.header("content-type"), Expected.ContentType) << Target;
        EXPECT_EQ(Actual.has("content-type"), !Expected.ContentType.empty()) << Target;
        for (const auto &[Name, Value] : Expected.Headers)
        {
            std::string Lower = Name;
            for (char &C : Lower)
                C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
            EXPECT_EQ(Actual.header(Lower), Value) << Target << " " << Name;
        }
        EXPECT_EQ(Actual.header("content-length"), std::to_string(Expected.Body.size())) << Target;
        EXPECT_FALSE(Actual.has("server")) << Target; // Drogon's own Server header is off
        EXPECT_FALSE(Actual.has("date")) << Target; // no Date header, like the former implementation
        EXPECT_FALSE(Actual.has("content-encoding")) << Target; // no compression: the bytes are the router's
    }
    const Reply Post = httpRequest(Api->port(), "POST", "/projects");
    const ApiResponse ExpectedPost = Direct.call("/projects", std::nullopt, "0.0.0.0", std::nullopt, "POST");
    EXPECT_EQ(Post.Status, 405);
    EXPECT_EQ(Post.Body, ExpectedPost.Body);
    EXPECT_EQ(Post.header("allow"), "GET,HEAD");
}

TEST(ApiAuth, OversizedAndMalformedRequestsAreRefused)
{
    auto Api = startApi();
    // a header far above the limit: 431 and the connection is closed
    const Reply Big = httpRequest(Api->port(), "GET", "/projects", std::nullopt, {{"X-Big", std::string(40 * 1024, 'a')}});
    EXPECT_EQ(Big.Status, 431);
    EXPECT_TRUE(Big.json()["error"].is_string());
    // garbage instead of HTTP: 400
    asio::io_context Io;
    asio::ip::tcp::socket Socket(Io);
    Socket.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Api->port()));
    asio::write(Socket, asio::buffer(std::string("this is not http\r\n\r\n")));
    beast::flat_buffer Buffer;
    http::response<http::string_body> Response;
    http::read(Socket, Buffer, Response);
    // the relay refuses it itself: 400 and a JSON body (Drogon used to answer an empty 405 for a method it does not know)
    EXPECT_EQ(Response.result_int(), 400u);
    EXPECT_TRUE(json::parse(Response.body())["error"].is_string());
    // a request line that is no request line at all: 400
    asio::ip::tcp::socket Garbage(Io);
    Garbage.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Api->port()));
    asio::write(Garbage, asio::buffer(std::string("GARBAGE\r\n\r\n")));
    beast::flat_buffer GarbageBuffer;
    http::response<http::string_body> GarbageResponse;
    http::read(Garbage, GarbageBuffer, GarbageResponse);
    EXPECT_EQ(GarbageResponse.result_int(), 400u);
    // a body (here above the former 64 KiB limit): refused by the relay as 400, whatever its size (Drogon answered 413)
    http::request<http::string_body> Post{http::verb::post, "/projects", 11};
    Post.set(http::field::host, "127.0.0.1");
    Post.set(http::field::connection, "close");
    Post.body() = std::string(100 * 1024, 'x');
    Post.prepare_payload();
    asio::ip::tcp::socket Second(Io);
    Second.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Api->port()));
    boost::system::error_code Ec;
    http::write(Second, Post, Ec); // the server may close before it has read everything
    http::response<http::string_body> Refused;
    beast::flat_buffer Buffer2;
    http::read(Second, Buffer2, Refused, Ec);
    if (!Ec)
        EXPECT_EQ(Refused.result_int(), 400u);
    // a small body on a POST is read and answered 405
    const Reply Small = httpRequest(Api->port(), "POST", "/projects");
    EXPECT_EQ(Small.Status, 405);
}

TEST(ApiAuth, ASlowClientDoesNotHoldAConnectionForEver)
{
    ApiServiceOptions Options;
    Options.RequestTimeout = 300ms;
    Options.IdleTimeout = 300ms;
    auto Api = startApi(std::move(Options));
    asio::io_context Io;
    asio::ip::tcp::socket Socket(Io);
    Socket.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Api->port()));
    // half a request line, then nothing: the server closes the connection after the timeout
    asio::write(Socket, asio::buffer(std::string("GET /proj")));
    const auto Start = std::chrono::steady_clock::now();
    boost::system::error_code Ec;
    char Byte;
    const std::size_t Read = Socket.read_some(asio::buffer(&Byte, 1), Ec);
    EXPECT_EQ(Read, 0u);
    EXPECT_TRUE(Ec == asio::error::eof || Ec == asio::error::connection_reset || Ec == asio::error::connection_aborted) << Ec.message();
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 5s);
    // an idle connection (no byte at all) is closed as well
    asio::ip::tcp::socket Idle(Io);
    Idle.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Api->port()));
    const std::size_t IdleRead = Idle.read_some(asio::buffer(&Byte, 1), Ec);
    EXPECT_EQ(IdleRead, 0u);
    EXPECT_TRUE(Ec == asio::error::eof || Ec == asio::error::connection_reset || Ec == asio::error::connection_aborted) << Ec.message();
    // and the service still answers
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
}

TEST(ApiAuth, ShutdownClosesIdleConnectionsAndIsIdempotent)
{
    auto Api = startApi();
    asio::io_context Io;
    asio::ip::tcp::socket Idle(Io);
    Idle.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Api->port()));
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
    const auto Port = Api->port();
    const auto Start = std::chrono::steady_clock::now();
    Api->shutdown();
    Api->shutdown();
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 4s);
    boost::system::error_code Ec;
    char Byte;
    EXPECT_EQ(Idle.read_some(asio::buffer(&Byte, 1), Ec), 0u);
    EXPECT_TRUE(Ec);
    // nobody listens any more
    asio::ip::tcp::socket After(Io);
    After.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Port), Ec);
    EXPECT_TRUE(Ec);
}
