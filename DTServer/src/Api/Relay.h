#pragma once

// The relay in front of the HTTP server of the REST API: the front listener that clients really connect to.
//
// Why: the HTTP server (Drogon) cannot be made to enforce the limits of this API on its own (it sees a connection only after
// its first complete request on Windows and macOS, keeps only the first of duplicate header lines, rewrites request targets,
// answers some malformed requests itself, shares ports and ends the process when a bind fails). So Drogon is a BACKEND only:
// it listens on 127.0.0.1 on an ephemeral port, and this relay listens on the configured address. It is an HTTP/1.x-aware,
// bounded forwarder, NOT a blind pipe. Per client connection (one coroutine on the I/O thread of the relay):
//
//   * counts connections (`MaxConnections`, per client address `MaxConnectionsPerIp` unless behind a proxy);
//   * reads ONE request head at a time (request line + header block up to CRLFCRLF, at most 16 KiB) under a whole-request
//     deadline (`RequestTimeout`) and a keep-alive idle limit (`IdleTimeout`); never reads more than the head and one read
//     chunk beyond it (pipelined requests wait in the socket: backpressure by not reading);
//   * validates the head strictly (RequestHead.h) and answers a refusal ITSELF with a JSON error and `Connection: close`;
//   * forwards the head to Drogon (peer address and secret in the private header, duplicate headers folded) over a connection
//     borrowed from a small POOL of persistent keep-alive connections that the relay owns (`BackendPoolSize`, opened on demand,
//     one request at a time on each; the client connections do not own backend connections: a few thousand short client
//     connections open no more backend connections than the pool holds). A connection goes back to the pool only after a
//     complete, cleanly framed answer on which nothing is pending; in any doubtful state it is closed ABORTIVELY (RST,
//     SO_LINGER 0), so that it leaves no TIME_WAIT on the relay's ephemeral ports. A request that finds its borrowed idle
//     connection dead (closed by Drogon while idle) is repeated once before any answer byte (every forwarded request: the API
//     has no state-changing route);
//   * bounds the wait for the answer head (`BackendResponseTimeout`, 504), answers 502 when the HTTP server closes without or
//     sends an invalid answer, 503 when it cannot be reached and 503 ("overloaded") at once when `MaxWaitingRequests` requests
//     already wait for a backend connection;
//   * relays the answer, of three kinds. SMALL answers (Content-Length up to 64 KiB: most JSON answers, but NOT all: a `/series`
//     page passes 64 KiB at roughly 450-500 points, and `/elements` and `/state` of large twins can too) are read COMPLETELY
//     from the HTTP server before the client gets a byte. LONG answers are streamed with a fixed buffer (and capped, see "the
//     pool"). STATIC ASSETS, the embedded documentation files (the Swagger UI, `openapi.yaml`), are not copied through the
//     HTTP server at all: the router (authentication and all) answers an EMPTY 200 with the private header
//     `X-DT-Static: <file>`, the relay sees it on the answer head of its own backend connection (only there), releases the
//     connection like after a small answer, strips the header and writes the head with the length of the file and the body
//     straight from the embedded read-only bytes. A client that does not read is closed when `WriteTimeout` for the whole
//     answer has passed, or when one write makes no progress for `WriteStallTimeout`. Then the relay reads the next request.
//
// The pool (the state machine of a backend connection; everything on the I/O thread):
//
//   Limited --(answer head here, small answer: complete in memory, clean)--> Idle (or handed to the first waiter)
//   Limited --(answer head here, static asset marker, clean)--> Idle (or handed to the first waiter), like a small answer
//   Limited --(answer head here, long answer, body copy allowed, see below)--> Body
//   Limited --(answer head here, long answer, body copy NOT allowed)--> closed, slot freed, the client gets 503
//   Body    --(relayed cleanly, idle list + limited < pool size)--> Idle
//   Body    --(any other end)--> closed abortively
//   Idle    --(borrowed by a request)--> Limited
//   Limited/Body/Idle --(doubtful state: error, timeout, `Connection: close`, surplus byte, FIN pending, client gone)--> closed
//
// `BackendPoolSize` limits the LIMITED connections only (connecting, or carrying a request that waits for its answer head):
// those are the ones that need a worker of the HTTP server. A pool slot is held only until an answer head arrives. A
// connection in the body copy is bound to its client and to nobody else, so a client that reads slowly or never (until
// `WriteTimeout` or `WriteStallTimeout`) pins that one connection and no place of the pool. But every such copy holds the
// unsent rest of the answer in the HTTP server (Drogon keeps a whole response in memory until it is written), so the copies
// are CAPPED: a long answer leaves the limited set only while fewer than `MaxBodyCopies` copies exist, and (not behind a
// proxy) fewer than `MaxBodyCopiesPerIp` of them belong to the address of its client (an IPv6 client counts by its /64
// prefix, see clientAddressKey()). Otherwise it is REFUSED: it is not streamed and keeps no slot; its backend connection is
// discarded (abortively, so Drogon drops its rendered answer), its slot goes on to the first waiter, and the client gets
// `503` ("busy with large answers") with `Retry-After: 1` and `Connection: close` (and a rate-limited warning is logged: at
// most one line per 10 s, with the number of refusals since the last line and the cap that was hit). So a long answer never
// streams while it holds a slot (clients that do not read cannot pin the pool), and the memory of the HTTP server is bounded
// by `MaxBodyCopies` long answers. What the caps cannot do: long JSON answers of everybody are refused while enough
// clients that never read hold the copies (until their write timeouts end them); docs files and small answers never are
// affected. The connections of the relay are therefore at most the pool size plus `MaxBodyCopies`, and idle + limited
// connections never exceed the pool size. Whoever
// frees a limited slot or a connection (a release after the head, a discard) GIVES it directly to the first waiter that has
// time left (first come, first served; nobody can take it in between); without waiters it becomes free for anyone. A waiter
// whose time has run out takes nothing. A retry of a request (see above) keeps its slot and does not queue again.
//
// Threads: ONE I/O thread, owned by the relay (all per-connection state lives on it; the counters are atomic). Shutdown:
// stopAccepting() closes the listener and the idle CLIENT connections at once (idle backend connections stay until stop()),
// requests in progress end normally, waitIdle() waits for them, stop() closes everything that is left (the client
// connections, the idle and all other backend connections) and joins the thread.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <boost/asio/ip/tcp.hpp>

namespace DIGITAL_TWIN_SERVER
{
    struct RelayOptions
    {
        /** The address the clients connect to (port 0: a free one). */
        boost::asio::ip::tcp::endpoint Listen;
        /** The per-process secret that the private peer header carries to the HTTP server (never logged). */
        std::string Secret;
        /** Behind a reverse proxy every connection comes from the proxy: no per-address limit. */
        bool BehindProxy = false;
        std::size_t MaxConnections = 1024;
        /** Connections at a time from one client address; 0: off. */
        std::size_t MaxConnectionsPerIp = 256;
        /** Time a request head may take to arrive, from its first byte (whole-request deadline). */
        std::chrono::milliseconds RequestTimeout{30'000};
        /** Time a connection may stay silent between two requests (and before the first). */
        std::chrono::milliseconds IdleTimeout{30'000};
        /** Time the delivery of one answer to the client may take, from its first byte to its last. */
        std::chrono::milliseconds WriteTimeout{60'000};
        /**
         * A write to the client (of any answer: long, small, static, an error) that makes NO progress for this long closes the
         * connection (counted in `ClosedWriteStall`). Recycles dead readers sooner; it is no defence by itself (a client that
         * takes a byte now and then is bounded by `WriteTimeout` only). 0: off.
         */
        std::chrono::milliseconds WriteStallTimeout{10'000};
        /** Time a connection that was told to close (every "close" answer) may stay open before the relay closes it. */
        std::chrono::milliseconds ClosingLinger{2'000};
        /** Time the connect to the HTTP server may take. */
        std::chrono::milliseconds BackendConnectTimeout{5'000};
        /**
         * Time a request may take from the moment it is handed to the backend side until the HEAD of the answer of the HTTP
         * server is here: the wait for a free backend connection, the connect, the request and the answer (the wait for a
         * worker, the login check, the database). Over it: `504`, the client connection is closed and the backend connection
         * discarded. It must exceed the queue wait + login check (10 s) + database (15 s) + pool wait of a request that is in
         * order; a worker that is stuck beyond it is not waited for any longer.
         */
        std::chrono::milliseconds BackendResponseTimeout{120'000};
        /**
         * Most connections to the HTTP server that are WAITING FOR THE HEAD of an answer (at most `MaxConnections`, at least
         * 1), and the size of the idle list. They are opened on demand, borrowed by one request at a time and kept; a request
         * waits for a free one (within `BackendResponseTimeout`). A connection whose answer head has arrived is no longer
         * counted: a long body is copied on it while the client reads, or the request is refused (see "the pool" above).
         */
        std::size_t BackendPoolSize = 64;
        /**
         * Requests that may wait for a backend connection at a time; the next one gets `503` ("overloaded") at once. 0 means
         * "never wait": as soon as every pool slot is taken the next request gets `503` ("overloaded") at once.
         */
        std::size_t MaxWaitingRequests = 256;
        /**
         * Long answers (Content-Length over 64 KiB) whose body is copied OUTSIDE the pool limit at a time (see "the pool" above);
         * a further long answer is refused with 503 (+ `Retry-After`). 0: none (every long answer is refused; small answers up
         * to 64 KiB and static assets are unaffected).
         */
        std::size_t MaxBodyCopies = 64;
        /**
         * Of those, at most this many for one client address (IPv6: for one /64 prefix; not applied with `BehindProxy`: all
         * connections then come from the proxy); 0: no per-address cap.
         */
        std::size_t MaxBodyCopiesPerIp = 8;
        /**
         * FOR TESTS ONLY: the time limit of one request (instead of `BackendResponseTimeout`), by its request target. Null: off.
         */
        std::function<std::chrono::milliseconds(const std::string &Target)> ResponseTimeoutForTests;
        /**
         * FOR TESTS ONLY: called on the I/O thread when a complete small answer is in memory (or the head of a static asset was read) and it is decided what happens to
         * its backend connection (released or discarded), right before that happens. Lets a test hold the I/O thread there.
         */
        std::function<void(const std::string &Target)> BeforeReleaseHookForTests;
        /**
         * FOR TESTS ONLY: SO_SNDBUF of the client sockets (nullopt: the system's choice), so that a write to a client stalls early.
         * On Windows 0 turns the send buffering off (a send completes when the client has taken the data).
         */
        std::optional<std::size_t> ClientSendBufferForTests;
    };

    /** What the relay did so far (all monotonic except the two gauges). */
    struct RelayCounters
    {
        std::atomic<std::uint64_t> Accepted{0};
        std::atomic<std::uint64_t> RefusedConnectionLimit{0};
        std::atomic<std::uint64_t> RefusedPerIpLimit{0};
        std::atomic<std::uint64_t> ClosedRequestTimeout{0};
        std::atomic<std::uint64_t> ClosedIdle{0};
        std::atomic<std::uint64_t> ClosedWriteTimeout{0};
        /** Connections closed because one write to the client made no progress for `WriteStallTimeout`. */
        std::atomic<std::uint64_t> ClosedWriteStall{0};
        /** Static assets (embedded docs files) delivered completely by the relay itself / their body bytes (HEAD: none). */
        std::atomic<std::uint64_t> StaticServed{0};
        std::atomic<std::uint64_t> StaticBytes{0};
        /** Connections that were told to close, did not, and were closed after `ClosingLinger`. */
        std::atomic<std::uint64_t> ClosedLingering{0};
        std::atomic<std::uint64_t> RejectedMalformed{0};
        std::atomic<std::uint64_t> RejectedTooLarge{0};
        std::atomic<std::uint64_t> RejectedFraming{0};
        std::atomic<std::uint64_t> RejectedMethod{0};
        /** Requests answered 503 because the HTTP server could not be reached. */
        std::atomic<std::uint64_t> RejectedBackend{0};
        /** Answers broken after the client got their start (the client connection is closed), or the HTTP server closed or garbled one. */
        std::atomic<std::uint64_t> BackendFailures{0};
        /** Requests answered 502: the HTTP server closed the connection without an answer or sent one that is not valid (nothing was sent to the client yet). */
        std::atomic<std::uint64_t> BadGateways{0};
        /** Requests answered 504: no answer head within `BackendResponseTimeout`. */
        std::atomic<std::uint64_t> BackendTimeouts{0};
        /** Requests answered 503 ("overloaded") because `MaxWaitingRequests` requests already waited for a backend connection. */
        std::atomic<std::uint64_t> RejectedWaitQueue{0};
        /** Connections to the HTTP server ever opened / closed by the relay (abortively) / open now (idle, limited or in a body copy). */
        std::atomic<std::uint64_t> BackendConnectionsOpened{0};
        std::atomic<std::uint64_t> BackendConnectionsDiscarded{0};
        std::atomic<std::size_t> BackendOpen{0};
        /** The most connections that were open at a time. */
        std::atomic<std::size_t> BackendOpenPeak{0};
        /** Connections whose answer head is here and whose body is being copied to a client now OUTSIDE the pool limit (at most `MaxBodyCopies`). */
        std::atomic<std::size_t> BackendBodyCopy{0};
        /** Long answers refused with 503 (no slot kept, backend connection discarded) because the cap of body copies or of body copies per address was reached (ever). */
        std::atomic<std::uint64_t> BackendBodyCopyRefused{0};
        /** Gauge: entries of the per-address map of body copies (client addresses, IPv6 /64 prefixes, that have a copy now; 0 at rest). */
        std::atomic<std::size_t> BackendBodyCopyAddresses{0};
        /** Gauges of the pool: limited connections including slots already granted to waiters / idle connections / requests that wait now. */
        std::atomic<std::size_t> BackendLimited{0};
        std::atomic<std::size_t> BackendIdle{0};
        std::atomic<std::size_t> BackendWaiting{0};
        /** Requests that had to wait for a backend connection (every request that found the pool exhausted, ever). */
        std::atomic<std::uint64_t> BackendWaited{0};
        std::atomic<std::uint64_t> Forwarded{0};
        /** Connections open now. */
        std::atomic<std::size_t> Open{0};
        /** Requests that are being served now (head received, answer not complete). */
        std::atomic<std::size_t> Busy{0};
        /** The most bytes that one connection held in buffers at a time (request side, answer side, I/O chunk). */
        std::atomic<std::size_t> PeakBufferedBytes{0};
    };

    /**
     * The key under which the per-address caps (`MaxConnectionsPerIp`, `MaxBodyCopiesPerIp`) count a client: the full address
     * for IPv4 and IPv4-mapped IPv6 (as IPv4), the /64 PREFIX for any other IPv6 address (`2001:db8:1:2::/64`; an end user is
     * given a whole /64 and can use any address in it), the scope id ignored.
     */
    std::string clientAddressKey(const boost::asio::ip::address &Address);

    class Relay
    {
    public:
        /**
         * Binds and listens (no connection is accepted before start()). Throws ApiStartError(Bind) with the reason. On
         * Windows without SO_REUSEADDR (it would let another process take the port), elsewhere with it, like the broker.
         */
        static std::unique_ptr<Relay> bind(RelayOptions Options);

        Relay(const Relay &) = delete;
        Relay &operator=(const Relay &) = delete;
        ~Relay();

        /** The address that is listened on (the real port if the options said 0). */
        boost::asio::ip::tcp::endpoint localEndpoint() const;

        /** Starts the I/O thread and accepts; requests are forwarded to 127.0.0.1:`BackendPort`. Once. */
        void start(std::uint16_t BackendPort);

        /**
         * Closes the listener and every CLIENT connection that is not serving a request; later requests end their connection.
         * The idle backend connections stay open until stop().
         */
        void stopAccepting();

        /** Waits until no request is being served, at most until `Deadline`; true if none is. */
        bool waitIdle(std::chrono::steady_clock::time_point Deadline);

        /** Closes every connection (client connections, idle and other backend connections), stops the I/O thread and joins it. Idempotent. */
        void stop();

        const RelayCounters &counters() const;

    private:
        struct Impl;
        explicit Relay(std::unique_ptr<Impl> I);
        std::unique_ptr<Impl> I;
    };
}
