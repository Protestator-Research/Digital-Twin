#pragma once

// A client session: the state of one client identifier that can outlive its connection (MQTT 3.1.1 4.1, MQTT 5 4.1).
// Port of DTServerRust/src/broker/client.rs. It owns the queue of QoS 1/2 messages towards the client with the state of
// their handshakes, and the packet identifiers of the QoS 2 PUBLISH packets received from the client that wait for
// their PUBREL. Subscriptions live in the SubscriptionStore, keyed by the same SessionId.
//
// THREADING CONTRACT: a ClientSession is touched only on the broker's io_context thread (there is no lock: where Rust
// locks the `inner` mutex, this class relies on the thread). Every public member function except the accessors of the
// const identity (Id, ClientId, Username) calls ThreadChecker::check() (debug builds). Ops for the durable copy (Op)
// are submitted in the order of the state changes. Nothing here waits: packets are handed to the SessionOut of the
// connection, which queues them for the writer.
//
// The functions that take a `ConnId` ignore calls of a connection that is not the current one of the session (it was
// taken over or the session was destroyed); that is how a stale connection is kept from touching the new one.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Broker/Limits.h"
#include "Broker/Protocol.h"
#include "Broker/SessionOut.h"
#include "Broker/SessionStore.h"
#include "Broker/Subscriptions.h"
#include "Broker/ThreadChecker.h"
#include "Hub/Message.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Every queue entry owns a packet identifier (1 to 65535), so the queue cannot be longer. */
    inline constexpr std::size_t MaxQueuedHardLimit = 65'535;

    /** The limits one session works with. */
    struct SessionLimits
    {
        std::size_t MaxBytes = 4 * 1024 * 1024;
        std::size_t MaxQueued = 1000;

        SessionLimits() = default;
        explicit SessionLimits(const BrokerLimits &Limits)
            : MaxBytes(Limits.MaxPendingSendBytes), MaxQueued(Limits.MaxQueuedMessages < MaxQueuedHardLimit ? Limits.MaxQueuedMessages : MaxQueuedHardLimit)
        {
        }
    };

    /** Where a queued message is in its delivery. */
    enum class EntryState
    {
        /** Not sent on the current connection. */
        Queued,
        /** PUBLISH sent, waiting for PUBACK (QoS 1) or PUBREC (QoS 2). */
        Sent,
        /** QoS 2: PUBREC received, PUBREL sent, waiting for PUBCOMP. */
        PubrecReceived
    };

    /** (packet id, state, dup) of one queue entry, for tests and logs. */
    struct EntryInfo
    {
        std::uint16_t PacketId = 0;
        EntryState State = EntryState::Queued;
        bool Dup = false;

        friend bool operator==(const EntryInfo &, const EntryInfo &) = default;
    };

    /** What a PUBREC from the client asks the connection to do. */
    struct PubrecAction
    {
        enum class Kind
        {
            /** Send PUBREL with `Reason` (always 0 in MQTT 3.1.1). `Durable`: the change must be durable before the packet leaves. */
            Release,
            /** The client refused the message (MQTT 5): the flow is over, nothing is sent. */
            Done
        };

        Kind Action = Kind::Done;
        std::uint8_t Reason = 0;
        bool Durable = false;

        static PubrecAction release(std::uint8_t Reason, bool Durable) { return {Kind::Release, Reason, Durable}; }
        static PubrecAction done() { return {Kind::Done, 0, false}; }

        friend bool operator==(const PubrecAction &, const PubrecAction &) = default;
    };

    /** Result of checking an incoming QoS 2 PUBLISH against the identifiers that wait for their PUBREL. */
    enum class Inbound
    {
        /** First time this identifier is seen: deliver the message. */
        New,
        /** The client repeats a PUBLISH that was delivered already: only acknowledge it. */
        Duplicate,
        /** More identifiers wait for their PUBREL than allowed. */
        Exceeded,
        /** The connection is not the current one of the session any more. */
        Stale
    };

    /** What detach() did. */
    enum class Detached
    {
        /** Another connection owns the session, nothing changed. */
        Stale,
        /** The session waits offline for the client. */
        Kept,
        /** The session had expiry 0 and is closed; the caller removes it from the registry. */
        Destroyed
    };

    /** What the connection of a CONNECT announces. */
    struct AttachParams
    {
        std::uint64_t ConnId = 0;
        std::shared_ptr<SessionOut> Out;
        ProtocolVersion Version = ProtocolVersion::V311;
        std::uint32_t ExpirySeconds = 0;
        std::uint16_t ReceiveMaximum = 65535;
        std::optional<std::uint32_t> MaximumPacketSize;
    };

    /** Result of ClientSession::inboundRelease. */
    struct InboundRelease
    {
        /** The identifier was known (and the connection current). */
        bool Known = false;
        /** An op was submitted: the PUBCOMP waits for a barrier. */
        bool Submitted = false;

        friend bool operator==(const InboundRelease &, const InboundRelease &) = default;
    };

    class ClientSession
    {
    public:
        const SessionId Id;
        const std::string ClientId;
        /** User name that created the session. */
        const std::optional<std::string> Username;

        /** `Persist` may be null (sessions are then kept in memory only). */
        ClientSession(SessionId Id, std::string ClientId, std::optional<std::string> Username, SessionLimits Limits,
                      std::shared_ptr<SessionStore> Persist);

        /**
         * A session loaded from the durable store: offline, in the store, with everything that was in flight waiting to
         * be sent again. `NowMs` stands in for a missing disconnect time (the broker was killed while the client was
         * connected).
         */
        static std::shared_ptr<ClientSession> restore(SessionSnapshot Snapshot, SessionLimits Limits,
                                                      std::shared_ptr<SessionStore> Persist, std::int64_t NowMs);

        // --- durable copy ---

        /**
         * Submits an op that does not touch the queue (a subscription change). Returns whether it was submitted,
         * which means the acknowledgement has to wait for a barrier.
         */
        bool persistOp(Op Change);

        // --- connection ---

        /**
         * Makes the connection the one of the session. An earlier connection is told to close (session taken over).
         * Everything that was sent and not acknowledged on it is queued again. Nothing is delivered until start().
         * `Subscriptions` is only read to describe the session to the store. Returns true if ops were submitted, so
         * the CONNACK has to wait for a barrier.
         */
        bool attach(AttachParams Params, const SubscriptionStore &Subscriptions);

        /**
         * The CONNACK is queued: deliveries may begin. First the PUBREL of every QoS 2 message whose PUBREC arrived on
         * an earlier connection, then the messages that were not acknowledged (with DUP = 1), then the rest. Returns
         * false if the connection is not the current one.
         */
        bool start(std::uint64_t ConnId);

        /**
         * The connection ended. Without a newer connection the unacknowledged messages go back to the queue, and the
         * session either waits for the client or, with expiry 0, is destroyed.
         */
        Detached detach(std::uint64_t ConnId, std::int64_t NowMs);

        /**
         * Ends the session for good: the connection (if any) is told that its session was taken over, the queue is
         * dropped and the store forgets the session. The caller removes it from the registry.
         */
        void destroy();

        /**
         * MQTT 5 DISCONNECT with a Session Expiry Interval: replaces the expiry of the session (capped by `MaxSeconds`).
         * Raising 0 is a protocol error (MQTT 3.14.2.2.2): returns false and leaves the session as it is (it ends with
         * the connection). A stale connection changes nothing and gets true.
         */
        bool applyDisconnectExpiry(std::uint64_t ConnId, std::uint32_t Requested, std::uint32_t MaxSeconds);

        /** True if `ConnId` is the connection of the session (and the session is not destroyed). */
        bool isCurrent(std::uint64_t ConnId) const;
        /** True if the session is offline and its expiry has passed. */
        bool isExpired(std::int64_t NowMs) const;
        /** True if the session outlives its connection (counts against `MaxPersistentSessions`). */
        bool isPersistent() const;
        bool isClosed() const;

        // --- delivery to the client ---

        /**
         * Delivers a message with the given QoS (already the minimum of the message and the subscription). QoS 0 goes to
         * the connection if there is a started one; QoS 1/2 is queued, also for an offline session, and sent as far as
         * the Receive Maximum of the client allows. Exception: a message of the server itself (Origin::Server) at QoS
         * 1/2 is only queued while the session has a connection (attached, started or not: it is sent at start()); for
         * an offline session it is skipped (nothing is retained, so it would only replay outdated values). Returns
         * true if the message was queued in a session mirrored in the store, so that a publisher's acknowledgement has
         * to wait for a barrier.
         */
        bool deliver(const Message &Item, QoS Qos);

        /** PUBACK of the client. Unknown identifiers (and identifiers of QoS 2 messages) are ignored. */
        void onPuback(std::uint64_t ConnId, std::uint16_t PacketId);
        /** PUBREC of the client for a QoS 2 message. */
        PubrecAction onPubrec(std::uint64_t ConnId, std::uint16_t PacketId, std::uint8_t Reason);
        /** PUBCOMP of the client: the QoS 2 handshake is over. */
        void onPubcomp(std::uint64_t ConnId, std::uint16_t PacketId);

        // --- QoS 2 from the client ---

        /**
         * Looks at the identifier of a QoS 2 PUBLISH of the client and, if it is new, remembers it right away,
         * atomically with the check, so that a repeated PUBLISH can never be delivered twice, whatever happens to the
         * connection while the message is dispatched. `MaxAwaiting` is the number of identifiers that may wait for
         * their PUBREL (MQTT 5 only).
         */
        Inbound inboundBegin(std::uint64_t ConnId, std::uint16_t PacketId, std::optional<std::size_t> MaxAwaiting);

        /**
         * Submits the op for an identifier remembered by inboundBegin(). Called after the message was delivered (so a
         * stored identifier implies a stored message) and before the PUBREC is sent. Returns true if an op was
         * submitted (the PUBREC waits for a barrier).
         */
        bool inboundPersist(std::uint16_t PacketId);

        /** PUBREL of the client: whether the identifier was known and whether an op was submitted (the PUBCOMP waits for a barrier). */
        InboundRelease inboundRelease(std::uint64_t ConnId, std::uint16_t PacketId);

        // --- introspection (tests and logs) ---

        std::uint64_t dropped() const;
        std::size_t queueLen() const;
        std::size_t queuedBytes() const;
        std::size_t inFlight() const;
        /** (packet id, state, dup) of every entry in queue order. */
        std::vector<EntryInfo> entries() const;
        /** The identifiers of QoS 2 PUBLISH packets that wait for their PUBREL, ascending. */
        std::vector<std::uint16_t> inboundIds() const;
        std::uint32_t expirySeconds() const;
        /** A drop of the current episode was logged as a warning already. */
        bool dropWarned() const;

    private:
        struct Entry
        {
            std::uint64_t Seq = 0;
            std::uint16_t PacketId = 0;
            QoS Qos = QoS::AtLeastOnce;
            EntryState State = EntryState::Queued;
            /** The PUBLISH was sent on an earlier connection (or is being resent): it goes out with DUP = 1. */
            bool Dup = false;
            Message Item;

            StoredEntry stored() const;
        };

        struct Conn
        {
            std::uint64_t Id = 0;
            std::shared_ptr<SessionOut> Out;
        };

        bool submit(Op Change);
        SessionSnapshot snapshot(const SubscriptionStore &Subscriptions) const;
        bool current(std::uint64_t ConnId) const;
        void closeLocked();
        void requeueSent();
        std::uint16_t allocatePacketId();
        void pump();
        /** Index of the entry that owns `PacketId`, or npos. */
        std::size_t find(std::uint16_t PacketId) const;
        void removeAt(std::size_t Index);

        static constexpr std::size_t NotFound = static_cast<std::size_t>(-1);

        SessionLimits Limits;
        std::shared_ptr<SessionStore> Persist;
        ThreadChecker Thread;

        std::optional<Conn> Connection;
        /** False from the attach until the CONNACK is queued: nothing is delivered before it, not even QoS 0. */
        bool Started = false;
        /** The session was destroyed. A closed session accepts nothing and submits no ops. */
        bool Closed = false;
        ProtocolVersion Version = ProtocolVersion::V311;
        /** Receive Maximum of the client: how many QoS 1/2 PUBLISH packets may be unacknowledged. */
        std::uint16_t ReceiveMaximum = 65535;
        /** Maximum Packet Size of the client (MQTT 5). */
        std::optional<std::uint32_t> MaxPacketSize;
        std::uint32_t ExpirySeconds = 0;
        std::optional<std::int64_t> DisconnectedAtMs;
        /** The session exists in the durable store. */
        bool InDb = false;
        /**
         * Messages for the client in delivery order (ascending Seq). Entries keep their position. On a live connection
         * the ones in flight (sent, not finished) come first; after a reconnect the sent ones are Queued again, so
         * PUBREC received entries can sit behind them.
         */
        std::deque<Entry> Queue;
        /** Topic and payload bytes of all entries. */
        std::size_t QueuedBytes = 0;
        /** Entries that are Sent or PubrecReceived. */
        std::size_t InFlightCount = 0;
        std::uint64_t NextSeq = 1;
        std::uint16_t NextPacketId = 0;
        /** Packet identifier to Seq of the entry that owns it. */
        std::unordered_map<std::uint16_t, std::uint64_t> Ids;
        /** Packet identifiers of QoS 2 PUBLISH packets of the client that wait for their PUBREL. */
        std::unordered_set<std::uint16_t> InboundQos2;
        /** Messages dropped because the queue was full. */
        std::uint64_t DroppedCount = 0;
        /** A drop of the current episode was logged as a warning already; cleared when a message fits again. */
        bool DropWarned = false;
    };
}
