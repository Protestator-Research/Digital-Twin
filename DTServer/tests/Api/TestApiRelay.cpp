// The relay in front of the REST API (Relay.h) as a whole: what reaches the HTTP server and how (duplicate headers, the private
// peer header), what a process that bypasses the relay gets, the client address that reaches the login check, the start on a
// taken port, and the relay on its own against a fake HTTP server (answers the real one never gives). The tests that start the
// service run in a process of their own (see CMakeLists.txt).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Api/Docs.h"
#include "Api/Relay.h"
#include "Api/ApiTestSupport.h"
#include "Logging/Log.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ApiTest;
using namespace std::chrono_literals;

namespace
{
    std::string request(const std::string &Target, const std::string &Extra = "", const std::string &Method = "GET")
    {
        return rawRequest(Target, Extra, Method);
    }

    std::shared_ptr<LoginThrottle> blockedThrottle(const std::vector<std::string> &Addresses)
    {
        auto Throttle = LoginThrottle::create(ThrottleConfig{});
        for (const std::string &Address : Addresses)
            for (std::uint32_t I = 0; I < ThrottleConfig{}.MaxFailures; ++I)
                Throttle->recordFailure("someone", boost::asio::ip::make_address(Address));
        return Throttle;
    }

    /** One request with the given header lines over a new connection; the status of the answer. */
    int statusOf(std::uint16_t Port, const std::string &Extra)
    {
        RawConnection Connection(Port);
        EXPECT_TRUE(Connection.write(request("/twins/x/versions", Extra + "Connection: close\r\n")));
        bool Closed = false;
        return rawStatus(Connection.read(3s, Closed));
    }
}

// ---- duplicate headers: visible now, folded --------------------------------------------------------------------------------

TEST(ApiRelay, DuplicateForwardedForLinesAreFoldedAndTheLastEntryIsTheClient)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = blockedThrottle({"5.5.5.5"});
    Options.BehindProxy = true;
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    // the last entry of the folded line is the client: 6.6.6.6 is free (400: the login passed, the id is invalid) ...
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: 5.5.5.5\r\nX-Forwarded-For: 6.6.6.6\r\n"), 400);
    // ... 5.5.5.5 is blocked, wherever the lines are: last line, or last entry of one line
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: 6.6.6.6\r\nX-Forwarded-For: 5.5.5.5\r\n"), 401);
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: 6.6.6.6, 5.5.5.5\r\n"), 401);
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: 6.6.6.6\r\nX-Forwarded-For: 7.7.7.7, 5.5.5.5\r\nX-Forwarded-For: 5.5.5.5\r\n"), 401);
    // a client cannot get past the proxy's entry by sending its own lines first (the proxy's entry is the last)
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: 5.5.5.5\r\nx-forwarded-for: 8.8.8.8\r\n"), 400);
    EXPECT_EQ(Stub->Checks.load(), 2) << "the blocked ones were refused without a check";
}

TEST(ApiRelay, WithoutAProxyTheForwardedHeaderMeansNothing)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = blockedThrottle({"127.0.0.1"});
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: 6.6.6.6\r\n"), 401) << "the peer is blocked, whatever the header says";
    EXPECT_EQ(Stub->Checks.load(), 0);
}

TEST(ApiRelay, DuplicateAuthorizationHostAndContentLengthAreRefused)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    EXPECT_EQ(statusOf(Api->port(), Credentials + "authorization: " + basic("admin", "other") + "\r\n"), 400);
    EXPECT_EQ(statusOf(Api->port(), Credentials + "Host: other\r\n"), 400);
    EXPECT_EQ(statusOf(Api->port(), Credentials + "Content-Length: 0\r\ncontent-length: 0\r\n"), 400);
    EXPECT_EQ(Stub->Checks.load(), 0) << "none of them reached the login check";
    EXPECT_EQ(Api->counters().Forwarded, 0u);
    // one of each is fine
    EXPECT_EQ(statusOf(Api->port(), Credentials + "Content-Length: 0\r\n"), 400 /* the id is invalid: past the login */);
    EXPECT_EQ(Stub->Checks.load(), 1);
}

// ---- the client address and the private header ------------------------------------------------------------------------------

TEST(ApiRelay, TheRealPeerAddressReachesTheLoginCheck)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = blockedThrottle({"127.0.0.1"});
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    // Drogon sees the relay (127.0.0.1) for every client: the address of the client is what the throttle blocked
    EXPECT_EQ(statusOf(Api->port(), Credentials), 401);
    EXPECT_EQ(Stub->Checks.load(), 0) << "refused by the throttle on the address of the peer, before any check";
}

TEST(ApiRelay, TheRealPeerAddressReachesTheLoginCheckOverIpv6)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Listen = "[::1]:0";
    Options.DatabaseUrl = UNREACHABLE_DATABASE;
    Options.Authenticator = Stub;
    Options.Throttle = blockedThrottle({"::1"});
    std::unique_ptr<ApiService> Api;
    try
    {
        Api = ApiService::start(std::move(Options));
    }
    catch (const ApiStartError &Error)
    {
        if (Error.kind() == ApiStartError::Kind::Bind)
            GTEST_SKIP() << "no IPv6 loopback on this machine: " << Error.what();
        throw;
    }
    asio::io_context Io;
    asio::ip::tcp::socket Socket(Io);
    boost::system::error_code Ec;
    Socket.connect(asio::ip::tcp::endpoint(asio::ip::address_v6::loopback(), Api->port()), Ec);
    ASSERT_FALSE(Ec) << Ec.message();
    const std::string Bytes = request("/twins/x/versions", "Authorization: " + basic("admin", "pw") + "\r\nConnection: close\r\n");
    asio::write(Socket, asio::buffer(Bytes));
    std::string Answer;
    char Buffer[4096];
    for (;;)
    {
        const std::size_t N = Socket.read_some(asio::buffer(Buffer), Ec);
        if (Ec)
            break;
        Answer.append(Buffer, N);
    }
    EXPECT_EQ(rawStatus(Answer), 401) << Answer;
    EXPECT_EQ(Stub->Checks.load(), 0) << "the IPv6 address of the peer reached the throttle";
}

TEST(ApiRelay, ADirectConnectionToTheBackendPortIsRefused)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    const std::uint16_t Backend = Api->backendPortForTests();
    ASSERT_NE(Backend, 0);
    EXPECT_NE(Backend, Api->port());
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    const std::string Right(64, '0'); // as long as the real secret, but not it
    const std::vector<std::string> Attempts = {
        request("/projects", Credentials),
        request("/projects", Credentials + "X-DT-Peer: " + Right + " 10.1.2.3\r\n"),
        request("/projects", Credentials + "X-DT-Peer: short 10.1.2.3\r\n"),
        request("/projects", Credentials + "X-DT-Peer: \r\n"),
        request("/projects", Credentials + "X-DT-Peer: " + Right + "\r\n"),
        request("/*", "", "OPTIONS"),
    };
    std::uint64_t Expected = 0;
    for (const std::string &Bytes : Attempts)
    {
        RawConnection Connection(Backend);
        ASSERT_TRUE(Connection.write(Bytes));
        bool Closed = false;
        const std::string Answer = Connection.read(3s, Closed);
        EXPECT_EQ(rawStatus(Answer), 403) << Bytes << " -> " << Answer;
        EXPECT_NE(rawBody(Answer).find("{\"error\":"), std::string::npos) << Answer;
        EXPECT_TRUE(Closed || Connection.waitClosed(2s)) << "the connection is closed after the refusal";
        ++Expected;
        EXPECT_TRUE(eventually([&] { return Api->counters().BypassAttempts == Expected; })) << Api->counters().BypassAttempts;
    }
    EXPECT_EQ(Stub->Checks.load(), 0) << "the login check was never asked";
    EXPECT_EQ(Api->counters().PeakQueued, 0u) << "nothing reached the workers";
    EXPECT_EQ(Api->counters().Forwarded, 0u);
    // the way through the relay is open
    EXPECT_EQ(get(Api->port(), "/nothing", basic("admin", "pw")).Status, 404);
    EXPECT_EQ(Api->counters().BypassAttempts, Expected);
}

// ---- the start ---------------------------------------------------------------------------------------------------------------

TEST(ApiRelay, ATakenPortIsACleanBindErrorAndTheServiceCanStartElsewhere)
{
    // a listener that does not share its port (no SO_REUSEADDR: on Windows that would let the relay bind the same port)
    asio::io_context Io;
    asio::ip::tcp::acceptor Taken(Io);
    Taken.open(asio::ip::tcp::v4());
    Taken.bind(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    Taken.listen();
    const std::uint16_t Port = Taken.local_endpoint().port();

    ApiServiceOptions Options;
    Options.Listen = "127.0.0.1:" + std::to_string(Port);
    Options.DatabaseUrl = UNREACHABLE_DATABASE;
    try
    {
        ApiService::start(Options);
        FAIL() << "the port is taken";
    }
    catch (const ApiStartError &Error)
    {
        EXPECT_EQ(Error.kind(), ApiStartError::Kind::Bind);
        EXPECT_NE(std::string(Error.what()).find(std::to_string(Port)), std::string::npos) << Error.what();
        EXPECT_EQ(std::string(Error.what()).find("secret"), std::string::npos);
    }
    // the process is alive, and Drogon's one start was not used up: the API starts on another port, also next to the taken one
    auto Api = startApi();
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
    // the bind is checked before the once-per-process rule
    try
    {
        ApiService::start(Options);
        FAIL() << "the port is taken";
    }
    catch (const ApiStartError &Error)
    {
        EXPECT_EQ(Error.kind(), ApiStartError::Kind::Bind);
    }
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
}

TEST(ApiRelay, TheRelayListensOnTheConfiguredAddressAndTheHttpServerBehindItOnAPortOfItsOwn)
{
    ApiServiceOptions Options;
    Options.Listen = "0.0.0.0:0";
    Options.DatabaseUrl = UNREACHABLE_DATABASE;
    auto Api = ApiService::start(std::move(Options));
    EXPECT_TRUE(Api->localEndpoint().address().is_unspecified());
    EXPECT_NE(Api->backendPortForTests(), Api->port());
    // the backend port answers on the loopback address, as a refusal (no secret); the configured listener is the relay
    RawConnection Direct(Api->backendPortForTests());
    ASSERT_TRUE(Direct.write(request("/nothing")));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Direct.read(3s, Closed)), 403);
}

// ---- the relay on its own, against a fake HTTP server -------------------------------------------------------------------------

namespace
{
    /**
     * A fake HTTP server: reads request heads, remembers them, and answers with what the responder says. One thread per
     * connection; the destructor closes everything.
     */
    class FakeBackend
    {
    public:
        /** Gets the head, returns the bytes to send; `Close` ends the connection after them. */
        using Responder = std::function<std::string(const std::string &Head, bool &Close)>;

        explicit FakeBackend(Responder TheResponder)
            : Reply(std::move(TheResponder)), Acceptor(Io, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0))
        {
            Loop = std::thread([this] {
                for (;;)
                {
                    auto Socket = std::make_shared<asio::ip::tcp::socket>(Io);
                    boost::system::error_code Ec;
                    Acceptor.accept(*Socket, Ec);
                    if (Ec)
                        return;
                    std::lock_guard Lock(Mutex);
                    Sockets.push_back(Socket);
                    Workers.emplace_back([this, Socket] { serve(*Socket); });
                }
            });
        }

        ~FakeBackend()
        {
            boost::system::error_code Ignored;
            Acceptor.close(Ignored);
            if (Loop.joinable())
                Loop.join();
            {
                std::lock_guard Lock(Mutex);
                for (auto &Socket : Sockets)
                    Socket->close(Ignored);
            }
            for (auto &Worker : Workers)
                if (Worker.joinable())
                    Worker.join();
        }

        std::uint16_t port() const { return Acceptor.local_endpoint().port(); }

        std::vector<std::string> heads()
        {
            std::lock_guard Lock(Mutex);
            return Heads;
        }

        std::size_t connections()
        {
            std::lock_guard Lock(Mutex);
            return Sockets.size();
        }

        /**
         * The next `Count` heads that arrive on a connection that has served a request before are dropped: the connection is
         * closed with a reset before the head is processed (what an HTTP server that closes an idle connection just as a
         * request arrives does). The responder never sees them.
         */
        void dropNextHeadsOnKeptConnections(int Count, std::chrono::milliseconds Delay = 0ms)
        {
            DropDelay = Delay;
            DropNext = Count;
        }

        /** Heads that were dropped so far (counted when the drop starts, i.e. before its delay). */
        int dropped() const { return Dropped.load(); }

        /** Closes every connection from the server's side (a FIN, the data written so far still arrives). */
        void closeAllConnections()
        {
            std::lock_guard Lock(Mutex);
            boost::system::error_code Ignored;
            for (auto &Socket : Sockets)
                Socket->close(Ignored);
        }

    private:
        void serve(asio::ip::tcp::socket &Socket)
        {
            std::string In;
            char Buffer[4096];
            int Served = 0;
            for (;;)
            {
                std::size_t End = In.find("\r\n\r\n");
                while (End == std::string::npos)
                {
                    boost::system::error_code Ec;
                    const std::size_t N = Socket.read_some(asio::buffer(Buffer), Ec);
                    if (Ec)
                        return;
                    In.append(Buffer, N);
                    End = In.find("\r\n\r\n");
                }
                const std::string Head = In.substr(0, End + 4);
                In.erase(0, End + 4);
                if (Served > 0 && DropNext.load() > 0 && DropNext.fetch_sub(1) > 0)
                {
                    ++Dropped;
                    if (DropDelay.count() > 0)
                        std::this_thread::sleep_for(DropDelay);
                    boost::system::error_code Ec;
                    Socket.set_option(asio::socket_base::linger(true, 0), Ec);
                    Socket.close(Ec); // without processing the request
                    return;
                }
                ++Served;
                bool Close = false;
                const std::string Out = Reply(Head, Close);
                {
                    std::lock_guard Lock(Mutex);
                    Heads.push_back(Head);
                }
                boost::system::error_code Ec;
                asio::write(Socket, asio::buffer(Out), Ec);
                if (Ec || Close)
                {
                    Socket.close(Ec);
                    return;
                }
            }
        }

        Responder Reply;
        std::atomic<int> DropNext{0};
        std::atomic<int> Dropped{0};
        std::chrono::milliseconds DropDelay{0};
        asio::io_context Io;
        asio::ip::tcp::acceptor Acceptor;
        std::mutex Mutex;
        std::vector<std::string> Heads;
        std::vector<std::shared_ptr<asio::ip::tcp::socket>> Sockets;
        std::vector<std::thread> Workers;
        std::thread Loop;
    };

    std::string okAnswer(const std::string &Body, const std::string &Extra = "")
    {
        return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(Body.size()) + "\r\n" + Extra + "\r\n" + Body;
    }

    std::unique_ptr<Relay> startRelay(std::uint16_t BackendPort, RelayOptions Options = {})
    {
        Options.Listen = asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0);
        if (Options.Secret.empty())
            Options.Secret = "s3cret";
        auto TheRelay = Relay::bind(std::move(Options));
        TheRelay->start(BackendPort);
        return TheRelay;
    }

    std::uint16_t closedPort()
    {
        asio::io_context Io;
        asio::ip::tcp::acceptor A(Io, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0));
        return A.local_endpoint().port();
    }
}

TEST(ApiRelayOnItsOwn, ForwardsTheValidatedHeadWithTheSecretAndNothingFromTheClientThatIsPrivate)
{
    FakeBackend Backend([](const std::string &, bool &) { return okAnswer("ok"); });
    auto TheRelay = startRelay(Backend.port());
    RawConnection Connection(TheRelay->localEndpoint().port());
    ASSERT_TRUE(Connection.write("GET /twins/x/state?at=1 HTTP/1.1\r\n"
                                 "Host: example.org\r\n"
                                 "X-DT-Peer: evil 1.2.3.4\r\n"
                                 "x-dt-peer: evil2 5.6.7.8\r\n"
                                 "Connection: keep-alive, X-DT-Peer\r\n"
                                 "Keep-Alive: timeout=5\r\n"
                                 "Proxy-Connection: keep-alive\r\n"
                                 "X-Forwarded-For: 1.1.1.1\r\n"
                                 "Accept: text/html\r\n"
                                 "Cookie: a=1\r\n"
                                 "x-forwarded-for: 2.2.2.2, 3.3.3.3\r\n"
                                 "Accept: application/json\r\n"
                                 "Cookie: b=2\r\n"
                                 "Content-Length: 0\r\n"
                                 "X-Empty:\r\n"
                                 "X-Spaces:   padded value \t\r\n"
                                 "\r\n"));
    bool Closed = false;
    const std::string Answer = Connection.readResponse(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200) << Answer;
    const auto Heads = Backend.heads();
    ASSERT_EQ(Heads.size(), 1u);
    EXPECT_EQ(Heads[0], "GET /twins/x/state?at=1 HTTP/1.1\r\n"
                        "X-DT-Peer: s3cret 127.0.0.1\r\n" // right after the request line, the only line of that name
                        "Host: example.org\r\n"
                        "X-Forwarded-For: 1.1.1.1, 2.2.2.2, 3.3.3.3\r\n" // folded in order
                        "Accept: text/html, application/json\r\n"
                        "Cookie: a=1; b=2\r\n"
                        "X-Empty: \r\n"
                        "X-Spaces: padded value\r\n"
                        "\r\n");
    EXPECT_EQ(TheRelay->counters().Forwarded, 1u);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, AnHttp10RequestAndAConnectionCloseRequestEndTheConnectionAfterTheAnswer)
{
    FakeBackend Backend([](const std::string &, bool &) { return okAnswer("ok"); });
    RelayOptions Options;
    Options.ClosingLinger = 300ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    for (const std::string &Bytes : {std::string("GET /x HTTP/1.0\r\n\r\n"), std::string("GET /x HTTP/1.1\r\nConnection: close\r\n\r\n")})
    {
        RawConnection Connection(TheRelay->localEndpoint().port());
        ASSERT_TRUE(Connection.write(Bytes));
        bool Closed = false;
        const std::string Answer = Connection.read(3s, Closed);
        EXPECT_EQ(rawStatus(Answer), 200) << Answer;
        EXPECT_TRUE(Closed) << Bytes;
    }
    const auto Heads = Backend.heads();
    ASSERT_EQ(Heads.size(), 2u);
    for (const std::string &Head : Heads)
    {
        EXPECT_EQ(Head.rfind("GET /x HTTP/1.1\r\n", 0), 0u) << "the HTTP server always gets HTTP/1.1";
        EXPECT_EQ(Head.find("Connection:"), std::string::npos) << "the connection to the HTTP server is persistent: " << Head;
    }
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, AnUnreachableHttpServerIsA503AsJson)
{
    auto TheRelay = startRelay(closedPort());
    RawConnection Connection(TheRelay->localEndpoint().port());
    ASSERT_TRUE(Connection.write(request("/projects")));
    bool Closed = false;
    const std::string Answer = Connection.read(5s, Closed);
    EXPECT_EQ(rawStatus(Answer), 503) << Answer;
    EXPECT_NE(Answer.find("Content-Type: application/json"), std::string::npos);
    EXPECT_NE(rawBody(Answer).find("{\"error\":"), std::string::npos);
    EXPECT_TRUE(Closed || Connection.waitClosed(3s));
    EXPECT_EQ(TheRelay->counters().RejectedBackend, 1u);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, AnHttpServerThatClosesWithoutAnAnswerIsA502AsJsonAndTheClientIsClosed)
{
    FakeBackend Backend([](const std::string &, bool &Close) {
        Close = true;
        return std::string(); // closes the connection without a word
    });
    auto TheRelay = startRelay(Backend.port());
    RawConnection Connection(TheRelay->localEndpoint().port());
    ASSERT_TRUE(Connection.write(request("/projects")));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 502) << Answer;
    EXPECT_NE(Answer.find("Content-Type: application/json"), std::string::npos);
    EXPECT_NE(rawBody(Answer).find("{\"error\":"), std::string::npos) << Answer;
    EXPECT_TRUE(Closed || Connection.waitClosed(3s));
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendFailures == 1; }));
    EXPECT_EQ(TheRelay->counters().BadGateways, 1u);
    EXPECT_EQ(TheRelay->counters().Forwarded, 0u);
    EXPECT_EQ(TheRelay->counters().BackendOpen, 0u) << "the connection that failed is gone";
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, AnAnswerThatIsNotAnHttpAnswerIsA502BeforeTheClientGetsAnyByte)
{
    for (const std::string &Garbage :
         {std::string("HTTP/1.1 20 OK\r\nContent-Length: 0\r\n\r\n"), std::string("HTTP/1.1 200OK\r\nContent-Length: 0\r\n\r\n"),
          std::string("HTTP/2.0 200 OK\r\nContent-Length: 0\r\n\r\n"), std::string("HTTP/1.1 100 Continue\r\n\r\n"),
          std::string("nonsense\r\n\r\n")})
    {
        FakeBackend Backend([&](const std::string &, bool &) { return Garbage; });
        auto TheRelay = startRelay(Backend.port());
        RawConnection Connection(TheRelay->localEndpoint().port());
        ASSERT_TRUE(Connection.write(request("/x")));
        bool Closed = false;
        const std::string Answer = Connection.read(3s, Closed);
        EXPECT_EQ(rawStatus(Answer), 502) << Garbage << " -> " << Answer;
        EXPECT_NE(Answer.find("Connection: close"), std::string::npos);
        EXPECT_TRUE(Closed || Connection.waitClosed(3s));
        EXPECT_EQ(TheRelay->counters().BadGateways, 1u) << Garbage;
        expectPoolAtRest(*TheRelay, 64);
    }
}

TEST(ApiRelayOnItsOwn, AKeptBackendConnectionThatWasClosedInTheMeantimeIsReplacedOnce)
{
    std::atomic<int> Calls{0};
    // the first answer ends the backend connection silently (no `Connection: close`): the next request meets a dead connection
    FakeBackend Backend([&](const std::string &, bool &Close) {
        Close = Calls.fetch_add(1) == 0;
        return okAnswer("ok");
    });
    auto TheRelay = startRelay(Backend.port());
    RawConnection Connection(TheRelay->localEndpoint().port());
    bool Closed = false;
    for (int I = 0; I < 3; ++I)
    {
        ASSERT_TRUE(Connection.write(request("/x")));
        EXPECT_EQ(rawStatus(Connection.readResponse(3s, Closed)), 200) << I;
    }
    EXPECT_EQ(TheRelay->counters().Forwarded, 3u);
    EXPECT_EQ(TheRelay->counters().BackendFailures, 0u) << "the dead connection was replaced, the client noticed nothing";
    EXPECT_EQ(Backend.connections(), 2u);
    EXPECT_GE(TheRelay->counters().BackendConnectionsDiscarded, 1u);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, AnAnswerWithoutAKnownLengthIsRelayedUntilTheEndAndTheClientIsClosed)
{
    FakeBackend Backend([](const std::string &, bool &Close) {
        Close = true;
        return std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n");
    });
    RelayOptions Options;
    Options.ClosingLinger = 300ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    RawConnection Connection(TheRelay->localEndpoint().port());
    ASSERT_TRUE(Connection.write(request("/x")));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200);
    EXPECT_NE(Answer.find("5\r\nhello\r\n0\r\n\r\n"), std::string::npos) << Answer;
    EXPECT_TRUE(Closed);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, MoreBytesThanTheContentLengthAreNotForwardedAndTheConnectionEnds)
{
    FakeBackend Backend([](const std::string &, bool &) {
        return okAnswer("ok") + "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil"; // a second answer that nobody asked for
    });
    RelayOptions Options;
    Options.ClosingLinger = 300ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    RawConnection Connection(TheRelay->localEndpoint().port());
    ASSERT_TRUE(Connection.write(request("/x")));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200);
    EXPECT_EQ(Answer.find("evil"), std::string::npos) << Answer;
    EXPECT_TRUE(Closed);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, AHeadAnswerHasNoBodyAndTheConnectionStaysUsable)
{
    FakeBackend Backend([](const std::string &Head, bool &) {
        // like Drogon: the headers of the GET (with its Content-Length), no body for HEAD
        const bool IsHead = Head.rfind("HEAD ", 0) == 0;
        return IsHead ? std::string("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n") : okAnswer("hello");
    });
    auto TheRelay = startRelay(Backend.port());
    RawConnection Connection(TheRelay->localEndpoint().port());
    ASSERT_TRUE(Connection.write(request("/x", "", "HEAD") + request("/x")));
    bool Closed = false;
    std::string All;
    const auto End = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < End && All.find("hello") == std::string::npos)
        All += Connection.read(100ms, Closed);
    const std::size_t Second = All.find("HTTP/1.1 200 OK", 1);
    ASSERT_NE(Second, std::string::npos) << All;
    EXPECT_EQ(All.substr(0, Second), "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n") << "the HEAD answer has no body";
    EXPECT_EQ(rawBody(All.substr(Second)), "hello");
    EXPECT_FALSE(Closed);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, ShutdownRefusesNewConnectionsClosesIdleOnesAndLetsARunningRequestFinish)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.find("/slow") != std::string::npos)
            while (!Release.load())
                std::this_thread::sleep_for(10ms);
        return okAnswer("done");
    });
    auto TheRelay = startRelay(Backend.port());
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Running(Port);
    ASSERT_TRUE(Running.write(request("/slow")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().Busy == 1; }));
    RawConnection Idle(Port);
    ASSERT_TRUE(Idle.write(request("/fast")));
    bool Closed = false;
    ASSERT_EQ(rawStatus(Idle.readResponse(3s, Closed)), 200);

    TheRelay->stopAccepting();
    EXPECT_TRUE(Idle.waitClosed(2s)) << "idle connections end at once";
    // a connect is refused now (async: Windows retries a refused connect for ~2 s)
    asio::io_context Io;
    asio::ip::tcp::socket Late(Io);
    bool Connected = false;
    Late.async_connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Port),
                       [&](const boost::system::error_code &Ec) { Connected = !Ec; });
    Io.run_for(300ms);
    EXPECT_FALSE(Connected) << "the listener is closed";
    EXPECT_FALSE(TheRelay->waitIdle(std::chrono::steady_clock::now() + 200ms)) << "the request is still running";
    Release = true;
    EXPECT_TRUE(TheRelay->waitIdle(std::chrono::steady_clock::now() + 3s));
    const std::string Answer = Running.readResponse(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200) << Answer;
    EXPECT_EQ(rawBody(Answer), "done");
    TheRelay->stop();
    expectPoolAtRest(*TheRelay, 64);
}

// ---- M1: the wait for the answer of the HTTP server is bounded -----------------------------------------------------------------

TEST(ApiRelayOnItsOwn, AnHttpServerThatNeverAnswersIsA504AsJsonAndTheConnectionsAreClosed)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &, bool &) {
        while (!Release.load())
            std::this_thread::sleep_for(10ms);
        return okAnswer("late");
    });
    RelayOptions Options;
    Options.BackendResponseTimeout = 400ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    RawConnection Connection(TheRelay->localEndpoint().port());
    const auto Start = std::chrono::steady_clock::now();
    ASSERT_TRUE(Connection.write(request("/projects")));
    bool Closed = false;
    const std::string Answer = Connection.read(5s, Closed);
    const auto Took = std::chrono::steady_clock::now() - Start;
    EXPECT_EQ(rawStatus(Answer), 504) << Answer;
    EXPECT_NE(Answer.find("Content-Type: application/json"), std::string::npos);
    EXPECT_NE(rawBody(Answer).find("{\"error\":"), std::string::npos) << Answer;
    EXPECT_GE(Took, 350ms) << "the answer is waited for";
    EXPECT_LT(Took, 4s);
    EXPECT_TRUE(Closed || Connection.waitClosed(3s));
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 1u);
    EXPECT_EQ(TheRelay->counters().Forwarded, 0u);
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendOpen == 0 && TheRelay->counters().Busy == 0; }))
        << "the backend connection is discarded and the slot of the request is free";
    EXPECT_EQ(TheRelay->counters().BackendConnectionsDiscarded, 1u);
    Release = true;
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, TheWaitForAFreeBackendConnectionIsPartOfTheTimeLimit)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &, bool &) {
        while (!Release.load())
            std::this_thread::sleep_for(10ms);
        return okAnswer("late");
    });
    RelayOptions Options;
    Options.BackendResponseTimeout = 600ms;
    Options.BackendPoolSize = 1;
    auto TheRelay = startRelay(Backend.port(), Options);
    RawConnection First(TheRelay->localEndpoint().port());
    ASSERT_TRUE(First.write(request("/a")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendOpen == 1; }));
    std::this_thread::sleep_for(300ms);
    RawConnection Second(TheRelay->localEndpoint().port());
    const auto Start = std::chrono::steady_clock::now();
    ASSERT_TRUE(Second.write(request("/b"))); // no free connection: waits, and runs into its own limit
    bool Closed = false;
    const std::string Late = Second.read(5s, Closed);
    const auto Took = std::chrono::steady_clock::now() - Start;
    EXPECT_EQ(rawStatus(Late), 504) << Late;
    EXPECT_GE(Took, 500ms);
    EXPECT_LT(Took, 4s);
    const std::string Early = First.read(5s, Closed);
    EXPECT_EQ(rawStatus(Early), 504) << Early;
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 2u);
    Release = true;
    expectPoolAtRest(*TheRelay, 1);
}

// ---- M2: the pool of backend connections ---------------------------------------------------------------------------------------

TEST(ApiRelayOnItsOwn, ManyShortClientConnectionsShareOneBackendConnection)
{
    FakeBackend Backend([](const std::string &, bool &) { return okAnswer("ok"); });
    auto TheRelay = startRelay(Backend.port());
    for (int I = 0; I < 300; ++I)
    {
        RawConnection Connection(TheRelay->localEndpoint().port());
        ASSERT_TRUE(Connection.write(request("/x", "Connection: close\r\n")));
        bool Closed = false;
        ASSERT_EQ(rawStatus(Connection.read(3s, Closed)), 200) << I;
    }
    // (one, or two when the next client was served before the release of the previous answer was complete)
    EXPECT_LE(Backend.connections(), 2u) << "no connection to the HTTP server per client connection (300 client connections)";
    EXPECT_LE(TheRelay->counters().BackendConnectionsOpened, 2u);
    EXPECT_EQ(TheRelay->counters().BackendConnectionsDiscarded, 0u);
    EXPECT_EQ(TheRelay->counters().Forwarded, 300u);
    EXPECT_GE(TheRelay->counters().BackendOpen, 1u) << "the connection is kept";
    EXPECT_LE(TheRelay->counters().BackendOpen, 2u);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, TheBackendPoolIsBoundedAndRequestsWaitForAFreeConnection)
{
    std::atomic<int> Running{0};
    std::atomic<int> Peak{0};
    FakeBackend Backend([&](const std::string &, bool &) {
        const int Now = ++Running;
        int Seen = Peak.load();
        while (Now > Seen && !Peak.compare_exchange_weak(Seen, Now))
        {
        }
        std::this_thread::sleep_for(30ms);
        --Running;
        return okAnswer("ok");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 3;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    std::atomic<int> Good{0};
    std::vector<std::thread> Clients;
    for (int C = 0; C < 8; ++C)
        Clients.emplace_back([&] {
            for (int I = 0; I < 25; ++I)
            {
                RawConnection Connection(Port);
                bool Closed = false;
                if (Connection.write(request("/x", "Connection: close\r\n")) && rawStatus(Connection.read(10s, Closed)) == 200)
                    ++Good;
            }
        });
    for (auto &Client : Clients)
        Client.join();
    EXPECT_EQ(Good.load(), 200) << "every request got its answer (none was refused or timed out)";
    EXPECT_LE(Peak.load(), 3) << "never more requests in the HTTP server than the pool holds";
    EXPECT_LE(TheRelay->counters().BackendConnectionsOpened, 3u);
    EXPECT_LE(Backend.connections(), 3u);
    EXPECT_EQ(TheRelay->counters().RejectedBackend, 0u);
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 0u);
    expectPoolAtRest(*TheRelay, 3);
}

TEST(ApiRelayOnItsOwn, ABackendConnectionThatDiesWhileIdleIsReplacedWithoutProcessingARequestTwice)
{
    FakeBackend Backend([](const std::string &, bool &) { return okAnswer("ok"); });
    auto TheRelay = startRelay(Backend.port());
    RawConnection Connection(TheRelay->localEndpoint().port());
    bool Closed = false;
    ASSERT_TRUE(Connection.write(request("/first")));
    ASSERT_EQ(rawStatus(Connection.readResponse(3s, Closed)), 200);
    // the next head reaches a backend connection that is reset before it processes anything: the relay cannot see that in
    // advance (the connection looked fine), it sees a failure before the first byte of an answer and repeats the request once
    Backend.dropNextHeadsOnKeptConnections(1);
    ASSERT_TRUE(Connection.write(request("/second")));
    EXPECT_EQ(rawStatus(Connection.readResponse(3s, Closed)), 200) << "the client noticed nothing";
    ASSERT_TRUE(Connection.write(request("/third")));
    EXPECT_EQ(rawStatus(Connection.readResponse(3s, Closed)), 200);
    // what the HTTP server (and so the login check and the throttle behind it) processed: each request exactly once
    const auto Heads = Backend.heads();
    ASSERT_EQ(Heads.size(), 3u);
    EXPECT_EQ(Heads[0].rfind("GET /first ", 0), 0u);
    EXPECT_EQ(Heads[1].rfind("GET /second ", 0), 0u);
    EXPECT_EQ(Heads[2].rfind("GET /third ", 0), 0u);
    EXPECT_EQ(TheRelay->counters().Forwarded, 3u);
    EXPECT_EQ(TheRelay->counters().BackendFailures, 0u);
    EXPECT_EQ(TheRelay->counters().BadGateways, 0u);
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened, 2u);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, StoppingTheRelayClosesEveryBackendConnection)
{
    FakeBackend Backend([](const std::string &, bool &) { return okAnswer("ok"); });
    auto TheRelay = startRelay(Backend.port());
    {
        RawConnection Connection(TheRelay->localEndpoint().port());
        ASSERT_TRUE(Connection.write(request("/x")));
        bool Closed = false;
        ASSERT_EQ(rawStatus(Connection.readResponse(3s, Closed)), 200);
    }
    EXPECT_EQ(TheRelay->counters().BackendOpen, 1u);
    TheRelay->stop();
    EXPECT_EQ(TheRelay->counters().BackendOpen, 0u);
    EXPECT_EQ(TheRelay->counters().BackendConnectionsDiscarded, 1u);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, ASurplusAfterAHeadAnswerEndsTheBackendConnectionAndIsNotForwarded)
{
    FakeBackend Backend([](const std::string &Head, bool &) {
        if (Head.rfind("HEAD ", 0) == 0)
            return std::string("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"); // a HEAD answer must have no body
        return okAnswer("ok");
    });
    RelayOptions Options;
    Options.ClosingLinger = 300ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    RawConnection Connection(TheRelay->localEndpoint().port());
    ASSERT_TRUE(Connection.write(request("/x", "", "HEAD")));
    bool Closed = false;
    const std::string Answer = Connection.read(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200);
    EXPECT_EQ(Answer.find("hello"), std::string::npos) << Answer;
    EXPECT_TRUE(Closed);
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendOpen == 0; })) << "not returned to the pool";
    expectPoolAtRest(*TheRelay, 64);
}

// ---- M4: the client address behind a proxy, through the relay ---------------------------------------------------------------

TEST(ApiRelay, ABadByteInTheClientsForwardedForLineDoesNotMoveItsFailuresOntoTheProxy)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = blockedThrottle({"5.5.5.5"});
    Options.BehindProxy = true;
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    // two lines: the client's own (with an obs-text byte) and the one the proxy appended: the proxy's entry decides
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: \x80\r\nX-Forwarded-For: 5.5.5.5\r\n"), 401)
        << "the blocked address of the proxy's entry is the one that is used, not the peer (the proxy)";
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: 6.6.6.6\x80, 7.7.7.7\r\nX-Forwarded-For: 5.5.5.5\r\n"), 401);
    // one line, as nginx writes it: the client's value (with the bad byte), then the address of the client as the proxy saw it
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: \xff\xfe, 5.5.5.5\r\n"), 401);
    EXPECT_EQ(Stub->Checks.load(), 0) << "all three were refused by the throttle before a check";
    // and a free address behind the same bad bytes passes the throttle
    EXPECT_EQ(statusOf(Api->port(), Credentials + "X-Forwarded-For: \x80\r\nX-Forwarded-For: 6.6.6.6\r\n"), 400);
    EXPECT_EQ(Stub->Checks.load(), 1);
}

// ---- a request with a pooled connection is answered once ----------------------------------------------------------------------

TEST(ApiRelay, EveryRequestOfAKeptConnectionIsCheckedOnceOverTheSharedBackendConnections)
{
    auto Stub = std::make_shared<StubAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Stub;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    RawConnection Connection(Api->port());
    bool Closed = false;
    for (int I = 0; I < 20; ++I)
    {
        ASSERT_TRUE(Connection.write(request("/twins/x/versions", Credentials)));
        ASSERT_EQ(rawStatus(Connection.readResponse(3s, Closed)), 400) << I;
    }
    EXPECT_EQ(Stub->Checks.load(), 20);
    EXPECT_EQ(Api->counters().BackendConnectionsOpened, 1u);
    EXPECT_EQ(Api->counters().BadGateways, 0u);
    expectPoolAtRest(*Api);
}

// ---- M1 through the real service ---------------------------------------------------------------------------------------------

TEST(ApiRelay, ARequestThatTheWorkersDoNotAnswerInTimeIsA504)
{
    auto Gate = std::make_shared<GatedAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Gate;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    Options.BackendResponseTimeout = 500ms;
    Options.RequestTimeout = 60s;
    Options.IdleTimeout = 60s;
    auto Api = startApi(std::move(Options));
    RawConnection Connection(Api->port());
    ASSERT_TRUE(Connection.write(request("/projects", "Authorization: " + basic("admin", "pw") + "\r\n")));
    bool Closed = false;
    const std::string Answer = Connection.read(5s, Closed);
    EXPECT_EQ(rawStatus(Answer), 504) << Answer;
    EXPECT_NE(rawBody(Answer).find("{\"error\":"), std::string::npos);
    EXPECT_TRUE(Closed || Connection.waitClosed(3s));
    EXPECT_EQ(Api->counters().BackendTimeouts, 1u);
    // the service goes on: a request that does not need the worker is answered on a new backend connection
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 401) << "(no credentials: refused before the gate)";
    Gate->release();
    expectPoolAtRest(*Api);
}

// ---- the pool is not pinned by clients that do not read (M1), waiters are served in order (S1), overload is refused at once (S2) ---

namespace
{
    const std::string BIG_TARGET = "/big";

    std::string bigAnswer(std::size_t Size = 8 * 1024 * 1024)
    {
        return okAnswer(std::string(Size, 'x'));
    }

    /** Answers "/big..." with an 8 MiB body, everything else with a short one. */
    FakeBackend::Responder bigOrSmall()
    {
        return [](const std::string &Head, bool &) { return Head.find(BIG_TARGET) != std::string::npos ? bigAnswer() : okAnswer("small"); };
    }

    /** A client that asks for something and then reads `Chunk` bytes every `Pause` (a very slow reader). */
    class SlowReader
    {
    public:
        SlowReader(std::uint16_t Port, const std::string &Bytes, std::chrono::milliseconds ThePause) : Connection(Port), Pause(ThePause)
        {
            Sent = Connection.write(Bytes);
            Thread = std::thread([this] {
                bool Closed = false;
                while (!Stop.load() && !Closed)
                {
                    (void)Connection.readSome(1024, Closed);
                    std::this_thread::sleep_for(Pause);
                }
            });
        }
        ~SlowReader()
        {
            Stop = true;
            if (Thread.joinable())
                Thread.join();
        }
        bool Sent = false;

    private:
        RawConnection Connection;
        std::chrono::milliseconds Pause;
        std::atomic<bool> Stop{false};
        std::thread Thread;
    };

    /**
     * The third client of the pinned-pool tests: its answer must not wait for the stuck clients. The old behaviour (a stuck
     * client pins a pool slot) made it wait for the whole `WriteTimeout`, so half of it is the bound (not a fixed second: a
     * loaded machine must not trip it).
     */
    void expectThirdClientServedAtOnce(std::uint16_t Port, std::chrono::milliseconds WriteTimeout)
    {
        RawConnection Third(Port);
        const auto Start = std::chrono::steady_clock::now();
        ASSERT_TRUE(Third.write(request("/small", "Connection: close\r\n")));
        bool Closed = false;
        const std::string Answer = Third.read(WriteTimeout, Closed);
        const auto Took = std::chrono::steady_clock::now() - Start;
        EXPECT_EQ(rawStatus(Answer), 200) << Answer;
        EXPECT_EQ(rawBody(Answer), "small");
        EXPECT_LT(Took, WriteTimeout / 2) << "the pool is not held by the clients that do not read";
    }
}

TEST(ApiRelayOnItsOwn, TwoClientsThatNeverReadDoNotPinAPoolOfTwoAndTheirConnectionsAreGivenBack)
{
    FakeBackend Backend(bigOrSmall());
    RelayOptions Options;
    Options.BackendPoolSize = 2;
    Options.WriteTimeout = 4s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Stuck1(Port);
    RawConnection Stuck2(Port);
    ASSERT_TRUE(Stuck1.write(request(BIG_TARGET)));
    ASSERT_TRUE(Stuck2.write(request(BIG_TARGET)));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendBodyCopy == 2; })) << "both are in their body copy";
    expectThirdClientServedAtOnce(Port, Options.WriteTimeout);
    EXPECT_EQ(TheRelay->counters().BackendWaited, 0u) << "nobody had to wait for a connection: the pool was not exhausted";
    EXPECT_EQ(TheRelay->counters().BackendBodyCopy, 2u) << "the two are still stuck";
    EXPECT_LE(TheRelay->counters().BackendOpenPeak, 4u) << "the pool (2) plus the clients in a body copy (2)";
    // WriteTimeout ends them; nothing leaks
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().ClosedWriteTimeout == 2; }, 8s));
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendBodyCopy == 0 && TheRelay->counters().BackendOpen <= 2; }))
        << "open " << TheRelay->counters().BackendOpen.load() << " in body copy " << TheRelay->counters().BackendBodyCopy.load();
    EXPECT_EQ(TheRelay->counters().BackendWaited, 0u);
    // and the pool serves as before
    RawConnection Again(Port);
    ASSERT_TRUE(Again.write(request("/small")));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Again.readResponse(3s, Closed)), 200);
    expectPoolAtRest(*TheRelay, 2);
}

TEST(ApiRelayOnItsOwn, TwoClientsThatReadVerySlowlyDoNotPinAPoolOfTwo)
{
    FakeBackend Backend(bigOrSmall());
    RelayOptions Options;
    Options.BackendPoolSize = 2;
    Options.WriteTimeout = 4s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    SlowReader Slow1(Port, request(BIG_TARGET), 30ms);
    SlowReader Slow2(Port, request(BIG_TARGET), 30ms);
    ASSERT_TRUE(Slow1.Sent && Slow2.Sent);
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendBodyCopy == 2; }));
    expectThirdClientServedAtOnce(Port, Options.WriteTimeout);
    EXPECT_EQ(TheRelay->counters().BackendWaited, 0u);
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().ClosedWriteTimeout == 2; }, 10s));
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendBodyCopy == 0 && TheRelay->counters().BackendOpen <= 2; }));
    expectPoolAtRest(*TheRelay, 2);
}

TEST(ApiRelayOnItsOwn, ASmallAnswerIsReadCompletelyAndTheConnectionIsBackBeforeTheClientReadsAnything)
{
    // A pool of ONE connection. Client A asks for a ~60 KiB answer (a small one) and does not read; its receive buffer is small
    // and so is the send buffer of the relay's socket to it, so the relay's write to A STALLS. If the connection were released
    // only after that write (the old behaviour), client B would have to wait for it; it must be answered at once, through the
    // same one connection, while A's write is still in progress.
    constexpr std::size_t Size = 60 * 1024; // under the 64 KiB limit
    FakeBackend Backend([&](const std::string &Head, bool &) {
        return Head.find("GET /a ") == 0 ? okAnswer(std::string(Size, 'y')) : okAnswer("tiny");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    Options.WriteTimeout = 6s;
    Options.ClientSendBufferForTests = 0;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection A(Port, 4096);
    ASSERT_TRUE(A.write(request("/a")));
    // the answer was read completely into memory, the connection is back in the pool, and A's write is stuck (not finished)
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendIdle == 1 && TheRelay->counters().Busy == 1; }))
        << "idle " << TheRelay->counters().BackendIdle.load() << " busy " << TheRelay->counters().Busy.load();
    EXPECT_GE(TheRelay->counters().PeakBufferedBytes, Size) << "the answer was held in memory before it was written";
    EXPECT_LE(TheRelay->counters().PeakBufferedBytes, 128u * 1024u);
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(TheRelay->counters().Forwarded, 0u) << "A's write is still stalled (otherwise this test proves nothing)";
    EXPECT_EQ(TheRelay->counters().BackendBodyCopy, 0u) << "a small answer is never a body copy";
    // B is answered through the one backend connection while A is stuck
    RawConnection B(Port);
    const auto Start = std::chrono::steady_clock::now();
    ASSERT_TRUE(B.write(request("/b")));
    bool Closed = false;
    const std::string Answer = B.readResponse(Options.WriteTimeout, Closed);
    const auto Took = std::chrono::steady_clock::now() - Start;
    EXPECT_EQ(rawBody(Answer), "tiny");
    EXPECT_LT(Took, Options.WriteTimeout / 2) << "B did not wait for the write to A";
    EXPECT_TRUE(eventually([&] {
        return TheRelay->counters().Forwarded == 1 && TheRelay->counters().Busy == 1 && TheRelay->counters().BackendConnectionsOpened == 1;
    })) << "B was served over the same connection while A is still being written to: forwarded "
        << TheRelay->counters().Forwarded.load() << " busy " << TheRelay->counters().Busy.load();
    // a client that now reads gets the complete answer
    const std::string Complete = A.readResponse(5s, Closed);
    EXPECT_EQ(rawStatus(Complete), 200);
    EXPECT_EQ(rawBody(Complete).size(), Size);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, AnAnswerOverTheSmallLimitIsStreamedAndAnAnswerAtTheLimitIsNot)
{
    FakeBackend Backend([](const std::string &Head, bool &) {
        return Head.find("/over") != std::string::npos ? okAnswer(std::string(64 * 1024 + 1, 'z')) : okAnswer(std::string(64 * 1024, 'z'));
    });
    RelayOptions Options;
    Options.WriteTimeout = 1s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection At(Port);
    bool Closed = false;
    ASSERT_TRUE(At.write(request("/at")));
    EXPECT_EQ(rawBody(At.readResponse(3s, Closed)).size(), 64u * 1024u);
    EXPECT_EQ(TheRelay->counters().BackendBodyCopy, 0u);
    RawConnection Over(Port);
    ASSERT_TRUE(Over.write(request("/over")));
    EXPECT_EQ(rawBody(Over.readResponse(3s, Closed)).size(), 64u * 1024u + 1u);
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().Forwarded == 2; }));
    EXPECT_EQ(TheRelay->counters().BackendOpen, 1u) << "both went back to the one idle connection";
    EXPECT_EQ(TheRelay->counters().BackendBodyCopy, 0u);
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, AClientThatAbortsInTheMiddleOfALargeBodyDoesNotDisturbTheNextClient)
{
    FakeBackend Backend(bigOrSmall());
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    {
        RawConnection Aborting(Port);
        ASSERT_TRUE(Aborting.write(request(BIG_TARGET)));
        bool Closed = false;
        std::string Start; // (a single small read: the rest of the 8 MiB stays unread)
        for (const auto End = std::chrono::steady_clock::now() + 3s; Start.empty() && !Closed && std::chrono::steady_clock::now() < End;)
        {
            Start = Aborting.readSome(1024, Closed);
            std::this_thread::sleep_for(5ms);
        }
        EXPECT_NE(Start.find("HTTP/1.1 200"), std::string::npos) << "the body has started";
        EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendBodyCopy == 1; }));
        Aborting.abort();
    }
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendConnectionsDiscarded == 1; })) << "the connection is discarded";
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendBodyCopy == 0 && TheRelay->counters().BackendOpen == 0; }));
    RawConnection Next(Port);
    ASSERT_TRUE(Next.write(request("/small")));
    bool Closed = false;
    const std::string Answer = Next.readResponse(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200) << Answer.substr(0, 200);
    EXPECT_EQ(rawBody(Answer), "small") << "a complete, correct answer, nothing left over from the aborted one";
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened, 2u);
    EXPECT_EQ(TheRelay->counters().BackendFailures, 0u);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, WaitersForTheBackendAreServedInTheOrderTheyArrived)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.find("GET /a ") == 0)
            while (!Release.load())
                std::this_thread::sleep_for(5ms);
        else
            std::this_thread::sleep_for(20ms);
        return okAnswer("ok");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    constexpr int Waiting = 8;
    std::vector<std::unique_ptr<RawConnection>> Clients;
    Clients.push_back(std::make_unique<RawConnection>(Port));
    ASSERT_TRUE(Clients.back()->write(request("/a")));
    ASSERT_TRUE(eventually([&] { return Backend.heads().size() == 0 && TheRelay->counters().BackendOpen == 1 && TheRelay->counters().Busy == 1; }));
    for (int I = 0; I < Waiting; ++I)
    {
        Clients.push_back(std::make_unique<RawConnection>(Port));
        ASSERT_TRUE(Clients.back()->write(request("/w" + std::to_string(I))));
        ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == static_cast<std::uint64_t>(I + 1); })) << I;
    }
    Release = true;
    for (auto &Client : Clients)
    {
        bool Closed = false;
        EXPECT_EQ(rawStatus(Client->readResponse(5s, Closed)), 200);
    }
    const auto Heads = Backend.heads();
    ASSERT_EQ(Heads.size(), static_cast<std::size_t>(Waiting + 1));
    EXPECT_EQ(Heads[0].rfind("GET /a ", 0), 0u);
    for (int I = 0; I < Waiting; ++I)
        EXPECT_EQ(Heads[I + 1].rfind("GET /w" + std::to_string(I) + " ", 0), 0u) << "first come, first served: " << I;
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened, 1u) << "the one connection was handed on from waiter to waiter";
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 0u);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, ADiscardedConnectionWakesTheFirstWaiterWhichOpensANewOne)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.find("GET /a ") == 0)
        {
            while (!Release.load())
                std::this_thread::sleep_for(5ms);
            return okAnswer("first", "Connection: close\r\n"); // the relay may not keep this connection
        }
        return okAnswer("second");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    Options.ClosingLinger = 300ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection First(Port);
    ASSERT_TRUE(First.write(request("/a")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendOpen == 1; }));
    RawConnection Second(Port);
    ASSERT_TRUE(Second.write(request("/b")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 1; }));
    Release = true;
    bool Closed = false;
    EXPECT_EQ(rawBody(First.read(3s, Closed)), "first");
    const std::string Answer = Second.readResponse(3s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200) << Answer;
    EXPECT_EQ(rawBody(Answer), "second");
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened, 2u) << "the waiter opened a new connection in the slot that was freed";
    EXPECT_EQ(TheRelay->counters().BackendConnectionsDiscarded, 1u);
    EXPECT_EQ(Backend.connections(), 2u);
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 0u);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, RequestsBeyondTheWaitLimitAreRefusedAtOnceWith503)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.find("GET /a ") == 0)
            while (!Release.load())
                std::this_thread::sleep_for(5ms);
        return okAnswer("ok");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    Options.MaxWaitingRequests = 2;
    Options.BackendResponseTimeout = 10s; // (a refusal that waited would end in a 504 only after this)
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Running(Port), W1(Port), W2(Port), Refused(Port);
    ASSERT_TRUE(Running.write(request("/a")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendOpen == 1; }));
    ASSERT_TRUE(W1.write(request("/w1")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 1; }));
    ASSERT_TRUE(W2.write(request("/w2")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 2; }));
    const auto Start = std::chrono::steady_clock::now();
    ASSERT_TRUE(Refused.write(request("/w3")));
    bool Closed = false;
    const std::string Answer = Refused.read(Options.BackendResponseTimeout, Closed);
    EXPECT_EQ(rawStatus(Answer), 503) << Answer;
    EXPECT_NE(rawBody(Answer).find("overloaded"), std::string::npos) << Answer;
    EXPECT_NE(Answer.find("Content-Type: application/json"), std::string::npos);
    EXPECT_LT(std::chrono::steady_clock::now() - Start, Options.BackendResponseTimeout / 2) << "a fast refusal, not a wait that ends in 504";
    EXPECT_EQ(TheRelay->counters().RejectedWaitQueue, 1u);
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 0u);
    Release = true;
    for (RawConnection *C : {&Running, &W1, &W2})
        EXPECT_EQ(rawStatus(C->readResponse(3s, Closed)), 200);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, ClientsFromDifferentAddressesNeverSeeEachOthersPeerHeaderOnAPooledConnection)
{
    FakeBackend Backend([](const std::string &, bool &) { return okAnswer("ok"); });
    RelayOptions Options;
    Options.BackendPoolSize = 1; // ONE backend connection for everybody
    Options.Listen = asio::ip::tcp::endpoint(asio::ip::address_v4::any(), 0);
    Options.Secret = "s3cret";
    auto TheRelay = Relay::bind(std::move(Options));
    TheRelay->start(Backend.port());
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const auto To = asio::ip::make_address("127.0.0.1");
    RawConnection A(To, Port, asio::ip::make_address("127.0.0.1"));
    std::unique_ptr<RawConnection> B;
    try
    {
        B = std::make_unique<RawConnection>(To, Port, asio::ip::make_address("127.0.0.2"));
    }
    catch (const boost::system::system_error &Error)
    {
        GTEST_SKIP() << "no second loopback address (127.0.0.2) on this machine: " << Error.what();
    }
    std::vector<std::string> Expected;
    bool Closed = false;
    for (int I = 0; I < 20; ++I)
    {
        RawConnection &Client = I % 2 == 0 ? A : *B;
        Expected.push_back(I % 2 == 0 ? "127.0.0.1" : "127.0.0.2");
        ASSERT_TRUE(Client.write(request("/r" + std::to_string(I))));
        ASSERT_EQ(rawStatus(Client.readResponse(3s, Closed)), 200) << I;
    }
    const auto Heads = Backend.heads();
    ASSERT_EQ(Heads.size(), Expected.size());
    for (std::size_t I = 0; I < Heads.size(); ++I)
    {
        std::size_t Count = 0;
        for (std::size_t At = Heads[I].find("X-DT-Peer:"); At != std::string::npos; At = Heads[I].find("X-DT-Peer:", At + 1))
            ++Count;
        EXPECT_EQ(Count, 1u) << Heads[I];
        EXPECT_NE(Heads[I].find("X-DT-Peer: s3cret " + Expected[I] + "\r\n"), std::string::npos) << I << ": " << Heads[I];
    }
    EXPECT_EQ(Backend.connections(), 1u) << "all of them went over the same backend connection";
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, TheIpv6PeerAddressIsTheOneInTheHeadOfAPooledConnection)
{
    FakeBackend Backend([](const std::string &, bool &) { return okAnswer("ok"); });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    Options.Listen = asio::ip::tcp::endpoint(asio::ip::address_v6::loopback(), 0);
    Options.Secret = "s3cret";
    std::unique_ptr<Relay> TheRelay;
    try
    {
        TheRelay = Relay::bind(std::move(Options));
    }
    catch (const ApiStartError &Error)
    {
        GTEST_SKIP() << "no IPv6 loopback: " << Error.what();
    }
    TheRelay->start(Backend.port());
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Client(asio::ip::address_v6::loopback(), Port, asio::ip::address_v6::loopback());
    bool Closed = false;
    for (int I = 0; I < 3; ++I)
    {
        ASSERT_TRUE(Client.write(request("/v6")));
        ASSERT_EQ(rawStatus(Client.readResponse(3s, Closed)), 200);
    }
    for (const std::string &Head : Backend.heads())
        EXPECT_NE(Head.find("X-DT-Peer: s3cret ::1\r\n"), std::string::npos) << Head;
    expectPoolAtRest(*TheRelay, 1);
}

// ---- through the real service ---------------------------------------------------------------------------------------------------

TEST(ApiRelay, TwoClientsThatNeverReadTheSwaggerBundleHoldNothingAndDoNotBlockAPoolOfTwo)
{
    // The bundle is a static asset: the relay writes it from memory, so a client that never reads it holds neither a pool slot nor
    // a backend connection nor a body copy.
    ApiServiceOptions Options = quickLimits();
    Options.BackendPoolSize = 2;
    Options.WriteTimeout = 4s;
    auto Api = startApi(std::move(Options));
    RawConnection Stuck1(Api->port(), 4096);
    RawConnection Stuck2(Api->port(), 4096);
    ASSERT_TRUE(Stuck1.write(request("/docs/swagger-ui/swagger-ui-bundle.js")));
    ASSERT_TRUE(Stuck2.write(request("/docs/swagger-ui/swagger-ui-bundle.js")));
    ASSERT_TRUE(eventually([&] { return Api->counters().RequestsInProgress == 2 && Api->counters().BackendLimited == 0; }))
        << "both are in the write of the bundle, the backend connection is already free";
    for (int I = 0; I < 5; ++I)
    {
        const auto Start = std::chrono::steady_clock::now();
        EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
        EXPECT_LT(std::chrono::steady_clock::now() - Start, Options.WriteTimeout / 2) << I << " (a pinned slot would wait for the WriteTimeout)";
    }
    EXPECT_EQ(Api->counters().BackendWaited, 0u);
    EXPECT_EQ(Api->counters().BackendBodyCopy, 0u) << "no body copy for a static asset";
    EXPECT_EQ(Api->counters().BackendBodyCopyRefused, 0u);
    EXPECT_EQ(Api->counters().BackendLimited, 0u);
    EXPECT_EQ(Api->counters().BackendConnectionsOpen, Api->counters().BackendIdle) << "every backend connection is idle";
    EXPECT_TRUE(eventually([&] { return Api->counters().ClosedWriteTimeout == 2; }, 12s));
    EXPECT_TRUE(eventually([&] { return Api->counters().BackendConnectionsOpen <= 2; }));
    EXPECT_EQ(get(Api->port(), "/nothing").Status, 404);
    expectPoolAtRest(*Api, 2);
}

TEST(ApiRelay, TwentyClientsFromOneAddressThatNeverReadTheSwaggerBundleChangeNothingForAnybody)
{
    // The bundle (1.4 MB) is a static asset, served by the relay from memory: twenty clients from one address that never read it
    // take no body copy, are refused nothing, hold no backend connection and cannot make the API unavailable. (Before, the
    // bundle was a body copy and these twenty ran into the caps; the caps for LONG JSON answers are tested with a fake backend,
    // `TwentyClientsFromOneAddressThatNeverReadLongJsonAnswers...`.)
    ApiServiceOptions Options = quickLimits();
    Options.BackendPoolSize = 4;
    Options.WriteTimeout = 30s; // (the stalled writes are alive for the whole test: timing cannot invalidate the assertions)
    auto Api = startApi(Options);
    const std::uint16_t Port = Api->port();
    const ApiService &Service = *Api;
    std::atomic<bool> Sampling{true};
    std::atomic<std::size_t> MostCopies{0};
    std::thread Sampler([&] {
        while (Sampling.load())
        {
            const std::size_t Now = Service.counters().BackendBodyCopy;
            std::size_t Seen = MostCopies.load();
            while (Now > Seen && !MostCopies.compare_exchange_weak(Seen, Now))
            {
            }
            std::this_thread::sleep_for(2ms);
        }
    });
    struct StopSampler // (a failed ASSERT must not leave the thread joinable)
    {
        std::atomic<bool> &Flag;
        std::thread &Thread;
        ~StopSampler()
        {
            Flag = false;
            if (Thread.joinable())
                Thread.join();
        }
    } Stopper{Sampling, Sampler};
    std::vector<std::unique_ptr<RawConnection>> Stuck;
    for (int I = 0; I < 20; ++I)
    {
        Stuck.push_back(std::make_unique<RawConnection>(Port, 4096));
        ASSERT_TRUE(Stuck.back()->write(request("/docs/swagger-ui/swagger-ui-bundle.js")));
    }
    // all twenty are in the write of the bundle (a request in progress each) and none holds the backend
    ASSERT_TRUE(eventually([&] { return Service.counters().RequestsInProgress == 20 && Service.counters().BackendLimited == 0; }, 20s))
        << Service.counters().RequestsInProgress;
    const std::uint64_t WaitedBefore = Service.counters().BackendWaited; // (the twenty requests queued for the 4 connections for their heads)
    // 20 small requests, from new connections and from one kept connection, while the twenty are stalled
    const auto Bound = Options.WriteTimeout / 4;
    std::chrono::milliseconds Slowest{0};
    RawConnection Another(Port);
    for (int I = 0; I < 20; ++I)
    {
        const auto Start = std::chrono::steady_clock::now();
        if (I % 2 == 0)
        {
            EXPECT_EQ(get(Port, "/nothing").Status, 404) << I;
        }
        else
        {
            bool Closed = false;
            ASSERT_TRUE(Another.write(request("/nothing")));
            EXPECT_EQ(rawStatus(Another.readResponse(Options.WriteTimeout, Closed)), 404) << I;
        }
        const auto Took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - Start);
        Slowest = std::max(Slowest, Took);
        EXPECT_LT(Took, Bound) << "request " << I << " waited (bound " << Bound.count() << " ms)";
    }
    // the docs of another client are served in full, too
    const Reply Spec = get(Port, "/openapi.yaml");
    EXPECT_EQ(Spec.Status, 200);
    EXPECT_TRUE(Spec.Body == embeddedApiDoc("openapi.yaml"));
    const ApiServiceCounters C = Service.counters();
    EXPECT_EQ(C.BackendWaited, WaitedBefore) << "nobody waited for a connection while the twenty were stalled";
    EXPECT_EQ(C.BackendWaiting, 0u);
    EXPECT_EQ(C.BackendLimited, 0u) << "no pool slot is held by a client that does not read";
    EXPECT_EQ(C.BackendBodyCopy, 0u) << "the bundle takes no body copy";
    EXPECT_EQ(C.BackendBodyCopyAddresses, 0u);
    EXPECT_EQ(C.BackendBodyCopyRefused, 0u) << "nobody was refused anything";
    EXPECT_EQ(C.BackendTimeouts, 0u);
    EXPECT_EQ(C.RequestsInProgress, 20u) << "the twenty are still stalled (otherwise this test proves nothing)";
    EXPECT_EQ(C.StaticServed, 1u) << "only /openapi.yaml; the bundles are not complete";
    EXPECT_EQ(C.ClosedWriteTimeout, 0u);
    Sampling = false;
    Sampler.join();
    EXPECT_EQ(MostCopies.load(), 0u) << "the gauge of body copies was never above 0";
    RecordProperty("SlowestSmallRequestMs", static_cast<int>(Slowest.count()));
    std::cout << "slowest of 20 small requests while 20 clients of one address stalled on the bundle: " << Slowest.count() << " ms\n";
    Stuck.clear(); // (the stalled writes end with their clients)
    EXPECT_EQ(get(Port, "/nothing").Status, 404);
    expectPoolAtRest(*Api, 4);
}

TEST(ApiRelay, ClientsThatGiveUpMidwayAreNoTroubleForTheRelayOrTheHttpServer)
{
    // (the bundle is written by the relay itself; the same clients against a LONG JSON answer, a body copy, are in
    // `ApiRelayOnItsOwn.ClientsThatGiveUpMidwayInALongBodyCopyAreNoTroubleAndTheirAddressIsFreeAgain`)
    ApiServiceOptions Options;
    Options.WriteTimeout = 5s;
    Options.MaxBodyCopiesPerIp = 0; // no per-address cap (what the test is about: clients that give up, not the cap)
    auto Api = startApi(std::move(Options));
    const std::uint16_t Port = Api->port();
    constexpr int Threads = 3;
    constexpr int PerThread = 100; // 300 in all: half close right after the head (FIN), half abort in the middle of the body (RST)
    std::vector<std::thread> Clients;
    for (int T = 0; T < Threads; ++T)
        Clients.emplace_back([&, T] {
            for (int I = 0; I < PerThread; ++I)
            {
                try
                {
                    RawConnection Connection(Port);
                    if (!Connection.write(request("/docs/swagger-ui/swagger-ui-bundle.js")))
                        continue;
                    if ((I + T) % 2 == 0)
                        continue; // closes right after the head (the destructor)
                    bool Closed = false;
                    std::this_thread::sleep_for(15ms);
                    (void)Connection.readSome(8192, Closed); // takes a little of the body ...
                    Connection.abort();                  // ... and resets
                }
                catch (...)
                {
                }
            }
        });
    for (auto &Client : Clients)
        Client.join();
    ASSERT_TRUE(eventually([&] { return Api->counters().ConnectionsOpen == 0 && Api->counters().BackendBodyCopy == 0; }, 20s))
        << "open " << Api->counters().ConnectionsOpen << " in body copy " << Api->counters().BackendBodyCopy;
    EXPECT_TRUE(eventually([&] { return Api->counters().InFlight == 0; }));
    EXPECT_LE(Api->counters().BackendConnectionsOpen, 64u);
    EXPECT_EQ(Api->counters().BadGateways, 0u);
    EXPECT_EQ(Api->counters().BackendTimeouts, 0u);
#ifdef _WIN32
    const auto Cpu = [] {
        FILETIME Create, Exit, Kernel, User;
        GetProcessTimes(GetCurrentProcess(), &Create, &Exit, &Kernel, &User);
        const auto Ticks = [](const FILETIME &T) { return (static_cast<std::uint64_t>(T.dwHighDateTime) << 32) | T.dwLowDateTime; };
        return (Ticks(Kernel) + Ticks(User)) / 10'000; // ms
    };
    const std::uint64_t Before = Cpu();
    std::this_thread::sleep_for(1s);
    EXPECT_LT(Cpu() - Before, 300u) << "the process is idle after the aborted clients (no spinning on a half-dead connection)";
#endif
    // normal requests are answered promptly
    std::chrono::milliseconds Slowest{0};
    for (int I = 0; I < 50; ++I)
    {
        const auto Start = std::chrono::steady_clock::now();
        EXPECT_EQ(get(Port, "/nothing").Status, 404) << I;
        Slowest = std::max(Slowest, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - Start));
    }
    EXPECT_LT(Slowest, Options.WriteTimeout / 2) << "(derived from the option, not a fixed second: a loaded machine must not trip it)";
    const Reply Bundle = get(Port, "/docs/swagger-ui/swagger-ui-bundle.js");
    EXPECT_EQ(Bundle.Status, 200);
    EXPECT_GT(Bundle.Body.size(), 1000u * 1000u) << "a complete bundle after all the aborted ones";
    RecordProperty("SlowestNormalRequestMs", static_cast<int>(Slowest.count()));
    std::cout << "slowest of 50 normal requests after the aborted clients: " << Slowest.count() << " ms\n";
    expectPoolAtRest(*Api);
}

TEST(ApiRelay, AbandonedJobsAreSkippedAndTheFullQueueStillAnswers503)
{
    // one worker, held by a request that waits in the authenticator; a queue of one. The relay gives up on both requests
    // (504) and discards their connections: the second job stays in the queue, its connection is gone
    auto Gate = std::make_shared<GatedAuthenticator>();
    ApiServiceOptions Options;
    Options.Authenticator = Gate;
    Options.Throttle = LoginThrottle::create(ThrottleConfig{});
    Options.WorkerThreads = 1;
    Options.MaxQueuedRequests = 1;
    Options.BackendResponseTimeout = 600ms;
    Options.RequestTimeout = 60s;
    Options.IdleTimeout = 60s;
    auto Api = startApi(std::move(Options));
    const std::string Credentials = "Authorization: " + basic("admin", "pw") + "\r\n";
    RawConnection First(Api->port());
    ASSERT_TRUE(First.write(request("/projects", Credentials)));
    ASSERT_TRUE(requestIsInWorker(*Api));
    RawConnection Second(Api->port());
    ASSERT_TRUE(Second.write(request("/projects", Credentials)));
    ASSERT_TRUE(eventually([&] { return Api->counters().Queued == 1; }));
    bool Closed = false;
    EXPECT_EQ(rawStatus(First.read(5s, Closed)), 504);
    EXPECT_EQ(rawStatus(Second.read(5s, Closed)), 504);
    EXPECT_EQ(Api->counters().Queued, 1u) << "the abandoned job is still queued";
    // the relay has replacement connections, but the queue bound of the workers still says 503 to new requests, at once
    const auto Start = std::chrono::steady_clock::now();
    RawConnection Third(Api->port());
    ASSERT_TRUE(Third.write(request("/projects", Credentials)));
    const std::string Refused = Third.read(2s, Closed);
    EXPECT_EQ(rawStatus(Refused), 503) << Refused; // (a wait that ended in a timeout would be a 504)
    EXPECT_NE(rawBody(Refused).find("overloaded"), std::string::npos) << Refused;
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 2 * Options.BackendResponseTimeout) << "refused at once, not after a wait";
    EXPECT_EQ(Api->counters().RejectedOverloaded, 1u);
    // the worker gets free: the abandoned job is skipped without a login check or a query. (A job is abandoned when it starts
    // more than `BackendResponseTimeout` after its request ARRIVED; the relay's deadline started a little before the arrival,
    // so the test lets some more time pass than the 504 took.)
    std::this_thread::sleep_for(Options.BackendResponseTimeout / 2);
    Gate->release();
    EXPECT_TRUE(eventually([&] { return Api->counters().InFlight == 0; }, 8s));
    EXPECT_EQ(Api->counters().JobsSkippedAbandoned, 1u);
    expectPoolAtRest(*Api);
}

// ---- the transitions of the pool state machine --------------------------------------------------------------------------------------
//
// These tests hold the I/O thread of the relay in `BeforeReleaseHookForTests` (the moment a complete small answer is in memory and
// the fate of its backend connection is decided) so that the order of what happens next does not depend on the scheduler.

namespace
{
    /** Waits until `Flag` is set (at most 10 s). */
    bool waitFlag(const std::atomic<bool> &Flag)
    {
        return waitUntil([&] { return Flag.load(); }, 10s);
    }

    std::vector<std::string> targetsOf(const std::vector<std::string> &Heads)
    {
        std::vector<std::string> Result;
        for (const std::string &Head : Heads)
        {
            const std::size_t Start = Head.find(' ') + 1;
            Result.push_back(Head.substr(Start, Head.find(' ', Start) - Start));
        }
        return Result;
    }
}

// What this test guards: that a waiter whose time has run out takes nothing. The relay has TWO places that check it (the waker in
// takeWaiter(), and the waiter itself after it was handed something, in borrowBackend()). This test removes the guard only if BOTH
// checks are removed: with one of them left the other still keeps the expired request from taking the connection (it is then
// passed on by the surviving check), so the test cannot fail for the removal of one check alone. (The README says the same.)
TEST(ApiRelayOnItsOwn, AnExpiredWaiterTakesNeitherTheFreedConnectionNorTheSlotAndTheNextWaiterGetsIt)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.rfind("GET /a ", 0) == 0)
            while (!Release.load())
                std::this_thread::sleep_for(5ms);
        return okAnswer("ok");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    Options.BackendResponseTimeout = 30s;
    // the holder and the second waiter have 30 s, the first waiter only 1.5 s
    Options.ResponseTimeoutForTests = [](const std::string &Target) { return Target == "/w1" ? 1500ms : 30000ms; };
    // the I/O thread is held for longer than that when the holder's answer is complete: the timer of /w1 cannot run (it would
    // end the wait on its own), so the waker itself meets a waiter whose time has run out
    Options.BeforeReleaseHookForTests = [](const std::string &Target) {
        if (Target == "/a")
            std::this_thread::sleep_for(2000ms);
    };
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Holder(Port), W1(Port), W2(Port);
    ASSERT_TRUE(Holder.write(request("/a")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendLimited == 1 && TheRelay->counters().Busy == 1; }));
    ASSERT_TRUE(W1.write(request("/w1")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 1; }));
    ASSERT_TRUE(W2.write(request("/w2")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 2; }));
    Release = true;
    bool Closed = false;
    EXPECT_EQ(rawStatus(Holder.readResponse(10s, Closed)), 200);
    const std::string Late = W1.read(10s, Closed);
    EXPECT_EQ(rawStatus(Late), 504) << Late;
    EXPECT_EQ(rawStatus(W2.readResponse(10s, Closed)), 200) << "the connection went to the next waiter";
    EXPECT_EQ(targetsOf(Backend.heads()), (std::vector<std::string>{"/a", "/w2"})) << "the expired request never reached the HTTP server";
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 1u);
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened, 1u) << "no connection was wasted on the expired waiter";
    EXPECT_EQ(TheRelay->counters().BackendConnectionsDiscarded, 0u);
    EXPECT_EQ(TheRelay->counters().BackendFailures, 0u);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, AHandedConnectionThatIsNoLongerQuietIsReplacedInTheSameSlot)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.rfind("GET /a ", 0) == 0)
            while (!Release.load())
                std::this_thread::sleep_for(5ms);
        return okAnswer("ok");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    // the connection is judged clean at the release; then the HTTP server closes it, before the waiter looks at it
    Options.BeforeReleaseHookForTests = [&](const std::string &Target) {
        if (Target == "/a")
        {
            Backend.closeAllConnections();
            std::this_thread::sleep_for(300ms); // (the FIN is here)
        }
    };
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Holder(Port), Waiter(Port);
    ASSERT_TRUE(Holder.write(request("/a")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendLimited == 1 && TheRelay->counters().Busy == 1; }));
    ASSERT_TRUE(Waiter.write(request("/w")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 1; }));
    Release = true;
    bool Closed = false;
    EXPECT_EQ(rawStatus(Holder.readResponse(10s, Closed)), 200);
    const std::string Answer = Waiter.readResponse(10s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200) << "the waiter is still answered: " << Answer;
    EXPECT_EQ(targetsOf(Backend.heads()), (std::vector<std::string>{"/a", "/w"}));
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened, 2u) << "a new connection in the slot of the dead one";
    EXPECT_EQ(TheRelay->counters().BackendConnectionsDiscarded, 1u);
    EXPECT_EQ(TheRelay->counters().BackendOpenPeak, 1u) << "no extra slot was used";
    EXPECT_EQ(TheRelay->counters().BackendFailures, 0u);
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 0u);
    expectPoolAtRest(*TheRelay, 1);
}

namespace
{
    /**
     * `stop()` while two waiters are queued and the first of them has just been given what the holder freed (a connection, or
     * with `DiscardAnswer` a slot) but has not run yet: stop() must return in time and not crash, and nothing leaks.
     */
    void stopWhileAWaiterIsGrantedAndOthersQueue(bool DiscardAnswer)
    {
        std::atomic<bool> Release{false};
        std::atomic<bool> InHook{false};
        std::atomic<bool> Proceed{false};
        FakeBackend Backend([&](const std::string &Head, bool &) {
            if (Head.rfind("GET /a ", 0) == 0)
            {
                while (!Release.load())
                    std::this_thread::sleep_for(5ms);
                if (DiscardAnswer)
                    return okAnswer("ok", "Connection: close\r\n"); // the relay does not keep this connection: its SLOT is handed on
            }
            return okAnswer("ok");
        });
        RelayOptions Options;
        Options.BackendPoolSize = 1;
        Options.BeforeReleaseHookForTests = [&](const std::string &Target) {
            if (Target != "/a")
                return;
            InHook = true;
            waitUntil([&] { return Proceed.load(); }, 5s);
        };
        auto TheRelay = startRelay(Backend.port(), Options);
        const std::uint16_t Port = TheRelay->localEndpoint().port();
        RawConnection Holder(Port), W1(Port), W2(Port);
        ASSERT_TRUE(Holder.write(request("/a", DiscardAnswer ? "" : "")));
        ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendLimited == 1 && TheRelay->counters().Busy == 1; }));
        ASSERT_TRUE(W1.write(request("/w1")));
        ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 1; }));
        ASSERT_TRUE(W2.write(request("/w2")));
        ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 2; }));
        Release = true;
        ASSERT_TRUE(waitFlag(InHook)) << "the holder's answer is complete";
        // stop() is called while the I/O thread is still in the hook: its request is queued before the grant is made
        std::chrono::steady_clock::duration Took{};
        std::thread Stopper([&] {
            const auto Start = std::chrono::steady_clock::now();
            TheRelay->stop();
            Took = std::chrono::steady_clock::now() - Start;
        });
        std::this_thread::sleep_for(150ms);
        Proceed = true;
        Stopper.join();
        EXPECT_LT(Took, 4s) << "stop() returned in time";
        EXPECT_EQ(TheRelay->counters().Open, 0u);
        EXPECT_EQ(TheRelay->counters().BackendOpen, 0u);
        EXPECT_EQ(TheRelay->counters().BackendLimited, 0u) << "no slot leaked";
        EXPECT_EQ(TheRelay->counters().BackendWaiting, 0u);
        bool Closed = false;
        (void)W1.read(3s, Closed);
        EXPECT_TRUE(Closed) << "the waiters' connections are closed";
        (void)W2.read(3s, Closed);
        EXPECT_TRUE(Closed);
        expectPoolAtRest(*TheRelay, 1);
    }
}

TEST(ApiRelayOnItsOwn, StopWhileAWaiterWasHandedAConnectionAndOthersQueueReturnsInTime)
{
    stopWhileAWaiterIsGrantedAndOthersQueue(false);
}

TEST(ApiRelayOnItsOwn, StopWhileAWaiterWasGrantedASlotAndOthersQueueReturnsInTime)
{
    stopWhileAWaiterIsGrantedAndOthersQueue(true);
}

TEST(ApiRelayOnItsOwn, TheRetryOfADeadKeptConnectionKeepsItsPlaceBeforeThoseThatCameLater)
{
    FakeBackend Backend([](const std::string &, bool &) { return okAnswer("ok"); });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection First(Port);
    bool Closed = false;
    ASSERT_TRUE(First.write(request("/first")));
    ASSERT_EQ(rawStatus(First.readResponse(5s, Closed)), 200); // the one connection is idle now (and was used)
    // the next head is reset after 700 ms: the request that took the connection (/r) meets a dead one, while two others queue
    Backend.dropNextHeadsOnKeptConnections(1, 700ms);
    RawConnection Retry(Port), W1(Port), W2(Port);
    ASSERT_TRUE(Retry.write(request("/r")));
    ASSERT_TRUE(eventually([&] { return Backend.dropped() == 1; }));
    ASSERT_TRUE(W1.write(request("/w1")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 1; }));
    ASSERT_TRUE(W2.write(request("/w2")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 2; }));
    EXPECT_EQ(rawStatus(Retry.readResponse(10s, Closed)), 200) << "the retried request is answered";
    EXPECT_EQ(rawStatus(W1.readResponse(10s, Closed)), 200);
    EXPECT_EQ(rawStatus(W2.readResponse(10s, Closed)), 200);
    EXPECT_EQ(targetsOf(Backend.heads()), (std::vector<std::string>{"/first", "/r", "/w1", "/w2"}))
        << "the retry stayed in its slot: it did not queue behind the requests that came later";
    EXPECT_EQ(TheRelay->counters().BackendFailures, 0u);
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 0u);
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened, 2u);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, ALongBodyThatEndsWhileThePoolIsFullClosesItsConnectionAndTheOpenCountStaysWithinThePoolPlusTheCopies)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.find(BIG_TARGET) != std::string::npos)
            return bigAnswer(3 * 1024 * 1024);
        while (!Release.load())
            std::this_thread::sleep_for(5ms);
        return okAnswer("held");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    Options.MaxBodyCopies = 2;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection A(Port), B(Port);
    ASSERT_TRUE(A.write(request(BIG_TARGET)));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendBodyCopy == 1 && TheRelay->counters().BackendLimited == 0; }))
        << "A is in its body copy, outside the limit";
    ASSERT_TRUE(B.write(request("/hold")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendLimited == 1; })) << "the pool is full";
    EXPECT_LE(TheRelay->counters().BackendOpen, 1u + 1u);
    bool Closed = false;
    const std::string Body = A.readResponse(20s, Closed); // A now reads everything: the body ends while the pool is full
    EXPECT_EQ(rawStatus(Body), 200);
    EXPECT_EQ(rawBody(Body).size(), 3u * 1024u * 1024u);
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendBodyCopy == 0; }));
    EXPECT_EQ(TheRelay->counters().BackendConnectionsDiscarded, 1u) << "no room for it in the pool: its connection was closed";
    EXPECT_EQ(TheRelay->counters().BackendOpen, 1u);
    EXPECT_LE(TheRelay->counters().BackendOpenPeak, Options.BackendPoolSize + Options.MaxBodyCopies);
    Release = true;
    EXPECT_EQ(rawStatus(B.readResponse(10s, Closed)), 200);
    EXPECT_LE(TheRelay->counters().BackendOpenPeak, 2u);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, ABackendThatDiesInTheMiddleOfALongBodyClosesTheClientConnection)
{
    FakeBackend Backend([](const std::string &Head, bool &Close) {
        if (Head.find(BIG_TARGET) != std::string::npos)
        {
            Close = true; // dies after the first MiB of 4
            return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(4 * 1024 * 1024) + "\r\n\r\n" + std::string(1024 * 1024, 'x');
        }
        return okAnswer("small");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 2;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Client(Port);
    ASSERT_TRUE(Client.write(request(BIG_TARGET)));
    bool Closed = false;
    const std::string Received = Client.read(10s, Closed);
    EXPECT_TRUE(Closed) << "the client connection is closed: the answer cannot be completed";
    EXPECT_LT(rawBody(Received).size(), 4u * 1024u * 1024u);
    EXPECT_TRUE(eventually([&] { return TheRelay->counters().BackendFailures == 1; }));
    EXPECT_EQ(TheRelay->counters().Forwarded, 0u);
    // the relay goes on
    RawConnection Next(Port);
    ASSERT_TRUE(Next.write(request("/small")));
    EXPECT_EQ(rawBody(Next.readResponse(5s, Closed)), "small");
    expectPoolAtRest(*TheRelay, 2);
}

TEST(ApiRelayOnItsOwn, ASmallBodyThatNeverCompletesIsA504AndTheSlotComesBack)
{
    FakeBackend Backend([](const std::string &Head, bool &) {
        if (Head.find("GET /half ") == 0)
            return std::string("HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\nonly ten b"); // and silence, the connection stays open
        return okAnswer("fine");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    Options.BackendResponseTimeout = 600ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Client(Port);
    ASSERT_TRUE(Client.write(request("/half")));
    bool Closed = false;
    const std::string Answer = Client.read(10s, Closed);
    EXPECT_EQ(rawStatus(Answer), 504) << Answer;
    EXPECT_EQ(Answer.find("only ten b"), std::string::npos) << "nothing of the incomplete answer reached the client";
    EXPECT_TRUE(Closed || Client.waitClosed(3s));
    EXPECT_EQ(TheRelay->counters().BackendTimeouts, 1u);
    EXPECT_EQ(TheRelay->counters().Forwarded, 0u);
    // the slot is back: the next request is served at once (a pool of one)
    RawConnection Next(Port);
    ASSERT_TRUE(Next.write(request("/ok")));
    EXPECT_EQ(rawBody(Next.readResponse(5s, Closed)), "fine");
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, ANewcomerThatArrivesDuringAHandOverCannotOvertakeTheWaiter)
{
    std::atomic<bool> Release{false};
    std::atomic<bool> InHook{false};
    std::atomic<bool> NewcomerSent{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.rfind("GET /a ", 0) == 0)
            while (!Release.load())
                std::this_thread::sleep_for(5ms);
        return okAnswer("ok");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    // The I/O thread is held when the holder's answer is complete. The newcomer's request reaches the relay's socket meanwhile, so
    // its read is ready before the wake-up of the waiter that the release causes: the newcomer is the first to run.
    Options.BeforeReleaseHookForTests = [&](const std::string &Target) {
        if (Target != "/a")
            return;
        InHook = true;
        waitUntil([&] { return NewcomerSent.load(); }, 5s);
        std::this_thread::sleep_for(200ms);
    };
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Holder(Port), Waiter(Port), Newcomer(Port); // (connected and idle: the head arrives in one write)
    ASSERT_TRUE(Holder.write(request("/a")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendLimited == 1 && TheRelay->counters().Busy == 1; }));
    ASSERT_TRUE(Waiter.write(request("/w")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendWaited == 1; }));
    Release = true;
    ASSERT_TRUE(waitFlag(InHook));
    ASSERT_TRUE(Newcomer.write(request("/n")));
    NewcomerSent = true;
    bool Closed = false;
    EXPECT_EQ(rawStatus(Holder.readResponse(10s, Closed)), 200);
    EXPECT_EQ(rawStatus(Waiter.readResponse(10s, Closed)), 200);
    EXPECT_EQ(rawStatus(Newcomer.readResponse(10s, Closed)), 200);
    EXPECT_EQ(targetsOf(Backend.heads()), (std::vector<std::string>{"/a", "/w", "/n"}))
        << "the waiter that was there first is served before the newcomer";
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened, 1u);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, WithNoWaitingAllowedARequestThatFindsThePoolBusyIsRefusedAtOnce)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend([&](const std::string &Head, bool &) {
        if (Head.rfind("GET /a ", 0) == 0)
            while (!Release.load())
                std::this_thread::sleep_for(5ms);
        return okAnswer("ok");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    Options.MaxWaitingRequests = 0; // 0: never wait
    Options.BackendResponseTimeout = 10s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    RawConnection Holder(Port), Other(Port);
    ASSERT_TRUE(Holder.write(request("/a")));
    ASSERT_TRUE(eventually([&] { return TheRelay->counters().BackendLimited == 1; }));
    ASSERT_TRUE(Other.write(request("/b")));
    bool Closed = false;
    const std::string Answer = Other.read(Options.BackendResponseTimeout, Closed);
    EXPECT_EQ(rawStatus(Answer), 503) << Answer;
    EXPECT_EQ(TheRelay->counters().RejectedWaitQueue, 1u);
    EXPECT_EQ(TheRelay->counters().BackendWaited, 0u);
    Release = true;
    EXPECT_EQ(rawStatus(Holder.readResponse(5s, Closed)), 200);
    expectPoolAtRest(*TheRelay, 1);
}

// ---- the cap of body copies (what Drogon holds for clients that never read a long answer) ----------------------------------------------

/** The 503 that a long answer over a cap gets: JSON error, `Retry-After`, the connection is closed (and the answer is complete). */
static void expectBusyRefusal(RawConnection &Client, std::chrono::milliseconds Limit)
{
    bool Closed = false;
    const std::string Answer = Client.read(Limit, Closed);
    EXPECT_EQ(rawStatus(Answer), 503) << Answer.substr(0, 300);
    EXPECT_NE(Answer.find("Retry-After: 1\r\n"), std::string::npos) << Answer.substr(0, 300);
    EXPECT_NE(Answer.find("Connection: close\r\n"), std::string::npos);
    EXPECT_EQ(rawBody(Answer), "{\"error\":\"the REST API is busy with large answers, try again\"}");
    EXPECT_TRUE(Closed || Client.waitClosed(5s)) << "the client connection is closed after the refusal";
}

TEST(ApiRelayOnItsOwn, ALongAnswerOverTheGlobalCapIsRefusedWith503AndItsSlotIsFreeAtOnce)
{
    FakeBackend Backend(bigOrSmall());
    RelayOptions Options;
    Options.BackendPoolSize = 4;
    Options.MaxBodyCopies = 2;
    Options.MaxBodyCopiesPerIp = 0; // (everybody is 127.0.0.1 here)
    Options.WriteTimeout = 4s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    RawConnection Stuck1(Port), Stuck2(Port);
    ASSERT_TRUE(Stuck1.write(request(BIG_TARGET)));
    ASSERT_TRUE(Stuck2.write(request(BIG_TARGET)));
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy == 2; })) << "the two copies the cap allows";
    // three more long answers: refused, not streamed, no slot kept
    for (int I = 0; I < 3; ++I)
    {
        RawConnection Over(Port);
        ASSERT_TRUE(Over.write(request(BIG_TARGET)));
        expectBusyRefusal(Over, Options.WriteTimeout);
    }
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 3u);
    EXPECT_EQ(C.BackendBodyCopy.load(), 2u) << "at most MaxBodyCopies copies outside the limit";
    EXPECT_EQ(C.BackendLimited.load(), 0u) << "the slots of the refused answers are free: nothing is pinned";
    EXPECT_EQ(C.BackendConnectionsDiscarded.load(), 3u) << "the backend connection of a refused answer is discarded";
    EXPECT_EQ(C.Forwarded.load(), 0u);
    // another client is answered at once while both copies are still stalled
    for (int I = 0; I < 5; ++I)
        expectThirdClientServedAtOnce(Port, Options.WriteTimeout);
    EXPECT_EQ(C.BackendWaited.load(), 0u);
    EXPECT_EQ(C.BackendBodyCopy.load(), 2u) << "the two are still stalled";
    EXPECT_LE(C.BackendOpenPeak.load(), Options.BackendPoolSize + Options.MaxBodyCopies);
    // WriteTimeout ends the two stalled copies, everything comes back
    EXPECT_TRUE(eventually([&] { return C.ClosedWriteTimeout.load() == 2; }, 12s)) << C.ClosedWriteTimeout.load();
    expectPoolAtRest(*TheRelay, 4);
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 3u);
}

TEST(ApiRelayOnItsOwn, WithNoBodyCopiesAllowedEveryLongAnswerIsRefusedAndSmallOnesAreNot)
{
    FakeBackend Backend(bigOrSmall());
    RelayOptions Options;
    Options.BackendPoolSize = 2;
    Options.MaxBodyCopies = 0;
    Options.WriteTimeout = 3s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    for (int I = 0; I < 4; ++I) // more than the pool: nothing stays pinned
    {
        RawConnection Long(Port);
        ASSERT_TRUE(Long.write(request(BIG_TARGET)));
        expectBusyRefusal(Long, Options.WriteTimeout);
    }
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 4u);
    EXPECT_EQ(C.BackendBodyCopy.load(), 0u);
    EXPECT_EQ(C.BackendWaited.load(), 0u);
    RawConnection Small(Port);
    bool Closed = false;
    ASSERT_TRUE(Small.write(request("/small")));
    EXPECT_EQ(rawBody(Small.readResponse(3s, Closed)), "small");
    ASSERT_TRUE(Small.write(request("/small")));
    EXPECT_EQ(rawBody(Small.readResponse(3s, Closed)), "small") << "the connection of a small answer is kept";
    expectPoolAtRest(*TheRelay, 2);
}

TEST(ApiRelayOnItsOwn, TheCapOfBodyCopiesPerClientAddressRefusesTheOffendingAddressAndStreamsToAnother)
{
    FakeBackend Backend(bigOrSmall());
    RelayOptions Options;
    Options.BackendPoolSize = 8;
    Options.MaxBodyCopies = 16;
    Options.MaxBodyCopiesPerIp = 1;
    Options.WriteTimeout = 4s;
    Options.Listen = asio::ip::tcp::endpoint(asio::ip::address_v4::any(), 0);
    Options.Secret = "s3cret";
    auto TheRelay = Relay::bind(std::move(Options));
    TheRelay->start(Backend.port());
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const auto To = asio::ip::make_address("127.0.0.1");
    const RelayCounters &C = TheRelay->counters();
    RawConnection Stuck(To, Port, asio::ip::make_address("127.0.0.1"));
    ASSERT_TRUE(Stuck.write(request(BIG_TARGET)));
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 1; }));
    // the second long answer of the same address is refused
    {
        RawConnection Second(To, Port, asio::ip::make_address("127.0.0.1"));
        ASSERT_TRUE(Second.write(request(BIG_TARGET)));
        expectBusyRefusal(Second, Options.WriteTimeout);
    }
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 1u);
    EXPECT_EQ(C.BackendLimited.load(), 0u) << "no slot is kept";
    EXPECT_EQ(C.BackendBodyCopy.load(), 1u);
    // ANOTHER address still gets its long answer streamed (the copy of 127.0.0.1 is still stalled)
    std::unique_ptr<RawConnection> Other;
    try
    {
        Other = std::make_unique<RawConnection>(To, Port, asio::ip::make_address("127.0.0.2"));
    }
    catch (const boost::system::system_error &Error)
    {
        std::cout << "[  NOTE   ] no second loopback address (127.0.0.2) on this machine, the other-address half is skipped: " << Error.what() << "\n";
    }
    if (Other)
    {
        ASSERT_TRUE(Other->write(request(BIG_TARGET)));
        bool Closed = false;
        const std::string Answer = Other->readResponse(20s, Closed);
        EXPECT_EQ(rawStatus(Answer), 200) << Answer.substr(0, 200);
        EXPECT_EQ(rawBody(Answer).size(), 8u * 1024u * 1024u) << "the other address is streamed its long answer";
        EXPECT_EQ(C.BackendBodyCopyRefused.load(), 1u) << "only the offending address was refused";
    }
    EXPECT_TRUE(eventually([&] { return C.ClosedWriteTimeout.load() == 1; }, 12s));
    Other.reset();
    expectPoolAtRest(*TheRelay, 8);
}

TEST(ApiRelayOnItsOwn, BehindAProxyOnlyTheGlobalCapOfBodyCopiesApplies)
{
    FakeBackend Backend(bigOrSmall());
    RelayOptions Options;
    Options.BackendPoolSize = 8;
    Options.BehindProxy = true;
    Options.MaxBodyCopies = 3;
    Options.MaxBodyCopiesPerIp = 1; // (not applied: every connection comes from the proxy)
    Options.WriteTimeout = 3s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    std::vector<std::unique_ptr<RawConnection>> Stuck;
    for (int I = 0; I < 3; ++I)
    {
        Stuck.push_back(std::make_unique<RawConnection>(Port));
        ASSERT_TRUE(Stuck.back()->write(request(BIG_TARGET)));
    }
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 3; })) << "three copies from one address: the per-address cap is off";
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 0u);
    RawConnection Fourth(Port);
    ASSERT_TRUE(Fourth.write(request(BIG_TARGET)));
    expectBusyRefusal(Fourth, Options.WriteTimeout);
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 1u) << "the global cap still holds";
    EXPECT_EQ(C.BackendLimited.load(), 0u);
    EXPECT_TRUE(eventually([&] { return C.ClosedWriteTimeout.load() == 3; }, 12s));
    Stuck.clear();
    expectPoolAtRest(*TheRelay, 8);
}

// ---- static assets through the relay, against a fake HTTP server -------------------------------------------------------------------------
//
// The router answers a docs file with an EMPTY 200 and `X-DT-Static: <file>`; the relay (and only it, and only on the answer of its own
// backend connection) writes the file from the embedded bytes. The fake backend plays the router here.

namespace
{
    struct StaticFile
    {
        const char *Key;
        const char *ContentType;
    };

    const StaticFile STATIC_FILES[] = {
        {"index.html", "text/html; charset=utf-8"},
        {"swagger-ui/swagger-ui.css", "text/css; charset=utf-8"},
        {"swagger-ui/swagger-ui-bundle.js", "text/javascript; charset=utf-8"},
        {"openapi.yaml", "application/yaml"},
    };

    /** What the router's answer for a docs file looks like on the wire: lower case names, as Drogon writes them. */
    std::string staticMarker(const std::string &Key, const std::string &Type)
    {
        return "HTTP/1.1 200 OK\r\ncontent-length: 0\r\nx-dt-static: " + Key + "\r\ncontent-type: " + Type + "\r\n\r\n";
    }

    /** `/sz/<bytes>`: an answer of that many bytes; `/static/<n>`: the n-th docs file; `/hold`: waits for `Release`; anything else: "small". */
    FakeBackend::Responder sizedResponder(std::atomic<bool> &Release)
    {
        return [&Release](const std::string &Head, bool &) {
            const std::size_t Start = Head.find(' ') + 1;
            const std::string Target = Head.substr(Start, Head.find(' ', Start) - Start);
            if (Target.rfind("/sz/", 0) == 0)
                return okAnswer(std::string(static_cast<std::size_t>(std::stoull(Target.substr(4))), 'j'));
            if (Target.rfind("/static/", 0) == 0)
            {
                const StaticFile &File = STATIC_FILES[std::stoul(Target.substr(8))];
                return staticMarker(File.Key, File.ContentType);
            }
            if (Target == "/hold")
            {
                while (!Release.load())
                    std::this_thread::sleep_for(5ms);
                return okAnswer("held");
            }
            return okAnswer("small");
        };
    }

    /** A client that can take almost nothing (small receive buffer): its writes stall quickly. */
    std::unique_ptr<RawConnection> slowClient(std::uint16_t Port, const std::string &Bytes)
    {
        auto Client = std::make_unique<RawConnection>(Port, 4096);
        EXPECT_TRUE(Client->write(Bytes));
        return Client;
    }

    /** How many of the clients were sent an answer with `Status` (reads 64 bytes of each at most: a stalled copy stays stalled). */
    std::size_t statusCount(std::vector<std::unique_ptr<RawConnection>> &Clients, int Status)
    {
        std::size_t Count = 0;
        for (auto &Client : Clients)
        {
            std::string Bytes;
            bool Closed = false;
            for (const auto End = std::chrono::steady_clock::now() + 2s; Bytes.size() < 12 && !Closed && std::chrono::steady_clock::now() < End;)
            {
                Bytes += Client->readSome(64, Closed);
                std::this_thread::sleep_for(5ms);
            }
            if (rawStatus(Bytes) == Status)
                ++Count;
        }
        return Count;
    }

    RelayOptions stalledClientsOptions()
    {
        RelayOptions Options;
        Options.ClientSendBufferForTests = 0; // (a write completes when the client has taken the data: a stalled reader stalls it)
        Options.WriteTimeout = 30s;
        return Options;
    }
}

TEST(ApiRelayOnItsOwn, AStaticAssetIsWrittenByTheRelayFromTheEmbeddedBytesWithTheHeadersOfTheFileForGetAndHead)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options;
    Options.BackendPoolSize = 1;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    RawConnection Client(Port);
    std::uint64_t Served = 0, Bytes = 0;
    for (std::size_t I = 0; I < std::size(STATIC_FILES); ++I)
    {
        const StaticFile &File = STATIC_FILES[I];
        const std::string_view Data = embeddedApiDoc(File.Key);
        bool Closed = false;
        ASSERT_TRUE(Client.write(request("/static/" + std::to_string(I))));
        const std::string Got = Client.readResponse(10s, Closed);
        EXPECT_EQ(Got.substr(0, Got.find("\r\n\r\n")),
                  "HTTP/1.1 200 OK\r\ncontent-length: " + std::to_string(Data.size()) + "\r\ncontent-type: " + File.ContentType)
            << File.Key << ": the head of the backend with the length of the FILE, and the private header gone";
        EXPECT_TRUE(rawBody(Got) == Data) << File.Key;
        EXPECT_FALSE(Closed) << "the client connection is kept";
        ++Served;
        Bytes += Data.size();
        // HEAD: the same head, no body, the connection is usable afterwards
        ASSERT_TRUE(Client.write(request("/static/" + std::to_string(I), "", "HEAD")));
        std::string Head;
        for (const auto End = std::chrono::steady_clock::now() + 5s; Head.find("\r\n\r\n") == std::string::npos && std::chrono::steady_clock::now() < End;)
            Head += Client.read(50ms, Closed);
        EXPECT_EQ(Head, Got.substr(0, Got.find("\r\n\r\n") + 4)) << "HEAD: exactly the head of the GET, nothing after it";
        ++Served;
    }
    EXPECT_TRUE(eventually([&] { return C.StaticServed.load() == Served && C.Forwarded.load() == Served; })) << C.StaticServed.load();
    EXPECT_EQ(C.StaticBytes.load(), Bytes) << "bytes of the GET answers";
    EXPECT_EQ(C.BackendBodyCopy.load(), 0u) << "a static asset never takes a body copy";
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 0u);
    EXPECT_EQ(C.BackendBodyCopyAddresses.load(), 0u);
    EXPECT_EQ(C.BadGateways.load(), 0u);
    EXPECT_EQ(C.BackendConnectionsOpened.load(), 1u) << "all of them over the one pooled connection: it went back to the pool each time";
    EXPECT_LE(C.PeakBufferedBytes.load(), 128u * 1024u) << "the 1.4 MB are written from the embedded bytes, not buffered";
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, AStaticAssetsBackendConnectionIsFreeBeforeTheClientWritesAndManyStalledClientsHoldNothing)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions();
    Options.BackendPoolSize = 1; // ONE backend connection
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    std::vector<std::unique_ptr<RawConnection>> Stuck;
    for (int I = 0; I < 20; ++I)
        Stuck.push_back(slowClient(Port, request("/static/2"))); // the 1.4 MB bundle, never read
    ASSERT_TRUE(eventually([&] { return C.Busy.load() == 20 && C.BackendLimited.load() == 0 && C.BackendIdle.load() == 1; }, 20s))
        << "busy " << C.Busy.load() << " limited " << C.BackendLimited.load() << " idle " << C.BackendIdle.load();
    EXPECT_EQ(C.BackendBodyCopy.load(), 0u);
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 0u);
    EXPECT_EQ(C.BackendOpen.load(), 1u) << "the one backend connection, idle, while twenty clients are in the write";
    EXPECT_EQ(C.StaticServed.load(), 0u) << "the twenty writes are stalled";
    const std::uint64_t WaitedBefore = C.BackendWaited.load(); // (the twenty requests queued for the one connection for their heads)
    // another client (another connection, same address): small answers, docs, and LONG JSON answers (body copies: capped, but
    // the twenty stalled static clients count nowhere) - every one is served at once
    const auto Start = std::chrono::steady_clock::now();
    for (int I = 0; I < 12; ++I)
    {
        RawConnection Other(Port);
        bool Closed = false;
        ASSERT_TRUE(Other.write(request(I % 3 == 0 ? "/sz/204800" : "/small", "Connection: close\r\n")));
        const std::string Answer = Other.readResponse(10s, Closed);
        EXPECT_EQ(rawStatus(Answer), 200) << I;
        EXPECT_EQ(rawBody(Answer).size(), I % 3 == 0 ? 204800u : 5u) << I;
    }
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 10s) << "(the pool was never held: nobody waited for a WriteTimeout of 30 s)";
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 0u) << "the twenty stalled static clients cost the long answers nothing";
    EXPECT_EQ(C.BackendWaited.load(), WaitedBefore) << "nobody had to wait for a connection while the twenty were stalled";
    EXPECT_EQ(C.Busy.load(), 20u);
    EXPECT_EQ(C.BackendOpen.load(), 1u);
    Stuck.clear();
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, ABackendAnswerWithAnUnusableStaticMarkerIsA502AndTheConnectionIsDiscarded)
{
    FakeBackend Backend([](const std::string &Head, bool &) {
        const std::size_t Start = Head.find(' ') + 1;
        const std::string Target = Head.substr(Start, Head.find(' ', Start) - Start);
        if (Target == "/unknown")
            return staticMarker("no/such/file", "text/plain");
        if (Target == "/empty-key")
            return staticMarker("", "text/plain");
        if (Target == "/twice")
            return std::string("HTTP/1.1 200 OK\r\ncontent-length: 0\r\nx-dt-static: index.html\r\nx-dt-static: openapi.yaml\r\n\r\n");
        if (Target == "/with-body")
            return std::string("HTTP/1.1 200 OK\r\ncontent-length: 5\r\nx-dt-static: index.html\r\n\r\nhello");
        if (Target == "/no-length")
            return std::string("HTTP/1.1 200 OK\r\nx-dt-static: index.html\r\n\r\n");
        if (Target == "/not-200")
            return std::string("HTTP/1.1 404 Not Found\r\ncontent-length: 0\r\nx-dt-static: index.html\r\n\r\n");
        return okAnswer("small");
    });
    RelayOptions Options;
    Options.BackendPoolSize = 2;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    std::uint64_t Expected = 0;
    for (const char *Target : {"/unknown", "/empty-key", "/twice", "/with-body", "/no-length", "/not-200"})
    {
        RawConnection Client(Port);
        ASSERT_TRUE(Client.write(request(Target)));
        bool Closed = false;
        const std::string Answer = Client.read(5s, Closed);
        EXPECT_EQ(rawStatus(Answer), 502) << Target << ": " << Answer;
        EXPECT_EQ(rawBody(Answer), "{\"error\":\"the HTTP server of the REST API sent an invalid answer\"}") << Target;
        EXPECT_EQ(Answer.find("x-dt-static"), std::string::npos) << Target;
        EXPECT_TRUE(Closed || Client.waitClosed(3s)) << Target << ": the client connection is closed";
        ++Expected;
        EXPECT_TRUE(eventually([&] { return C.BadGateways.load() == Expected; })) << Target;
    }
    EXPECT_EQ(C.StaticServed.load(), 0u);
    EXPECT_EQ(C.BackendFailures.load(), Expected);
    EXPECT_EQ(C.BackendConnectionsDiscarded.load(), Expected) << "the backend connection of such an answer is not kept";
    // the relay goes on
    RawConnection Next(Port);
    ASSERT_TRUE(Next.write(request("/small")));
    bool Closed = false;
    EXPECT_EQ(rawBody(Next.readResponse(5s, Closed)), "small");
    expectPoolAtRest(*TheRelay, 2);
}

TEST(ApiRelayOnItsOwn, AMarkerInARequestHeaderOfTheClientNeverReachesTheHttpServerAndChangesNothing)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    auto TheRelay = startRelay(Backend.port());
    RawConnection Client(TheRelay->localEndpoint().port());
    ASSERT_TRUE(Client.write(request("/small", "X-DT-Static: swagger-ui/swagger-ui.css\r\nx-dt-static: openapi.yaml\r\n")));
    bool Closed = false;
    const std::string Answer = Client.readResponse(5s, Closed);
    EXPECT_EQ(rawStatus(Answer), 200);
    EXPECT_EQ(rawBody(Answer), "small") << "not the file the header names";
    ASSERT_EQ(Backend.heads().size(), 1u);
    EXPECT_EQ(Backend.heads()[0].find("tatic"), std::string::npos) << Backend.heads()[0];
    EXPECT_EQ(TheRelay->counters().StaticServed.load(), 0u);
    expectPoolAtRest(*TheRelay, 64);
}

// ---- the caps of body copies for long JSON answers, sized for real traffic -----------------------------------------------------------------

TEST(ApiRelayOnItsOwn, TheDefaultCapsAreSizedForRealTraffic)
{
    const RelayOptions R;
    EXPECT_EQ(R.MaxBodyCopies, 64u);
    EXPECT_EQ(R.MaxBodyCopiesPerIp, 8u);
    EXPECT_EQ(R.BackendPoolSize, 64u);
    EXPECT_EQ(R.WriteStallTimeout, 10s);
    EXPECT_EQ(R.WriteTimeout, 60s);
    const ApiServiceOptions A;
    EXPECT_EQ(A.MaxBodyCopies, 64u);
    EXPECT_EQ(A.MaxBodyCopiesPerIp, 8u);
    EXPECT_EQ(A.WriteStallTimeout, 10s);
}

TEST(ApiRelayOnItsOwn, EightConcurrentLongAnswersFromOneAddressAreAllowedAndTheNinthIsRefused)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions(); // the default caps: 64 / 8
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    std::vector<std::unique_ptr<RawConnection>> Stuck;
    for (int I = 0; I < 8; ++I)
        Stuck.push_back(slowClient(Port, request("/sz/204800"))); // 200 KB, never read
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 8; }, 20s)) << C.BackendBodyCopy.load();
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 0u) << "eight from one address are allowed";
    EXPECT_EQ(C.BackendBodyCopyAddresses.load(), 1u) << "one address";
    RawConnection Ninth(Port);
    ASSERT_TRUE(Ninth.write(request("/sz/204800")));
    expectBusyRefusal(Ninth, 10s);
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 1u);
    EXPECT_EQ(C.BackendBodyCopy.load(), 8u);
    EXPECT_EQ(C.BackendLimited.load(), 0u) << "the refused answer keeps no slot";
    // the eight are still stalled: small answers, docs and a long answer of nobody else is possible only from another address (the
    // loopback range makes that testable elsewhere); small ones are served
    expectThirdClientServedAtOnce(Port, 30s);
    Stuck.clear();
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, TwentyClientsFromOneAddressThatNeverReadLongJsonAnswersAreCappedAndEverythingElseIsServed)
{
    // The analogue of the old swagger-bundle regression test, for the answers that still take body copies. A WriteTimeout of 30 s
    // keeps the stalled copies alive for the whole test: the assertions right after the 20 long requests are decided cannot be
    // invalidated by time.
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions();
    Options.BackendPoolSize = 4;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    std::vector<std::unique_ptr<RawConnection>> Stuck;
    for (int I = 0; I < 20; ++I)
        Stuck.push_back(slowClient(Port, request("/sz/204800")));
    // decided: a copy (the per-address cap 8) or a refusal
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() + C.BackendBodyCopyRefused.load() == 20; }, 20s))
        << C.BackendBodyCopy.load() << " copies, " << C.BackendBodyCopyRefused.load() << " refused";
    EXPECT_EQ(C.BackendBodyCopy.load(), 8u) << "the cap of one address";
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 12u) << "the rest, at once";
    EXPECT_EQ(C.BackendBodyCopyAddresses.load(), 1u);
    EXPECT_EQ(C.BackendLimited.load(), 0u) << "no pool slot is held";
    EXPECT_EQ(C.BackendWaiting.load(), 0u);
    EXPECT_EQ(statusCount(Stuck, 503), 12u) << "twelve of the twenty clients were told 503";
    EXPECT_EQ(C.ClosedWriteTimeout.load(), 0u) << "(none of the stalled writes has timed out yet: the assertions above are not about time)";
    // everything else is served promptly while the eight copies are stalled: small answers, the docs, from other connections
    for (int I = 0; I < 10; ++I)
        expectThirdClientServedAtOnce(Port, Options.WriteTimeout);
    for (const char *Target : {"/static/0", "/static/3"})
    {
        RawConnection Other(Port);
        bool Closed = false;
        ASSERT_TRUE(Other.write(request(Target, "Connection: close\r\n")));
        EXPECT_EQ(rawStatus(Other.readResponse(10s, Closed)), 200) << Target;
    }
    EXPECT_EQ(C.BackendBodyCopy.load(), 8u);
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 12u);
    Stuck.clear();
    expectPoolAtRest(*TheRelay, 4);
}

TEST(ApiRelayOnItsOwn, AnIpv6ClientIsCountedByItsSlash64Prefix)
{
    // the key of the per-address caps
    const auto Key = [](const char *Text) { return clientAddressKey(asio::ip::make_address(Text)); };
    EXPECT_EQ(Key("203.0.113.7"), "203.0.113.7");
    EXPECT_EQ(Key("::ffff:203.0.113.7"), "203.0.113.7") << "IPv4-mapped: the full IPv4 address";
    EXPECT_EQ(Key("2001:db8:1:2:3:4:5:6"), "2001:db8:1:2::/64");
    EXPECT_EQ(Key("2001:db8:1:2:ffff:ffff:ffff:ffff"), Key("2001:db8:1:2::1")) << "the same /64: the same key";
    EXPECT_NE(Key("2001:db8:1:3::1"), Key("2001:db8:1:2::1")) << "another /64";
    EXPECT_NE(Key("2001:db8:2:2::1"), Key("2001:db8:1:2::1"));
    EXPECT_EQ(Key("::1"), "::/64") << "the loopback address is in the all-zero /64";
    EXPECT_EQ(Key("fe80::1%12"), Key("fe80::abcd")) << "the scope id is not part of the key";
    EXPECT_NE(Key("203.0.113.7"), Key("203.0.113.8")) << "IPv4: every address on its own";
    asio::ip::address_v6 Scoped = asio::ip::make_address_v6("fe80::1");
    Scoped.scope_id(7);
    EXPECT_EQ(clientAddressKey(Scoped), "fe80::/64");
}

TEST(ApiRelayOnItsOwn, TheCapOfBodyCopiesPerAddressCountsAnIpv6ClientByItsPrefixAndFreesItAgain)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions();
    Options.MaxBodyCopiesPerIp = 1;
    Options.Listen = asio::ip::tcp::endpoint(asio::ip::address_v6::loopback(), 0);
    Options.Secret = "s3cret";
    std::unique_ptr<Relay> TheRelay;
    try
    {
        TheRelay = Relay::bind(std::move(Options));
    }
    catch (const ApiStartError &Error)
    {
        GTEST_SKIP() << "no IPv6 loopback: " << Error.what();
    }
    TheRelay->start(Backend.port());
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    // (only ::1 exists as a loopback address, so two addresses of one /64 cannot be had here: the key function above tests that)
    RawConnection First(asio::ip::address_v6::loopback(), Port, asio::ip::address_v6::loopback());
    RawConnection Second(asio::ip::address_v6::loopback(), Port, asio::ip::address_v6::loopback());
    ASSERT_TRUE(First.write(request("/sz/8388608"))); // (8 MiB: no kernel buffer takes it all)
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 1; }, 10s));
    EXPECT_EQ(C.BackendBodyCopyAddresses.load(), 1u);
    ASSERT_TRUE(Second.write(request("/sz/8388608")));
    expectBusyRefusal(Second, 10s);
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 1u);
    First.abort();
    expectPoolAtRest(*TheRelay, 64);
    RawConnection Third(asio::ip::address_v6::loopback(), Port, asio::ip::address_v6::loopback());
    ASSERT_TRUE(Third.write(request("/sz/204800")));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Third.readResponse(10s, Closed)), 200) << "the address is free again";
    expectPoolAtRest(*TheRelay, 64);
}

// ---- the per-address count of body copies returns to zero, however a copy ends ------------------------------------------------------------
//
// With `MaxBodyCopiesPerIp = 1` a count that is not given back would refuse every later long answer of the address for good. Each test
// ends a copy of the address in one way and then needs (1) the per-address map empty (`expectPoolAtRest` asserts the gauge) and (2) a new
// long answer of the same address streamed, not refused.

namespace
{
    FakeBackend::Responder dyingOrSized(std::atomic<bool> &Release)
    {
        auto Sized = sizedResponder(Release);
        return [Sized](const std::string &Head, bool &Close) {
            if (Head.find("GET /die ") == 0)
            {
                Close = true; // dies after the first MiB of 4
                return std::string("HTTP/1.1 200 OK\r\nContent-Length: 4194304\r\n\r\n") + std::string(1024 * 1024, 'x');
            }
            return Sized(Head, Close);
        };
    }

    RelayOptions oneCopyPerAddress()
    {
        RelayOptions Options = stalledClientsOptions();
        Options.MaxBodyCopiesPerIp = 1;
        Options.BackendPoolSize = 4;
        return Options;
    }

    /** The address has no count left, and a long answer of it is streamed (200 and complete), not refused. */
    void expectAddressIsFree(const Relay &TheRelay, std::uint16_t Port)
    {
        const RelayCounters &C = TheRelay.counters();
        EXPECT_TRUE(eventually([&] { return C.BackendBodyCopyAddresses.load() == 0 && C.BackendBodyCopy.load() == 0; }))
            << "addresses " << C.BackendBodyCopyAddresses.load() << " copies " << C.BackendBodyCopy.load();
        const std::uint64_t Refused = C.BackendBodyCopyRefused.load();
        RawConnection Client(Port);
        ASSERT_TRUE(Client.write(request("/sz/204800")));
        bool Closed = false;
        const std::string Answer = Client.readResponse(10s, Closed);
        EXPECT_EQ(rawStatus(Answer), 200) << Answer.substr(0, 200);
        EXPECT_EQ(rawBody(Answer).size(), 204800u);
        EXPECT_EQ(C.BackendBodyCopyRefused.load(), Refused) << "the address was not refused: its count came back to zero";
    }
}

TEST(ApiRelayOnItsOwn, TheCountOfAnAddressReturnsToZeroWhenACopyEndsCleanlyIntoTheIdleList)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(dyingOrSized(Release));
    auto TheRelay = startRelay(Backend.port(), oneCopyPerAddress());
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    for (int I = 0; I < 3; ++I)
        expectAddressIsFree(*TheRelay, Port);
    EXPECT_EQ(TheRelay->counters().BackendBodyCopyRefused.load(), 0u);
    EXPECT_EQ(TheRelay->counters().BackendConnectionsOpened.load(), 1u) << "each copy ended clean: its connection went to the idle list";
    expectPoolAtRest(*TheRelay, 4);
}

TEST(ApiRelayOnItsOwn, TheCountOfAnAddressReturnsToZeroWhenACopyEndsCleanlyAndThePoolIsFullSoItsConnectionIsClosed)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(dyingOrSized(Release));
    RelayOptions Options = oneCopyPerAddress();
    Options.BackendPoolSize = 1;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    auto A = slowClient(Port, request("/sz/3145728"));
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 1 && C.BackendLimited.load() == 0; }, 10s));
    EXPECT_EQ(C.BackendBodyCopyAddresses.load(), 1u);
    RawConnection B(Port);
    ASSERT_TRUE(B.write(request("/hold")));
    ASSERT_TRUE(eventually([&] { return C.BackendLimited.load() == 1; })) << "the pool (of one) is full";
    bool Closed = false;
    const std::string Body = A->readResponse(20s, Closed); // A reads everything now: the copy ends while the pool is full
    EXPECT_EQ(rawBody(Body).size(), 3145728u);
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 0; }));
    EXPECT_EQ(C.BackendConnectionsDiscarded.load(), 1u) << "no room in the pool: the copy's connection was closed";
    Release = true;
    EXPECT_EQ(rawStatus(B.readResponse(10s, Closed)), 200);
    expectAddressIsFree(*TheRelay, Port);
    expectPoolAtRest(*TheRelay, 1);
}

TEST(ApiRelayOnItsOwn, TheCountOfAnAddressReturnsToZeroWhenACopyEndsByTheWriteTimeout)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(dyingOrSized(Release));
    RelayOptions Options = oneCopyPerAddress();
    Options.WriteTimeout = 1500ms;
    Options.WriteStallTimeout = 0ms; // off: the whole-answer limit is what ends it
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    auto Stuck = slowClient(Port, request("/sz/8388608"));
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 1; }, 10s));
    EXPECT_EQ(C.BackendBodyCopyAddresses.load(), 1u);
    ASSERT_TRUE(eventually([&] { return C.ClosedWriteTimeout.load() == 1; }, 10s)) << "ended by the write timeout";
    EXPECT_EQ(C.ClosedWriteStall.load(), 0u);
    expectAddressIsFree(*TheRelay, Port);
    expectPoolAtRest(*TheRelay, 4);
}

TEST(ApiRelayOnItsOwn, TheCountOfAnAddressReturnsToZeroWhenACopyEndsByTheStallLimit)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(dyingOrSized(Release));
    RelayOptions Options = oneCopyPerAddress();
    Options.WriteTimeout = 60s;
    Options.WriteStallTimeout = 700ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    const auto Start = std::chrono::steady_clock::now();
    auto Stuck = slowClient(Port, request("/sz/8388608"));
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 1; }, 10s));
    ASSERT_TRUE(eventually([&] { return C.ClosedWriteStall.load() == 1; }, 10s)) << "ended by the stall limit";
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 15s) << "(far below the WriteTimeout of 60 s)";
    EXPECT_EQ(C.ClosedWriteTimeout.load(), 0u);
    bool Closed = false;
    (void)Stuck->read(2s, Closed);
    EXPECT_TRUE(Closed);
    expectAddressIsFree(*TheRelay, Port);
    expectPoolAtRest(*TheRelay, 4);
}

TEST(ApiRelayOnItsOwn, TheCountOfAnAddressReturnsToZeroWhenTheClientAbortsInTheMiddleOfACopy)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(dyingOrSized(Release));
    auto TheRelay = startRelay(Backend.port(), oneCopyPerAddress());
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    auto Aborting = slowClient(Port, request("/sz/8388608"));
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 1; }, 10s));
    Aborting->abort();
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 0; }, 10s));
    EXPECT_EQ(C.ClosedWriteTimeout.load(), 0u);
    expectAddressIsFree(*TheRelay, Port);
    expectPoolAtRest(*TheRelay, 4);
}

TEST(ApiRelayOnItsOwn, TheCountOfAnAddressReturnsToZeroWhenTheBackendDiesInTheMiddleOfACopy)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(dyingOrSized(Release));
    auto TheRelay = startRelay(Backend.port(), oneCopyPerAddress());
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    RawConnection Client(Port);
    ASSERT_TRUE(Client.write(request("/die")));
    bool Closed = false;
    (void)Client.read(10s, Closed);
    EXPECT_TRUE(Closed) << "the answer cannot be completed: the client connection is closed";
    ASSERT_TRUE(eventually([&] { return C.BackendFailures.load() == 1; }));
    expectAddressIsFree(*TheRelay, Port);
    expectPoolAtRest(*TheRelay, 4);
}

TEST(ApiRelayOnItsOwn, ALongAnswerThatIsRefusedToAClientThatIsAlreadyGoneLeavesNothingBehind)
{
    std::atomic<bool> Go{false};
    FakeBackend Backend([&](const std::string &, bool &) {
        while (!Go.load())
            std::this_thread::sleep_for(5ms);
        return bigAnswer(2 * 1024 * 1024);
    });
    RelayOptions Options;
    Options.BackendPoolSize = 2;
    Options.MaxBodyCopies = 0; // every long answer is refused
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    RawConnection Client(Port);
    ASSERT_TRUE(Client.write(request("/long")));
    ASSERT_TRUE(eventually([&] { return C.BackendLimited.load() == 1; })) << "the request waits for its answer head";
    Client.abort(); // gone before the 503 is written (the relay does not watch the client during that wait)
    std::this_thread::sleep_for(200ms);
    Go = true;
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopyRefused.load() == 1; })) << "decided: refused";
    ASSERT_TRUE(eventually([&] { return C.Open.load() == 0; })) << "the session ended";
    EXPECT_EQ(C.BackendBodyCopy.load(), 0u);
    EXPECT_EQ(C.BackendConnectionsDiscarded.load(), 1u);
    EXPECT_EQ(C.ClosedWriteTimeout.load(), 0u) << "a reset, not a timeout";
    EXPECT_EQ(C.Forwarded.load(), 0u);
    Go = true;
    RawConnection Next(Port);
    ASSERT_TRUE(Next.write(request("/other")));
    bool Closed = false;
    EXPECT_EQ(rawStatus(Next.read(5s, Closed)), 503) << "(every long answer is refused here; the relay is alive and answers)";
    expectPoolAtRest(*TheRelay, 2);
}

// ---- a reconnect in the slot of a dead kept connection that fails or times out --------------------------------------------------------------

namespace
{
    /**
     * A backend that serves ONE connection: it answers the first request, and when the second arrives on that kept connection it waits
     * `Delay` and resets the connection (without an answer: the relay repeats the request once, in its slot, on a NEW connection).
     * Then it never accepts again: either its listener is closed first (a refused connect), or it stays open with a backlog of one that
     * `fillBacklog()` has filled (a connect that hangs until the relay gives up).
     */
    class DyingKeptBackend
    {
    public:
        DyingKeptBackend(bool CloseListener, std::chrono::milliseconds Delay) : Acceptor(Io), Conn(Io), Filler(FillerIo)
        {
            Acceptor.open(asio::ip::tcp::v4());
            Acceptor.bind(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0));
            Acceptor.listen(1);
            Thread = std::thread([this, CloseListener, Delay] {
                boost::system::error_code Ec;
                Acceptor.accept(Conn, Ec);
                if (Ec)
                    return;
                std::string In;
                char Buffer[4096];
                for (int Served = 0;;)
                {
                    std::size_t End = In.find("\r\n\r\n");
                    while (End == std::string::npos)
                    {
                        const std::size_t N = Conn.read_some(asio::buffer(Buffer), Ec);
                        if (Ec)
                            return;
                        In.append(Buffer, N);
                        End = In.find("\r\n\r\n");
                    }
                    In.erase(0, End + 4);
                    if (++Served == 1)
                    {
                        asio::write(Conn, asio::buffer(okAnswer("ok")), Ec);
                        continue;
                    }
                    std::this_thread::sleep_for(Delay);
                    if (CloseListener)
                        Acceptor.close(Ec); // BEFORE the reset: the relay's reconnect is refused
                    Conn.set_option(asio::socket_base::linger(true, 0), Ec);
                    Conn.close(Ec);
                    return;
                }
            });
        }

        ~DyingKeptBackend()
        {
            boost::system::error_code Ignored;
            Acceptor.close(Ignored);
            Conn.close(Ignored);
            if (Thread.joinable())
                Thread.join();
        }

        std::uint16_t port() const { return Acceptor.local_endpoint().port(); }

        /** One more connection that nobody accepts: it fills the backlog (of one), so the next connect hangs. */
        void fillBacklog()
        {
            boost::system::error_code Ec;
            Filler.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port()), Ec);
        }

    private:
        asio::io_context Io;
        asio::ip::tcp::acceptor Acceptor;
        asio::ip::tcp::socket Conn;
        asio::io_context FillerIo;
        asio::ip::tcp::socket Filler;
        std::thread Thread;
    };

    struct RetryCase
    {
        bool CloseListener;
        bool FillBacklog;
        std::chrono::milliseconds ConnectTimeout;
        std::chrono::milliseconds Deadline;
        int Status;
        bool TimedOut; // counted as a backend timeout (504), else as an unreachable backend (503)
    };

    void expectFailedReconnectFreesTheSlotOnce(const RetryCase &Case)
    {
        DyingKeptBackend Backend(Case.CloseListener, 150ms);
        RelayOptions Options;
        Options.BackendPoolSize = 1;
        Options.BackendConnectTimeout = Case.ConnectTimeout;
        Options.ResponseTimeoutForTests = [D = Case.Deadline](const std::string &Target) { return Target == "/second" ? D : 60000ms; };
        auto TheRelay = startRelay(Backend.port(), Options);
        const std::uint16_t Port = TheRelay->localEndpoint().port();
        const RelayCounters &C = TheRelay->counters();
        bool Closed = false;
        {
            RawConnection First(Port);
            ASSERT_TRUE(First.write(request("/first")));
            ASSERT_EQ(rawBody(First.readResponse(5s, Closed)), "ok");
        }
        ASSERT_TRUE(eventually([&] { return C.BackendIdle.load() == 1; })) << "the connection is kept";
        if (Case.FillBacklog)
            Backend.fillBacklog();
        RawConnection Second(Port);
        ASSERT_TRUE(Second.write(request("/second")));
        const std::string Answer = Second.read(15s, Closed);
        EXPECT_EQ(rawStatus(Answer), Case.Status) << Answer;
        EXPECT_TRUE(Closed || Second.waitClosed(3s));
        EXPECT_EQ(C.RejectedBackend.load(), Case.TimedOut ? 0u : 1u);
        EXPECT_EQ(C.BackendTimeouts.load(), Case.TimedOut ? 1u : 0u);
        EXPECT_EQ(C.BackendConnectionsOpened.load(), 1u) << "the reconnect never succeeded";
        EXPECT_EQ(C.BackendConnectionsDiscarded.load(), 1u) << "only the dead kept connection";
        EXPECT_EQ(C.BackendOpen.load(), 0u);
        // the slot of the retry was given back EXACTLY once (twice would leave `Limited` wrapped around, never at rest)
        expectPoolAtRest(*TheRelay, 1);
        EXPECT_EQ(C.BackendLimited.load(), 0u);
    }
}

TEST(ApiRelayOnItsOwn, AReconnectInAKeptSlotThatIsRefusedFreesTheSlotExactlyOnce)
{
    expectFailedReconnectFreesTheSlotOnce({true, false, 5s, 30s, 503, false});
}

TEST(ApiRelayOnItsOwn, AReconnectInAKeptSlotThatHangsUntilTheConnectTimeoutFreesTheSlotExactlyOnce)
{
    expectFailedReconnectFreesTheSlotOnce({false, true, 500ms, 30s, 503, false});
}

TEST(ApiRelayOnItsOwn, AReconnectInAKeptSlotThatHangsUntilTheDeadlineIsA504AndFreesTheSlotExactlyOnce)
{
    expectFailedReconnectFreesTheSlotOnce({false, true, 5s, 900ms, 504, true});
}

// ---- the operator signal: a rate-limited warning when long answers are refused because of a cap --------------------------------------------

TEST(ApiRelayOnItsOwn, RefusalsByTheGlobalCapAreWarnedAboutAtMostOncePerTenSecondsWithTheCountAndWithoutAnAddress)
{
    ScopedLogCapture Log;
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions();
    Options.MaxBodyCopies = 1;
    Options.MaxBodyCopiesPerIp = 0;
    Options.WriteTimeout = 60s;
    Options.WriteStallTimeout = 0ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    auto Stuck = slowClient(Port, request("/sz/8388608"));
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 1; }, 10s));
    EXPECT_FALSE(Log.contains("cap on body copies")) << "no refusal yet, no line";
    const auto refuse = [&] {
        RawConnection Over(Port);
        ASSERT_TRUE(Over.write(request("/sz/204800")));
        expectBusyRefusal(Over, 10s);
    };
    for (int I = 0; I < 4; ++I)
        refuse();
    const auto warnings = [&] {
        std::vector<std::string> Lines;
        for (const std::string &Line : Log.lines())
            if (Line.find("cap on body copies") != std::string::npos)
                Lines.push_back(Line);
        return Lines;
    };
    ASSERT_EQ(warnings().size(), 1u) << "four refusals within ten seconds: one line (the first one is logged at once)";
    EXPECT_NE(warnings()[0].find("WARN"), std::string::npos) << warnings()[0];
    EXPECT_NE(warnings()[0].find("1 by the global cap"), std::string::npos) << warnings()[0];
    EXPECT_NE(warnings()[0].find("0 by the per-address cap"), std::string::npos) << warnings()[0];
    EXPECT_EQ(warnings()[0].find("127.0.0.1"), std::string::npos) << "no client address in the line";
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 4u);
    std::this_thread::sleep_for(10200ms);
    refuse();
    ASSERT_EQ(warnings().size(), 2u) << "the next refusal after ten seconds is logged again, with the ones suppressed in between";
    EXPECT_NE(warnings()[1].find("4 by the global cap"), std::string::npos) << warnings()[1];
    EXPECT_EQ(warnings()[1].find("127.0.0.1"), std::string::npos);
}

TEST(ApiRelayOnItsOwn, ARefusalByThePerAddressCapIsWarnedAboutAsSuch)
{
    ScopedLogCapture Log;
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions();
    Options.MaxBodyCopiesPerIp = 1;
    Options.WriteStallTimeout = 0ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    auto Stuck = slowClient(Port, request("/sz/8388608"));
    ASSERT_TRUE(eventually([&] { return C.BackendBodyCopy.load() == 1; }, 10s));
    RawConnection Over(Port);
    ASSERT_TRUE(Over.write(request("/sz/204800")));
    expectBusyRefusal(Over, 10s);
    std::string Line;
    for (const std::string &L : Log.lines())
        if (L.find("cap on body copies") != std::string::npos)
            Line = L;
    EXPECT_NE(Line.find("0 by the global cap"), std::string::npos) << Line;
    EXPECT_NE(Line.find("1 by the per-address cap"), std::string::npos) << Line;
    EXPECT_EQ(Line.find("127.0.0.1"), std::string::npos) << "no client address in the line";
}

// ---- the stall limit ----------------------------------------------------------------------------------------------------------------------

TEST(ApiRelayOnItsOwn, AReaderThatTakesBytesNowAndThenIsNotClosedByTheStallLimitButOneThatTakesNoneIs)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions();
    Options.WriteStallTimeout = 1500ms;
    Options.WriteTimeout = 60s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    constexpr std::size_t Size = 600'000;
    auto Dead = slowClient(Port, request("/sz/600000")); // takes nothing
    RawConnection Slow(Port, 4096);
    ASSERT_TRUE(Slow.write(request("/sz/600000")));
    std::string Received;
    bool Closed = false;
    const auto Start = std::chrono::steady_clock::now();
    while (!Closed && rawBody(Received).size() < Size && std::chrono::steady_clock::now() - Start < 40s)
    {
        Received += Slow.readSome(4096, Closed); // a trickle: some bytes every 20 ms
        std::this_thread::sleep_for(20ms);
    }
    const auto Took = std::chrono::steady_clock::now() - Start;
    EXPECT_EQ(rawStatus(Received), 200);
    EXPECT_EQ(rawBody(Received).size(), Size) << "the slow reader got everything";
    EXPECT_GT(Took, 3s) << "(slower than twice the stall limit: that is the point)";
    EXPECT_TRUE(eventually([&] { return C.ClosedWriteStall.load() == 1; }, 10s)) << "the reader that took nothing was closed";
    EXPECT_EQ(C.ClosedWriteTimeout.load(), 0u);
    EXPECT_TRUE(eventually([&] { return C.Forwarded.load() == 1; }));
    Dead.reset();
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, AReaderOfAboutTwentyKilobytesPerSecondIsNotClosedByAStallLimitOfOneAndAHalfSeconds)
{
    // The stall limit counts a write of at most WRITE_CHUNK (16 KiB) as the unit of progress, and an overlapped send on Windows
    // can complete only when the whole buffer was taken. This reader takes 4 KiB every 200 ms (about 20 KB/s) and so makes
    // progress all the time, but slowly: it must not be cut. (Every other test reads far faster than that. Measured on Windows 11
    // with loopback: this passes with chunks of 16 KiB and of 64 KiB alike, and from about 400 ms per 4 KiB on the reader is cut
    // with both, by the TCP window of the tiny receive buffer: so this is a guard against a stall limit that is too coarse, not
    // a proof of the chunk size.)
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions();
    Options.WriteStallTimeout = 1500ms;
    Options.WriteTimeout = 120s;
    auto TheRelay = startRelay(Backend.port(), Options);
    const RelayCounters &C = TheRelay->counters();
    constexpr std::size_t Size = 200'000;
    RawConnection Slow(TheRelay->localEndpoint().port(), 4096);
    ASSERT_TRUE(Slow.write(request("/sz/200000")));
    std::string Received;
    bool Closed = false;
    const auto Start = std::chrono::steady_clock::now();
    while (!Closed && rawBody(Received).size() < Size && std::chrono::steady_clock::now() - Start < 60s)
    {
        Received += Slow.readSome(4096, Closed);
        std::this_thread::sleep_for(200ms);
    }
    EXPECT_FALSE(Closed) << "closed after " << rawBody(Received).size() << " body bytes; stalls " << C.ClosedWriteStall.load();
    EXPECT_EQ(rawStatus(Received), 200);
    EXPECT_EQ(rawBody(Received).size(), Size) << "the slow reader got everything";
    EXPECT_EQ(C.ClosedWriteStall.load(), 0u) << "a reader that takes a few KB all the time is not stalled";
    EXPECT_EQ(C.ClosedWriteTimeout.load(), 0u);
    EXPECT_TRUE(eventually([&] { return C.Forwarded.load() == 1; }));
    expectPoolAtRest(*TheRelay, 64);
}

TEST(ApiRelayOnItsOwn, ASmallAnswerWriteThatTakesNoByteForTheStallLimitIsClosedAndItsBackendConnectionWasFreeAllAlong)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options = stalledClientsOptions();
    Options.BackendPoolSize = 1;
    Options.WriteStallTimeout = 700ms;
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    auto Stuck = slowClient(Port, request("/sz/60000")); // small: under 64 KiB
    ASSERT_TRUE(eventually([&] { return C.BackendIdle.load() == 1 && C.Busy.load() == 1; })) << "complete in memory, connection back";
    EXPECT_TRUE(eventually([&] { return C.ClosedWriteStall.load() == 1; }, 10s));
    EXPECT_EQ(C.ClosedWriteTimeout.load(), 0u);
    EXPECT_EQ(C.BackendBodyCopy.load(), 0u);
    Stuck.reset();
    expectPoolAtRest(*TheRelay, 1);
}

// ---- clients that give up in the middle of a long body copy -----------------------------------------------------------------------------------

TEST(ApiRelayOnItsOwn, ClientsThatGiveUpMidwayInALongBodyCopyAreNoTroubleAndTheirAddressIsFreeAgain)
{
    std::atomic<bool> Release{false};
    FakeBackend Backend(sizedResponder(Release));
    RelayOptions Options;
    Options.WriteTimeout = 5s;
    Options.MaxBodyCopiesPerIp = 0; // no per-address cap: what the test is about is the clients that give up, not the cap
    auto TheRelay = startRelay(Backend.port(), Options);
    const std::uint16_t Port = TheRelay->localEndpoint().port();
    const RelayCounters &C = TheRelay->counters();
    constexpr int Threads = 3;
    constexpr int PerThread = 40;
    std::vector<std::thread> Clients;
    for (int T = 0; T < Threads; ++T)
        Clients.emplace_back([&, T] {
            for (int I = 0; I < PerThread; ++I)
            {
                try
                {
                    RawConnection Connection(Port);
                    if (!Connection.write(request("/sz/2097152")))
                        continue;
                    if ((I + T) % 2 == 0)
                        continue; // closes right after the head (the destructor)
                    bool Closed = false;
                    std::this_thread::sleep_for(15ms);
                    (void)Connection.readSome(8192, Closed); // takes a little of the body ...
                    Connection.abort();                  // ... and resets
                }
                catch (...)
                {
                }
            }
        });
    for (auto &Client : Clients)
        Client.join();
    ASSERT_TRUE(eventually([&] { return C.Open.load() == 0 && C.BackendBodyCopy.load() == 0; }, 20s))
        << "open " << C.Open.load() << " in body copy " << C.BackendBodyCopy.load();
    EXPECT_EQ(C.BadGateways.load(), 0u);
    EXPECT_EQ(C.BackendTimeouts.load(), 0u);
    EXPECT_EQ(C.BackendBodyCopyRefused.load(), 0u) << "no cap was reached: every copy was decided as a copy";
    RawConnection Next(Port);
    ASSERT_TRUE(Next.write(request("/sz/204800")));
    bool Closed = false;
    const std::string Answer = Next.readResponse(10s, Closed);
    EXPECT_EQ(rawBody(Answer).size(), 204800u) << "a complete, correct answer after all the aborted ones";
    expectPoolAtRest(*TheRelay, 64);
}
