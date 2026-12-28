// The limits of the relay in front of the REST API (Relay.h): connection counts, the time and the size of a request head,
// pipelining, slow readers, half-closed connections. The relay enforces them on the raw bytes, before anything reaches the HTTP
// server, on every platform and from the very first byte of a connection. Every test runs in a process of its own (the service
// starts once per process), see CMakeLists.txt. The service counters are what the tests assert on (not the memory of the
// process).

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Api/ApiTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ApiTest;
using namespace std::chrono_literals;

namespace
{
    const std::string DOCS_BUNDLE = "/docs/swagger-ui/swagger-ui-bundle.js";

    /** What one connection may hold in buffers at most: a head (16 KiB), one read chunk behind it, the answer's head and chunk. */
    constexpr std::size_t BUFFER_BOUND = 128 * 1024;

    std::string request(const std::string &Target, const std::string &Extra = "", const std::string &Method = "GET")
    {
        return rawRequest(Target, Extra, Method);
    }

    /** quickLimits() with a short linger for half-closed connections. */
    ApiServiceOptions lingerLimits()
    {
        ApiServiceOptions Options = quickLimits();
        Options.ClosingLinger = 300ms;
        return Options;
    }

    /**
     * True once the server has really closed its socket: writes to a half-closed connection are accepted by the peer, writes to
     * a closed one fail (reset) within a moment. (Reading cannot tell: the end of the stream is already there after the half-close.)
     */
    bool serverClosedFully(RawConnection &Connection, std::chrono::milliseconds Limit = 3s)
    {
        const auto End = std::chrono::steady_clock::now() + Limit;
        while (std::chrono::steady_clock::now() < End)
        {
            if (!Connection.write("X-Keep-Open: y\r\n", 100ms))
                return true;
            std::this_thread::sleep_for(50ms);
        }
        return false;
    }

    /** Distinct header lines without end: `X-Flood-<n>: xxx...`. */
    std::string floodLine(int I)
    {
        return "X-Flood-" + std::to_string(I) + ": xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\r\n";
    }
}

// ---- header lines without end: the relay reads at most 16 KiB of a head, from the first byte on ------------------------------

TEST(ApiLimits, AnEndlessHeaderBlockOnTheFirstRequestIsCutOff)
{
    // Not guarded before the relay on Windows and macOS: Drogon does not report a connection before its first complete request
    auto Api = startApi(quickLimits());
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write("GET /nothing HTTP/1.1\r\nHost: 127.0.0.1\r\n"));
    std::size_t Sent = 0;
    for (int I = 0; I < 400000 && Sent < 64u * 1024 * 1024; ++I)
    {
        const std::string Line = floodLine(I);
        if (!Connection.write(Line, 200ms))
            break; // reset by the server, or the server stopped reading
        Sent += Line.size();
    }
    bool Closed = false;
    (void)Connection.read(5s, Closed); // (the 431 may be lost to the reset that ends a connection that is still being flooded)
    EXPECT_TRUE(Closed || Connection.waitClosed(5s)) << "the flood must end with the connection closed";
    EXPECT_TRUE(eventually([&] { return Api->counters().RejectedTooLarge == 1; })) << Api->counters().RejectedTooLarge;
    EXPECT_LT(Sent, 32u * 1024 * 1024) << "the flood did not run on";
    EXPECT_LE(Api->counters().PeakBufferedBytes, BUFFER_BOUND) << "the relay must not buffer a flood";
    EXPECT_EQ(Api->counters().Forwarded, 0u) << "nothing of it reached the HTTP server";
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404); // the service is fine
}

TEST(ApiLimits, AnEndlessHeaderBlockOnAKeptConnectionIsCutOff)
{
    auto Api = startApi(quickLimits());
    RawConnection Connection(Api->port());
    warmUp(Connection);
    ASSERT_TRUE(Connection.write("GET /nothing HTTP/1.1\r\nHost: 127.0.0.1\r\n"));
    for (int I = 0; I < 6000; ++I)
        if (!Connection.write(floodLine(I), 200ms))
            break;
    EXPECT_TRUE(Connection.waitClosed(5s));
    EXPECT_TRUE(eventually([&] { return Api->counters().RejectedTooLarge == 1; }));
    EXPECT_LE(Api->counters().PeakBufferedBytes, BUFFER_BOUND);
}

TEST(ApiLimits, TheHeadSizeLimitIs16KiBIncludingTheRequestLineAndCookies)
{
    auto Api = startApi(quickLimits());
    // the head: request line, Host line, one padded line, the empty line; `Total` bytes in all
    const auto Head = [](const std::string &Name, std::size_t Total) {
        const std::string Before = "GET /nothing HTTP/1.1\r\nHost: 127.0.0.1\r\n" + Name + ": ";
        const std::string After = "\r\n\r\n";
        return Before + std::string(Total - Before.size() - After.size(), 'a') + After;
    };
    const auto Status = [&](const std::string &Bytes) {
        RawConnection Connection(Api->port());
        EXPECT_TRUE(Connection.write(Bytes));
        bool Closed = false;
        return rawStatus(Connection.readResponse(3s, Closed));
    };
    constexpr std::size_t Limit = 16 * 1024;
    for (const char *Name : {"X-Pad", "Cookie"})
    {
        EXPECT_EQ(Status(Head(Name, Limit - 1)), 404) << Name << ": just below the limit";
        EXPECT_EQ(Status(Head(Name, Limit)), 404) << Name << ": exactly the limit";
        EXPECT_EQ(Status(Head(Name, Limit + 1)), 431) << Name << ": just above the limit";
    }
    // the request line counts: a long target
    EXPECT_EQ(Status("GET /" + std::string(Limit - 40, 'a') + " HTTP/1.1\r\nHost: x\r\n\r\n"), 404);
    EXPECT_EQ(Status("GET /" + std::string(Limit, 'a') + " HTTP/1.1\r\nHost: x\r\n\r\n"), 431);
    EXPECT_EQ(Api->counters().RejectedTooLarge, 3u);
}

// ---- slowloris and the exemption of requests in flight -------------------------------------------------------------------------

TEST(ApiLimits, ADripFedFirstRequestIsClosedOnEveryPlatform)
{
    auto Api = startApi(quickLimits()); // RequestTimeout 1 s
    RawConnection Connection(Api->port());
    const auto Start = std::chrono::steady_clock::now();
    ASSERT_TRUE(Connection.write("GET /nothing HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Slow: "));
    // one byte every 300 ms: the bytes keep coming, which resets any idle timer
    bool Closed = false;
    for (int I = 0; I < 40 && !Closed; ++I)
    {
        if (!Connection.write("a", 100ms))
        {
            Closed = true;
            break;
        }
        std::string Ignored = Connection.read(300ms, Closed);
    }
    EXPECT_TRUE(Closed) << "a drip-fed first request must not hold the connection";
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 6s);
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedRequestTimeout == 1; })) << Api->counters().ClosedRequestTimeout;
    EXPECT_EQ(Api->counters().ClosedIdle, 0u);
    EXPECT_EQ(Api->counters().Forwarded, 0u);
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
}

TEST(ApiLimits, ARequestThatArrivesTooSlowlyIsClosed)
{
    auto Api = startApi(quickLimits()); // RequestTimeout 1 s
    RawConnection Connection(Api->port());
    warmUp(Connection);
    const auto Start = std::chrono::steady_clock::now();
    ASSERT_TRUE(Connection.write("GET /nothing HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Slow: "));
    bool Closed = false;
    for (int I = 0; I < 40 && !Closed; ++I)
    {
        if (!Connection.write("a", 100ms))
        {
            Closed = true;
            break;
        }
        std::string Ignored = Connection.read(300ms, Closed);
    }
    EXPECT_TRUE(Closed) << "a drip-fed request must not hold the connection";
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 6s);
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedRequestTimeout == 1; })) << Api->counters().ClosedRequestTimeout;
    EXPECT_EQ(Api->counters().RejectedTooLarge, 0u);
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
}

TEST(ApiLimits, TheRequestDeadlineCountsFromTheFirstByteNotFromTheLastOne)
{
    // IdleTimeout is long, RequestTimeout short: one byte, then silence, ends with the REQUEST limit (not the idle one)
    ApiServiceOptions Options = quickLimits();
    Options.IdleTimeout = 60s;
    auto Api = startApi(std::move(Options));
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write("G"));
    EXPECT_TRUE(Connection.waitClosed(5s));
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedRequestTimeout == 1; }));
    EXPECT_EQ(Api->counters().ClosedIdle, 0u);
}

TEST(ApiLimits, AnIdleKeptConnectionIsClosed)
{
    auto Api = startApi(quickLimits());
    RawConnection Connection(Api->port());
    warmUp(Connection);
    EXPECT_TRUE(Connection.waitClosed(5s));
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedIdle == 1; }));
    EXPECT_EQ(Api->counters().ClosedRequestTimeout, 0u);
}

TEST(ApiLimits, ARequestInFlightLongerThanTheIdleLimitStillGetsItsAnswer)
{
    // IdleTimeout and RequestTimeout 1 s: the request waits in the authenticator for 4 s, which neither limit may cut
    auto Gate = std::make_shared<GatedAuthenticator>();
    ApiServiceOptions Options = quickLimits();
    Options.Authenticator = Gate;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/projects", "Authorization: " + basic("admin", "pw") + "\r\n")));
    bool Closed = false;
    std::string Early = Connection.read(4s, Closed);
    EXPECT_FALSE(Closed) << "the connection of a request in flight was closed";
    EXPECT_TRUE(Early.empty());
    EXPECT_EQ(Api->counters().InFlight, 1u);
    EXPECT_EQ(Api->counters().RequestsInProgress, 1u);
    Gate->release();
    const std::string Answer = Connection.readResponse(8s, Closed); // (Windows needs about 2 s to learn that the database port is closed)
    EXPECT_EQ(rawStatus(Answer), 503) << Answer; // the login passed, the database does not exist
    EXPECT_EQ(Api->counters().ClosedIdle, 0u);
    EXPECT_EQ(Api->counters().ClosedRequestTimeout, 0u);
    // afterwards the idle limit applies again
    EXPECT_TRUE(Connection.waitClosed(5s));
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedIdle == 1; }));
}

// ---- pipelining: one request at a time ------------------------------------------------------------------------------------

TEST(ApiLimits, PipelinedRequestsAreServedInOrderOneAtATime)
{
    // The first request waits in the authenticator. The two pipelined behind it are in the same write, but are not read
    // (and so not forwarded) before the first one is answered: at no time is more than one request in the server.
    auto Gate = std::make_shared<GatedAuthenticator>();
    ApiServiceOptions Options = quickLimits();
    Options.RequestTimeout = 30s;
    Options.IdleTimeout = 30s;
    Options.Authenticator = Gate;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/projects", Credentials) + request("/nothing-second", Credentials) +
                                 request("/nothing-third", Credentials)));
    ASSERT_TRUE(eventually([&] { return Api->counters().InFlight == 1; }));
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(Api->counters().InFlight, 1u) << "the pipelined requests must wait";
    EXPECT_EQ(Api->counters().Queued, 0u);
    EXPECT_EQ(Api->counters().PeakQueued, 1u) << "the first request only (queued for the instant before a worker took it)";
    Gate->release();
    // the three answers, in the order of the requests (they may arrive in one read)
    bool Closed = false;
    std::string All;
    const auto End = std::chrono::steady_clock::now() + 10s;
    const auto Count = [&] {
        std::size_t N = 0;
        for (std::size_t At = All.find("HTTP/1.1 "); At != std::string::npos; At = All.find("HTTP/1.1 ", At + 1))
            ++N;
        return N;
    };
    while (std::chrono::steady_clock::now() < End && (Count() < 3 || All.find("no such route", All.find("no such route") + 1) == std::string::npos))
        All += Connection.read(100ms, Closed);
    std::vector<int> Statuses;
    for (std::size_t At = All.find("HTTP/1.1 "); At != std::string::npos; At = All.find("HTTP/1.1 ", At + 1))
        Statuses.push_back(std::atoi(All.c_str() + At + 9));
    EXPECT_EQ(Statuses, (std::vector<int>{503, 404, 404})) << All; // /projects: the database does not exist
    EXPECT_EQ(Api->counters().Forwarded, 3u);
    EXPECT_EQ(Api->counters().PeakQueued, 1u) << "never more than one request in the server";
}

TEST(ApiLimits, AFloodOfPipelinedRequestsNeverGrowsTheMemory)
{
    // The client sends requests for the 1.4 MB bundle without ever reading an answer. The relay serves one, cannot deliver the
    // answer, and does not read the next request: what is buffered stays at about one head and one chunk, and the stalled
    // connection ends at the write deadline.
    ApiServiceOptions Options = quickLimits();
    Options.RequestTimeout = 60s;
    Options.IdleTimeout = 60s;
    Options.WriteTimeout = 1500ms;
    auto Api = startApi(std::move(Options));
    RawConnection Connection(Api->port());
    std::string Burst;
    for (int I = 0; I < 400; ++I)
        Burst += request(DOCS_BUNDLE);
    (void)Connection.write(Burst, 5s); // (the kernel buffers take part of it, the rest cannot be written: that is the point)
    std::size_t Sent = 0;
    for (int I = 0; I < 200 && Sent < 8u * 1024 * 1024; ++I)
    {
        if (!Connection.write(Burst, 200ms))
            break;
        Sent += Burst.size();
    }
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedWriteTimeout == 1; }, 10s)) << Api->counters().ClosedWriteTimeout;
    EXPECT_LE(Api->counters().PeakBufferedBytes, BUFFER_BOUND);
    EXPECT_LE(Api->counters().Forwarded, 3u) << "the relay does not run ahead of a client that does not read";
    EXPECT_TRUE(eventually([&] { return Api->counters().ConnectionsOpen == 0; }));
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
}

TEST(ApiLimits, AClientThatNeverReadsIsClosedAfterTheWriteDeadline)
{
    ApiServiceOptions Options = quickLimits();
    Options.WriteTimeout = 1s;
    auto Api = startApi(std::move(Options));
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request(DOCS_BUNDLE))); // 1.4 MB that nobody reads
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedWriteTimeout == 1; }, 8s)) << Api->counters().ClosedWriteTimeout;
    EXPECT_LE(Api->counters().PeakBufferedBytes, BUFFER_BOUND) << "the bundle is streamed, not buffered";
    bool Closed = false;
    (void)Connection.read(5s, Closed);
    EXPECT_TRUE(Closed);
    EXPECT_TRUE(eventually([&] { return Api->counters().InFlight == 0; }));
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
    expectPoolAtRest(*Api);
}

TEST(ApiLimits, TheBundleIsStreamedCompleteWithoutBufferingItAll)
{
    auto Api = startApi();
    const Reply R = get(Api->port(), DOCS_BUNDLE);
    EXPECT_EQ(R.Status, 200);
    EXPECT_GT(R.Body.size(), 1000u * 1000u);
    EXPECT_LE(Api->counters().PeakBufferedBytes, BUFFER_BOUND);
    expectPoolAtRest(*Api);
}

TEST(ApiLimits, AFullQueueIsAnswered503)
{
    // one worker, held by a request that waits in the authenticator; a queue of one: the next request waits, the one after is refused
    auto Gate = std::make_shared<GatedAuthenticator>();
    ApiServiceOptions Options = quickLimits();
    Options.RequestTimeout = 60s;
    Options.IdleTimeout = 60s;
    Options.Authenticator = Gate;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    Options.WorkerThreads = 1;
    Options.MaxQueuedRequests = 1;
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    RawConnection First(Api->port());
    ASSERT_TRUE(First.write(request("/projects", Credentials)));
    ASSERT_TRUE(eventually([&] { return Api->counters().InFlight == 1 && Api->counters().Queued == 0; }));
    RawConnection Second(Api->port());
    ASSERT_TRUE(Second.write(request("/projects", Credentials)));
    ASSERT_TRUE(eventually([&] { return Api->counters().Queued == 1; }));
    RawConnection Third(Api->port());
    ASSERT_TRUE(Third.write(request("/projects", Credentials)));
    bool Closed = false;
    const std::string Refused = Third.read(2s, Closed);
    EXPECT_EQ(rawStatus(Refused), 503) << Refused;
    EXPECT_NE(rawBody(Refused).find("overloaded"), std::string::npos) << Refused;
    EXPECT_TRUE(Closed);
    EXPECT_EQ(Api->counters().RejectedOverloaded, 1u);
    Gate->release();
    EXPECT_EQ(rawStatus(First.readResponse(8s, Closed)), 503);
    EXPECT_EQ(rawStatus(Second.readResponse(8s, Closed)), 503);
    expectPoolAtRest(*Api);
}

// ---- connection counts ---------------------------------------------------------------------------------------------------

TEST(ApiLimits, TheNumberOfConnectionsIsLimited)
{
    ApiServiceOptions Options = quickLimits();
    Options.IdleTimeout = 60s;
    Options.RequestTimeout = 60s;
    Options.MaxConnections = 5;
    Options.MaxConnectionsPerIp = 0; // all clients are 127.0.0.1
    auto Api = startApi(std::move(Options));
    std::vector<std::unique_ptr<RawConnection>> Holders;
    for (int I = 0; I < 5; ++I)
    {
        Holders.push_back(std::make_unique<RawConnection>(Api->port()));
        ASSERT_TRUE(Holders.back()->write(request("/nothing")));
        bool Closed = false;
        ASSERT_EQ(rawStatus(Holders.back()->readResponse(3s, Closed)), 404);
    }
    EXPECT_EQ(Api->counters().ConnectionsOpen, 5u);
    // the sixth is closed at once, without an answer
    RawConnection Sixth(Api->port());
    (void)Sixth.write(request("/nothing"), 500ms);
    bool Closed = false;
    const std::string Answer = Sixth.read(2s, Closed);
    EXPECT_TRUE(Closed);
    EXPECT_TRUE(Answer.empty()) << Answer;
    EXPECT_TRUE(eventually([&] { return Api->counters().RefusedConnectionLimit == 1; })) << Api->counters().RefusedConnectionLimit;
    // a slot that is freed is used again
    Holders.pop_back();
    EXPECT_TRUE(eventually([&] { return Api->counters().ConnectionsOpen == 4; }));
    RawConnection Again(Api->port());
    ASSERT_TRUE(Again.write(request("/nothing")));
    EXPECT_EQ(rawStatus(Again.readResponse(3s, Closed)), 404);
}

TEST(ApiLimits, TheNumberOfConnectionsPerAddressIsLimitedExceptBehindAProxy)
{
    ApiServiceOptions Options = quickLimits();
    Options.IdleTimeout = 60s;
    Options.RequestTimeout = 60s;
    Options.MaxConnections = 100;
    Options.MaxConnectionsPerIp = 3;
    auto Api = startApi(std::move(Options));
    std::vector<std::unique_ptr<RawConnection>> Holders;
    for (int I = 0; I < 3; ++I)
    {
        Holders.push_back(std::make_unique<RawConnection>(Api->port()));
        ASSERT_TRUE(Holders.back()->write(request("/nothing")));
        bool Closed = false;
        ASSERT_EQ(rawStatus(Holders.back()->readResponse(3s, Closed)), 404);
    }
    RawConnection Fourth(Api->port());
    (void)Fourth.write(request("/nothing"), 500ms);
    bool Closed = false;
    EXPECT_TRUE(Fourth.read(2s, Closed).empty());
    EXPECT_TRUE(Closed);
    EXPECT_TRUE(eventually([&] { return Api->counters().RefusedPerIpLimit == 1; }));
    EXPECT_EQ(Api->counters().RefusedConnectionLimit, 0u);
}

TEST(ApiLimits, BehindAProxyThereIsNoLimitPerAddress)
{
    ApiServiceOptions Options = quickLimits();
    Options.IdleTimeout = 60s;
    Options.RequestTimeout = 60s;
    Options.BehindProxy = true;
    Options.MaxConnections = 100;
    Options.MaxConnectionsPerIp = 2; // ignored: every connection comes from the proxy
    auto Api = startApi(std::move(Options));
    std::vector<std::unique_ptr<RawConnection>> Holders;
    for (int I = 0; I < 6; ++I)
    {
        Holders.push_back(std::make_unique<RawConnection>(Api->port()));
        ASSERT_TRUE(Holders.back()->write(request("/nothing")));
        bool Closed = false;
        ASSERT_EQ(rawStatus(Holders.back()->readResponse(3s, Closed)), 404) << I;
    }
    EXPECT_EQ(Api->counters().RefusedPerIpLimit, 0u);
}

// ---- the port accepts when start() returns -----------------------------------------------------------------------------------

TEST(ApiLimits, TheFirstConnectionRightAfterStartIsAccepted)
{
    ApiServiceOptions Options;
    Options.Listen = "0.0.0.0:0"; // a wildcard address
    Options.DatabaseUrl = UNREACHABLE_DATABASE;
    auto Api = ApiService::start(std::move(Options));
    // no retry: the connection has to be accepted at once and answered
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/nothing", "Connection: close\r\n")));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Connection.read(3s, Closed)), 404);
}

// ---- framing: what the relay refuses before the HTTP server sees it -------------------------------------------------------------

TEST(ApiLimits, RequestsWithABodyAreRefusedForEveryMethod)
{
    auto Api = startApi(quickLimits());
    struct Case
    {
        std::string Method;
        std::string Head;
        std::string Body;
    };
    const Case Cases[] = {
        {"GET", "Content-Length: 5\r\n", "hello"},
        {"POST", "Content-Length: 5\r\n", "hello"},
        {"GET", "Content-Length: 5abc\r\n", "hello"},
        {"GET", "Content-Length: +5\r\n", "hello"},
        {"GET", "Content-Length: 00\r\n", ""},
        {"GET", "Transfer-Encoding: chunked\r\n", "5\r\nhello\r\n0\r\n\r\n"},
        {"DELETE", "Content-Length : 5\r\n", "hello"}, // a header name with trailing white space
    };
    for (const Case &C : Cases)
    {
        RawConnection Connection(Api->port());
        ASSERT_TRUE(Connection.write(request("/projects", C.Head, C.Method) + C.Body));
        bool Closed = false;
        const std::string Answer = Connection.read(3s, Closed);
        EXPECT_EQ(rawStatus(Answer), 400) << C.Method << " " << C.Head << ": " << Answer;
        EXPECT_NE(rawBody(Answer).find("\"error\""), std::string::npos) << C.Head << ": " << Answer;
        EXPECT_NE(Answer.find("Content-Type: application/json"), std::string::npos) << Answer;
        EXPECT_NE(Answer.find("Connection: close"), std::string::npos) << C.Head << ": the connection is closed after the refusal";
        EXPECT_TRUE(Closed || Connection.waitClosed(2s)) << C.Head;
    }
    EXPECT_EQ(Api->counters().RejectedFraming, 6u);
    EXPECT_EQ(Api->counters().RejectedMalformed, 1u) << "the header name with white space";
    EXPECT_EQ(Api->counters().Forwarded, 0u);
    // no body, and an empty one, is fine
    RawConnection Fine(Api->port());
    ASSERT_TRUE(Fine.write(request("/nothing", "Content-Length: 0\r\n", "POST")));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Fine.read(500ms, Closed)), 404);
}

TEST(ApiLimits, WhatTheRelayAnswersBeforeTheRouterIsAsked)
{
    auto Api = startApi(quickLimits());
    const auto Exchange = [&](const std::string &Bytes) {
        RawConnection Connection(Api->port());
        EXPECT_TRUE(Connection.write(Bytes));
        bool Closed = false;
        return Connection.read(2s, Closed);
    };
    const auto ExpectJson = [&](const std::string &Answer, int Status, const std::string &Text) {
        EXPECT_EQ(rawStatus(Answer), Status) << Text << ": " << Answer.substr(0, 300);
        EXPECT_NE(Answer.find("Content-Type: application/json"), std::string::npos) << Text << ": " << Answer.substr(0, 300);
        EXPECT_NE(Answer.find("Connection: close"), std::string::npos) << Text;
        EXPECT_NE(rawBody(Answer).find("{\"error\":"), std::string::npos) << Text << ": " << Answer.substr(0, 300);
    };

    // a Transfer-Encoding of any kind
    ExpectJson(Exchange(request("/projects", "Transfer-Encoding: gzip\r\n")), 400, "Transfer-Encoding");
    // Expect, with every value: 417
    ExpectJson(Exchange(request("/projects", "Expect: something-else\r\n")), 417, "Expect");
    ExpectJson(Exchange(request("/nothing", "Expect: 100-continue\r\nConnection: close\r\n")), 417, "Expect 100-continue");
    ExpectJson(Exchange(request("/projects", "Expect: 100-continue\r\nContent-Length: 5\r\n") + "hello"), 417,
               "Expect 100-continue with a body (no interim answer)");
    // a request line of 64 KiB or more: the head is too large
    ExpectJson(Exchange("GET /" + std::string(70 * 1024, 'a')), 431, "a long request line");
    // a request that is no HTTP at all
    ExpectJson(Exchange("GARBAGE\r\n\r\n"), 400, "GARBAGE");
    ExpectJson(Exchange("this is not http\r\n\r\n"), 400, "not http");
    // the HTTP/2 preface
    ExpectJson(Exchange("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"), 400, "HTTP/2 preface");
    // TRACE (a standard method that the relay does not pass on): 405 with Allow
    const std::string Trace = Exchange(request("/projects", "", "TRACE"));
    ExpectJson(Trace, 405, "TRACE");
    EXPECT_NE(Trace.find("Allow: GET,HEAD"), std::string::npos);
    // methods that are not on the relay's own list (the relay's own list decides, whatever Drogon's method table knows): 501
    for (const char *Method : {"PROPFIND", "COPY", "MKCOL", "get", "FROBNICATE"})
        ExpectJson(Exchange(request("/projects", "", Method)), 501, Method);
    EXPECT_EQ(Api->counters().Forwarded, 0u) << "none of these reached the HTTP server";
    EXPECT_EQ(Api->counters().RejectedMethod, 6u);
    EXPECT_EQ(Api->counters().RejectedFraming, 4u);
    EXPECT_EQ(Api->counters().RejectedTooLarge, 1u);
    EXPECT_EQ(Api->counters().RejectedMalformed, 3u);
}

TEST(ApiLimits, EveryMalformedHeadIsAnswered400AsJson)
{
    auto Api = startApi(quickLimits());
    struct Case
    {
        const char *Name;
        std::string Bytes;
    };
    const Case Cases[] = {
        {"two spaces in the request line", "GET  /nothing HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"no version", "GET /nothing\r\nHost: x\r\n\r\n"},
        {"HTTP/0.9", "GET /nothing HTTP/0.9\r\nHost: x\r\n\r\n"},
        {"HTTP/1.2", "GET /nothing HTTP/1.2\r\nHost: x\r\n\r\n"},
        {"HTTP/2.0", "GET /nothing HTTP/2.0\r\nHost: x\r\n\r\n"},
        {"lower case version", "GET /nothing http/1.1\r\nHost: x\r\n\r\n"},
        {"method with a bad character", "G(T /nothing HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"absolute form", "GET http://example.org/nothing HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"a target without a slash", "GET nothing HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"asterisk form", "OPTIONS * HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"authority form", "CONNECT example.org:443 HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"a fragment in the target", "GET /nothing#x HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"a high byte in the target", "GET /n\xC3\xB6thing HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"a NUL in the target", std::string("GET /not") + '\0' + "hing HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"a NUL in a value", std::string("GET /nothing HTTP/1.1\r\nHost: x") + '\0' + "y\r\n\r\n"},
        {"a control character in a value", "GET /nothing HTTP/1.1\r\nHost: x\x01y\r\n\r\n"},
        {"a bare LF in the request line", "GET /nothing HTTP/1.1\nHost: x\r\n\r\n"},
        {"a bare LF in a header", "GET /nothing HTTP/1.1\r\nHost: x\nX-A: b\r\n\r\n"},
        {"a bare CR", "GET /nothing HTTP/1.1\r\nHost: x\rX-A: b\r\n\r\n"},
        {"a header line without a colon", "GET /nothing HTTP/1.1\r\nHost: x\r\nNoColon\r\n\r\n"},
        {"an empty header name", "GET /nothing HTTP/1.1\r\nHost: x\r\n: y\r\n\r\n"},
        {"a header name with a space", "GET /nothing HTTP/1.1\r\nHost: x\r\nX A: y\r\n\r\n"},
        {"white space before the colon", "GET /nothing HTTP/1.1\r\nHost: x\r\nX-A : y\r\n\r\n"},
        {"a tab before the colon", "GET /nothing HTTP/1.1\r\nHost: x\r\nX-A\t: y\r\n\r\n"},
        {"obsolete line folding (space)", "GET /nothing HTTP/1.1\r\nHost: x\r\nX-A: b\r\n c\r\n\r\n"},
        {"obsolete line folding (tab)", "GET /nothing HTTP/1.1\r\nHost: x\r\nX-A: b\r\n\tc\r\n\r\n"},
        {"a leading empty line", "\r\nGET /nothing HTTP/1.1\r\nHost: x\r\n\r\n"},
        {"an Upgrade header", "GET /nothing HTTP/1.1\r\nHost: x\r\nUpgrade: h2c\r\nConnection: Upgrade, HTTP2-Settings\r\n\r\n"},
        {"the upgrade token alone", "GET /nothing HTTP/1.1\r\nHost: x\r\nConnection: upgrade\r\n\r\n"},
        {"two Host lines", "GET /nothing HTTP/1.1\r\nHost: x\r\nHost: y\r\n\r\n"},
        {"two Authorization lines", "GET /nothing HTTP/1.1\r\nHost: x\r\nAuthorization: a\r\nAuthorization: b\r\n\r\n"},
        {"two Content-Length lines", "GET /nothing HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nContent-Length: 0\r\n\r\n"},
        {"Content-Length with a sign", "GET /nothing HTTP/1.1\r\nHost: x\r\nContent-Length: -0\r\n\r\n"},
        {"Content-Length with a comma", "GET /nothing HTTP/1.1\r\nHost: x\r\nContent-Length: 0, 0\r\n\r\n"},
    };
    std::uint64_t Expected = 0;
    for (const Case &C : Cases)
    {
        RawConnection Connection(Api->port());
        ASSERT_TRUE(Connection.write(C.Bytes)) << C.Name;
        bool Closed = false;
        const std::string Answer = Connection.read(3s, Closed);
        EXPECT_EQ(rawStatus(Answer), 400) << C.Name << ": " << Answer.substr(0, 200);
        EXPECT_NE(Answer.find("Content-Type: application/json"), std::string::npos) << C.Name;
        EXPECT_NE(Answer.find("Connection: close"), std::string::npos) << C.Name;
        EXPECT_NE(rawBody(Answer).find("{\"error\":"), std::string::npos) << C.Name << ": " << Answer.substr(0, 200);
        EXPECT_TRUE(Closed || Connection.waitClosed(2s)) << C.Name;
        ++Expected;
    }
    EXPECT_EQ(Api->counters().RejectedMalformed + Api->counters().RejectedFraming, Expected);
    EXPECT_EQ(Api->counters().Forwarded, 0u);
}

TEST(ApiLimits, TargetsAreForwardedAsTheyAreAndOptionsGoToTheRouter)
{
    auto Api = startApi(quickLimits());
    const auto Status = [&](const std::string &Line, const std::string &Extra = "") {
        RawConnection Connection(Api->port());
        EXPECT_TRUE(Connection.write(Line + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + Extra + "Connection: close\r\n\r\n"));
        bool Closed = false;
        return rawStatus(Connection.read(8s, Closed)); // (a request that reaches the database waits for its refusal: ~2 s on Windows)
    };
    EXPECT_EQ(Status("GET /projects"), 503);
    EXPECT_EQ(Status("GET /nothing"), 404);
    // what the HTTP server used to rewrite silently is refused now (the old tests pinned the rewrite)
    EXPECT_EQ(Status("GET http://example.org/projects"), 400);
    EXPECT_EQ(Status("GET whatever/projects"), 400);
    EXPECT_EQ(Status("OPTIONS *"), 400) << "`OPTIONS *` (server-wide options) is not offered";
    // OPTIONS: Drogon would answer `OPTIONS /*` itself with 200 and an Allow list; the router answers it like any other target
    for (const char *Target : {"OPTIONS /*", "OPTIONS /projects"})
    {
        RawConnection Connection(Api->port());
        EXPECT_TRUE(Connection.write(std::string(Target) + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"));
        bool Closed = false;
        const std::string Answer = Connection.read(2s, Closed);
        EXPECT_NE(rawStatus(Answer), 200) << Target << ": " << Answer;
        EXPECT_EQ(Answer.find("PATCH"), std::string::npos) << Target << ": Drogon's Allow list is not sent: " << Answer;
    }
}

TEST(ApiLimits, OptionsNeedsCredentialsWhenAuthenticationIsOn)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write("OPTIONS /* HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"));
    bool Closed = false;
    const std::string Answer = Connection.read(2s, Closed);
    EXPECT_EQ(rawStatus(Answer), 401) << Answer;
}

TEST(ApiLimits, AWebSocketUpgradeIsRefusedAndTheConnectionClosed)
{
    auto Api = startApi(quickLimits());
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/docs/", "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                                                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n")));
    bool Closed = false;
    const std::string Answer = Connection.read(2s, Closed);
    EXPECT_EQ(rawStatus(Answer), 400) << Answer;
    EXPECT_EQ(Answer.find("Switching"), std::string::npos);
    EXPECT_EQ(Answer.find("sec-websocket-accept"), std::string::npos);
    EXPECT_TRUE(Closed || Connection.waitClosed(2s)) << "the connection must not stay open for a WebSocket that never starts";
    // another upgrade (h2c) is refused the same way (it used to be ignored)
    RawConnection Other(Api->port());
    ASSERT_TRUE(Other.write(request("/nothing", "Upgrade: h2c\r\nConnection: Upgrade, HTTP2-Settings\r\nHTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n")));
    EXPECT_EQ(rawStatus(Other.read(2s, Closed)), 400);
}

// ---- half-closed connections: a "close" answer must not leave the slot to a client that never closes ------------------------
// Every close answer ends with a FIN of the relay; it goes on reading (and discarding) until the client closes or
// `ClosingLinger` has passed. The client here never closes its side.

TEST(ApiLimits, AConnectionCloseRequestThatStaysOpenIsClosedByTheServer)
{
    auto Api = startApi(lingerLimits());
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/nothing", "Connection: close\r\n")));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 404) << Answer;
    EXPECT_TRUE(Closed) << "the server shut its side down";
    // the client does not close: after the linger the server does
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedLingering == 1; })) << Api->counters().ClosedLingering;
    EXPECT_TRUE(eventually([&] { return Api->counters().ConnectionsOpen == 0; }));
    EXPECT_TRUE(serverClosedFully(Connection));
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
}

TEST(ApiLimits, AClientThatClosesAfterAConnectionCloseAnswerIsNotCounted)
{
    auto Api = startApi(lingerLimits());
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404); // `Connection: close`; the client closes after the answer
    EXPECT_TRUE(eventually([&] { return Api->counters().ConnectionsOpen == 0; }));
    EXPECT_EQ(Api->counters().ClosedLingering, 0u);
}

TEST(ApiLimits, AFramingRefusalThatStaysOpenIsClosedByTheServer)
{
    auto Api = startApi(lingerLimits());
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/projects", "Content-Length: 5\r\n") + "hello"));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 400) << Answer;
    EXPECT_TRUE(Closed);
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedLingering == 1; })) << Api->counters().ClosedLingering;
    EXPECT_TRUE(serverClosedFully(Connection));
}

TEST(ApiLimits, AnOverloadedRefusalThatStaysOpenIsClosedByTheServer)
{
    auto Gate = std::make_shared<GatedAuthenticator>();
    ApiServiceOptions Options = lingerLimits();
    Options.RequestTimeout = 60s;
    Options.IdleTimeout = 60s;
    Options.ClosingLinger = 300ms;
    Options.Authenticator = Gate;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    Options.WorkerThreads = 1;
    Options.MaxQueuedRequests = 1;
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    RawConnection First(Api->port());
    ASSERT_TRUE(First.write(request("/projects", Credentials)));
    ASSERT_TRUE(eventually([&] { return Api->counters().InFlight == 1 && Api->counters().Queued == 0; }));
    RawConnection Second(Api->port());
    ASSERT_TRUE(Second.write(request("/projects", Credentials)));
    ASSERT_TRUE(eventually([&] { return Api->counters().Queued == 1; }));
    RawConnection Third(Api->port());
    ASSERT_TRUE(Third.write(request("/projects", Credentials)));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Third.read(2s, Closed)), 503);
    EXPECT_TRUE(Closed);
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedLingering == 1; })) << Api->counters().ClosedLingering;
    EXPECT_TRUE(serverClosedFully(Third));
    Gate->release();
    EXPECT_EQ(rawStatus(First.readResponse(8s, Closed)), 503);
    EXPECT_EQ(rawStatus(Second.readResponse(8s, Closed)), 503);
    EXPECT_EQ(Api->counters().ClosedLingering, 1u) << "the two connections that were answered normally stay";
}

TEST(ApiLimits, AFloodOfHeaderLinesAfterARefusalIsDiscardedNotBuffered)
{
    ApiServiceOptions Options = lingerLimits();
    Options.RequestTimeout = 60s;
    Options.IdleTimeout = 60s;
    Options.ClosingLinger = 500ms;
    auto Api = startApi(std::move(Options));
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/projects", "Content-Length: 5\r\n") + "hello"));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Connection.read(3s, Closed)), 400);
    // the refused request is over; the client keeps sending header lines of a request that never ends
    std::size_t Sent = 0;
    (void)Connection.write("GET /nothing HTTP/1.1\r\nHost: 127.0.0.1\r\n");
    for (int I = 0; I < 400000 && Sent < 64u * 1024 * 1024; ++I)
    {
        const std::string Line = floodLine(I);
        if (!Connection.write(Line, 200ms))
            break;
        Sent += Line.size();
    }
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedLingering == 1; })) << Api->counters().ClosedLingering;
    EXPECT_TRUE(eventually([&] { return Api->counters().ConnectionsOpen == 0; }));
    EXPECT_TRUE(serverClosedFully(Connection));
    EXPECT_LT(Sent, 32u * 1024 * 1024) << "the flood did not run on";
    EXPECT_LE(Api->counters().PeakBufferedBytes, BUFFER_BOUND);
}

TEST(ApiLimits, ClientsThatHalfCloseAndStayCannotUseUpTheConnectionSlots)
{
    constexpr std::size_t Slots = 20;
    ApiServiceOptions Options = lingerLimits();
    Options.RequestTimeout = 60s; // neither idle limit may free the slots in this test
    Options.IdleTimeout = 60s;
    Options.MaxConnections = Slots;
    Options.MaxConnectionsPerIp = 0; // all clients are 127.0.0.1
    auto Api = startApi(std::move(Options));
    std::vector<std::unique_ptr<RawConnection>> Holders;
    for (std::size_t I = 0; I < Slots; ++I)
    {
        Holders.push_back(std::make_unique<RawConnection>(Api->port()));
        ASSERT_TRUE(Holders.back()->write(request("/nothing", "Connection: close\r\n")));
        bool Closed = false;
        EXPECT_EQ(rawStatus(Holders.back()->read(3s, Closed)), 404);
    }
    // a fresh client gets served as soon as the relay has closed the half-closed connections
    int Status = 0;
    EXPECT_TRUE(eventually(
        [&] {
            try
            {
                Status = get(Api->port(), "/nothing").Status;
            }
            catch (...)
            {
                Status = 0; // refused: all slots taken
            }
            return Status == 404;
        },
        8s));
    EXPECT_EQ(Status, 404);
    EXPECT_GE(Api->counters().ClosedLingering, 1u) << "slots were freed by closing half-closed connections";
}

// ---- a refused request stops the later requests of the connection ------------------------------------------------------------

TEST(ApiLimits, APipelinedRequestBehindARefusedOneIsNotServed)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options = lingerLimits();
    Options.Authenticator = Stub;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    // the header name `Content-Length ` (with a space) is refused; the request behind it is complete
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/x", "Content-Length : 40\r\n") + request("/projects", Credentials)));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 400) << Answer;
    EXPECT_TRUE(Closed);
    EXPECT_EQ(Stub->Checks.load(), 0) << "the login check ran for a request behind a refused one";
    EXPECT_EQ(Api->counters().PeakQueued, 0u) << "nothing reached the workers";
    EXPECT_EQ(Api->counters().RejectedMalformed, 1u) << "only the first request counts as a refusal";
    EXPECT_EQ(Api->counters().Forwarded, 0u);
}

TEST(ApiLimits, APipelinedRequestBehindAConnectionCloseRequestIsNotServed)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options = lingerLimits();
    Options.Authenticator = Stub;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    // the first request has no credentials (401, no check) and closes the connection; the second one would be checked
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/projects", "Connection: close\r\n") + request("/projects", Credentials)));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 401) << Answer;
    EXPECT_TRUE(Closed);
    EXPECT_EQ(Stub->Checks.load(), 0);
    // HTTP/1.0 closes as well
    RawConnection Old(Api->port());
    ASSERT_TRUE(Old.write("GET /projects HTTP/1.0\r\n\r\n" + request("/projects", Credentials)));
    EXPECT_EQ(rawStatus(Old.read(3s, Closed)), 401);
    EXPECT_EQ(Stub->Checks.load(), 0);
}

// ---- header size: cookies and empty names ----------------------------------------------------------------------------------------

TEST(ApiLimits, CookieLinesCountForTheHeaderLimit)
{
    auto Api = startApi(quickLimits());
    const auto Status = [&](const std::string &Extra) {
        RawConnection Connection(Api->port());
        EXPECT_TRUE(Connection.write(request("/nothing", Extra + "Connection: close\r\n")));
        bool Closed = false;
        return rawStatus(Connection.read(3s, Closed));
    };
    EXPECT_EQ(Status("Cookie: a=1; b=2\r\n"), 404);
    EXPECT_EQ(Status("Cookie: big=" + std::string(20 * 1024, 'x') + "\r\n"), 431);
    // many small cookies
    std::string Many = "Cookie: ";
    for (int I = 0; I < 3000; ++I)
        Many += "c" + std::to_string(I) + "=0123456789; ";
    EXPECT_EQ(Status(Many + "\r\n"), 431);
}

TEST(ApiLimits, AnEmptyHeaderNameIsRefused)
{
    auto Api = startApi(quickLimits());
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/nothing", ": x\r\n")));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 400) << Answer;
    EXPECT_NE(rawBody(Answer).find("invalid header name"), std::string::npos) << Answer;
}

// ---- the working directory -----------------------------------------------------------------------------------------------

TEST(ApiLimits, NothingIsWrittenToTheWorkingDirectory)
{
    namespace fs = std::filesystem;
    const auto List = [] {
        std::set<std::string> Names;
        for (const auto &Entry : fs::directory_iterator(fs::current_path()))
            Names.insert(Entry.path().filename().string());
        return Names;
    };
    const std::set<std::string> Before = List();
    {
        auto Api = startApi(quickLimits());
        EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
        EXPECT_EQ(get(Api->port(), "/openapi.yaml").Status, 200);
        Api->shutdown();
    }
    const std::set<std::string> After = List();
    EXPECT_EQ(After, Before);
    EXPECT_EQ(After.count("NUL"), 0u);
    EXPECT_EQ(After.count("uploads"), 0u);
    EXPECT_EQ(After.count("dtserver-api"), 0u);
}

// ---- the method rule: standard methods keep the order of the Rust server (401, 404, 405) ----------------------------------------

TEST(ApiLimits, TheStandardMethodsKeepTheOrderOfTheRustServerAndOthersAreRefusedBeforeTheLogin)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options = quickLimits();
    Options.Authenticator = Stub;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    const auto Status = [&](const std::string &Method, const std::string &Target, bool WithCredentials) {
        RawConnection Connection(Api->port());
        EXPECT_TRUE(Connection.write(request(Target, std::string(WithCredentials ? Credentials : "") + "Connection: close\r\n", Method)));
        bool Closed = false;
        return rawStatus(Connection.read(3s, Closed));
    };
    for (const char *Method : {"POST", "PUT", "DELETE", "PATCH", "OPTIONS"})
    {
        EXPECT_EQ(Status(Method, "/projects", false), 401) << Method << ": the login first";
        EXPECT_EQ(Status(Method, "/nothing", true), 404) << Method << ": then the route";
        EXPECT_EQ(Status(Method, "/projects", true), 405) << Method << ": then the method";
    }
    EXPECT_EQ(Stub->Checks.load(), 10) << "only the requests with credentials were checked";
    // not on the list: refused by the relay, before the login check (the Rust server would say 401, 404 or 405)
    EXPECT_EQ(Status("PROPFIND", "/projects", false), 501);
    EXPECT_EQ(Status("TRACE", "/nothing", true), 405);
    EXPECT_EQ(Stub->Checks.load(), 10) << "no login check for a method the relay refuses";
}

// ---- the number of header lines -----------------------------------------------------------------------------------------------

TEST(ApiLimits, MoreThan100HeaderLinesAreRefusedAndExactly100ArePassed)
{
    auto Api = startApi(quickLimits());
    const auto Lines = [](int Count) {
        std::string Text;
        for (int I = 0; I < Count; ++I)
            Text += "X-Many-" + std::to_string(I) + ": v\r\n";
        return Text;
    };
    // `request()` adds the Host line: 99 more make exactly 100
    RawConnection Fine(Api->port());
    ASSERT_TRUE(Fine.write(request("/nothing", Lines(99))));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Fine.readResponse(3s, Closed)), 404);
    RawConnection Many(Api->port());
    ASSERT_TRUE(Many.write(request("/nothing", Lines(100))));
    const std::string Refused = Many.read(3s, Closed);
    EXPECT_EQ(rawStatus(Refused), 431) << Refused;
    EXPECT_NE(rawBody(Refused).find("{\"error\":"), std::string::npos);
    EXPECT_EQ(Api->counters().RejectedTooLarge, 1u);
    EXPECT_EQ(Api->counters().Forwarded, 1u);
}

TEST(ApiLimits, AHeadThatArrivesOneByteAtATimeIsParsed)
{
    // a quadratic rescan of the buffer on every read, or per-byte cost beyond that, would show here as a hang
    ApiServiceOptions Options = quickLimits();
    Options.RequestTimeout = 30s;
    auto Api = startApi(std::move(Options));
    std::string Head = "GET /nothing HTTP/1.1\r\nHost: x\r\n";
    for (int I = 0; Head.size() < 12 * 1024; ++I)
        Head += "X-Pad-" + std::to_string(I) + ": " + std::string(400, 'p') + "\r\n";
    Head += "\r\n";
    RawConnection Connection(Api->port());
    const auto Start = std::chrono::steady_clock::now();
    for (const char C : Head)
        ASSERT_TRUE(Connection.write(std::string_view(&C, 1)));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Connection.readResponse(10s, Closed)), 404);
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 20s);
}

// ---- the backend pool: no connection per client connection ----------------------------------------------------------------------

TEST(ApiLimits, ThousandsOfShortClientConnectionsOpenNoMoreBackendConnectionsThanThePoolHolds)
{
    auto Api = startApi();
    constexpr int Threads = 6;
    constexpr int PerThread = 500;
    std::atomic<int> Answered{0};
    std::atomic<int> Wrong{0};
    std::vector<std::thread> Clients;
    for (int T = 0; T < Threads; ++T)
        Clients.emplace_back([&] {
            for (int I = 0; I < PerThread; ++I)
            {
                try
                {
                    // a new TCP connection for every request
                    if (get(Api->port(), "/nothing").Status == 404)
                        ++Answered;
                    else
                        ++Wrong;
                }
                catch (...)
                {
                    ++Wrong;
                }
            }
        });
    for (auto &Client : Clients)
        Client.join();
    const ApiServiceCounters Counters = Api->counters();
    EXPECT_EQ(Answered.load(), Threads * PerThread);
    EXPECT_EQ(Wrong.load(), 0) << "no 503 (or anything else) for the ports of the machine";
    EXPECT_EQ(Counters.RejectedBackend, 0u);
    EXPECT_EQ(Counters.BadGateways, 0u);
    EXPECT_EQ(Counters.BackendTimeouts, 0u);
    EXPECT_EQ(Counters.Forwarded, static_cast<std::uint64_t>(Threads * PerThread));
    EXPECT_LE(Counters.BackendConnectionsOpened, 64u) << "the pool size, not the number of client connections";
    EXPECT_GE(Counters.BackendConnectionsOpened, 1u);
    EXPECT_EQ(Counters.BackendConnectionsDiscarded + Counters.BackendConnectionsOpen, Counters.BackendConnectionsOpened);
    expectPoolAtRest(*Api);
}
