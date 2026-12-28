// The embedded documentation files (Swagger UI, openapi.yaml) are served by the RELAY from the embedded read-only bytes, not
// copied through the HTTP server (Relay.h, "static assets"): the router answers an empty 200 with the private header
// `X-DT-Static: <file>`, the relay honours it on the answers of its own backend connection only. These tests run the real service
// on 127.0.0.1 (every test in a process of its own, see CMakeLists.txt); the fake-backend side (an unknown file, a forged
// answer) is in TestApiRelay.cpp.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "Api/Docs.h"
#include "Api/ApiTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ApiTest;
using namespace std::chrono_literals;

namespace
{
    struct DocsFile
    {
        const char *Uri;
        const char *Key; // the file in the embedded table
        const char *ContentType;
    };

    const DocsFile DOCS_FILES[] = {
        {"/docs/", "index.html", "text/html; charset=utf-8"},
        {"/docs/swagger-ui/swagger-ui.css", "swagger-ui/swagger-ui.css", "text/css; charset=utf-8"},
        {"/docs/swagger-ui/swagger-ui-bundle.js", "swagger-ui/swagger-ui-bundle.js", "text/javascript; charset=utf-8"},
        {"/openapi.yaml", "openapi.yaml", "application/yaml"},
        {"/docs/openapi.yaml", "openapi.yaml", "application/yaml"},
    };

    const std::string BUNDLE = "/docs/swagger-ui/swagger-ui-bundle.js";

    std::string request(const std::string &Target, const std::string &Extra = "", const std::string &Method = "GET")
    {
        return rawRequest(Target, Extra, Method);
    }

    /** The raw head (status line and header lines, without the empty line) of the first answer in `Bytes`. */
    std::string rawHead(const std::string &Bytes)
    {
        const auto End = Bytes.find("\r\n\r\n");
        return End == std::string::npos ? std::string() : Bytes.substr(0, End);
    }

    std::string lowerCase(std::string Text)
    {
        for (char &C : Text)
            C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
        return Text;
    }
}

TEST(ApiStatic, EveryDocsRouteIsByteIdenticalForGetAndHeadAndNeedsCredentialsWhenAuthenticationIsOn)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    const std::uint16_t Port = Api->port();
    const std::string Good = basic("admin", "pw");
    std::uint64_t Expected = 0, ExpectedBytes = 0;
    for (const DocsFile &File : DOCS_FILES)
    {
        const std::string_view Bytes = embeddedApiDoc(File.Key);
        ASSERT_FALSE(Bytes.empty()) << File.Key;
        // no credentials, and wrong ones: 401 with the challenge and the JSON error, nothing of the file
        for (const char *Method : {"GET", "HEAD"})
        {
            const Reply Denied = httpRequest(Port, Method, File.Uri);
            EXPECT_EQ(Denied.Status, 401) << Method << " " << File.Uri;
            EXPECT_EQ(Denied.header("www-authenticate"), R"(Basic realm="dt-history", charset="UTF-8")");
            EXPECT_FALSE(Denied.has("x-dt-static")) << "the private header never reaches a client";
            EXPECT_EQ(Denied.Body.find("swagger"), std::string::npos);
        }
        if (&File == &DOCS_FILES[0]) // (once: failed logins are throttled per address)
            EXPECT_EQ(httpRequest(Port, "GET", File.Uri, basic("admin", "wrong")).Status, 401) << File.Uri;
        // with credentials: the bytes, the type and the length of the embedded file, nothing else
        const Reply Got = httpRequest(Port, "GET", File.Uri, Good);
        EXPECT_EQ(Got.Status, 200) << File.Uri;
        EXPECT_TRUE(Got.Body == Bytes) << File.Uri << ": " << Got.Body.size() << " bytes, the file has " << Bytes.size();
        EXPECT_EQ(Got.header("content-type"), File.ContentType) << File.Uri;
        EXPECT_EQ(Got.header("content-length"), std::to_string(Bytes.size())) << File.Uri;
        EXPECT_FALSE(Got.has("x-dt-static")) << File.Uri;
        EXPECT_FALSE(Got.has("server"));
        EXPECT_FALSE(Got.has("date"));
        EXPECT_FALSE(Got.has("content-encoding"));
        const Reply Head = httpRequest(Port, "HEAD", File.Uri, Good);
        EXPECT_EQ(Head.Status, 200) << File.Uri;
        EXPECT_TRUE(Head.Body.empty()) << File.Uri;
        EXPECT_EQ(Head.header("content-type"), File.ContentType) << File.Uri;
        EXPECT_EQ(Head.header("content-length"), std::to_string(Bytes.size())) << "HEAD says the length of the GET: " << File.Uri;
        EXPECT_EQ(Head.Headers, Got.Headers) << "HEAD: the headers of the GET, " << File.Uri;
        Expected += 2;
        ExpectedBytes += Bytes.size();
        EXPECT_TRUE(eventually([&] { return Api->counters().StaticServed == Expected; })) << Api->counters().StaticServed;
    }
    EXPECT_EQ(Api->counters().StaticBytes, ExpectedBytes) << "bytes of the GET answers (HEAD has no body)";
    EXPECT_EQ(Api->counters().BackendBodyCopyRefused, 0u);
    EXPECT_EQ(Api->counters().BadGateways, 0u);
    // the redirect is no static asset: it is the router's own answer
    EXPECT_EQ(httpRequest(Port, "GET", "/docs").Status, 401);
    const Reply Redirect = httpRequest(Port, "GET", "/docs", Good);
    EXPECT_EQ(Redirect.Status, 307);
    EXPECT_EQ(Redirect.header("location"), "docs/");
    // a method other than GET and HEAD is 405 before any file ...
    EXPECT_EQ(httpRequest(Port, "POST", "/docs/", Good).Status, 405);
    // ... and an unknown docs name is 404, but without credentials both are 401 first: authentication comes before routing
    EXPECT_EQ(httpRequest(Port, "GET", "/docs/nothing", Good).Status, 404);
    EXPECT_EQ(httpRequest(Port, "GET", "/docs/nothing").Status, 401) << "401 before 404";
    EXPECT_EQ(httpRequest(Port, "POST", "/docs/").Status, 401) << "401 before 405";
    EXPECT_EQ(Api->counters().StaticServed, Expected);
    expectPoolAtRest(*Api);
}

TEST(ApiStatic, TheRawHeadOfAStaticAnswerHasTheHeadersOfTheFileAndNothingPrivate)
{
    auto Api = startApi();
    for (const DocsFile &File : DOCS_FILES)
    {
        const std::string_view Bytes = embeddedApiDoc(File.Key);
        for (const char *Method : {"GET", "HEAD"})
        {
            RawConnection Connection(Api->port());
            ASSERT_TRUE(Connection.write(request(File.Uri, "", Method)));
            bool Closed = false;
            std::string Answer;
            if (std::string(Method) == "HEAD")
            {
                // wait for the end of the head (no fixed time: a loaded machine is slow), then see that nothing follows it
                for (const auto End = std::chrono::steady_clock::now() + 10s;
                     Answer.find("\r\n\r\n") == std::string::npos && !Closed && std::chrono::steady_clock::now() < End;)
                    Answer += Connection.read(50ms, Closed);
                Answer += Connection.read(300ms, Closed);
            }
            else
                Answer = Connection.readResponse(10s, Closed);
            EXPECT_EQ(rawHead(Answer), "HTTP/1.1 200 OK\r\ncontent-length: " + std::to_string(Bytes.size()) + "\r\ncontent-type: " + File.ContentType)
                << Method << " " << File.Uri;
            EXPECT_EQ(lowerCase(Answer).find("x-dt-static"), std::string::npos) << Method << " " << File.Uri;
            if (std::string(Method) == "GET")
                EXPECT_TRUE(rawBody(Answer) == Bytes) << File.Uri;
            else
                EXPECT_TRUE(rawBody(Answer).empty());
            // and the connection is kept: a second request on it is answered
            ASSERT_TRUE(Connection.write(request("/nothing")));
            EXPECT_EQ(rawStatus(Connection.readResponse(3s, Closed)), 404) << "the connection stays usable after a static answer";
        }
    }
    expectPoolAtRest(*Api);
}

TEST(ApiStatic, AClientThatNeverReadsTheBundleHoldsNeitherABackendConnectionNorABodyCopy)
{
    ApiServiceOptions Options = quickLimits();
    Options.BackendPoolSize = 1; // ONE backend connection for everybody
    constexpr std::chrono::milliseconds WriteTimeout = 6s;
    Options.WriteTimeout = WriteTimeout;
    Options.ClientSendBufferForTests = 0; // (a write completes when the client has taken the data: the 1.4 MB cannot vanish into the buffers of the system)
    auto Api = startApi(std::move(Options));
    const std::uint16_t Port = Api->port();
    const ApiService &Service = *Api;
    // A request for something else first, so that the one backend connection exists and is idle.
    EXPECT_EQ(get(Port, "/nothing").Status, 404);
    ASSERT_TRUE(eventually([&] { return Service.counters().BackendIdle == 1; }));
    constexpr int Stuck = 24;
    std::vector<std::unique_ptr<RawConnection>> Clients;
    for (int I = 0; I < Stuck; ++I)
    {
        Clients.push_back(std::make_unique<RawConnection>(Port, 4096)); // a client that can take almost nothing
        ASSERT_TRUE(Clients.back()->write(request(BUNDLE)));
    }
    ASSERT_TRUE(eventually([&] { return Service.counters().RequestsInProgress == Stuck; })) << Service.counters().RequestsInProgress;
    // Every one of them is in the write of the 1.4 MB: the backend connection was released BEFORE that write, so it is idle,
    // nobody holds a slot, and there is no body copy. (The checks are made while the writes are stalled.)
    ASSERT_TRUE(eventually([&] { return Service.counters().BackendIdle == 1 && Service.counters().BackendLimited == 0; }));
    {
        const ApiServiceCounters C = Service.counters();
        EXPECT_EQ(C.BackendBodyCopy, 0u);
        EXPECT_EQ(C.BackendBodyCopyAddresses, 0u);
        EXPECT_EQ(C.BackendBodyCopyRefused, 0u) << "static assets take no part in the caps of body copies";
        EXPECT_EQ(C.BackendLimited, 0u);
        EXPECT_EQ(C.BackendWaiting, 0u);
        EXPECT_EQ(C.BackendConnectionsOpen, 1u) << "the one backend connection, idle";
        EXPECT_EQ(C.StaticServed, 0u) << "the writes are still stalled (otherwise this test proves nothing)";
    }
    const std::uint64_t WaitedBefore = Service.counters().BackendWaited; // (the 24 requests queued for the one connection for their heads)
    // another client is served at once, through that one connection, and so is the bundle for a reader
    const auto Start = std::chrono::steady_clock::now();
    for (int I = 0; I < 5; ++I)
        EXPECT_EQ(get(Port, "/nothing").Status, 404);
    const Reply Bundle = get(Port, BUNDLE);
    EXPECT_EQ(Bundle.Status, 200);
    EXPECT_TRUE(Bundle.Body == embeddedApiDoc("swagger-ui/swagger-ui-bundle.js"));
    // (the stalled clients let go of their writes only at WriteTimeout: whoever had to wait for them would take that long)
    EXPECT_LT(std::chrono::steady_clock::now() - Start, WriteTimeout - 1s) << "nobody waited for the stalled clients";
    EXPECT_EQ(Service.counters().BackendWaited, WaitedBefore) << "nobody waited for the connection while the 24 were stalled";
    EXPECT_EQ(Service.counters().BackendConnectionsOpen, 1u);
    EXPECT_EQ(Service.counters().BackendBodyCopy, 0u);
    // WriteTimeout ends every stalled write
    EXPECT_TRUE(eventually([&] { return Service.counters().ClosedWriteTimeout == Stuck; }, WriteTimeout + 12s)) << Service.counters().ClosedWriteTimeout;
    EXPECT_EQ(Service.counters().ClosedWriteStall, 0u) << "the stall limit (10 s) is longer than WriteTimeout here";
    Clients.clear();
    EXPECT_EQ(get(Port, "/nothing").Status, 404);
    expectPoolAtRest(*Api, 1);
}

TEST(ApiStatic, TheStallLimitClosesANeverReadingClientAfterWriteStallTimeoutAndNotAnyLaterThanThat)
{
    ApiServiceOptions Options = quickLimits();
    Options.WriteTimeout = 30s;
    Options.WriteStallTimeout = 1s;
    Options.ClientSendBufferForTests = 0; // (the 1.4 MB must not vanish into the send buffer of the system)
    auto Api = startApi(std::move(Options));
    RawConnection Stuck(Api->port(), 4096);
    const auto Start = std::chrono::steady_clock::now();
    ASSERT_TRUE(Stuck.write(request(BUNDLE)));
    ASSERT_TRUE(eventually([&] { return Api->counters().ClosedWriteStall == 1; }, 10s)) << Api->counters().ClosedWriteStall;
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 8s) << "far below the WriteTimeout of 30 s";
    EXPECT_EQ(Api->counters().ClosedWriteTimeout, 0u) << "it was the stall limit, not the whole-answer limit";
    EXPECT_EQ(Api->counters().StaticServed, 0u);
    EXPECT_TRUE(eventually([&] { return Api->counters().ConnectionsOpen == 0; }));
    bool Closed = false;
    (void)Stuck.read(2s, Closed);
    EXPECT_TRUE(Closed) << "the client connection is closed";
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
    expectPoolAtRest(*Api);
}

TEST(ApiStatic, AClientSentStaticHeaderHasNoEffect)
{
    auto Api = startApi();
    const std::uint16_t Port = Api->port();
    // as a request header on routes that are not docs files, on unknown routes, on docs routes, in several cases and values
    for (const char *Target : {"/projects", "/nothing", "/twins/x/versions", "/docs", "/docs/nothing"})
    {
        const Reply Plain = get(Port, Target);
        for (const char *Value : {"index.html", "swagger-ui/swagger-ui-bundle.js", "openapi.yaml", "does/not/exist", ""})
        {
            const Reply Forged = httpRequest(Port, "GET", Target, std::nullopt, {{"X-DT-Static", Value}, {"x-dt-static", "openapi.yaml"}});
            EXPECT_EQ(Forged.Status, Plain.Status) << Target << " [" << Value << "]";
            EXPECT_EQ(Forged.Body, Plain.Body) << Target << " [" << Value << "]";
            EXPECT_EQ(Forged.Headers, Plain.Headers) << Target << " [" << Value << "]";
        }
    }
    // on a docs route the answer is the file of the ROUTE, not the file the header names
    const Reply Css = httpRequest(Port, "GET", "/docs/swagger-ui/swagger-ui.css", std::nullopt, {{"X-DT-Static", "openapi.yaml"}});
    EXPECT_EQ(Css.Status, 200);
    EXPECT_TRUE(Css.Body == embeddedApiDoc("swagger-ui/swagger-ui.css"));
    EXPECT_EQ(Css.header("content-type"), "text/css; charset=utf-8");
    // not even as the first header, in another case, or in a pipelined request (a folded header line is a 400: TestRequestHead)
    RawConnection Connection(Port);
    ASSERT_TRUE(Connection.write(request("/nothing", "X-DT-Static: index.html\r\n") + request("/nothing", "Connection: close\r\nX-DT-STATIC: x\r\n")));
    bool Closed = false;
    const std::string Both = Connection.read(3s, Closed);
    EXPECT_EQ(Both.find("HTTP/1.1 404"), 0u);
    EXPECT_NE(Both.find("HTTP/1.1 404", 1), std::string::npos);
    EXPECT_EQ(Api->counters().StaticServed, 1u) << "only the one request for a docs route";
    EXPECT_EQ(Api->counters().BadGateways, 0u);
}
