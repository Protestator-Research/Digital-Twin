#include "Api/Database.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>

#if __has_include(<libpq-fe.h>)
#include <libpq-fe.h>
#else
// The parsing of the URL has to be the one of libpq (the same one that opens the connection later); a look-alike would
// accept URLs that libpq rejects. CMake puts the include directory of libpq on the path (DTServer/CMakeLists.txt).
#error "libpq-fe.h is not on the include path of DigitalTwinServerCore"
#endif

#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    std::optional<std::map<std::string, std::string>> parseConnectionString(const std::string &Url)
    {
        if (Url.empty())
            return std::nullopt;
        // The error text of libpq can quote a fragment of the URL (the password): it is freed and never looked at.
        char *ErrorMessage = nullptr;
        PQconninfoOption *Options = PQconninfoParse(Url.c_str(), &ErrorMessage);
        if (ErrorMessage)
            PQfreemem(ErrorMessage);
        if (!Options)
            return std::nullopt;
        std::map<std::string, std::string> Set;
        for (const PQconninfoOption *Option = Options; Option->keyword; ++Option)
            if (Option->val)
                Set[Option->keyword] = Option->val;
        PQconninfoFree(Options);
        return Set;
    }

    std::string mergeConnectionOptions(const std::optional<std::string> &UrlOptions, const std::string &Ours)
    {
        // `options` of libpq is one string of command line switches; a later `-c name=value` wins over an earlier one.
        if (!UrlOptions || UrlOptions->empty())
            return Ours;
        return *UrlOptions + " " + Ours;
    }

    std::map<std::string, std::string> connectionParameters(const std::string &Url, const std::optional<std::string> &SearchPath)
    {
        const auto InUrl = parseConnectionString(Url).value_or(std::map<std::string, std::string>{});
        const auto UrlSets = [&](const char *Keyword) { return InUrl.count(Keyword) != 0; };

        std::string Ours = std::string("-c statement_timeout=") + API_STATEMENT_TIMEOUT_MS +
                           " -c default_transaction_read_only=on -c timezone=UTC -c datestyle=ISO -c extra_float_digits=3";
        if (SearchPath)
            Ours += " -c search_path=" + *SearchPath;

        std::map<std::string, std::string> Parameters;
        // In libpqxx a key of this map REPLACES the same key of the URL, so the `options` of the URL are put in front of
        // ours here (the Rust API appends its options to those of the URL as well).
        std::optional<std::string> UrlOptions;
        if (const auto It = InUrl.find("options"); It != InUrl.end())
            UrlOptions = It->second;
        Parameters["options"] = mergeConnectionOptions(UrlOptions, Ours);
        // sqlx always announces UTF-8 and the code reads the text of the results as UTF-8.
        Parameters["client_encoding"] = "UTF8";
        if (!UrlSets("connect_timeout"))
            Parameters["connect_timeout"] = std::to_string(API_ACQUIRE_TIMEOUT_S);
        if (!UrlSets("application_name"))
            Parameters["application_name"] = "digital-twin-api";
        // A database host that disappears without a reset (cable, firewall, crashed machine) would block a worker thread
        // in a query for ever: TCP keepalives (dead after 10 + 3 * 5 seconds) end that connection with an error.
        if (!UrlSets("keepalives"))
            Parameters["keepalives"] = "1";
        if (!UrlSets("keepalives_idle"))
            Parameters["keepalives_idle"] = "10";
        if (!UrlSets("keepalives_interval"))
            Parameters["keepalives_interval"] = "5";
        if (!UrlSets("keepalives_count"))
            Parameters["keepalives_count"] = "3";
#ifdef __linux__
        if (!UrlSets("tcp_user_timeout"))
            Parameters["tcp_user_timeout"] = "30000";
#endif
        return Parameters;
    }

    ApiError classifyDatabaseError(const std::exception &E)
    {
        if (const auto *Api = dynamic_cast<const ApiError *>(&E))
            return *Api;
        if (dynamic_cast<const pqxx::broken_connection *>(&E))
        {
            DT_LOG_WARN() << "history database not available: " << E.what();
            return ApiError::databaseUnavailable();
        }
        if (const auto *Sql = dynamic_cast<const pqxx::sql_error *>(&E))
        {
            // class 08 connection exception, 53 insufficient resources, 57P0x shutdown of the server
            const std::string Code(Sql->sqlstate());
            if (Code == "57014")
            {
                DT_LOG_WARN() << "query canceled by the statement timeout: " << E.what();
                return ApiError::queryTimeout();
            }
            if (Code.rfind("08", 0) == 0 || Code.rfind("53", 0) == 0 || Code.rfind("57P0", 0) == 0)
            {
                DT_LOG_WARN() << "history database not available: " << E.what();
                return ApiError::databaseUnavailable();
            }
            DT_LOG_ERROR() << "database error in the REST API: " << E.what();
            return ApiError::internal();
        }
        DT_LOG_ERROR() << "database error in the REST API: " << E.what();
        return ApiError::internal();
    }

    std::shared_ptr<HistoryDatabase> HistoryDatabase::create(const std::string &Url, const std::optional<std::string> &SearchPath)
    {
        if (!parseConnectionString(Url))
            throw ApiStartError(ApiStartError::Kind::InvalidDatabaseUrl,
                                "the API database URL is invalid (expected postgres://user:password@host:port/database)");
        return std::shared_ptr<HistoryDatabase>(new HistoryDatabase(Url, SearchPath));
    }

    HistoryDatabase::HistoryDatabase(std::string Url, std::optional<std::string> SearchPath)
        : Url(std::move(Url)), SearchPath(std::move(SearchPath))
    {
    }

    HistoryDatabase::~HistoryDatabase()
    {
        close();
    }

    std::unique_ptr<pqxx::connection> HistoryDatabase::connect()
    {
        const std::map<std::string, std::string> Parameters = connectionParameters(Url, SearchPath);
        auto Connection = std::make_unique<pqxx::connection>(Url, Parameters);

        // The same settings once more at the session level, in case something between (a pooler) dropped the startup options.
        pqxx::nontransaction Tx(*Connection);
        Tx.exec("SELECT set_config('default_transaction_read_only', 'on', false), "
                "set_config('statement_timeout', $1, false), set_config('TimeZone', 'UTC', false), "
                "set_config('DateStyle', 'ISO', false), set_config('extra_float_digits', '3', false), "
                "set_config('client_encoding', 'UTF8', false), "
                "set_config('search_path', COALESCE($2, current_setting('search_path')), false)",
                pqxx::params{std::string(API_STATEMENT_TIMEOUT_MS), SearchPath});
        return Connection;
    }

    HistoryDatabase::Lease HistoryDatabase::lease()
    {
        const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(API_ACQUIRE_TIMEOUT_S);
        std::unique_lock Lock(Mutex);
        for (;;)
        {
            if (Closed)
                throw ApiError::databaseUnavailable();
            if (!Idle.empty())
            {
                auto Connection = std::move(Idle.back());
                Idle.pop_back();
                return Lease(shared_from_this(), std::move(Connection), true);
            }
            if (Open < API_MAX_CONNECTIONS)
            {
                ++Open;
                Lock.unlock();
                try
                {
                    return Lease(shared_from_this(), connect(), false);
                }
                catch (const std::exception &E)
                {
                    dropped();
                    throw classifyDatabaseError(E);
                }
            }
            if (Available.wait_until(Lock, Deadline) == std::cv_status::timeout && Idle.empty() && Open >= API_MAX_CONNECTIONS)
            {
                DT_LOG_WARN() << "history database not available: no free connection within " << API_ACQUIRE_TIMEOUT_S << " seconds";
                throw ApiError::databaseUnavailable();
            }
        }
    }

    void HistoryDatabase::giveBack(std::unique_ptr<pqxx::connection> Connection)
    {
        {
            std::lock_guard Lock(Mutex);
            if (!Closed && Connection && Connection->is_open())
                Idle.push_back(std::move(Connection));
            else
                --Open;
        }
        Available.notify_one();
    }

    void HistoryDatabase::dropped()
    {
        {
            std::lock_guard Lock(Mutex);
            --Open;
        }
        Available.notify_one();
    }

    void HistoryDatabase::close()
    {
        std::vector<std::unique_ptr<pqxx::connection>> ToClose;
        {
            std::lock_guard Lock(Mutex);
            Closed = true;
            Open -= Idle.size();
            ToClose.swap(Idle);
        }
        Available.notify_all();
        ToClose.clear();
    }

    HistoryDatabase::Lease::Lease(std::shared_ptr<HistoryDatabase> Owner, std::unique_ptr<pqxx::connection> Connection, bool Reused)
        : Owner(std::move(Owner)), Connection(std::move(Connection)), Reused(Reused)
    {
    }

    HistoryDatabase::Lease::Lease(Lease &&Other) noexcept
        : Owner(std::move(Other.Owner)), Connection(std::move(Other.Connection)), Reused(Other.Reused), Answered(Other.Answered)
    {
    }

    HistoryDatabase::Lease::~Lease()
    {
        if (Owner)
            Owner->giveBack(std::move(Connection));
    }

    pqxx::result HistoryDatabase::Lease::exec(std::string_view Sql, const pqxx::params &Params)
    {
        for (int Attempt = 0;; ++Attempt)
        {
            if (!Connection)
            {
                // the previous connection of this lease died: the slot is still counted as open
                try
                {
                    Connection = Owner->connect();
                }
                catch (const std::exception &E)
                {
                    throw classifyDatabaseError(E);
                }
                Reused = false;
            }
            try
            {
                pqxx::nontransaction Tx(*Connection);
                pqxx::result Result = Tx.exec(Sql, Params);
                Answered = true;
                return Result;
            }
            catch (const pqxx::broken_connection &)
            {
                Connection.reset();
                // an idle connection that the server closed in the meantime: one more try with a fresh one
                if (Attempt == 0 && Reused && !Answered)
                    continue;
                throw;
            }
        }
    }
}
