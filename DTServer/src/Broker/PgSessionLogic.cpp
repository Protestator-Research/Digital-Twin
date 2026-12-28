#include "Broker/PgSessionLogic.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <unordered_set>

#include "Broker/PgSessionEmbeddedSchema.h"
#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    std::string_view PgSql::schema()
    {
        return pgSessionEmbeddedSchemaSql();
    }

    // --- encodings ---

    std::int16_t pgProtocolToDb(ProtocolVersion Version)
    {
        return Version == ProtocolVersion::V311 ? 4 : 5;
    }

    std::optional<ProtocolVersion> pgProtocolFromDb(std::int16_t Value)
    {
        switch (Value)
        {
        case 4:
            return ProtocolVersion::V311;
        case 5:
            return ProtocolVersion::V5;
        default:
            return std::nullopt;
        }
    }

    std::int16_t pgQosToDb(QoS Level)
    {
        return static_cast<std::int16_t>(qosBits(Level));
    }

    std::optional<QoS> pgQosFromDb(std::int16_t Value)
    {
        if (Value < 0 || Value > 255)
            return std::nullopt;
        return qosFromBits(static_cast<std::uint8_t>(Value));
    }

    std::int16_t pgOriginToDb(Origin Value)
    {
        return Value == Origin::Client ? 0 : 1;
    }

    std::optional<Origin> pgOriginFromDb(std::int16_t Value)
    {
        switch (Value)
        {
        case 0:
            return Origin::Client;
        case 1:
            return Origin::Server;
        default:
            return std::nullopt;
        }
    }

    std::int64_t pgIdToDb(SessionId Id)
    {
        // Session ids start at 1 and count up, so they fit a BIGINT for any realistic lifetime.
        return static_cast<std::int64_t>(Id);
    }

    std::optional<SessionId> pgIdFromDb(std::int64_t Value)
    {
        if (Value < 0)
            return std::nullopt;
        return static_cast<SessionId>(Value);
    }

    std::optional<std::uint16_t> pgPacketIdFromDb(std::int32_t Value)
    {
        if (Value < 1 || Value > 65535)
            return std::nullopt;
        return static_cast<std::uint16_t>(Value);
    }

    // --- rows to snapshots ---

    std::optional<SessionSnapshot> pgSessionFromDb(std::int64_t Id, std::string ClientId, std::optional<std::string> Username,
                                                   std::int16_t Protocol, std::int64_t ExpirySeconds,
                                                   std::optional<std::int64_t> DisconnectedAtMs)
    {
        auto Identifier = pgIdFromDb(Id);
        auto Version = pgProtocolFromDb(Protocol);
        if (!Identifier || !Version || ExpirySeconds < 0 ||
            ExpirySeconds > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()))
            return std::nullopt;
        SessionSnapshot Snapshot;
        Snapshot.Id = *Identifier;
        Snapshot.ClientId = std::move(ClientId);
        Snapshot.Username = std::move(Username);
        Snapshot.Version = *Version;
        Snapshot.ExpirySeconds = static_cast<std::uint32_t>(ExpirySeconds);
        Snapshot.DisconnectedAtMs = DisconnectedAtMs;
        return Snapshot;
    }

    std::optional<StoredSubscription> pgSubscriptionFromDb(std::string Filter, std::int16_t Qos, bool NoLocal)
    {
        auto Level = pgQosFromDb(Qos);
        if (!Level)
            return std::nullopt;
        StoredSubscription Subscription;
        Subscription.Filter = std::move(Filter);
        Subscription.GrantedQos = *Level;
        Subscription.NoLocal = NoLocal;
        return Subscription;
    }

    std::optional<StoredEntry> pgEntryFromDb(std::int64_t Seq, std::int32_t PacketId, std::int16_t Qos, bool PubrecReceived,
                                             std::int16_t OriginValue, std::string Topic, std::vector<std::uint8_t> Payload,
                                             std::int64_t ReceivedAtMs)
    {
        // only QoS 1 and 2 are queued
        auto Level = pgQosFromDb(Qos);
        if (!Level || *Level == QoS::AtMostOnce || Seq < 0)
            return std::nullopt;
        auto Packet = pgPacketIdFromDb(PacketId);
        auto From = pgOriginFromDb(OriginValue);
        if (!Packet || !From)
            return std::nullopt;
        StoredEntry Entry;
        Entry.Seq = static_cast<std::uint64_t>(Seq);
        Entry.PacketId = *Packet;
        Entry.EntryQos = *Level;
        Entry.PubrecReceived = PubrecReceived;
        Entry.EntryOrigin = *From;
        Entry.Topic = makeTopic(Topic);
        Entry.Payload = Bytes(std::move(Payload));
        Entry.ReceivedAtMs = ReceivedAtMs;
        return Entry;
    }

    std::pair<std::vector<StoredEntry>, std::size_t> pgDedupeByPacketId(std::vector<StoredEntry> Entries)
    {
        std::unordered_set<std::uint16_t> Seen;
        const std::size_t Total = Entries.size();
        std::vector<StoredEntry> Kept;
        Kept.reserve(Total);
        for (auto &Entry : Entries)
            if (Seen.insert(Entry.PacketId).second)
                Kept.push_back(std::move(Entry));
        const std::size_t Dropped = Total - Kept.size();
        return {std::move(Kept), Dropped};
    }

    std::vector<std::string> pgSplitSql(std::string_view Sql)
    {
        std::vector<std::string> Statements;
        std::string Current;
        auto Flush = [&] {
            const auto Begin = Current.find_first_not_of(" \t\r\n");
            if (Begin != std::string::npos)
            {
                const auto End = Current.find_last_not_of(" \t\r\n");
                Statements.push_back(Current.substr(Begin, End - Begin + 1));
            }
            Current.clear();
        };
        std::size_t I = 0;
        while (I < Sql.size())
        {
            const char C = Sql[I];
            if (C == '-' && I + 1 < Sql.size() && Sql[I + 1] == '-')
            {
                while (I < Sql.size() && Sql[I] != '\n')
                    ++I;
                continue;
            }
            if (C == '\'' || C == '"')
            {
                Current.push_back(C);
                ++I;
                while (I < Sql.size())
                {
                    Current.push_back(Sql[I]);
                    if (Sql[I] == C)
                    {
                        if (I + 1 < Sql.size() && Sql[I + 1] == C) // doubled quote
                        {
                            Current.push_back(Sql[I + 1]);
                            I += 2;
                            continue;
                        }
                        ++I;
                        break;
                    }
                    ++I;
                }
                continue;
            }
            if (C == ';')
            {
                Flush();
                ++I;
                continue;
            }
            Current.push_back(C);
            ++I;
        }
        Flush();
        return Statements;
    }

    const char *pgOpName(const Op &Change)
    {
        struct Namer
        {
            const char *operator()(const PutSession &) const { return "PutSession"; }
            const char *operator()(const UpdateSession &) const { return "UpdateSession"; }
            const char *operator()(const DeleteSession &) const { return "DeleteSession"; }
            const char *operator()(const SetSubscription &) const { return "SetSubscription"; }
            const char *operator()(const RemoveSubscription &) const { return "RemoveSubscription"; }
            const char *operator()(const Enqueue &) const { return "Enqueue"; }
            const char *operator()(const OutboundPubrec &) const { return "OutboundPubrec"; }
            const char *operator()(const DeleteOutbound &) const { return "DeleteOutbound"; }
            const char *operator()(const AddInbound &) const { return "AddInbound"; }
            const char *operator()(const RemoveInbound &) const { return "RemoveInbound"; }
        };
        return std::visit(Namer{}, Change);
    }

    // --- errors ---

    bool pgIsDataSqlstate(std::string_view Code)
    {
        for (std::string_view Class : {"22", "23", "54"})
            if (Code.starts_with(Class))
                return true;
        return false;
    }

    namespace
    {
        std::string lowered(std::string_view Text)
        {
            std::string Result(Text);
            std::transform(Result.begin(), Result.end(), Result.begin(),
                           [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
            return Result;
        }

        bool has(const std::string &Text, std::string_view Needle)
        {
            return Text.find(Needle) != std::string::npos;
        }
    }

    PgConnectFailure pgClassifyConnectFailure(std::string_view LibpqMessage)
    {
        using Kind = SessionStoreError::Kind;
        const std::string Text = lowered(LibpqMessage);
        // Only fixed texts are returned: the message names the host, the user and sometimes more.
        // PQconninfoParse: the connection string / URL is malformed (the message quotes parts of it)
        if (has(Text, "error in connection string") || has(Text, "invalid uri") || has(Text, "uri query parameter") ||
            has(Text, "percent-encoded") || has(Text, "invalid connection option") || has(Text, "missing \"=\" after"))
            return {Kind::InvalidUrl, {}};
        if (has(Text, "password authentication failed") || has(Text, "authentication failed") ||
            has(Text, "password is required") || has(Text, "no password supplied"))
            return {Kind::Database, "SQLSTATE 28P01"};
        if (has(Text, "no pg_hba.conf entry") || has(Text, "is not permitted to log in") ||
            (has(Text, "role ") && has(Text, "does not exist")))
            return {Kind::Database, "SQLSTATE 28000"};
        if (has(Text, "database ") && has(Text, "does not exist"))
            return {Kind::Database, "SQLSTATE 3D000"};
        if (has(Text, "too many clients") || has(Text, "remaining connection slots"))
            return {Kind::Database, "SQLSTATE 53300"};
        if (has(Text, "the database system is starting up") || has(Text, "the database system is shutting down"))
            return {Kind::Database, "SQLSTATE 57P03"};
        if (has(Text, "closed the connection") || has(Text, "terminating connection") || has(Text, "connection reset") ||
            has(Text, "connection lost") || has(Text, "no connection to the server"))
            return {Kind::Unreachable, "I/O error: connection closed"};
        // A FATAL from the server is a refusal of the login (or of the session) in whatever language the server speaks
        // (lc_messages): the words above are English only. The code cannot be read from the text.
        if (has(Text, "fatal:"))
            return {Kind::Database, "SQLSTATE ?"};
        if (has(Text, "timeout expired"))
            return {Kind::Timeout, {}};
        if (has(Text, "refused"))
            return {Kind::Unreachable, "I/O error: connection refused"};
        if (has(Text, "timed out"))
            return {Kind::Unreachable, "I/O error: timed out"};
        if (has(Text, "could not translate host name") || has(Text, "name or service not known") ||
            has(Text, "no such host") || has(Text, "getaddrinfo") || has(Text, "unknown host"))
            return {Kind::Unreachable, "I/O error: host not found"};
        // last of the specific ones: the word is also part of host names ("pg-ssl.example")
        if (has(Text, "ssl") || has(Text, "tls"))
            return {Kind::Unreachable, "TLS error"};
        return {Kind::Unreachable, "I/O error: connection failed"};
    }

    // --- backlog ---

    PgBacklog::PgBacklog(std::size_t MaxItems, std::size_t MaxBytes) : MaxItems(MaxItems), MaxBytes(MaxBytes) {}

    std::size_t PgBacklog::weight(const Op &Change)
    {
        if (const auto *Message = std::get_if<Enqueue>(&Change))
            return (Message->Entry.Topic ? Message->Entry.Topic->size() : 0) + Message->Entry.Payload.size();
        return 0;
    }

    bool PgBacklog::admit(const Op &Change)
    {
        const std::size_t Weight = weight(Change);
        if (std::holds_alternative<Enqueue>(Change))
        {
            const std::size_t Current = EnqueueBytes.load(std::memory_order_relaxed);
            const std::size_t Sum =
                Weight > std::numeric_limits<std::size_t>::max() - Current ? std::numeric_limits<std::size_t>::max() : Current + Weight;
            if (Items.load(std::memory_order_relaxed) >= MaxItems || Sum > MaxBytes)
            {
                DroppedTotal.fetch_add(1, std::memory_order_relaxed);
                DroppedEpisode.fetch_add(1, std::memory_order_relaxed);
                if (!Warned.exchange(true, std::memory_order_relaxed))
                    DT_LOG_WARN() << "the session database is too far behind: queued messages of offline sessions are no "
                                     "longer stored (they are lost if the broker restarts before the database is back); "
                                     "queued="
                                  << Items.load(std::memory_order_relaxed);
                return false;
            }
        }
        Items.fetch_add(1, std::memory_order_relaxed);
        EnqueueBytes.fetch_add(Weight, std::memory_order_relaxed);
        return true;
    }

    void PgBacklog::admitBarrier()
    {
        Items.fetch_add(1, std::memory_order_relaxed);
    }

    void PgBacklog::withdraw(std::size_t Count, std::size_t Bytes)
    {
        Items.fetch_sub(Count, std::memory_order_relaxed);
        EnqueueBytes.fetch_sub(Bytes, std::memory_order_relaxed);
    }

    void PgBacklog::release(std::size_t Count, std::size_t Bytes)
    {
        withdraw(Count, Bytes);
        if (Warned.load(std::memory_order_relaxed) && Items.load(std::memory_order_relaxed) <= MaxItems / 2 &&
            EnqueueBytes.load(std::memory_order_relaxed) <= MaxBytes / 2 && Warned.exchange(false, std::memory_order_relaxed))
        {
            const std::uint64_t Dropped = DroppedEpisode.exchange(0, std::memory_order_relaxed);
            DT_LOG_INFO() << "the session database caught up: queued messages are stored again (dropped=" << Dropped << ")";
        }
    }

    // --- barrier and queue ---

    void PgBarrier::complete(bool Durable) &&
    {
        if (Internal)
        {
            Internal(Durable);
            return;
        }
        if (!Handler)
            return;
        // Posted, never run inline: the handler belongs to the io_context of the broker.
        boost::asio::post(Executor, [Done = std::move(Handler), Durable]() mutable { std::move(Done)(Durable); });
    }

    PgWriterQueue::PgWriterQueue(std::size_t MaxItems, std::size_t MaxBytes, std::size_t BatchSize)
        : BatchSize(BatchSize == 0 ? 1 : BatchSize), Backlog(MaxItems, MaxBytes)
    {
    }

    bool PgWriterQueue::submit(Op Change)
    {
        std::lock_guard Lock(Mutex);
        if (Closed || !Backlog.admit(Change))
            return false;
        Items.emplace_back(std::in_place_type<Op>, std::move(Change));
        Cv.notify_one();
        return true;
    }

    bool PgWriterQueue::addBarrier(PgBarrier &Barrier)
    {
        std::lock_guard Lock(Mutex);
        if (Closed)
            return false;
        Backlog.admitBarrier();
        Items.emplace_back(std::in_place_type<PgBarrier>, std::move(Barrier));
        Cv.notify_one();
        return true;
    }

    std::optional<PgBatch> PgWriterQueue::waitBatch()
    {
        PgBatch Batch;
        std::size_t Bytes = 0;
        {
            std::unique_lock Lock(Mutex);
            Cv.wait(Lock, [this] { return Aborted || !Items.empty(); });
            if (Aborted)
                return std::nullopt;
            while (!Items.empty() && Batch.Items < BatchSize)
            {
                PgItem Item = std::move(Items.front());
                Items.pop_front();
                ++Batch.Items;
                if (auto *Change = std::get_if<Op>(&Item))
                {
                    Bytes += PgBacklog::weight(*Change);
                    Batch.Ops.push_back(std::move(*Change));
                }
                else
                    Batch.Barriers.push_back(std::move(std::get<PgBarrier>(Item)));
            }
        }
        Backlog.release(Batch.Items, Bytes);
        return Batch;
    }

    bool PgWriterQueue::sleepUnlessAborted(std::chrono::milliseconds Duration)
    {
        std::unique_lock Lock(Mutex);
        return Cv.wait_for(Lock, Duration, [this] { return Aborted; });
    }

    bool PgWriterQueue::aborted() const
    {
        std::lock_guard Lock(Mutex);
        return Aborted;
    }

    void PgWriterQueue::close()
    {
        std::lock_guard Lock(Mutex);
        Closed = true;
    }

    void PgWriterQueue::abort()
    {
        {
            std::lock_guard Lock(Mutex);
            Aborted = true;
        }
        Cv.notify_all();
    }

    std::vector<PgBarrier> PgWriterQueue::takeRemainingBarriers()
    {
        std::vector<PgBarrier> Barriers;
        std::size_t Count = 0;
        std::size_t Bytes = 0;
        {
            std::lock_guard Lock(Mutex);
            for (auto &Item : Items)
            {
                ++Count;
                if (auto *Change = std::get_if<Op>(&Item))
                    Bytes += PgBacklog::weight(*Change);
                else
                    Barriers.push_back(std::move(std::get<PgBarrier>(Item)));
            }
            Items.clear();
        }
        Backlog.release(Count, Bytes);
        return Barriers;
    }
}
