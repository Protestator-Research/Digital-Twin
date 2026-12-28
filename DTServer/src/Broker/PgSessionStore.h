#pragma once

// The sessions in PostgreSQL. Port of `PgSessionStore` of DTServerRust/src/broker/persist.rs (see its README section
// "Session persistence (PostgreSQL)"). Database access is blocking libpqxx work on threads of the store:
//  * ONE writer thread applies the queue in transactions (group commit of up to 500 items) and completes the barriers
//    (posted to the executor of each barrier, in the order of the barriers) once everything before them is committed;
//  * one lock thread keeps the connection that holds the session-level advisory lock of the schema ("one broker per
//    session database") and checks it every 30 seconds.
// submit() and barrier() only queue (see SessionStore.h for the threading and lifetime contract).
//
// Creating the store (before the io_context runs; blocks up to 10 s for connecting and preparing, then for the load):
//
//     SessionStoreError is thrown (kind: InvalidUrl, Timeout, Unreachable, Database, MissingTables, InUse)
//     PgSessionStore::Opened Opened = PgSessionStore::connect(Database, Limits, nowUnixMs());
//     // Opened.Sessions: the stored sessions (expired ones deleted, connected ones stamped with `now`)
//     std::shared_ptr<SessionStore> Store = std::move(Opened.Store);
//
// Shutting down: Store->shutdown(timeout) (blocking; flushes what was submitted, completes every remaining barrier
// handler with `false`, closes the connections and releases the lock). The destructor does the same with a short
// timeout, so dropping the store never hangs, but then the handlers are posted from the destructor: shut down first.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "Broker/Limits.h"
#include "Broker/SessionStore.h"

namespace DIGITAL_TWIN_SERVER
{
    /** The state shared with the threads of the store (private to PgSessionStore.cpp). */
    struct PgSessionStoreState;

    class PgSessionStore final : public SessionStore
    {
    public:
        /** The store and the sessions it holds. */
        struct Opened
        {
            std::unique_ptr<PgSessionStore> Store;
            std::vector<SessionSnapshot> Sessions;
        };

        /**
         * Connects, prepares the database and returns the store with the sessions it holds. Blocking.
         *
         * An unreachable database is an error (after at most 10 seconds), not a retry loop. The tables are created if one
         * is missing. Sessions whose expiry has passed (`NowMs` against their disconnect time, with the expiry capped at
         * `Limits.SessionExpiryMaxSeconds`, as the broker does) are deleted. Sessions that were still connected when the
         * broker stopped or crashed start their expiry at `NowMs`. Loaded sessions are not cut back.
         *
         * @throws SessionStoreError  The message never contains the URL, the password or the message of the server.
         */
        static Opened connect(const SessionDatabase &Db, const BrokerLimits &Limits, std::int64_t NowMs);

        ~PgSessionStore() override;
        PgSessionStore(const PgSessionStore &) = delete;
        PgSessionStore &operator=(const PgSessionStore &) = delete;

        /** Enqueues a change; never blocks. After shutdown() nothing is accepted. */
        void submit(Op Change) override;

        /** Completes `Done` (posted to `Executor`, exactly once, in barrier order); `false` after shutdown. */
        void barrier(boost::asio::any_io_executor Executor, BarrierHandler Done) override;

        /**
         * Everything submitted so far is stored (or `Timeout` has passed), then the writer ends and the connections are
         * closed. Barriers that did not complete are completed with `false`. Afterwards submit() does nothing and
         * barrier() completes with `false`. A second call returns at once. Blocking; call it from a thread that is not
         * the broker's io thread (or before/after run()).
         *
         * Order at shutdown: a barrier() submitted after the queue was closed completes with `false` at once, so it can
         * complete BEFORE barriers that were queued earlier and are still waiting (the ones the shutdown does not flush complete with
         * `false` too, but later). Handlers must not rely on the order of barriers across the shutdown.
         *
         * The time limit is not a hard bound. `Timeout` limits the wait for the flush; then the writer is given
         * 2 s to end and, if it hangs, 10 s more after its statement was cancelled; the lock thread gets the same
         * (2 s + 10 s). cancel_query() opens a new connection to the server and blocks until it is accepted: on a dead
         * network that is bounded only by the TCP connect timeout of the operating system (about 21 s on Windows,
         * about 2 minutes on Linux), once for the writer and once for the lock thread. Worst case:
         * Timeout + 2 * (2 s + cancel_query + 10 s). A thread that still has not ended is detached (and logged) and ends
         * on its own; the shared state outlives it.
         */
        void shutdown(std::chrono::milliseconds Timeout) override;

        /** Items waiting for the writer. */
        std::size_t queued() const;

        /**
         * True if shutdown() had to detach the writer or the lock thread (they were stuck in libpq). Valid after
         * shutdown(). The process must then not run static destruction or curl_global_cleanup(): end it with quick_exit.
         */
        bool abandonedThreads() const override;

        /**
         * True while a connect()/setup thread that connect() let go after its time limit is still alive (process wide).
         * connect() threw SessionStoreError(Timeout) in that case; the thread may still be inside libpq.
         */
        static bool setupThreadAbandoned();

    private:
        explicit PgSessionStore(std::shared_ptr<PgSessionStoreState> State);

        std::shared_ptr<PgSessionStoreState> State;
    };
}
