#include "Broker/PgSessionStore.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>

#include "Broker/PgSessionWriter.h"
#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    using Kind = SessionStoreError::Kind;

    namespace
    {
        void completeAll(std::vector<PgBarrier> &Barriers, bool Durable)
        {
            for (auto &Barrier : Barriers)
            {
                try
                {
                    std::move(Barrier).complete(Durable);
                }
                catch (const std::exception &Error)
                {
                    DT_LOG_ERROR() << "a barrier of the session store failed to complete: " << Error.what();
                }
                catch (...)
                {
                    DT_LOG_ERROR() << "a barrier of the session store failed to complete";
                }
            }
            Barriers.clear();
        }

        // --- start: lock, schema, expiry ---

        /** Takes the lock that makes this broker the only one of the schema. The connection is kept for the life of the store. */
        std::unique_ptr<pqxx::connection> takeBrokerLock(const SessionDatabase &Db)
        {
            auto Connection = pgOpenConnection(Db, PgSessionConfig::ConnectTimeout);
            {
                pqxx::nontransaction Tx(*Connection);
                const pqxx::result Result = Tx.exec(PgSql::BrokerLock);
                if (Result.size() != 1 || Result[0].size() != 1)
                    throw SessionStoreError(Kind::Unreachable, "unexpected driver error");
                // NULL: current_schema() is NULL, the search_path names no schema that exists
                if (Result[0][0].is_null())
                    throw SessionStoreError(Kind::Database, "SQLSTATE 3F000");
                if (!Result[0][0].as<bool>())
                    throw SessionStoreError(Kind::InUse);
            }
            return Connection;
        }

        bool tablesExist(pqxx::work &Tx)
        {
            return Tx.query_value<bool>(PgSql::TablesExist);
        }

        /** Creates the tables if one is missing, expires and stamps the sessions. */
        void prepare(pqxx::connection &Connection, std::int64_t NowMs, std::int64_t MaxExpirySeconds,
                     const std::atomic<bool> &Abandoned)
        {
            pqxx::work Tx(Connection);
            if (!tablesExist(Tx))
            {
                // serialized, and checked again: a tool that applies the schema by hand may have created them meanwhile
                (void)Tx.exec(PgSql::SchemaLock);
                if (!tablesExist(Tx))
                {
                    try
                    {
                        for (const std::string &Statement : pgSplitSql(PgSql::schema()))
                            (void)Tx.exec(Statement);
                    }
                    catch (const pqxx::sql_error &Error)
                    {
                        if (Error.sqlstate() == "42501")
                            throw SessionStoreError(Kind::MissingTables);
                        throw;
                    }
                }
            }
            const auto Expired = Tx.exec(PgSql::DeleteExpired, pqxx::params{NowMs, MaxExpirySeconds}).affected_rows();
            (void)Tx.exec(PgSql::StampDisconnected, pqxx::params{NowMs});
            // connect() gave up waiting: nothing of the start-up may be committed for a broker that does not start
            if (Abandoned.load())
                throw SessionStoreError(Kind::Timeout);
            Tx.commit();
            if (Expired > 0)
                DT_LOG_INFO() << "expired MQTT sessions removed from the database (sessions=" << Expired << ")";
        }

        /**
         * Reads all sessions with their subscriptions, outbound entries and inbound identifiers. A row that cannot be
         * understood (an unknown protocol, QoS or origin, an identifier out of range) is skipped with a warning; it must
         * not keep the broker from starting.
         */
        std::vector<SessionSnapshot> load(pqxx::connection &Connection)
        {
            using Column = pqxx::row::size_type;
            std::vector<SessionSnapshot> Sessions;
            std::unordered_map<std::int64_t, std::size_t> Index;
            pqxx::nontransaction Tx(Connection);

            for (const auto &Row : Tx.exec(PgSql::LoadSessions))
            {
                const auto Id = Row[Column{0}].as<std::int64_t>();
                auto Snapshot = pgSessionFromDb(Id, Row[Column{1}].as<std::string>(), Row[Column{2}].as<std::optional<std::string>>(),
                                                Row[Column{3}].as<std::int16_t>(), Row[Column{4}].as<std::int64_t>(),
                                                Row[Column{5}].as<std::optional<std::int64_t>>());
                if (Snapshot)
                {
                    Index.emplace(Id, Sessions.size());
                    Sessions.push_back(std::move(*Snapshot));
                }
                else
                    DT_LOG_WARN() << "stored MQTT session skipped: it has an unknown protocol or an invalid value (session=" << Id
                                  << ")";
            }

            for (const auto &Row : Tx.exec(PgSql::LoadSubscriptions))
            {
                const auto Id = Row[Column{0}].as<std::int64_t>();
                const auto At = Index.find(Id);
                if (At == Index.end())
                    continue;
                auto Subscription = pgSubscriptionFromDb(Row[Column{1}].as<std::string>(), Row[Column{2}].as<std::int16_t>(),
                                                         Row[Column{3}].as<bool>());
                if (Subscription)
                    Sessions[At->second].Subscriptions.push_back(std::move(*Subscription));
                else
                    DT_LOG_WARN() << "stored subscription skipped: invalid QoS (session=" << Id << ")";
            }

            for (const auto &Row : Tx.exec(PgSql::LoadOutbound))
            {
                const auto Id = Row[Column{0}].as<std::int64_t>();
                const auto At = Index.find(Id);
                if (At == Index.end())
                    continue;
                const auto Seq = Row[Column{1}].as<std::int64_t>();
                const auto Payload = Row[Column{7}].as<pqxx::bytes>();
                std::vector<std::uint8_t> Octets(Payload.size());
                for (std::size_t I = 0; I < Payload.size(); ++I)
                    Octets[I] = static_cast<std::uint8_t>(Payload[I]);
                auto Entry = pgEntryFromDb(Seq, Row[Column{2}].as<std::int32_t>(), Row[Column{3}].as<std::int16_t>(),
                                           Row[Column{4}].as<bool>(), Row[Column{5}].as<std::int16_t>(),
                                           Row[Column{6}].as<std::string>(), std::move(Octets), Row[Column{8}].as<std::int64_t>());
                if (Entry)
                    Sessions[At->second].Outbound.push_back(std::move(*Entry));
                else
                    DT_LOG_WARN() << "stored message skipped: invalid value (session=" << Id << ", seq=" << Seq << ")";
            }
            // The schema has a unique key on (session, packet id), but a table from before that key may still hold two
            // entries with one identifier. They cannot both be in flight: the one with the lower seq (the older) stays.
            for (auto &Session : Sessions)
            {
                auto [Entries, Dropped] = pgDedupeByPacketId(std::move(Session.Outbound));
                Session.Outbound = std::move(Entries);
                if (Dropped > 0)
                    DT_LOG_WARN() << "stored messages skipped: they share a packet identifier with an older one (session="
                                  << Session.Id << ", dropped=" << Dropped << ")";
            }

            for (const auto &Row : Tx.exec(PgSql::LoadInbound))
            {
                const auto Id = Row[Column{0}].as<std::int64_t>();
                const auto At = Index.find(Id);
                if (At == Index.end())
                    continue;
                if (auto PacketId = pgPacketIdFromDb(Row[Column{1}].as<std::int32_t>()))
                    Sessions[At->second].InboundQos2.push_back(*PacketId);
                else
                    DT_LOG_WARN() << "stored packet identifier skipped: out of range (session=" << Id << ")";
            }
            return Sessions;
        }

        /** What the setup thread hands to connect(). */
        struct SetupState
        {
            std::mutex Mutex;
            std::condition_variable Cv;
            bool Done = false;
            /** Set by connect() when it stopped waiting: the thread then rolls back, closes its connections and ends. */
            std::atomic<bool> Abandoned{false};
            std::unique_ptr<pqxx::connection> Writer;
            std::unique_ptr<pqxx::connection> Lock;
            std::optional<SessionStoreError> Error;
        };
    }


    // --- the store ---

    struct PgSessionStoreState
    {
        explicit PgSessionStoreState(SessionDatabase Database) : Db(std::move(Database)) {}

        SessionDatabase Db;
        PgWriterQueue Queue;
        std::unique_ptr<PgBatchWriter> Writer;

        /** Guards the flags below and the in-flight barriers; signalled when one of them changes. */
        std::mutex Mutex;
        std::condition_variable Cv;
        bool WriterDone = false;
        bool LockDone = false;
        bool LockStop = false;
        /** Barriers of the batch the writer is applying right now: completed by the writer, or by shutdown if it is stuck. */
        std::vector<PgBarrier> InFlight;

        /** The lock thread's connection while it runs a statement (to cancel it at shutdown). */
        std::mutex LockActiveMutex;
        pqxx::connection *LockActive = nullptr;

        std::thread WriterThread;
        std::thread LockThread;
        std::atomic<bool> ShutDown{false};
        /** A thread of the store (writer, lock) did not end in time and was detached. */
        std::atomic<bool> Detached{false};

        std::vector<PgBarrier> takeInFlight()
        {
            std::lock_guard Guard(Mutex);
            std::vector<PgBarrier> Taken = std::move(InFlight);
            InFlight.clear();
            return Taken;
        }

        bool waitFor(bool PgSessionStoreState::*Flag, std::chrono::milliseconds Timeout)
        {
            std::unique_lock Guard(Mutex);
            return Cv.wait_for(Guard, Timeout, [&] { return this->*Flag; });
        }
    };

    namespace
    {
        /** Applies the queue in batches; barriers complete after the batch they are in is committed. */
        void writerMain(std::shared_ptr<PgSessionStoreState> S)
        {
            try
            {
                while (auto Batch = S->Queue.waitBatch())
                {
                    {
                        std::lock_guard Guard(S->Mutex);
                        S->InFlight = std::move(Batch->Barriers);
                    }
                    if (!Batch->Ops.empty() && !S->Writer->apply(Batch->Ops))
                        break; // stopping: the barriers of this batch are completed with false below
                    auto Done = S->takeInFlight();
                    completeAll(Done, true);
                }
            }
            catch (const std::exception &Error)
            {
                DT_LOG_ERROR() << "the writer of the session store stopped: " << Error.what();
            }
            catch (...)
            {
                DT_LOG_ERROR() << "the writer of the session store stopped";
            }
            // Nothing is accepted any more; whoever still waits is told that the data is not durable.
            S->Queue.close();
            auto Pending = S->takeInFlight();
            completeAll(Pending, false);
            auto Queued = S->Queue.takeRemainingBarriers();
            completeAll(Queued, false);
            S->Writer->closeConnection();
            {
                std::lock_guard Guard(S->Mutex);
                S->WriterDone = true;
            }
            S->Cv.notify_all();
        }

        /**
         * Keeps the connection that holds the lock open until the store stops. A lost connection means the lock is gone:
         * that is said once, and the broker runs on.
         */
        void lockMain(std::shared_ptr<PgSessionStoreState> S, std::unique_ptr<pqxx::connection> Connection)
        {
            for (;;)
            {
                {
                    std::unique_lock Guard(S->Mutex);
                    if (S->Cv.wait_for(Guard, PgSessionConfig::LockCheckInterval, [&] { return S->LockStop; }))
                        break;
                }
                try
                {
                    {
                        std::lock_guard Guard(S->LockActiveMutex);
                        S->LockActive = Connection.get();
                    }
                    pqxx::nontransaction Tx(*Connection);
                    (void)Tx.exec("SELECT 1");
                    std::lock_guard Guard(S->LockActiveMutex);
                    S->LockActive = nullptr;
                }
                catch (...)
                {
                    {
                        std::lock_guard Guard(S->LockActiveMutex);
                        S->LockActive = nullptr;
                    }
                    {
                        std::lock_guard Guard(S->Mutex);
                        if (S->LockStop)
                            break; // cancelled by shutdown, not lost
                    }
                    DT_LOG_WARN() << "the connection that holds the exclusive lock of the MQTT session database was lost: the "
                                     "lock is gone, so a second broker could use the same sessions now";
                    break;
                }
            }
            // closing the connection releases the lock
            try
            {
                Connection.reset();
            }
            catch (...)
            {
            }
            {
                std::lock_guard Guard(S->Mutex);
                S->LockDone = true;
            }
            S->Cv.notify_all();
        }

        /** Waits on a thread that the store started: joins it if it finished, otherwise lets it go (it holds the shared state). */
        void joinOrDetach(std::thread &Thread, bool Finished, const char *Name, std::atomic<bool> &Detached)
        {
            if (!Thread.joinable())
                return;
            if (Finished)
                Thread.join();
            else
            {
                DT_LOG_ERROR() << "the " << Name << " of the session store did not stop in time";
                Detached.store(true);
                Thread.detach();
            }
        }

        /** Number of connect/setup threads that were let go after the time limit and have not ended yet. */
        std::atomic<int> AbandonedSetupThreads{0};
    }

    PgSessionStore::PgSessionStore(std::shared_ptr<PgSessionStoreState> Shared) : State(std::move(Shared)) {}

    PgSessionStore::Opened PgSessionStore::connect(const SessionDatabase &Db, const BrokerLimits &Limits, std::int64_t NowMs)
    {
        const std::int64_t MaxExpirySeconds = static_cast<std::int64_t>(Limits.SessionExpiryMaxSeconds);

        // Only connecting and preparing are bounded: loading a large backlog must not make the broker unstartable. The
        // work runs on a thread so that the overall time can be limited; a thread that is still busy after the time
        // is let go and closes whatever it opened when it ends.
        auto Setup = std::make_shared<SetupState>();
        std::thread([Setup, Db, NowMs, MaxExpirySeconds]() {
            std::unique_ptr<pqxx::connection> Writer;
            std::unique_ptr<pqxx::connection> Lock;
            std::optional<SessionStoreError> Error;
            try
            {
                Writer = pgOpenConnection(Db, PgSessionConfig::ConnectTimeout);
                if (Setup->Abandoned.load())
                    throw SessionStoreError(Kind::Timeout);
                Lock = takeBrokerLock(Db);
                if (Setup->Abandoned.load())
                    throw SessionStoreError(Kind::Timeout);
                prepare(*Writer, NowMs, MaxExpirySeconds, Setup->Abandoned);
            }
            catch (const std::exception &Failure)
            {
                Error = pgToStoreError(Failure);
            }
            catch (...)
            {
                Error = SessionStoreError(Kind::Unreachable, "unexpected driver error");
            }
            if (Error || Setup->Abandoned.load())
            {
                // closing the connections releases the advisory lock
                Writer.reset();
                Lock.reset();
            }
            {
                std::lock_guard Guard(Setup->Mutex);
                Setup->Writer = std::move(Writer);
                Setup->Lock = std::move(Lock);
                Setup->Error = std::move(Error);
                Setup->Done = true;
                // the thread was let go by connect(): from here on it only notifies and ends
                if (Setup->Abandoned.load())
                    AbandonedSetupThreads.fetch_sub(1);
            }
            Setup->Cv.notify_all();
        }).detach();

        std::unique_ptr<pqxx::connection> Writer;
        std::unique_ptr<pqxx::connection> Lock;
        {
            std::unique_lock Guard(Setup->Mutex);
            if (!Setup->Cv.wait_for(Guard, PgSessionConfig::ConnectTimeout, [&] { return Setup->Done; }))
            {
                // The thread notices at its next step, rolls back what it has not committed and closes its connections.
                // (under the mutex: the thread has not set Done, so it will see Abandoned and count itself out)
                AbandonedSetupThreads.fetch_add(1);
                Setup->Abandoned.store(true);
                throw SessionStoreError(Kind::Timeout);
            }
            if (Setup->Error)
                throw *Setup->Error;
            Writer = std::move(Setup->Writer);
            Lock = std::move(Setup->Lock);
        }

        std::vector<SessionSnapshot> Sessions;
        try
        {
            Sessions = load(*Writer);
        }
        catch (const std::exception &Failure)
        {
            Lock.reset();
            Writer.reset();
            throw pgToStoreError(Failure);
        }

        auto Shared = std::make_shared<PgSessionStoreState>(Db);
        Shared->Writer = std::make_unique<PgBatchWriter>(
            Shared->Queue, [Db = Shared->Db] { return pgOpenConnection(Db, PgSessionConfig::AcquireTimeout); }, std::move(Writer));
        Shared->LockThread = std::thread(lockMain, Shared, std::move(Lock));
        Shared->WriterThread = std::thread(writerMain, Shared);

        Opened Result;
        Result.Store.reset(new PgSessionStore(std::move(Shared)));
        Result.Sessions = std::move(Sessions);
        return Result;
    }

    PgSessionStore::~PgSessionStore()
    {
        try
        {
            shutdown(std::chrono::seconds(2));
        }
        catch (...)
        {
        }
    }

    void PgSessionStore::submit(Op Change)
    {
        (void)State->Queue.submit(std::move(Change));
    }

    void PgSessionStore::barrier(boost::asio::any_io_executor Executor, BarrierHandler Done)
    {
        PgBarrier Barrier;
        Barrier.Executor = std::move(Executor);
        Barrier.Handler = std::move(Done);
        // Shut down (or the writer is gone): the handler is still invoked, with false, posted to its executor.
        if (!State->Queue.addBarrier(Barrier))
            std::move(Barrier).complete(false);
    }

    std::size_t PgSessionStore::queued() const
    {
        return State->Queue.queued();
    }

    void PgSessionStore::shutdown(std::chrono::milliseconds Timeout)
    {
        PgSessionStoreState &S = *State;
        if (S.ShutDown.exchange(true))
            return;

        // Everything submitted so far is stored (or the time is up).
        struct Flush
        {
            std::mutex Mutex;
            std::condition_variable Cv;
            bool Done = false;
        };
        auto Waiter = std::make_shared<Flush>();
        PgBarrier Last;
        Last.Internal = [Waiter](bool) {
            {
                std::lock_guard Guard(Waiter->Mutex);
                Waiter->Done = true;
            }
            Waiter->Cv.notify_all();
        };
        if (S.Queue.addBarrier(Last))
        {
            std::unique_lock Guard(Waiter->Mutex);
            if (!Waiter->Cv.wait_for(Guard, Timeout, [&] { return Waiter->Done; }))
                DT_LOG_WARN() << "the session database did not take all changes within " << Timeout.count() / 1000
                              << " seconds: they are lost (queued=" << S.Queue.queued() << ")";
        }

        S.Queue.close();
        S.Queue.abort();

        // The writer ends after the statement it is in; a statement that hangs is cancelled.
        bool WriterEnded = S.waitFor(&PgSessionStoreState::WriterDone, PgSessionConfig::StopGrace);
        if (!WriterEnded)
        {
            S.Writer->cancel();
            WriterEnded = S.waitFor(&PgSessionStoreState::WriterDone, std::chrono::seconds(10));
        }
        joinOrDetach(S.WriterThread, WriterEnded, "writer", S.Detached);
        if (!WriterEnded)
        {
            // It is stuck: nobody may wait for its barriers any longer.
            auto Pending = S.takeInFlight();
            completeAll(Pending, false);
            auto Queued = S.Queue.takeRemainingBarriers();
            completeAll(Queued, false);
        }

        // Closing the lock connection releases the lock.
        {
            std::lock_guard Guard(S.Mutex);
            S.LockStop = true;
        }
        S.Cv.notify_all();
        bool LockEnded = S.waitFor(&PgSessionStoreState::LockDone, PgSessionConfig::StopGrace);
        if (!LockEnded)
        {
            {
                std::lock_guard Guard(S.LockActiveMutex);
                if (S.LockActive != nullptr)
                {
                    try
                    {
                        S.LockActive->cancel_query();
                    }
                    catch (...)
                    {
                    }
                }
            }
            LockEnded = S.waitFor(&PgSessionStoreState::LockDone, std::chrono::seconds(10));
        }
        joinOrDetach(S.LockThread, LockEnded, "lock thread", S.Detached);
    }

    bool PgSessionStore::abandonedThreads() const
    {
        return State->Detached.load();
    }

    bool PgSessionStore::setupThreadAbandoned()
    {
        return AbandonedSetupThreads.load() > 0;
    }
}
