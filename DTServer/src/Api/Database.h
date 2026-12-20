#pragma once

// Connections of the REST API to the history database (PostgreSQL, libpqxx). Port of `connect_lazy` and the error
// mapping of DTServerRust/src/api/mod.rs.
//
//  - Connections are made lazily, when a request needs one, so the API starts (and answers 503) while the database is
//    down. A small pool (8 connections) is shared by the worker threads; a request waits at most 5 seconds for a free one.
//  - Every connection is read-only (`default_transaction_read_only = on`) and has a statement timeout of 15 seconds.
//    Both are set when the connection is opened (the `options` of the URL, if any, stay: ours are appended behind them like
//    in the Rust API) and once more with set_config(). `client_encoding` is UTF8 like with sqlx. The API should still
//    connect with a role that may only SELECT.
//  - TCP keepalives (idle 10 s, interval 5 s, 3 probes; on Linux also tcp_user_timeout 30 s) are set where the URL does not
//    set them, so that a query on a database host that vanished without a reset ends with an error instead of blocking a
//    worker thread for ever.
//  - All calls BLOCK: they run on the worker threads, never on the thread of the I/O.
//  - Accepted deviation from the Rust API: a connection that cannot be opened is always answered 503, also when the
//    server refused the login (wrong password, SQLSTATE 28P01, or an unknown database), which the Rust API answers 500.
//    libpqxx reports every failed connect as `broken_connection` with the text of libpq only; the SQLSTATE of the failed
//    connection is not exposed, and the (localized) text is not parsed. The error text goes to the log in every case.
//  - Errors of the driver are never passed on: classifyDatabaseError() turns them into an ApiError, the details only go
//    to the log. The URL is never logged at all.

#include <condition_variable>
#include <cstddef>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <pqxx/pqxx>

#include "Api/ApiError.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Time a single statement may run, enforced by the database. */
    inline constexpr const char *API_STATEMENT_TIMEOUT_MS = "15000";
    /** Connections of the pool. */
    inline constexpr std::size_t API_MAX_CONNECTIONS = 8;
    /** Time a request waits for a free connection (and for a connection to be opened). */
    inline constexpr int API_ACQUIRE_TIMEOUT_S = 5;

    /**
     * The libpq keywords a connection string (URL or `key=value` form) sets, parsed by libpq itself (PQconninfoParse);
     * nullopt if libpq cannot parse it. The error text of libpq is dropped: it can quote a part of the string.
     */
    std::optional<std::map<std::string, std::string>> parseConnectionString(const std::string &Url);

    /** `options` of the URL (if any) in front of ours: a later `-c name=value` wins. */
    std::string mergeConnectionOptions(const std::optional<std::string> &UrlOptions, const std::string &Ours);

    /**
     * The parameters given to libpqxx next to the URL; a key here replaces the same key of the URL (so `options` is the
     * merge of the options of the URL and ours; the keys that the URL sets itself are left alone where noted in the file).
     */
    std::map<std::string, std::string> connectionParameters(const std::string &Url, const std::optional<std::string> &SearchPath);

    /** The ApiError for an exception of the database layer (logged, never returned). */
    ApiError classifyDatabaseError(const std::exception &E);

    class HistoryDatabase : public std::enable_shared_from_this<HistoryDatabase>
    {
    public:
        /**
         * `Url` is `postgres://user:password@host:port/database` (or a libpq connection string). `SearchPath` selects the
         * schema (used by the tests; production uses the default). Throws ApiStartError (InvalidDatabaseUrl, the message
         * never contains the URL). Does not connect.
         */
        static std::shared_ptr<HistoryDatabase> create(const std::string &Url, const std::optional<std::string> &SearchPath = std::nullopt);

        HistoryDatabase(const HistoryDatabase &) = delete;
        HistoryDatabase &operator=(const HistoryDatabase &) = delete;
        ~HistoryDatabase();

        /** One connection for the duration of a request; goes back to the pool when destroyed. */
        class Lease
        {
        public:
            Lease(Lease &&Other) noexcept;
            Lease &operator=(Lease &&) = delete;
            Lease(const Lease &) = delete;
            Lease &operator=(const Lease &) = delete;
            ~Lease();

            /**
             * Runs one statement (autocommit, read-only) with the parameters `$1`, `$2`, ... A connection that turns out to
             * be dead before it has answered anything is replaced once. Throws pqxx exceptions (see classifyDatabaseError())
             * or ApiError (no connection possible).
             */
            pqxx::result exec(std::string_view Sql, const pqxx::params &Params = {});

        private:
            friend class HistoryDatabase;
            Lease(std::shared_ptr<HistoryDatabase> Owner, std::unique_ptr<pqxx::connection> Connection, bool Reused);

            std::shared_ptr<HistoryDatabase> Owner;
            std::unique_ptr<pqxx::connection> Connection;
            bool Reused;
            bool Answered = false;
        };

        /** Takes a connection from the pool or opens one. Throws ApiError::databaseUnavailable. */
        Lease lease();

        /** Closes the idle connections and refuses further leases. */
        void close();

    private:
        HistoryDatabase(std::string Url, std::optional<std::string> SearchPath);

        std::unique_ptr<pqxx::connection> connect();
        void giveBack(std::unique_ptr<pqxx::connection> Connection);
        void dropped();

        std::string Url;
        std::optional<std::string> SearchPath;

        std::mutex Mutex;
        std::condition_variable Available;
        std::vector<std::unique_ptr<pqxx::connection>> Idle;
        std::size_t Open = 0;
        bool Closed = false;
    };
}
