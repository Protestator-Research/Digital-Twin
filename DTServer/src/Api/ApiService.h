#pragma once

// The read-only REST API over the history database: an HTTP/1.1 server (no TLS) that answers the routes of ApiRouter.
// Port of `ApiService` of DTServerRust/src/api/mod.rs.
//
// TWO LAYERS. The configured address is listened on by OUR relay (Relay.h, Boost.Asio): it counts connections, reads each
// request head under a deadline and a size limit, validates it strictly (RequestHead.h), answers every refusal itself with
// the JSON error format of the router and forwards what is valid, one request at a time per connection, to Drogon. Drogon is
// a BACKEND only: it listens on 127.0.0.1 on an ephemeral port that nobody is told about, serves the router and never sees
// a byte that the relay did not validate. The relay tells Drogon who the client is in a private header
// (`X-DT-Peer: <secret> <address>`, the secret is a random per-process token); Drogon refuses (403, counted, logged without
// the value) every request that does not carry the secret, so a local process that connects to the backend port directly
// cannot bypass the relay or choose its address.
//
// ONE SERVICE PER PROCESS: Drogon is built around one application per process (`drogon::app()`): its listeners are fixed
// before it runs and it cannot be started again after it was stopped. So ApiService::start() works ONCE per process:
// a second start - also after shutdown() of the first service - throws ApiStartError::Kind::AlreadyStarted. (The checks
// of the arguments and the bind of the listen address come first: InvalidListen, InvalidDatabaseUrl and Bind are reported
// before AlreadyStarted, and a start that fails on one of them has not used up the one start.) A process that needs several
// API instances (the tests do) runs each one in its own process.
//
// Threads: the relay runs on ONE I/O thread of its own (accepting, parsing the heads, relaying the answers); Drogon runs on
// its own thread (the main event loop) with ONE I/O thread for the loopback connections; a pool of worker threads (own
// threads, so that a stuck one can be abandoned) does everything that blocks (the login check, the database). Neither is
// connected to the io_context of the broker and neither installs a signal handler (SIGINT and SIGTERM stay with
// ServerApp). A request is validated and forwarded by the relay (over a connection of its pool), parsed by Drogon, handled
// on a worker thread and written by Drogon; the relay copies the answer to the client with a fixed buffer.
//
// START ONCE, NO RETRY: after a failed start of Drogon (ApiStartError::Kind::Transport: it did not start, or did not accept a
// connection in time) the process-wide Drogon host may be half started and cannot be started again, so a start after a
// failed one also throws AlreadyStarted. A bind failure of the listen address is OUR error (Kind::Bind, nothing started,
// the process goes on); Drogon only binds a loopback port that the system picks, which cannot collide.
//
// Limits (so that a slow or hostile client cannot hold a connection or the memory), all enforced by the relay on the raw
// bytes before anything reaches Drogon:
//   * at most `MaxConnections` connections at a time and `MaxConnectionsPerIp` from one client address (not behind a proxy);
//     further ones are closed at once;
//   * the request head (request line and header block) up to 16 KiB (431); the API is read-only, so ANY request with a body,
//     a Content-Length other than 0, a Transfer-Encoding, an Expect or an Upgrade is refused with the connection closed;
//   * `RequestTimeout` (30 s) is the limit for a request head to ARRIVE, counted from its first byte, whatever the speed of
//     the bytes (a slowloris is closed); `IdleTimeout` (30 s) the silence allowed between two requests;
//   * ONE request at a time per connection: a pipelined request waits unread in the socket until the answer of the one before
//     was delivered, so nothing grows in memory (at most one head and one read chunk per connection);
//   * `WriteTimeout` (60 s) for delivering one answer, and `WriteStallTimeout` (10 s; 0: off) for a write that makes no progress
//     at all: a client that does not read is closed after either and holds nothing but its own connection (a long answer is
//     streamed on a backend connection that no longer counts against the pool, see Relay.h; a small one is read completely
//     first; the embedded documentation files are written by the relay from memory and hold no backend connection at all);
//   * a connection that was told to close (a refusal, `Connection: close`, HTTP/1.0) gets a FIN and is closed `ClosingLinger`
//     later if the client has not closed it;
//   * `BackendResponseTimeout` (120 s) for the answer of the HTTP server (wait for a backend connection, queue, login check,
//     database): over it the client gets `504` and the connection is closed. A relay that waits for ever would hold a client
//     slot and a backend connection until Drogon's own 10 minute backstop;
//   * the connections to Drogon are a POOL of persistent keep-alive connections owned by the relay, not one per client
//     connection (a client that connects, asks once and goes would otherwise leave a TIME_WAIT socket on an ephemeral port of
//     the machine for every request). At most min(`MaxConnections`, `BackendPoolSize` = 64) of them wait for an answer head
//     from the HTTP server at a time, the others wait for a free connection (inside `BackendResponseTimeout`; at most
//     `MaxWaitingBackendRequests` wait, the next ones get 503 "overloaded" at once; 0 means "never wait"). A small answer
//     (Content-Length up to 64 KiB) is read completely and its connection released at once. A LONG answer (a `/series` page
//     above roughly 450-500 points, large `/elements` or `/state` answers: JSON answers are NOT always small) is copied to its
//     client on a connection OUTSIDE that limit, but at most `MaxBodyCopies` (64) at a time and `MaxBodyCopiesPerIp` (8) per
//     client address (an IPv6 client counts by its /64 prefix; each such copy keeps the whole unsent answer in Drogon):
//     beyond that it is NOT streamed: its connection is discarded, its slot freed at once and the client gets 503 +
//     `Retry-After: 1` (and a rate-limited warning is logged). A pool slot is only held until an answer head arrives, so a
//     client that does not read cannot pin the pool. The connections to Drogon are at most pool size + `MaxBodyCopies`. The
//     embedded documentation files (including the 1.4 MB Swagger bundle) are NOT copied through Drogon at all: the router
//     only names the file (`X-DT-Static`) and the relay writes it from the embedded bytes, so they use neither a body copy
//     nor a backend connection;
//   * a queue of `MaxQueuedRequests` for the workers (503 "overloaded" beyond that).
// See DTServer/README.md, "REST API, HTTP layer", for the complete list of refusals and status codes.
//
// Typical use in main():
//
//     ApiServiceOptions Options;
//     Options.Listen = Config.Api.Listen;                                  // "127.0.0.1:8080"
//     Options.DatabaseUrl = Config.Api.effectiveDatabaseUrl(Config.History);
//     Options.BehindProxy = Config.Api.BehindProxy;
//     if (Config.Mqtt.Authentication == AuthMode::Sysml) {                  // same objects as the MQTT broker
//         Options.Authenticator = TheAuthenticator;
//         Options.Throttle = TheLoginThrottle;
//     }
//     auto Api = ApiService::start(Options);                                // throws ApiStartError
//     ...
//     Api->shutdown();                                                      // or let the destructor do it

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <boost/asio/ip/tcp.hpp>

#include "Api/ApiError.h"
#include "Auth/Authenticator.h"
#include "Auth/LoginThrottle.h"

namespace DIGITAL_TWIN_SERVER
{
    struct ApiServiceOptions
    {
        /** Socket address `ip:port` (`127.0.0.1:8080`, `[::1]:8080`); port 0 picks a free port (see ApiService::port()). */
        std::string Listen;
        /** `postgres://user:password@host:port/database`. Never logged. */
        std::string DatabaseUrl;
        /** The authenticator of the MQTT broker. Null: the API is open (bind it to localhost or put it behind a proxy). */
        std::shared_ptr<DIGITAL_TWIN_SERVER::Authenticator> Authenticator;
        /** The throttle of the MQTT broker (one instance for both protocols). Null with an Authenticator: a private one. */
        std::shared_ptr<LoginThrottle> Throttle;
        /** Client address from the last `X-Forwarded-For` entry (see BasicAuth). */
        bool BehindProxy = false;
        /** Schema of the `search_path` (the tests use their own schema); production leaves it empty. */
        std::optional<std::string> SearchPath;
        /** Threads for blocking work (login check, database). */
        std::size_t WorkerThreads = 8;
        /** The time a request head may take to arrive, from its first byte to its last (whole-request deadline). */
        std::chrono::milliseconds RequestTimeout{30'000};
        /** The silence allowed on a kept connection between two requests (and before the first). */
        std::chrono::milliseconds IdleTimeout{30'000};
        /** The time delivering one answer to the client may take (from its first byte to its last). */
        std::chrono::milliseconds WriteTimeout{60'000};
        /**
         * A client for which no write of up to 16 KiB completes for this long is closed, for every answer (long, small,
         * static): it must take about 16 KiB per `WriteStallTimeout` (10 s: about 1.6 KB/s) at least. Recycles dead readers sooner;
         * `WriteTimeout` stays the bound of the whole answer. 0: off.
         */
        std::chrono::milliseconds WriteStallTimeout{10'000};
        /**
         * How long a connection that the server told to close (every "close" answer) may stay open before the relay closes
         * it.
         */
        std::chrono::milliseconds ClosingLinger{2'000};
        /** Time running requests get to finish at shutdown before their connections are closed. */
        std::chrono::milliseconds ShutdownGrace{5'000};
        /**
         * Time a request may take, from the moment the relay hands it to the HTTP server, until the head of the answer is
         * here (wait for a free backend connection, queue wait, login check, database). Over it the relay answers `504` and
         * closes the client connection. Must exceed the queue wait + login check (10 s) + database (15 s) + the wait for a
         * backend connection of a healthy request.
         */
        std::chrono::milliseconds BackendResponseTimeout{120'000};
        /** Connections at a time. */
        std::size_t MaxConnections = 1024;
        /**
         * Connections at a time from one client address. Default (nullopt): a quarter of `MaxConnections`; 0: off. Ignored
         * with `BehindProxy` (all connections then come from the proxy).
         */
        std::optional<std::size_t> MaxConnectionsPerIp;
        /** Requests that may wait for a worker thread; further ones are answered 503 (`the REST API is overloaded`). */
        std::size_t MaxQueuedRequests = 256;
        /**
         * Connections of the relay to the HTTP server that wait for the head of an answer at a time (capped by
         * `MaxConnections`). A connection whose answer head is here and whose body is long does not count while it is one of the
         * `MaxBodyCopies` copies: see Relay.h, "the pool".
         */
        std::size_t BackendPoolSize = 64;
        /**
         * Requests that may wait for such a connection; the next one is answered 503 ("overloaded") at once. Default
         * (nullopt): `MaxQueuedRequests`. 0 means "never wait": as soon as every pool slot is taken the next request is
         * answered 503 at once (so `MaxQueuedRequests` = 0 without this option set also means that; the queue of the workers
         * itself is never smaller than 1).
         */
        std::optional<std::size_t> MaxWaitingBackendRequests;
        /**
         * Long answers (Content-Length over 64 KiB: `/series` pages above roughly 450-500 points, large `/elements` and `/state`
         * answers; not the embedded documentation, which the relay writes itself) whose body is copied to a client outside the
         * pool limit at a time. A long answer beyond this is refused with `503` (`Retry-After: 1`, its backend connection
         * discarded, no slot kept). Each copy holds the whole unsent answer in the HTTP server, so this bounds its memory to
         * about this many answers. 0: none (every long answer is refused; small answers up to 64 KiB are not affected).
         */
        std::size_t MaxBodyCopies = 64;
        /**
         * Of those, at most this many for one client address (an IPv6 client counts by its /64 prefix); 0: no per-address cap.
         * Ignored with `BehindProxy`.
         */
        std::size_t MaxBodyCopiesPerIp = 8;
        /**
         * FOR TESTS ONLY: called during start() after each step ("host-started", "workers-started", "relay-starting") inside
         * the guarded part: an exception thrown here exercises the clean-up of a failed start.
         */
        std::function<void(std::string_view Stage)> StartHookForTests;
        /**
         * FOR TESTS ONLY (not set by any configuration): SO_SNDBUF of the sockets of the clients (Relay's option of the same name), so
         * that a write to a reader that does not read stalls at once instead of disappearing into the buffer of the system. On
         * Windows 0 switches the buffering off.
         */
        std::optional<std::size_t> ClientSendBufferForTests;
    };

    /** What the relay and the limits did so far (for tests and diagnostics). */
    struct ApiServiceCounters
    {
        /** Connections accepted / open now. */
        std::uint64_t ConnectionsAccepted = 0;
        std::size_t ConnectionsOpen = 0;
        /** Connections closed at once because `MaxConnections` / `MaxConnectionsPerIp` was reached. */
        std::uint64_t RefusedConnectionLimit = 0;
        std::uint64_t RefusedPerIpLimit = 0;
        /** Connections closed because a request head took longer than `RequestTimeout` to arrive. */
        std::uint64_t ClosedRequestTimeout = 0;
        /** Connections closed because they were silent for longer than `IdleTimeout`. */
        std::uint64_t ClosedIdle = 0;
        /** Connections closed because an answer took longer than `WriteTimeout` to be delivered (a client that never reads). */
        std::uint64_t ClosedWriteTimeout = 0;
        /** Connections closed because a write of an answer made no progress for `WriteStallTimeout`. */
        std::uint64_t ClosedWriteStall = 0;
        /** Embedded documentation files written by the relay itself (no backend connection, no body copy) / their body bytes. */
        std::uint64_t StaticServed = 0;
        std::uint64_t StaticBytes = 0;
        /** Connections told to close that the client kept open and the relay closed after `ClosingLinger`. */
        std::uint64_t ClosedLingering = 0;
        /** Requests refused by the relay with a JSON error, by reason (RequestHead.h): malformed head / head above 16 KiB /
         *  body, Content-Length, Transfer-Encoding, Expect, Upgrade / a method the HTTP server does not know. */
        std::uint64_t RejectedMalformed = 0;
        std::uint64_t RejectedTooLarge = 0;
        std::uint64_t RejectedFraming = 0;
        std::uint64_t RejectedMethod = 0;
        /** Requests answered 503 because the HTTP server could not be reached; connections closed after a broken answer. */
        std::uint64_t RejectedBackend = 0;
        std::uint64_t BackendFailures = 0;
        /** Requests answered 502 (the HTTP server closed without or sent an invalid answer) / 504 (no answer head within `BackendResponseTimeout`). */
        std::uint64_t BadGateways = 0;
        std::uint64_t BackendTimeouts = 0;
        /** Requests answered 503 ("overloaded") at once because `MaxWaitingBackendRequests` requests waited for a backend connection. */
        std::uint64_t RejectedWaitQueue = 0;
        /** Persistent connections of the relay to the HTTP server: ever opened / closed by the relay / open now (idle, limited, in a body copy) / the most open at a time. */
        std::uint64_t BackendConnectionsOpened = 0;
        std::uint64_t BackendConnectionsDiscarded = 0;
        std::size_t BackendConnectionsOpen = 0;
        std::size_t BackendConnectionsOpenPeak = 0;
        /** Connections whose answer head is here and whose body is being copied to a client now outside the pool limit (at most `MaxBodyCopies`). */
        std::size_t BackendBodyCopy = 0;
        /** Long answers refused with 503 because the cap of body copies (or of one address) was reached (ever). */
        std::uint64_t BackendBodyCopyRefused = 0;
        /** Gauge: client addresses (IPv6: /64 prefixes) that have a body copy now (the map of the per-address cap; 0 at rest). */
        std::size_t BackendBodyCopyAddresses = 0;
        /** Gauges of the pool: limited connections (incl. slots granted to waiters) / idle connections / requests waiting for one. */
        std::size_t BackendLimited = 0;
        std::size_t BackendIdle = 0;
        std::size_t BackendWaiting = 0;
        /** Requests that had to wait for a backend connection (ever). */
        std::uint64_t BackendWaited = 0;
        /** Jobs that the workers skipped because they started later than `BackendResponseTimeout` after their request arrived (the relay has answered 504 by then). */
        std::uint64_t JobsSkippedAbandoned = 0;
        /** Requests forwarded and answered. */
        std::uint64_t Forwarded = 0;
        /** Requests the relay is serving now. */
        std::size_t RequestsInProgress = 0;
        /** The most bytes that a single connection ever held in buffers at a time (request side, answer side, I/O chunk). */
        std::size_t PeakBufferedBytes = 0;
        /** Requests that reached the HTTP server without the secret of the relay (a local process that bypassed it): 403. */
        std::uint64_t BypassAttempts = 0;
        /** Requests answered 503 because the queue of the workers was full. */
        std::uint64_t RejectedOverloaded = 0;
        /** Requests waiting for a worker now / the most that ever waited. */
        std::size_t Queued = 0;
        std::size_t PeakQueued = 0;
        /** Requests handed to the workers whose answer was not delivered yet. */
        std::size_t InFlight = 0;
    };

    class ApiService
    {
    public:
        /**
         * Binds `Options.Listen`, prepares the (lazy) database connections and starts serving in the background. Throws
         * ApiStartError (InvalidListen, Bind, InvalidDatabaseUrl, AlreadyStarted, Transport); the messages never contain
         * the database URL. Works once per process (see above).
         */
        static std::unique_ptr<ApiService> start(ApiServiceOptions Options);

        ApiService(const ApiService &) = delete;
        ApiService &operator=(const ApiService &) = delete;
        ~ApiService();

        /** The address the relay listens on (the port is the real one when `Listen` had port 0). */
        boost::asio::ip::tcp::endpoint localEndpoint() const;
        /** The port the API listens on (the real one when `Listen` had port 0). */
        std::uint16_t port() const { return localEndpoint().port(); }

        /**
         * Stops listening FIRST (a connect is refused from then on, as before the HTTP server library was used), closes the
         * idle connections, waits (at most `ShutdownGrace`) for the requests that are being served, closes every connection
         * and then stops Drogon. Idempotent. Like the 5 seconds of the Rust API the call is bounded: blocking work that is still
         * running at the end (a query on a database host that vanished without a reset, a login check) is NOT waited for. Its
         * worker thread is detached and holds only shared state, so it can end later without touching the destroyed service;
         * a warning is logged. The worst case, as implemented: `ShutdownGrace` (the wait for the running requests) plus the
         * bounded steps after it: stop of the relay (post and wait 500 ms, end of the connection tasks 500 ms), stop of the
         * worker threads (at most 500 ms, and at most `ShutdownGrace`), the barrier of the I/O loop of Drogon (500 ms) and the
         * stop of the relay's `stopAccepting()` call (500 ms) = at most `SHUTDOWN_STEPS_LIMIT` in all after the grace, plus the
         * join of the Drogon thread (the quit of its loop, a few milliseconds; a Drogon thread that never reached its loop is
         * waited for at most 2 s and then detached).
         */
        void shutdown();

        /** The most time the bounded steps of shutdown() take after the grace period (see there), with a little slack. */
        static constexpr std::chrono::milliseconds SHUTDOWN_STEPS_LIMIT{3'000};

        /** The counters of the relay and the limits (thread-safe). */
        ApiServiceCounters counters() const;

        /**
         * FOR TESTS ONLY: the loopback port of the HTTP server behind the relay (a test that wants to prove that a direct
         * connection is refused needs it; nothing else may connect there).
         */
        std::uint16_t backendPortForTests() const;

        /**
         * True if shutdown() had to detach a thread (a stuck worker, or the Drogon thread that never reached its loop):
         * then the process must end with quick_exit.
         */
        bool abandonedThreads() const;

        /** Parses `ip:port` (also `[v6]:port`); nullopt if it is not a socket address. */
        static std::optional<boost::asio::ip::tcp::endpoint> parseListen(const std::string &Text);

    private:
        struct Core;
        struct Slot;
        struct Impl;
        explicit ApiService(std::unique_ptr<Impl> I);
        std::unique_ptr<Impl> I;
    };
}
