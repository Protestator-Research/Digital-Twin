#pragma once

// The MQTT broker: listener, accept loop, connections, core and hub. Port of DTServerRust/src/broker/mod.rs.
//
//     BrokerOptions Options;                       // limits, protocol, authenticator, TLS, session store, ...
//     auto Server = Broker::start(1883, Options);  // throws boost::system::system_error if the port cannot be bound
//     Hub Bus = Server->hub();                     // thread-safe handle for the internal publishers / subscribers
//     auto Throttle = Server->throttle();          // shared with the REST API (same failure budget)
//     ...
//     Server->shutdown();                          // or just destroy the object
//
// THREADING: a Broker owns its io_context and ONE thread that runs it; all broker state (core, sessions, connections)
// lives on that thread. A small thread pool runs the blocking Authenticator::check calls. start(), shutdown(),
// the destructor and every accessor may be called from any thread EXCEPT the io thread of this broker (e.g. `main`);
// the accessors that need broker state (subscriptionCount, clientCount) are marshalled onto the io thread and wait for
// the answer, which can never come when they run on that thread: called there they throw std::logic_error, shutdown()
// logs an error and returns without doing anything, and destroying the Broker there terminates (the thread cannot join
// itself). hub() and throttle() are thread-safe handles and may be used anywhere.
//
// SHUTDOWN (shutdown(), also run by the destructor): stop accepting, close the hub (internal subscriptions end),
// stop the sweeper, end the connections (MQTT 5 clients get DISCONNECT 0x8B, 3.1.1 connections are just closed) and
// wait for them (at most 5 seconds), call BrokerOptions::Store->shutdown(5 s) (the session store writes what is queued
// and completes every parked barrier with `false`), let the io_context drain and join the thread. Afterwards the hub
// is closed and subscriptionCount()/clientCount() return 0. The destructor additionally joins the worker pool: a login
// check that is still running delays it until the check returns (checks are bounded by their deadline).
// The LIFETIME CONTRACT of Hub/Hub.h and Broker/SessionStore.h is followed: the io_context outlives everything that
// posts to it and is destroyed last.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/thread_pool.hpp>

#include "Auth/Authenticator.h"
#include "Auth/LoginThrottle.h"
#include "Auth/ThrottleConfig.h"
#include "Broker/BrokerCore.h"
#include "Broker/Connection.h"
#include "Broker/Limits.h"
#include "Broker/Protocol.h"
#include "Broker/SessionStore.h"
#include "Broker/Tls.h"
#include "Hub/Hub.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Everything besides the port that configures a broker. Plain data, every value has a default. */
    struct BrokerOptions
    {
        BrokerLimits Limits;
        /** MQTT versions clients may connect with. */
        ProtocolMode Protocol = ProtocolMode::V311;
        /** Verifies user name and password of every CONNECT; null accepts all clients. */
        std::shared_ptr<Authenticator> Auth;
        /** Blocking of repeated failed logins and limit of simultaneous checks (only used with an authenticator). */
        ThrottleConfig Throttle;
        /** Use this throttle instead of creating one from `Throttle` (shared with the REST API). */
        std::shared_ptr<LoginThrottle> SharedThrottle;
        /** Certificate and key of the listener: all connections then speak TLS (and only TLS). nullopt: plain TCP. */
        std::optional<BrokerTls> Tls;
        /**
         * Durable copy of the sessions that outlive their connection; null keeps them in memory only. The broker calls
         * Store->shutdown(5 s) in shutdown(), after the connections ended and before the io_context drains (the store
         * writes what is queued and completes every parked barrier handler with `false`, see SessionStore::shutdown).
         */
        std::shared_ptr<SessionStore> Store;
        /** The sessions the store held when the broker started (offline until their client connects). */
        std::vector<SessionSnapshot> Initial;
        /** Wall clock in Unix milliseconds for expiry; empty: the system clock (tests inject a fake). */
        std::function<std::int64_t()> Clock;
        /** How often the sweeper looks for expired sessions. */
        std::chrono::milliseconds SweepInterval{1000};
        /** Threads of the pool that runs the blocking login checks. */
        std::size_t AuthThreads = 16;
    };

    class Broker
    {
    public:
        /**
         * Binds the listener (dual stack, IPv4 only as fallback) and starts accepting connections. Port 0 selects an
         * ephemeral port, see port(). Throws boost::system::system_error if the listener cannot be created.
         */
        static std::unique_ptr<Broker> start(std::uint16_t Port, BrokerOptions Options = {});

        Broker(const Broker &) = delete;
        Broker &operator=(const Broker &) = delete;
        /** Runs shutdown() if that did not happen yet. */
        ~Broker();

        /** The endpoint the listener is bound to (`[::]:port` with the dual stack listener). */
        boost::asio::ip::tcp::endpoint localAddr() const { return LocalEndpoint; }
        /** Port the broker listens on (useful with port 0). */
        std::uint16_t port() const { return LocalEndpoint.port(); }
        /** The internal publish/subscribe handle. */
        Hub hub() const { return Core->hub(); }
        /**
         * The login throttle of this broker. Other front ends (the REST API) share it, so that a user name blocked over
         * one protocol is blocked over the other and the failure budget is not doubled.
         */
        std::shared_ptr<LoginThrottle> throttle() const { return Throttle; }

        /** Number of open client connections (including those that have not sent CONNECT yet). */
        std::size_t connectionCount() const { return Core->tracker()->total(); }
        /** Number of connection objects that still exist (they are gone shortly after the connection ended). */
        std::size_t aliveConnections() const { return Env ? Env->Alive->count() : 0; }
        /** Number of subscriptions (session, filter) of all client sessions, offline ones included. 0 after shutdown. Throws std::logic_error on the io thread. */
        std::size_t subscriptionCount() const;
        /** Number of client sessions, offline ones included. 0 after shutdown. Throws std::logic_error on the io thread. */
        std::size_t clientCount() const;

        /**
         * See the top of this file. Idempotent; blocks for at most about 10 seconds. Not to be called on the io thread of
         * this broker (it would wait for itself): there it logs an error and returns.
         */
        void shutdown();

        /** True if the session store had to detach a thread at shutdown (valid after shutdown()): end with quick_exit. */
        bool abandonedThreads() const { return Store && Store->abandonedThreads(); }

    private:
        Broker();

        template <typename Result, typename Function>
        Result onIoThread(Function Task, Result Fallback) const;
        boost::asio::awaitable<void> acceptLoop();
        /** Runs acceptLoop(); if it ends by an exception that is logged and the loop is started again (not at shutdown). */
        void startAccepting();
        bool onOwnIoThread() const { return std::this_thread::get_id() == IoThreadId; }
        void acceptOne(boost::asio::ip::tcp::socket Socket);
        void beginShutdown();

        // Declaration order is destruction order backwards: the io_context is destroyed last.
        mutable boost::asio::io_context Io;
        std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> Guard;
        std::unique_ptr<boost::asio::thread_pool> AuthPool;
        std::shared_ptr<BrokerCore> Core;
        std::shared_ptr<LoginThrottle> Throttle;
        std::shared_ptr<ConnectionEnv> Env;
        std::unique_ptr<boost::asio::ip::tcp::acceptor> Acceptor;
        boost::asio::ip::tcp::endpoint LocalEndpoint;
        std::shared_ptr<SessionStore> Store;
        std::thread IoThread;
        std::thread::id IoThreadId;
        std::atomic<bool> IoRunning{false};
        mutable std::mutex ShutdownMutex;
        bool ShutDown = false;
    };
}
