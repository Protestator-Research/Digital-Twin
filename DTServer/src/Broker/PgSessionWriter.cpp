#include "Broker/PgSessionWriter.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <variant>

#include <libpq-fe.h>

#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    // --- errors ---

    bool pgIsDataError(const std::exception &Error)
    {
        if (dynamic_cast<const PgDataError *>(&Error) != nullptr)
            return true;
        if (const auto *Sql = dynamic_cast<const pqxx::sql_error *>(&Error))
            return pgIsDataSqlstate(Sql->sqlstate());
        return false;
    }

    std::string pgPrimaryMessage(std::string_view Message)
    {
        // libpq: "ERROR:  primary message\nDETAIL:  ...\nCONTEXT: ..." (the severity is translated by the server)
        const auto End = Message.find_first_of("\r\n");
        std::string_view Line = Message.substr(0, End);
        const auto Colon = Line.find(":  ");
        if (Colon != std::string_view::npos && Colon > 0 && Colon <= 16 &&
            Line.substr(0, Colon).find(' ') == std::string_view::npos)
            Line.remove_prefix(Colon + 3);
        while (!Line.empty() && std::isspace(static_cast<unsigned char>(Line.back())))
            Line.remove_suffix(1);
        return std::string(Line);
    }

    std::string pgDescribeError(const std::exception &Error, bool Detail)
    {
        if (dynamic_cast<const PgDataError *>(&Error) != nullptr)
            return Detail ? std::string("SQLSTATE ") + PgDataError::Sqlstate + ": " + pgPrimaryMessage(Error.what())
                          : std::string("SQLSTATE ") + PgDataError::Sqlstate;
        if (const auto *Sql = dynamic_cast<const pqxx::sql_error *>(&Error))
        {
            const std::string Code = Sql->sqlstate().empty() ? "?" : std::string(Sql->sqlstate());
            // 08 (connection) and 28 (authorization) messages name the user or the host
            if (Detail && !Code.starts_with("08") && !Code.starts_with("28"))
                return "SQLSTATE " + Code + ": " + pgPrimaryMessage(Error.what());
            return "SQLSTATE " + Code;
        }
        if (dynamic_cast<const pqxx::in_doubt_error *>(&Error) != nullptr)
            return "commit outcome unknown";
        if (dynamic_cast<const pqxx::broken_connection *>(&Error) != nullptr)
            return pgClassifyConnectFailure(Error.what()).Detail.empty() ? "I/O error: connection failed"
                                                                         : pgClassifyConnectFailure(Error.what()).Detail;
        if (const auto *Store = dynamic_cast<const SessionStoreError *>(&Error))
            return Store->what();
        return "unexpected driver error";
    }

    SessionStoreError pgToStoreError(const std::exception &Error)
    {
        using Kind = SessionStoreError::Kind;
        if (const auto *Store = dynamic_cast<const SessionStoreError *>(&Error))
            return *Store;
        if (dynamic_cast<const pqxx::argument_error *>(&Error) != nullptr)
            return SessionStoreError(Kind::InvalidUrl);
        if (const auto *Sql = dynamic_cast<const pqxx::sql_error *>(&Error))
            return SessionStoreError(Kind::Database, pgDescribeError(*Sql, false));
        if (dynamic_cast<const pqxx::broken_connection *>(&Error) != nullptr)
        {
            const PgConnectFailure Failure = pgClassifyConnectFailure(Error.what());
            return SessionStoreError(Failure.Kind, Failure.Detail);
        }
        return SessionStoreError(Kind::Unreachable, "unexpected driver error");
    }

    // --- connections ---

    std::set<std::string> pgUrlKeys(const std::string &Url)
    {
        // Every error means "not a valid URL"; the text of libpq quotes parts of the URL and is dropped.
        if (Url.empty() || Url.find('\0') != std::string::npos)
            throw SessionStoreError(SessionStoreError::Kind::InvalidUrl);
        char *ErrorText = nullptr;
        PQconninfoOption *Options = PQconninfoParse(Url.c_str(), &ErrorText);
        if (ErrorText != nullptr)
            PQfreemem(ErrorText);
        if (Options == nullptr)
            throw SessionStoreError(SessionStoreError::Kind::InvalidUrl);
        std::set<std::string> Keys;
        for (const PQconninfoOption *Option = Options; Option->keyword != nullptr; ++Option)
            if (Option->val != nullptr)
                Keys.insert(Option->keyword);
        PQconninfoFree(Options);
        return Keys;
    }

    std::unique_ptr<pqxx::connection> pgOpenConnection(const SessionDatabase &Db, std::chrono::seconds ConnectTimeout)
    {
        const std::set<std::string> Given = pgUrlKeys(Db.Url);
        std::map<std::string, std::string> Parameters;
        Parameters["connect_timeout"] = std::to_string(std::max<long long>(1, ConnectTimeout.count()));
        Parameters["application_name"] = "dt-server mqtt sessions";
        // A network that dies silently must not hold a statement until the keepalive of the operating system.
        const std::pair<const char *, const char *> KeepAlives[] = {{"keepalives", "1"},
                                                                    {"keepalives_idle", "30"},
                                                                    {"keepalives_interval", "10"},
                                                                    {"keepalives_count", "3"},
                                                                    {"tcp_user_timeout", "30000"}};
        for (const auto &[Key, Value] : KeepAlives)
            if (!Given.contains(Key))
                Parameters[Key] = Value;

        auto Connection = std::make_unique<pqxx::connection>(Db.Url, Parameters);

        // Session settings instead of the `options` of the Rust store: an `options` parameter of the URL stays intact.
        // set_config takes the search_path with the same syntax as `-c search_path=...`.
        pqxx::nontransaction Settings(*Connection);
        // Like sqlx: text goes over the wire as UTF-8 whatever the encoding of the database or the role says, and bytea
        // comes back in the hex format that `as<pqxx::bytes>()` reads.
        (void)Settings.exec("SELECT set_config('client_encoding', 'UTF8', false)");
        (void)Settings.exec("SELECT set_config('bytea_output', 'hex', false)");
        (void)Settings.exec("SELECT set_config('statement_timeout', $1, false)",
                            pqxx::params{std::string(PgSessionConfig::StatementTimeoutMs)});
        if (Db.Schema)
            (void)Settings.exec("SELECT set_config('search_path', $1, false)", pqxx::params{*Db.Schema});
        return Connection;
    }

    // --- the statements ---

    namespace
    {
        /** libpq cuts a text parameter at a NUL without a word; PostgreSQL text cannot hold one anyway. */
        const std::string &checkedText(const std::string &Text, const char *What)
        {
            if (Text.find('\0') != std::string::npos)
                throw PgDataError(std::string("the ") + What + " contains a NUL character");
            return Text;
        }

        void execute(pqxx::work &Tx, const char *Sql, const pqxx::params &Parameters)
        {
            (void)Tx.exec(Sql, Parameters);
        }

        void setSubscription(pqxx::work &Tx, std::int64_t Id, const std::string &Filter, QoS Level, bool NoLocal)
        {
            pqxx::params P;
            P.append(Id);
            P.append(checkedText(Filter, "subscription filter"));
            P.append(pgQosToDb(Level));
            P.append(NoLocal);
            execute(Tx, PgSql::SetSubscription, P);
        }

        void enqueue(pqxx::work &Tx, std::int64_t Id, const StoredEntry &Entry)
        {
            static const std::byte NoBytes{};
            const std::string Topic = Entry.Topic ? *Entry.Topic : std::string();
            pqxx::params P;
            P.append(Id);
            P.append(static_cast<std::int64_t>(Entry.Seq));
            P.append(static_cast<std::int32_t>(Entry.PacketId));
            P.append(pgQosToDb(Entry.EntryQos));
            P.append(Entry.PubrecReceived);
            P.append(pgOriginToDb(Entry.EntryOrigin));
            P.append(checkedText(Topic, "topic"));
            // An empty payload must be an empty bytea, not NULL: give libpq a non-null pointer.
            P.append(Entry.Payload.empty() ? pqxx::bytes_view(&NoBytes, 0)
                                           : pqxx::bytes_view(reinterpret_cast<const std::byte *>(Entry.Payload.data()),
                                                              Entry.Payload.size()));
            P.append(Entry.ReceivedAtMs);
            execute(Tx, PgSql::Enqueue, P);
        }

        void addInbound(pqxx::work &Tx, std::int64_t Id, std::uint16_t PacketId)
        {
            pqxx::params P;
            P.append(Id);
            P.append(static_cast<std::int32_t>(PacketId));
            execute(Tx, PgSql::AddInbound, P);
        }

        struct OpApplier
        {
            pqxx::work &Tx;

            void operator()(const PutSession &Put) const
            {
                const SessionSnapshot &Session = Put.Snapshot;
                const std::int64_t Id = pgIdToDb(Session.Id);
                const std::string &ClientId = checkedText(Session.ClientId, "client identifier");
                {
                    pqxx::params P;
                    P.append(Id);
                    P.append(ClientId);
                    execute(Tx, PgSql::DeleteForPut, P);
                }
                {
                    pqxx::params P;
                    P.append(Id);
                    P.append(ClientId);
                    if (Session.Username)
                        P.append(checkedText(*Session.Username, "user name"));
                    else
                        P.append();
                    P.append(pgProtocolToDb(Session.Version));
                    P.append(static_cast<std::int64_t>(Session.ExpirySeconds));
                    if (Session.DisconnectedAtMs)
                        P.append(*Session.DisconnectedAtMs);
                    else
                        P.append();
                    execute(Tx, PgSql::InsertSession, P);
                }
                for (const auto &Subscription : Session.Subscriptions)
                    setSubscription(Tx, Id, Subscription.Filter, Subscription.GrantedQos, Subscription.NoLocal);
                for (const auto &Entry : Session.Outbound)
                    enqueue(Tx, Id, Entry);
                for (std::uint16_t PacketId : Session.InboundQos2)
                    addInbound(Tx, Id, PacketId);
            }

            void operator()(const UpdateSession &Update) const
            {
                pqxx::params P;
                P.append(pgIdToDb(Update.Id));
                P.append(static_cast<std::int64_t>(Update.ExpirySeconds));
                if (Update.DisconnectedAtMs)
                    P.append(*Update.DisconnectedAtMs);
                else
                    P.append();
                execute(Tx, PgSql::UpdateSession, P);
            }

            void operator()(const DeleteSession &Delete) const
            {
                pqxx::params P;
                P.append(pgIdToDb(Delete.Id));
                execute(Tx, PgSql::DeleteSession, P);
            }

            void operator()(const SetSubscription &Set) const
            {
                setSubscription(Tx, pgIdToDb(Set.Id), Set.Filter, Set.GrantedQos, Set.NoLocal);
            }

            void operator()(const RemoveSubscription &Remove) const
            {
                pqxx::params P;
                P.append(pgIdToDb(Remove.Id));
                P.append(checkedText(Remove.Filter, "subscription filter"));
                execute(Tx, PgSql::RemoveSubscription, P);
            }

            void operator()(const Enqueue &Message) const { enqueue(Tx, pgIdToDb(Message.Id), Message.Entry); }

            void operator()(const OutboundPubrec &Pubrec) const
            {
                pqxx::params P;
                P.append(pgIdToDb(Pubrec.Id));
                P.append(static_cast<std::int64_t>(Pubrec.Seq));
                execute(Tx, PgSql::OutboundPubrec, P);
            }

            void operator()(const DeleteOutbound &Delete) const
            {
                pqxx::params P;
                P.append(pgIdToDb(Delete.Id));
                P.append(static_cast<std::int64_t>(Delete.Seq));
                execute(Tx, PgSql::DeleteOutbound, P);
            }

            void operator()(const AddInbound &Add) const { addInbound(Tx, pgIdToDb(Add.Id), Add.PacketId); }

            void operator()(const RemoveInbound &Remove) const
            {
                pqxx::params P;
                P.append(pgIdToDb(Remove.Id));
                P.append(static_cast<std::int32_t>(Remove.PacketId));
                execute(Tx, PgSql::RemoveInbound, P);
            }
        };
    }

    void pgApplyOp(pqxx::work &Tx, const Op &Change)
    {
        std::visit(OpApplier{Tx}, Change);
    }

    void pgRunBatch(pqxx::connection &Connection, std::span<const Op> Ops)
    {
        pqxx::work Tx(Connection);
        for (const Op &Change : Ops)
            pgApplyOp(Tx, Change);
        Tx.commit();
    }

    // --- the writer ---

    PgBatchWriter::PgBatchWriter(PgWriterQueue &Queue, Opener Open, std::unique_ptr<pqxx::connection> Initial)
        : Queue(Queue), Open(std::move(Open)), Connection(std::move(Initial))
    {
    }

    PgBatchWriter::~PgBatchWriter()
    {
        closeConnection();
    }

    void PgBatchWriter::cancel()
    {
        std::lock_guard Lock(ConnMutex);
        if (Connection && Connection->is_open())
        {
            try
            {
                Connection->cancel_query();
            }
            catch (...)
            {
            }
        }
    }

    void PgBatchWriter::closeConnection()
    {
        std::unique_ptr<pqxx::connection> Old;
        {
            std::lock_guard Lock(ConnMutex);
            Old = std::move(Connection);
        }
        // closing (and the lock the session holds) happens in the destructor, outside the mutex
        if (Old)
        {
            try
            {
                Old->close();
            }
            catch (...)
            {
            }
        }
    }

    void PgBatchWriter::ensureConnection()
    {
        if (Connection && Connection->is_open())
            return;
        closeConnection();
        auto Fresh = Open();
        std::lock_guard Lock(ConnMutex);
        Connection = std::move(Fresh);
    }

    void PgBatchWriter::dropConnectionIfBroken(const std::exception &Error)
    {
        // An in-doubt commit leaves the connection in an unknown state; a closed one is useless.
        const bool InDoubt = dynamic_cast<const pqxx::in_doubt_error *>(&Error) != nullptr;
        if (InDoubt || !Connection || !Connection->is_open())
            closeConnection();
    }

    bool PgBatchWriter::transientFailure(const std::exception &Error)
    {
        dropConnectionIfBroken(Error);
        if (Queue.aborted())
            return true;
        const auto Now = std::chrono::steady_clock::now();
        if (!LastWarned || Now - *LastWarned >= PgSessionConfig::StallLogInterval)
        {
            Failing = true;
            LastWarned = Now;
            DT_LOG_WARN() << "the session database does not take the changes: they are queued and tried again ("
                          << pgDescribeError(Error, true) << ", queued=" << Queue.queued() << ")";
        }
        return false;
    }

    PgBatchWriter::Outcome PgBatchWriter::runWithRetry(std::span<const Op> Ops, std::string &DataErrorText)
    {
        auto Delay = PgSessionConfig::BackoffStart;
        for (;;)
        {
            if (Queue.aborted())
                return Outcome::Aborted;
            std::optional<Outcome> Result;
            // Failing to get a connection is never about the data of the batch, whatever SQLSTATE the server names
            // (Rust: an error of the pool is always retried).
            bool Connected = false;
            try
            {
                ensureConnection();
                Connected = true;
            }
            catch (const std::exception &Error)
            {
                if (transientFailure(Error))
                    return Outcome::Aborted;
            }
            if (Connected)
            {
                try
                {
                    pgRunBatch(*Connection, Ops);
                    Result = Outcome::Ok;
                }
                catch (const std::exception &Error)
                {
                    if (pgIsDataError(Error))
                    {
                        DataErrorText = pgDescribeError(Error, true);
                        Result = Outcome::DataError;
                    }
                    else if (transientFailure(Error))
                        return Outcome::Aborted;
                }
            }
            if (Result)
            {
                if (Failing)
                {
                    Failing = false;
                    LastWarned.reset();
                    DT_LOG_INFO() << "the session database is available again";
                }
                return *Result;
            }
            if (Queue.sleepUnlessAborted(Delay))
                return Outcome::Aborted;
            Delay = std::min(Delay * 2, PgSessionConfig::BackoffMax);
        }
    }

    bool PgBatchWriter::apply(std::span<const Op> Ops)
    {
        std::string Error;
        switch (runWithRetry(Ops, Error))
        {
        case Outcome::Ok:
            return true;
        case Outcome::Aborted:
            return false;
        case Outcome::DataError:
            break;
        }
        DT_LOG_ERROR() << "the session database refused a batch of changes: applying them one by one (" << Error
                       << ", ops=" << Ops.size() << ")";
        if (Ops.size() == 1)
        {
            DT_LOG_ERROR() << "change skipped: " << pgOpName(Ops[0]);
            return true;
        }
        for (const Op &Change : Ops)
        {
            std::string SingleError;
            switch (runWithRetry(std::span<const Op>(&Change, 1), SingleError))
            {
            case Outcome::Ok:
                break;
            case Outcome::Aborted:
                return false;
            case Outcome::DataError:
                DT_LOG_ERROR() << "change skipped: " << pgOpName(Change) << " (" << SingleError << ")";
                break;
            }
        }
        return true;
    }
}
