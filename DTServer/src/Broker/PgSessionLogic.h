#pragma once

// The part of the PostgreSQL session store that does not need a database: the SQL statements, the encodings between
// the broker's types and the columns, the backlog accounting, the queue the writer takes its batches from, and the
// classification of errors. Port of the pure parts of DTServerRust/src/broker/persist.rs.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "Broker/SessionStore.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Tuning constants of the store (the values of the Rust store). */
    namespace PgSessionConfig
    {
        /** Overall time `PgSessionStore::connect` may take to connect and prepare. */
        inline constexpr std::chrono::seconds ConnectTimeout{10};
        /** Time the writer waits for a connection (libpq connect_timeout of the writer's connection). */
        inline constexpr std::chrono::seconds AcquireTimeout{5};
        /** A statement that runs longer is cancelled by the server and retried like a lost connection. */
        inline constexpr const char *StatementTimeoutMs = "30000";
        /** Most items (ops and barriers) that share one transaction. */
        inline constexpr std::size_t BatchSize = 500;
        /** Wait before the first retry of a batch, doubled up to BackoffMax. */
        inline constexpr std::chrono::milliseconds BackoffStart{200};
        inline constexpr std::chrono::milliseconds BackoffMax{5000};
        /** Queued items from which the writer stops accepting Enqueue ops. */
        inline constexpr std::size_t MaxBacklogItems = 100'000;
        /** Topic and payload bytes of the queued Enqueue ops from which the writer stops accepting them. */
        inline constexpr std::size_t MaxBacklogBytes = 64u * 1024u * 1024u;
        /** How often the connection that holds the broker lock is checked. */
        inline constexpr std::chrono::seconds LockCheckInterval{30};
        /** A stall of the writer is logged again after this long. */
        inline constexpr std::chrono::seconds StallLogInterval{60};
        /** Time shutdown waits for a thread to end after the flush (then it cancels the running statement). */
        inline constexpr std::chrono::seconds StopGrace{2};
    }

    /**
     * The statements, in one place (verbatim from the Rust store). Table names are unqualified: the schema is
     * whatever the `search_path` of the connection selects. Every statement that touches the children of a session is
     * safe when the session row is gone: inserts are guarded by `WHERE EXISTS`, updates and deletes just match
     * nothing, so no foreign key violation can abort a batch.
     */
    namespace PgSql
    {
        /** The schema (sql/0001_mqtt_session.sql, embedded at build time). */
        std::string_view schema();

        /**
         * Do the four tables exist (in the schema of the `search_path`)? PostgreSQL checks the CREATE privilege before
         * it looks at `IF NOT EXISTS`, so the DDL only runs when something is missing.
         */
        inline constexpr const char *TablesExist =
            "SELECT to_regclass('mqtt_session') IS NOT NULL AND to_regclass('mqtt_subscription') IS NOT NULL "
            "AND to_regclass('mqtt_outbound') IS NOT NULL AND to_regclass('mqtt_inbound_qos2') IS NOT NULL";

        /** One broker per schema: session-level advisory lock on a key derived from a fixed seed and the schema. */
        inline constexpr const char *BrokerLock = "SELECT pg_try_advisory_lock(hashtextextended(current_schema(), 7364502))";

        /** Serializes the schema creation of brokers that start at the same moment. */
        inline constexpr const char *SchemaLock = "SELECT pg_advisory_xact_lock(7364501)";
        /** The key of SchemaLock (the tests hold the lock under this key). */
        inline constexpr std::int64_t SchemaLockKey = 7364501;

        /** `$1` now, `$2` the longest expiry in seconds. */
        inline constexpr const char *DeleteExpired =
            "DELETE FROM mqtt_session "
            "WHERE disconnected_at_ms IS NOT NULL AND disconnected_at_ms <= $1::bigint - LEAST(expiry_s, $2::bigint) * 1000";

        /** Sessions that were connected when the broker stopped or crashed start their expiry now. */
        inline constexpr const char *StampDisconnected =
            "UPDATE mqtt_session SET disconnected_at_ms = $1 WHERE disconnected_at_ms IS NULL";

        inline constexpr const char *LoadSessions =
            "SELECT session_id, client_id, username, protocol, expiry_s, disconnected_at_ms FROM mqtt_session ORDER BY "
            "session_id";

        inline constexpr const char *LoadSubscriptions =
            "SELECT session_id, filter, qos, no_local FROM mqtt_subscription ORDER BY session_id, filter";

        inline constexpr const char *LoadOutbound =
            "SELECT session_id, seq, packet_id, qos, pubrec_received, origin, topic, payload, received_at_ms "
            "FROM mqtt_outbound ORDER BY session_id, seq";

        inline constexpr const char *LoadInbound =
            "SELECT session_id, packet_id FROM mqtt_inbound_qos2 ORDER BY session_id, packet_id";

        /** PutSession: whatever is stored for this session id or client id goes. `$1` session id, `$2` client id. */
        inline constexpr const char *DeleteForPut = "DELETE FROM mqtt_session WHERE session_id = $1 OR client_id = $2";

        /** `$1` id, `$2` client id, `$3` user name, `$4` protocol, `$5` expiry, `$6` disconnect time. */
        inline constexpr const char *InsertSession =
            "INSERT INTO mqtt_session (session_id, client_id, username, protocol, expiry_s, disconnected_at_ms) "
            "VALUES ($1, $2, $3, $4, $5, $6)";

        /** `$1` id, `$2` expiry, `$3` disconnect time. */
        inline constexpr const char *UpdateSession =
            "UPDATE mqtt_session SET expiry_s = $2, disconnected_at_ms = $3 WHERE session_id = $1";

        inline constexpr const char *DeleteSession = "DELETE FROM mqtt_session WHERE session_id = $1";

        /** `$1` id, `$2` filter, `$3` QoS, `$4` No Local. */
        inline constexpr const char *SetSubscription =
            "INSERT INTO mqtt_subscription (session_id, filter, qos, no_local) "
            "SELECT $1::bigint, $2::text, $3::smallint, $4::boolean "
            "WHERE EXISTS (SELECT 1 FROM mqtt_session WHERE session_id = $1) "
            "ON CONFLICT (session_id, filter) DO UPDATE SET qos = EXCLUDED.qos, no_local = EXCLUDED.no_local";

        inline constexpr const char *RemoveSubscription = "DELETE FROM mqtt_subscription WHERE session_id = $1 AND filter = $2";

        /** `$1` id, `$2` seq, `$3` packet id, `$4` QoS, `$5` PUBREC received, `$6` origin, `$7` topic, `$8` payload, `$9` receive time. */
        inline constexpr const char *Enqueue =
            "INSERT INTO mqtt_outbound (session_id, seq, packet_id, qos, pubrec_received, origin, topic, payload, "
            "received_at_ms) "
            "SELECT $1::bigint, $2::bigint, $3::integer, $4::smallint, $5::boolean, $6::smallint, $7::text, $8::bytea, "
            "$9::bigint "
            "WHERE EXISTS (SELECT 1 FROM mqtt_session WHERE session_id = $1) "
            "ON CONFLICT (session_id, seq) DO UPDATE SET packet_id = EXCLUDED.packet_id, qos = EXCLUDED.qos, "
            "pubrec_received = EXCLUDED.pubrec_received, origin = EXCLUDED.origin, topic = EXCLUDED.topic, "
            "payload = EXCLUDED.payload, received_at_ms = EXCLUDED.received_at_ms";

        inline constexpr const char *OutboundPubrec =
            "UPDATE mqtt_outbound SET pubrec_received = true WHERE session_id = $1 AND seq = $2";

        inline constexpr const char *DeleteOutbound = "DELETE FROM mqtt_outbound WHERE session_id = $1 AND seq = $2";

        inline constexpr const char *AddInbound =
            "INSERT INTO mqtt_inbound_qos2 (session_id, packet_id) "
            "SELECT $1::bigint, $2::integer "
            "WHERE EXISTS (SELECT 1 FROM mqtt_session WHERE session_id = $1) "
            "ON CONFLICT (session_id, packet_id) DO NOTHING";

        inline constexpr const char *RemoveInbound = "DELETE FROM mqtt_inbound_qos2 WHERE session_id = $1 AND packet_id = $2";

        /** A statement with the number of its parameters (for the tests). */
        struct Statement
        {
            const char *Text;
            std::size_t Parameters;
        };

        /** Every statement. */
        inline constexpr std::array<Statement, 20> All{{
            {TablesExist, 0},
            {BrokerLock, 0},
            {SchemaLock, 0},
            {DeleteExpired, 2},
            {StampDisconnected, 1},
            {LoadSessions, 0},
            {LoadSubscriptions, 0},
            {LoadOutbound, 0},
            {LoadInbound, 0},
            {DeleteForPut, 2},
            {InsertSession, 6},
            {UpdateSession, 3},
            {DeleteSession, 1},
            {SetSubscription, 4},
            {RemoveSubscription, 2},
            {Enqueue, 9},
            {OutboundPubrec, 2},
            {DeleteOutbound, 2},
            {AddInbound, 2},
            {RemoveInbound, 2},
        }};
    }

    // --- encodings (mqtt_session.protocol, qos, origin, ids) ---

    /** `mqtt_session.protocol`: the protocol level of the CONNECT. */
    std::int16_t pgProtocolToDb(ProtocolVersion Version);
    std::optional<ProtocolVersion> pgProtocolFromDb(std::int16_t Value);
    std::int16_t pgQosToDb(QoS Level);
    std::optional<QoS> pgQosFromDb(std::int16_t Value);
    /** `mqtt_outbound.origin`: 0 = a client, 1 = the server. */
    std::int16_t pgOriginToDb(Origin Value);
    std::optional<Origin> pgOriginFromDb(std::int16_t Value);
    std::int64_t pgIdToDb(SessionId Id);
    std::optional<SessionId> pgIdFromDb(std::int64_t Value);
    /** A packet identifier is 1 to 65535. */
    std::optional<std::uint16_t> pgPacketIdFromDb(std::int32_t Value);

    // --- rows to snapshots (nullopt: the row cannot be understood) ---

    std::optional<SessionSnapshot> pgSessionFromDb(std::int64_t Id, std::string ClientId, std::optional<std::string> Username,
                                                   std::int16_t Protocol, std::int64_t ExpirySeconds,
                                                   std::optional<std::int64_t> DisconnectedAtMs);
    std::optional<StoredSubscription> pgSubscriptionFromDb(std::string Filter, std::int16_t Qos, bool NoLocal);
    std::optional<StoredEntry> pgEntryFromDb(std::int64_t Seq, std::int32_t PacketId, std::int16_t Qos, bool PubrecReceived,
                                             std::int16_t OriginValue, std::string Topic, std::vector<std::uint8_t> Payload,
                                             std::int64_t ReceivedAtMs);

    /**
     * Keeps the first entry (the lowest seq, they are loaded in that order) of every packet identifier. Returns the
     * kept entries and the number of dropped ones.
     */
    std::pair<std::vector<StoredEntry>, std::size_t> pgDedupeByPacketId(std::vector<StoredEntry> Entries);

    /**
     * The statements of a SQL file: split at semicolons outside of quotes, `--` comments removed, empty statements left
     * out. The schema contains plain statements only (no dollar quoting). The store runs them one by one (the Rust store
     * sends the file as one simple query).
     */
    std::vector<std::string> pgSplitSql(std::string_view Sql);

    /** Name of the alternative of an Op, for logs. */
    const char *pgOpName(const Op &Change);

    // --- errors ---

    /**
     * SQLSTATE classes of errors that are about the data of one change and nothing else: 22 (data exception, e.g. a NUL
     * in a text), 23 (integrity constraint) and 54 (program limit exceeded). They would fail again and again, so the
     * change is skipped (and logged) once the batch was split into single changes. EVERYTHING else is retried with
     * backoff: a visible stall is better than acknowledging a state that is never written.
     */
    bool pgIsDataSqlstate(std::string_view Code);

    /** What the failure of a connection attempt means, derived from the message of libpq (which is NOT passed on). */
    struct PgConnectFailure
    {
        SessionStoreError::Kind Kind;
        /** Fixed text without host, user, password or server message, e.g. "SQLSTATE 28P01" or "I/O error: connection refused". */
        std::string Detail;
    };
    PgConnectFailure pgClassifyConnectFailure(std::string_view LibpqMessage);

    // --- backlog ---

    /**
     * What is queued for the writer, and which ops are given up when the database stays away for long.
     *
     * The queue is unbounded because submit() must never block, so memory is bounded here instead. Only Enqueue is ever
     * dropped, because it is the only op that carries a payload and because losing it leaves a state that is at least
     * consistent: the stored queue has a gap, and the ops that follow for the lost message (OutboundPubrec,
     * DeleteOutbound) find no row and do nothing. It is NOT harmless: the publisher's acknowledgement waits for a
     * barrier, and a barrier does not know that an Enqueue before it was dropped (see the Rust documentation). Every
     * other op would leave something wrong behind (a message that comes back after a restart, a wrong expiry, a wrong
     * subscription, a broken QoS 2 deduplication). Barriers are never dropped.
     */
    class PgBacklog
    {
    public:
        PgBacklog(std::size_t MaxItems, std::size_t MaxBytes);

        /** Topic and payload bytes of an Enqueue; 0 for every other op. */
        static std::size_t weight(const Op &Change);

        /** Counts the op as queued. False: the op has to be dropped. */
        bool admit(const Op &Change);
        /** Counts a barrier as queued. */
        void admitBarrier();
        /** The item was not queued after all. */
        void withdraw(std::size_t Items, std::size_t Bytes);
        /** The writer took items out of the queue. Ends the episode of drops once the backlog is half empty. */
        void release(std::size_t Items, std::size_t Bytes);

        std::size_t queued() const { return Items.load(std::memory_order_relaxed); }
        std::uint64_t dropped() const { return DroppedTotal.load(std::memory_order_relaxed); }
        std::uint64_t droppedInEpisode() const { return DroppedEpisode.load(std::memory_order_relaxed); }
        /** A drop was reported and the backlog has not shrunk since. */
        bool warned() const { return Warned.load(std::memory_order_relaxed); }

    private:
        std::atomic<std::size_t> Items{0};
        std::atomic<std::size_t> EnqueueBytes{0};
        std::atomic<std::uint64_t> DroppedTotal{0};
        std::atomic<std::uint64_t> DroppedEpisode{0};
        std::atomic<bool> Warned{false};
        std::size_t MaxItems;
        std::size_t MaxBytes;
    };

    // --- the queue of the writer ---

    /** A barrier waiting in the queue. */
    struct PgBarrier
    {
        boost::asio::any_io_executor Executor;
        BarrierHandler Handler;
        /** Internal barrier (shutdown, tests): called directly on the thread that completes it instead of posting `Handler`. */
        std::function<void(bool)> Internal;

        /** Completes the barrier: posts the handler to its executor (never inline) or calls Internal. Exactly once. */
        void complete(bool Durable) &&;
    };

    using PgItem = std::variant<Op, PgBarrier>;

    /** The items the writer takes at once: applied in one transaction, then the barriers complete in order. */
    struct PgBatch
    {
        std::vector<Op> Ops;
        std::vector<PgBarrier> Barriers;
        /** Number of queue items (ops and barriers) in this batch. */
        std::size_t Items = 0;
    };

    /**
     * The queue between submit()/barrier() (any thread) and the writer thread. Thread-safe. The backlog accounting
     * (PgBacklog) is part of it.
     */
    class PgWriterQueue
    {
    public:
        PgWriterQueue(std::size_t MaxItems = PgSessionConfig::MaxBacklogItems,
                      std::size_t MaxBytes = PgSessionConfig::MaxBacklogBytes,
                      std::size_t BatchSize = PgSessionConfig::BatchSize);

        /** Queues a change. False: closed or dropped (backlog full, Enqueue only). Never blocks. */
        bool submit(Op Change);
        /** Queues a barrier. False (and `Barrier` untouched): the queue is closed, the caller completes it with false. */
        bool addBarrier(PgBarrier &Barrier);

        /**
         * Blocks until there are items, then takes an item and everything that is waiting behind it (up to the batch
         * size) and releases their share of the backlog. nullopt: abort() was called (items still queued stay in the
         * queue, see takeRemainingBarriers).
         */
        std::optional<PgBatch> waitBatch();

        /** Sleeps up to `Duration`. True: abort() was called (also before). */
        bool sleepUnlessAborted(std::chrono::milliseconds Duration);
        bool aborted() const;

        /** Nothing is accepted any more. */
        void close();
        /** The writer has to stop: wakes waitBatch and sleepUnlessAborted. */
        void abort();
        /** Empties the queue and returns its barriers in order (the ops are forgotten). */
        std::vector<PgBarrier> takeRemainingBarriers();

        std::size_t queued() const { return Backlog.queued(); }
        const PgBacklog &backlog() const { return Backlog; }

    private:
        mutable std::mutex Mutex;
        std::condition_variable Cv;
        std::deque<PgItem> Items;
        bool Closed = false;
        bool Aborted = false;
        std::size_t BatchSize;
        PgBacklog Backlog;
    };
}
