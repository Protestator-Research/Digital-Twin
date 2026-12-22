#pragma once

// Helpers of the API tests: a small blocking HTTP client (Boost.Beast) for the real server on 127.0.0.1, a stub
// authenticator, a router fixture that is called with chosen peer addresses, and a listener that never answers.

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <thread>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "Api/ApiService.h"
#include "Api/Docs.h"
#include "Api/Relay.h"
#include "Api/Router.h"
#include "Auth/Authenticator.h"
#include "Auth/LoginThrottle.h"

namespace DIGITAL_TWIN_SERVER::ApiTest
{
    namespace asio = boost::asio;
    namespace beast = boost::beast;
    namespace http = boost::beast::http;

    /** A database URL nobody listens on: a request that reaches the database answers 503. */
    inline const char *UNREACHABLE_DATABASE = "postgres://nobody:secret@127.0.0.1:1/none";

    /** The response of the server. */
    struct Reply
    {
        int Status = 0;
        /** Header names in lower case; the first value of each. */
        std::map<std::string, std::string> Headers;
        std::string Body;

        bool has(const std::string &Name) const { return Headers.count(Name) != 0; }
        std::string header(const std::string &Name) const
        {
            const auto It = Headers.find(Name);
            return It == Headers.end() ? std::string() : It->second;
        }
        /** The body as JSON (fails the test if it is not JSON). */
        nlohmann::json json() const
        {
            auto Parsed = nlohmann::json::parse(Body, nullptr, false);
            EXPECT_FALSE(Parsed.is_discarded()) << "not JSON: " << Body;
            return Parsed;
        }
    };

    using HeaderList = std::vector<std::pair<std::string, std::string>>;

    /** Sends one request over a new connection (`Connection: close`) and reads the answer. */
    inline Reply httpRequest(std::uint16_t Port, const std::string &Method, const std::string &Target,
                             const std::optional<std::string> &Authorization = std::nullopt, const HeaderList &Extra = {})
    {
        asio::io_context Io;
        asio::ip::tcp::socket Socket(Io);
        Socket.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Port));
        http::request<http::string_body> Request{http::string_to_verb(Method), Target, 11};
        Request.set(http::field::host, "127.0.0.1");
        Request.set(http::field::connection, "close");
        if (Authorization)
            Request.set(http::field::authorization, *Authorization);
        for (const auto &[Name, Value] : Extra)
            Request.insert(Name, Value);
        if (Method == "POST" || Method == "PUT" || Method == "PATCH")
            Request.prepare_payload();
        http::write(Socket, Request);

        beast::flat_buffer Buffer;
        http::response_parser<http::string_body> Parser;
        if (Method == "HEAD")
            Parser.skip(true);
        http::read(Socket, Buffer, Parser);
        Reply Result;
        const auto &Response = Parser.get();
        Result.Status = static_cast<int>(Response.result_int());
        for (const auto &Field : Response)
        {
            std::string Name(Field.name_string());
            for (char &C : Name)
                C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
            Result.Headers.emplace(std::move(Name), std::string(Field.value()));
        }
        Result.Body = Response.body();
        return Result;
    }

    inline Reply get(std::uint16_t Port, const std::string &Target, const std::optional<std::string> &Authorization = std::nullopt)
    {
        return httpRequest(Port, "GET", Target, Authorization);
    }

    /** `Basic base64(user:password)`. */
    inline std::string basic(const std::string &User, const std::string &Password)
    {
        static const char *Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const std::string In = User + ":" + Password;
        std::string Out;
        for (std::size_t I = 0; I < In.size(); I += 3)
        {
            const unsigned Byte0 = static_cast<unsigned char>(In[I]);
            const unsigned Byte1 = I + 1 < In.size() ? static_cast<unsigned char>(In[I + 1]) : 0;
            const unsigned Byte2 = I + 2 < In.size() ? static_cast<unsigned char>(In[I + 2]) : 0;
            Out += Alphabet[Byte0 >> 2];
            Out += Alphabet[((Byte0 & 3) << 4) | (Byte1 >> 4)];
            Out += I + 1 < In.size() ? Alphabet[((Byte1 & 15) << 2) | (Byte2 >> 6)] : '=';
            Out += I + 2 < In.size() ? Alphabet[Byte2 & 63] : '=';
        }
        return "Basic " + Out;
    }

    /** Accepts `admin` / `pw`, is "down" for the user `down`, rejects everyone else. Counts the checks. */
    class StubAuthenticator : public Authenticator
    {
    public:
        std::atomic<int> Checks{0};

        AuthOutcome check(std::string_view Username, std::span<const std::uint8_t> Password,
                          std::chrono::steady_clock::time_point) override
        {
            ++Checks;
            const std::string Pw(Password.begin(), Password.end());
            if (Username == "admin" && Pw == "pw")
                return AuthOutcome::accepted();
            if (Username == "down")
                return AuthOutcome::unavailable("backend down");
            return AuthOutcome::rejected();
        }
    };

    /** Blocks every check until release() (at most 20 seconds), then accepts. */
    class GatedAuthenticator : public Authenticator
    {
    public:
        AuthOutcome check(std::string_view, std::span<const std::uint8_t>, std::chrono::steady_clock::time_point) override
        {
            std::unique_lock Lock(Mutex);
            Changed.wait_for(Lock, std::chrono::seconds(20), [this] { return Released; });
            return AuthOutcome::accepted();
        }

        void release()
        {
            {
                std::lock_guard Lock(Mutex);
                Released = true;
            }
            Changed.notify_all();
        }

    private:
        std::mutex Mutex;
        std::condition_variable Changed;
        bool Released = false;
    };

    /** A TCP listener that completes the connection (the kernel does) and never says a word: a database that hangs. */
    class HangingListener
    {
    public:
        HangingListener() : Acceptor(Io, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0)) {}
        std::uint16_t port() const { return Acceptor.local_endpoint().port(); }

    private:
        asio::io_context Io;
        asio::ip::tcp::acceptor Acceptor;
    };

    /**
     * A plain TCP connection to the server for tests that send what an HTTP client library would not: raw bytes, in pieces,
     * slowly, without ever reading. Never blocks longer than the timeout it is given.
     */
    class RawConnection
    {
    public:
        explicit RawConnection(std::uint16_t Port) : Socket(Io)
        {
            Socket.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Port));
            Socket.non_blocking(true);
        }

        /** With a small receive buffer (set before the connect, so that the window the server sees is small): a client that cannot take much. */
        RawConnection(std::uint16_t Port, std::size_t ReceiveBuffer) : Socket(Io)
        {
            Socket.open(asio::ip::tcp::v4());
            Socket.set_option(asio::socket_base::receive_buffer_size(static_cast<int>(ReceiveBuffer)));
            Socket.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), Port));
            Socket.non_blocking(true);
        }

        /** From the local address `From` (another address of the loopback range: another peer address for the server) to `To`:`Port`. */
        RawConnection(const asio::ip::address &To, std::uint16_t Port, const asio::ip::address &From) : Socket(Io)
        {
            Socket.open(To.is_v6() ? asio::ip::tcp::v6() : asio::ip::tcp::v4());
            Socket.bind(asio::ip::tcp::endpoint(From, 0));
            Socket.connect(asio::ip::tcp::endpoint(To, Port));
            Socket.non_blocking(true);
        }

        /** One read of at most `Max` bytes without waiting (empty if nothing is there); `Closed` is set when the peer closed. */
        std::string readSome(std::size_t Max, bool &Closed)
        {
            std::string Result(Max, '\0');
            boost::system::error_code Ec;
            const std::size_t N = Socket.read_some(asio::buffer(Result.data(), Result.size()), Ec);
            Result.resize(Ec ? 0 : N);
            Closed = Ec && Ec != asio::error::would_block && Ec != asio::error::try_again;
            return Result;
        }

        /** Ends the connection with a reset (SO_LINGER 0) instead of a FIN: what a client that crashes or gives up does. */
        void abort()
        {
            boost::system::error_code Ec;
            Socket.set_option(asio::socket_base::linger(true, 0), Ec);
            Socket.close(Ec);
        }

        /** Writes everything; false when the connection failed or the data could not be written within `Timeout`. */
        bool write(std::string_view Data, std::chrono::milliseconds Timeout = std::chrono::seconds(10))
        {
            const auto End = std::chrono::steady_clock::now() + Timeout;
            while (!Data.empty())
            {
                boost::system::error_code Ec;
                const std::size_t N = Socket.write_some(asio::buffer(Data.data(), Data.size()), Ec);
                Data.remove_prefix(N);
                if (Ec == asio::error::would_block || Ec == asio::error::try_again)
                {
                    if (std::chrono::steady_clock::now() > End)
                        return false;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                else if (Ec)
                    return false;
            }
            return true;
        }

        /** Reads until the peer closes or `Timeout` passed; `Closed` tells which. A reset counts as closed. */
        std::string read(std::chrono::milliseconds Timeout, bool &Closed)
        {
            std::string Result;
            Closed = false;
            const auto End = std::chrono::steady_clock::now() + Timeout;
            char Buffer[16384];
            while (std::chrono::steady_clock::now() < End)
            {
                boost::system::error_code Ec;
                const std::size_t N = Socket.read_some(asio::buffer(Buffer), Ec);
                if (!Ec)
                {
                    Result.append(Buffer, N);
                    continue;
                }
                if (Ec == asio::error::would_block || Ec == asio::error::try_again)
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                else
                {
                    Closed = true; // end of stream, reset, abort
                    break;
                }
            }
            return Result;
        }

        /**
         * Reads one response (the headers and as many body bytes as its Content-Length says) and returns as soon as it is
         * complete, so that a connection that stays open does not make the caller wait for `Timeout`.
         */
        std::string readResponse(std::chrono::milliseconds Timeout, bool &Closed)
        {
            std::string Result;
            Closed = false;
            const auto End = std::chrono::steady_clock::now() + Timeout;
            char Buffer[16384];
            while (std::chrono::steady_clock::now() < End)
            {
                const auto HeaderEnd = Result.find("\r\n\r\n");
                if (HeaderEnd != std::string::npos)
                {
                    std::string Head = Result.substr(0, HeaderEnd);
                    for (char &C : Head)
                        C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
                    std::size_t Length = 0;
                    if (const auto At = Head.find("content-length:"); At != std::string::npos)
                        Length = static_cast<std::size_t>(std::atoll(Head.c_str() + At + 15));
                    if (Result.size() >= HeaderEnd + 4 + Length)
                        return Result;
                }
                boost::system::error_code Ec;
                const std::size_t N = Socket.read_some(asio::buffer(Buffer), Ec);
                if (!Ec)
                    Result.append(Buffer, N);
                else if (Ec == asio::error::would_block || Ec == asio::error::try_again)
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                else
                {
                    Closed = true;
                    break;
                }
            }
            return Result;
        }

        /** True once the peer closed the connection (what it sent before is discarded), within `Timeout`. */
        bool waitClosed(std::chrono::milliseconds Timeout)
        {
            bool Closed = false;
            (void)read(Timeout, Closed);
            return Closed;
        }

    private:
        asio::io_context Io;
        asio::ip::tcp::socket Socket;
    };

    /** The status code of the first response in raw bytes (0 if there is none). */
    inline int rawStatus(const std::string &Bytes)
    {
        if (Bytes.size() < 12 || Bytes.compare(0, 5, "HTTP/") != 0)
            return 0;
        return std::atoi(Bytes.c_str() + 9);
    }

    /** The body of the first response in raw bytes. */
    inline std::string rawBody(const std::string &Bytes)
    {
        const auto End = Bytes.find("\r\n\r\n");
        return End == std::string::npos ? std::string() : Bytes.substr(End + 4);
    }

    /** Options for tests of the limits: short timeouts. */
    inline ApiServiceOptions quickLimits()
    {
        ApiServiceOptions Options;
        Options.RequestTimeout = std::chrono::milliseconds(1000);
        Options.IdleTimeout = std::chrono::milliseconds(1000);
        return Options;
    }

    /** Starts the API on 127.0.0.1 with a free port. */
    inline std::unique_ptr<ApiService> startApi(ApiServiceOptions Options = {})
    {
        Options.Listen = "127.0.0.1:0";
        if (Options.DatabaseUrl.empty())
            Options.DatabaseUrl = UNREACHABLE_DATABASE;
        try
        {
            return ApiService::start(std::move(Options));
        }
        catch (const ApiStartError &Error)
        {
            if (Error.kind() != ApiStartError::Kind::AlreadyStarted)
                throw;
            // (not FAIL(): this helper returns a value)
            const std::string Message = "the REST API (Drogon) can be started only once per process: run this test in its own process (ctest does that; or --gtest_filter=Suite.Test)";
            ADD_FAILURE() << Message;
            throw std::runtime_error(Message);
        }
    }

    /** A request as raw bytes: `Method Target HTTP/1.1`, a Host header, `Extra` (header lines with their CRLF), the empty line. */
    inline std::string rawRequest(const std::string &Target, const std::string &Extra = "", const std::string &Method = "GET")
    {
        return Method + " " + Target + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + Extra + "\r\n";
    }

    /** Polls `Ready` until it is true or `Limit` has passed (no guessing how long something takes). */
    template <typename Predicate>
    bool waitUntil(Predicate Ready, std::chrono::milliseconds Limit = std::chrono::seconds(5))
    {
        const auto End = std::chrono::steady_clock::now() + Limit;
        while (std::chrono::steady_clock::now() < End)
        {
            if (Ready())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return Ready();
    }

    template <typename Predicate>
    bool eventually(Predicate Ready, std::chrono::milliseconds Limit = std::chrono::seconds(5))
    {
        return waitUntil(std::move(Ready), Limit);
    }

    /**
     * The rest state of the pool of backend connections, which every test of the pool calls at its end (after the clients are
     * gone; it waits for it with `eventually`): nobody holds a limited slot (`Limited`), nobody waits, no body copy is running,
     * and every open backend connection is idle and the idle ones fit into the pool, and the map of the per-address cap of body
     * copies is empty (`CopyAddresses`: a missed decrement would block an address for good). A leaked slot, waiter, connection
     * or per-address count fails the test.
     */
    inline void expectPoolAtRest(std::size_t Limited, std::size_t Waiting, std::size_t BodyCopy, std::size_t Open, std::size_t Idle,
                                 std::size_t PoolSize, bool Settled, std::size_t CopyAddresses = 0)
    {
        EXPECT_TRUE(Settled) << "the pool did not come to rest: limited " << Limited << ", waiting " << Waiting << ", body copies "
                             << BodyCopy << ", copy addresses " << CopyAddresses << ", open " << Open << ", idle " << Idle
                             << " (pool size " << PoolSize << ")";
        EXPECT_EQ(Limited, 0u) << "a pool slot leaked";
        EXPECT_EQ(Waiting, 0u) << "a waiter leaked";
        EXPECT_EQ(BodyCopy, 0u) << "a body copy leaked";
        EXPECT_EQ(CopyAddresses, 0u) << "a per-address body copy count leaked";
        EXPECT_EQ(Open, Idle) << "a backend connection that is neither idle nor limited nor in a body copy";
        EXPECT_LE(Idle, PoolSize) << "more idle connections than the pool holds";
    }

    inline void expectPoolAtRest(const ApiService &Api, std::size_t PoolSize = 64)
    {
        const auto AtRest = [&] {
            const ApiServiceCounters C = Api.counters();
            return C.BackendLimited == 0 && C.BackendWaiting == 0 && C.BackendBodyCopy == 0 && C.BackendBodyCopyAddresses == 0 &&
                   C.BackendConnectionsOpen == C.BackendIdle && C.BackendIdle <= PoolSize;
        };
        const bool Settled = waitUntil(AtRest);
        const ApiServiceCounters C = Api.counters();
        expectPoolAtRest(C.BackendLimited, C.BackendWaiting, C.BackendBodyCopy, C.BackendConnectionsOpen, C.BackendIdle, PoolSize, Settled,
                         C.BackendBodyCopyAddresses);
    }

    inline void expectPoolAtRest(const Relay &TheRelay, std::size_t PoolSize)
    {
        const RelayCounters &C = TheRelay.counters();
        const auto AtRest = [&] {
            return C.BackendLimited.load() == 0 && C.BackendWaiting.load() == 0 && C.BackendBodyCopy.load() == 0 &&
                   C.BackendBodyCopyAddresses.load() == 0 && C.BackendOpen.load() == C.BackendIdle.load() &&
                   C.BackendIdle.load() <= PoolSize;
        };
        const bool Settled = waitUntil(AtRest);
        expectPoolAtRest(C.BackendLimited.load(), C.BackendWaiting.load(), C.BackendBodyCopy.load(), C.BackendOpen.load(),
                         C.BackendIdle.load(), PoolSize, Settled, C.BackendBodyCopyAddresses.load());
    }

    /** One complete request and its answer on a kept connection (the connection is known to the server afterwards). */
    inline void warmUp(RawConnection &Connection)
    {
        ASSERT_TRUE(Connection.write(rawRequest("/nothing")));
        bool Closed = false;
        const std::string Answer = Connection.readResponse(std::chrono::seconds(2), Closed);
        ASSERT_EQ(rawStatus(Answer), 404) << Answer;
        ASSERT_FALSE(Closed);
    }

    /** True once a request is in a worker thread (handed over, not waiting in the queue). */
    inline bool requestIsInWorker(const ApiService &Api, std::chrono::milliseconds Limit = std::chrono::seconds(5))
    {
        return waitUntil([&] { return Api.counters().InFlight == 1 && Api.counters().Queued == 0; }, Limit);
    }

    /**
     * The answer of the router with the bytes of a static asset filled in: the router itself returns an EMPTY body and names the
     * embedded file (`StaticAsset`, HttpTypes.h); the relay writes the bytes. This is what a client gets, as far as the body goes.
     * The `StaticAsset` field is cleared in the result, so a comparison with what a client received does not see it.
     */
    inline ApiResponse resolveStaticAsset(ApiResponse Response)
    {
        if (Response.isStatic())
        {
            const std::optional<std::string_view> Bytes = findEmbeddedApiDoc(Response.StaticAsset);
            EXPECT_TRUE(Bytes.has_value()) << "the router named an unknown file: " << Response.StaticAsset;
            EXPECT_TRUE(Response.Body.empty()) << "a static asset answer carries no body of its own";
            Response.Body = std::string(Bytes.value_or(std::string_view()));
            Response.StaticAsset.clear();
        }
        return Response;
    }

    /** The router called directly: any peer address, no sockets. */
    class RouterFixture
    {
    public:
        explicit RouterFixture(std::optional<BasicAuth> Auth = std::nullopt, const std::string &Url = UNREACHABLE_DATABASE)
            : Router(HistoryDatabase::create(Url), std::move(Auth))
        {
        }

        /** The answer of a GET of `Target` from `Peer`, with the given header fields. */
        ApiResponse call(const std::string &Target, const std::optional<std::string> &Authorization = std::nullopt,
                         const std::string &Peer = "0.0.0.0", const std::optional<std::string> &Forwarded = std::nullopt,
                         const std::string &Method = "GET") const
        {
            ApiRequest Request;
            Request.Method = Method;
            Request.Target = Target;
            if (Authorization)
                Request.Headers.emplace_back("Authorization", *Authorization);
            if (Forwarded)
                Request.Headers.emplace_back("X-Forwarded-For", *Forwarded);
            return Router.handle(Request, asio::ip::make_address(Peer));
        }

        /** Like call(), with the bytes of a static asset resolved (`resolveStaticAsset()`): what the client finally gets as the body. */
        ApiResponse callResolved(const std::string &Target, const std::optional<std::string> &Authorization = std::nullopt,
                                 const std::string &Peer = "0.0.0.0") const
        {
            return resolveStaticAsset(call(Target, Authorization, Peer));
        }

        /** The status of a request for a versions list (400 for the bad id when the login passed). */
        int loginStatus(const std::string &User, const std::string &Password, const std::string &Peer,
                        const std::optional<std::string> &Forwarded = std::nullopt) const
        {
            return call("/twins/x/versions", basic(User, Password), Peer, Forwarded).Status;
        }

        ApiRouter Router;
    };
}
