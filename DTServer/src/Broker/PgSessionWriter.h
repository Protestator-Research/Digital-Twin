#pragma once

// The database side of the PostgreSQL session store: opening connections, the statement of every Op, error
// classification for libpqxx exceptions, and the writer that applies a batch with retries. Everything here is
// blocking; the store runs it on its writer thread. Port of the writer part of DTServerRust/src/broker/persist.rs.

#include <pqxx/pqxx>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "Broker/PgSessionLogic.h"

namespace DIGITAL_TWIN_SERVER
{
    /**
     * A change the database cannot take because of its data (the equivalent of the Rust `sqlx::Error::Encode`, or of
     * SQLSTATE 22021): thrown before sending when a text parameter contains a NUL, because libpq would silently cut the
     * text there.
     */
    class PgDataError : public std::runtime_error
    {
    public:
        explicit PgDataError(const std::string &What) : std::runtime_error(What) {}
        static constexpr const char *Sqlstate = "22021";
    };

    /** True for errors that are about the data of one change (see pgIsDataSqlstate): the change is skipped, not retried. */
    bool pgIsDataError(const std::exception &Error);

    /**
     * The primary message of a libpq error text: the first line without the severity prefix ("ERROR:  "). The lines
     * after it (DETAIL, CONTEXT, ...) can hold data values and are left out, as Rust logs only `db.message()`.
     */
    std::string pgPrimaryMessage(std::string_view Message);

    /**
     * A description for the log that contains nothing secret. `Detail` adds the message of the server, which is only
     * safe once the connection is authenticated (an authentication failure names the user).
     */
    std::string pgDescribeError(const std::exception &Error, bool Detail);

    /** The error `connect` reports for an exception (messages as in Rust, never the URL or the server's message). */
    SessionStoreError pgToStoreError(const std::exception &Error);

    /**
     * The keywords that the URL (or connection string) sets, parsed by libpq (PQconninfoParse; defaults are not
     * included). Throws SessionStoreError InvalidUrl for anything libpq cannot parse (an empty URL included); the text
     * of libpq, which quotes the URL, is dropped.
     */
    std::set<std::string> pgUrlKeys(const std::string &Url);

    /**
     * Opens a connection with the settings of the store: application name, connect timeout, keepalives (unless the URL
     * sets them), UTF8 as client encoding, the hex format for bytea, a statement timeout of 30 s and the `search_path`
     * of `Db.Schema`. Throws SessionStoreError (InvalidUrl) for a URL libpq cannot parse, otherwise pqxx exceptions; the
     * messages may contain the URL: callers must not log them (use pgDescribeError).
     */
    std::unique_ptr<pqxx::connection> pgOpenConnection(const SessionDatabase &Db, std::chrono::seconds ConnectTimeout);

    /** Applies one op inside the transaction (the statements of PgSql). Throws on a database error. */
    void pgApplyOp(pqxx::work &Tx, const Op &Change);

    /** Runs the ops in one transaction and commits. Throws on a database error (the transaction is rolled back). */
    void pgRunBatch(pqxx::connection &Connection, std::span<const Op> Ops);

    /**
     * Applies batches of ops with the retry rules of the Rust writer: every error except a data error is retried
     * (after 200 ms, doubling up to 5 s) for as long as it lasts (a lost connection is reopened with `Open`); the stall
     * is logged once a minute. A batch the database refuses for its data is split into single changes, and the ones
     * that fail are skipped and logged. Used by one thread at a time (cancel() excepted).
     */
    class PgBatchWriter
    {
    public:
        using Opener = std::function<std::unique_ptr<pqxx::connection>()>;

        /** `Queue` provides abort() and the sleeping; `Initial` is an open connection to start with (or null). */
        PgBatchWriter(PgWriterQueue &Queue, Opener Open, std::unique_ptr<pqxx::connection> Initial = {});
        ~PgBatchWriter();

        PgBatchWriter(const PgBatchWriter &) = delete;
        PgBatchWriter &operator=(const PgBatchWriter &) = delete;

        /** False: the queue was aborted before the batch was applied (the caller stops). True: applied or skipped. */
        bool apply(std::span<const Op> Ops);

        /** The last attempt failed with something that is not a data error. */
        bool failing() const { return Failing; }

        /** Cancels the statement that is running (thread-safe, for shutdown). */
        void cancel();
        /** Closes the connection (the writer thread, at its end). */
        void closeConnection();

    private:
        enum class Outcome
        {
            Ok,
            DataError,
            Aborted
        };

        Outcome runWithRetry(std::span<const Op> Ops, std::string &DataErrorText);
        void ensureConnection();
        void dropConnectionIfBroken(const std::exception &Error);
        /** Handles an error that is retried: drops a broken connection, logs the stall. True: the queue was aborted. */
        bool transientFailure(const std::exception &Error);

        PgWriterQueue &Queue;
        Opener Open;
        std::mutex ConnMutex;
        std::unique_ptr<pqxx::connection> Connection;
        /** The last attempt failed (so that the log says it once, not per retry). */
        bool Failing = false;
        /** When the stall was last logged (repeated every minute). */
        std::optional<std::chrono::steady_clock::time_point> LastWarned;
    };
}
