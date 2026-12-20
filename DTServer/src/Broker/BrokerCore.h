#pragma once

// State shared by all sessions of one broker: the registry of client sessions, the subscription store, delivery and the
// internal hub. Port of DTServerRust/src/broker/core.rs (the subscribe/unsubscribe handling of session.rs
// `handle_packet` lives here too, because it needs the subscription store and the session in one step).
//
// THREADING CONTRACT: all broker state (BrokerCore, every ClientSession, the SubscriptionStore) lives on ONE
// boost::asio::io_context thread (the executor given to create()) and is touched only there: there are no mutexes
// around it, where Rust locks `clients` / `store` / a session the single thread takes their place. Public entry points
// call ThreadChecker::check() (debug builds): the first call binds the object to the calling thread, a call from
// another thread aborts. The sweeper timer is an Asio timer on the same executor. What may be used from any thread:
//   * hub() / hubBackend(): the Hub handle and the HubBackend (see BrokerHub.h and Hub/Hub.h),
//   * isClosed().
// Everything else, including close() and shutdown(), must run on the io thread (post to the executor from elsewhere).
// Store barriers complete on the io_context (SessionStore.h), so SessionOut::sendOrdered completions run there too.
//
// Callbacks into other code: ClientSession / SessionOut call ConnectionSink::kicked() and send() synchronously; a sink
// must only queue or wake (see SessionOut.h) and never call back into the core.
//
// Shutdown (see also the LIFETIME CONTRACT in SessionStore.h and Hub/Hub.h): (1) close()/shutdown() on the io thread
// (hub closed, sweeper stopped), the connections end themselves (3b), (2) shut the session store down, (3) let
// io_context::run() drain, (4) destroy the io_context.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/steady_timer.hpp>

#include "Broker/BrokerHub.h"
#include "Broker/ClientSession.h"
#include "Broker/Codec.h"
#include "Broker/Limits.h"
#include "Broker/Protocol.h"
#include "Broker/SessionOut.h"
#include "Broker/SessionStore.h"
#include "Broker/Subscriptions.h"
#include "Broker/ThreadChecker.h"
#include "Broker/Tracker.h"
#include "Hub/Hub.h"
#include "Hub/Message.h"

namespace DIGITAL_TWIN_SERVER
{
    struct BrokerCoreOptions
    {
        /** ReceiveMaximum 0 is not legal (the CONNACK would announce it): it is raised to 1 like the Rust start does. */
        BrokerLimits Limits;
        /** Which MQTT versions clients may connect with. */
        ProtocolMode Protocol = ProtocolMode::V311;
        /**
         * True if the broker authenticates (Rust: `authenticator.is_some()`): a session then belongs to the user name
         * that created it and another user's CONNECT with the same client identifier is refused (IdentifierRejected).
         * The authenticator and the login throttle themselves belong to the connection (phase 3b).
         */
        bool EnforceSessionOwner = false;
        /** Durable copy of the sessions that outlive their connection; null keeps them in memory only. */
        std::shared_ptr<SessionStore> Store;
        /** The sessions the store held when the broker started. They are offline until their client connects. */
        std::vector<SessionSnapshot> Initial;
        /** Wall clock in Unix milliseconds (expiry, disconnect times). Default nowUnixMs; tests inject a fake. */
        std::function<std::int64_t()> Clock;
        /** How often the sweeper looks for expired sessions. */
        std::chrono::milliseconds SweepInterval{1000};
    };

    /** What a CONNECT asks of the session layer. */
    struct AttachRequest
    {
        std::string_view ClientId;
        std::optional<std::string_view> Username;
        /** Clean Session (3.1.1) / Clean Start (MQTT 5). */
        bool Clean = false;
        ProtocolVersion Version = ProtocolVersion::V311;
        /** Effective Session Expiry Interval in seconds. */
        std::uint32_t ExpirySeconds = 0;
        std::uint16_t ReceiveMaximum = 65535;
        std::optional<std::uint32_t> MaximumPacketSize;
        std::uint64_t ConnId = 0;
        std::shared_ptr<SessionOut> Out;
    };

    enum class AttachError
    {
        /** The client identifier belongs to another user (CONNACK identifierRejected). */
        IdentifierRejected,
        /** Too many sessions that outlive their connection (CONNACK quotaExceeded). */
        QuotaExceeded
    };

    struct Attached
    {
        std::shared_ptr<ClientSession> Session;
        /** An earlier session of the client was resumed. */
        bool SessionPresent = false;
        /** Ops were submitted to the store: the CONNACK waits for a barrier. */
        bool Submitted = false;
    };

    /** Either an Attached or an AttachError. */
    struct AttachResult
    {
        std::optional<Attached> Value;
        std::optional<AttachError> Error;

        bool ok() const { return Value.has_value(); }
        explicit operator bool() const { return ok(); }
    };

    /** Result of BrokerCore::subscribe. */
    struct SubscribeOutcome
    {
        /** The connection is not the current one of the session: end it with DISCONNECT 0x8E (nothing was changed). */
        bool TakenOver = false;
        /** One SUBACK code per requested filter. */
        std::vector<std::uint8_t> ReasonCodes;
        /** Ops were submitted: the SUBACK waits for a barrier (sendOrdered with Durable = true). */
        bool Durable = false;
    };

    /** Result of BrokerCore::unsubscribe. */
    struct UnsubscribeOutcome
    {
        bool TakenOver = false;
        /** One UNSUBACK reason code per filter (ignored by the encoder in 3.1.1). */
        std::vector<std::uint8_t> ReasonCodes;
        bool Durable = false;
    };

    class BrokerCore : public std::enable_shared_from_this<BrokerCore>
    {
    public:
        /** Creates the core on `Executor` (the broker's io_context) and loads the sessions of Options.Initial. */
        static std::shared_ptr<BrokerCore> create(boost::asio::any_io_executor Executor, BrokerCoreOptions Options);

        ~BrokerCore();
        BrokerCore(const BrokerCore &) = delete;
        BrokerCore &operator=(const BrokerCore &) = delete;

        const BrokerLimits &limits() const { return Limits; }
        ProtocolMode protocol() const { return Protocol; }
        bool enforcesSessionOwner() const { return EnforceSessionOwner; }
        /** The durable copy of the sessions, null if there is none. */
        const std::shared_ptr<SessionStore> &store() const { return Persist; }
        /** Counts connections in total and per remote IP (the accept loop of phase 3b uses it). */
        const std::shared_ptr<ConnectionTracker> &tracker() const { return Tracker; }
        const boost::asio::any_io_executor &executor() const { return Executor; }

        /** The Hub handle (thread-safe). */
        Hub hub() const { return Hub(Bus); }
        const std::shared_ptr<BrokerHub> &hubBackend() const { return Bus; }

        SessionId nextSessionId();
        /** Identifies a connection in the log and tells a stale detach from a current one. */
        std::uint64_t nextConnId();
        /** Wall clock of the broker in Unix milliseconds (the injected one or nowUnixMs). */
        std::int64_t nowMs() const { return Clock(); }

        /** Marks the broker as shut down and ends all internal subscriptions. */
        void close();
        /** Any thread. */
        bool isClosed() const { return Closed.load(std::memory_order_seq_cst); }
        /** close() and stopSweeper(). */
        void shutdown();

        /**
         * Delivers a message to the internal subscribers and to every session with a matching subscription (once per
         * session, with the lower of `Qos` and the highest QoS the session subscribed with; the publishing session
         * included unless its subscriptions use the MQTT 5 No Local option). `Publisher` is the session the message
         * came from, nullopt for the server itself. Never blocks.
         *
         * Returns true if the message was queued in a session that is mirrored in the durable store, so the
         * acknowledgement of the publisher has to wait for a barrier.
         */
        bool dispatch(Message Item, std::optional<SessionId> Publisher, QoS Qos);

        /**
         * Makes a connection the owner of the session of its client identifier: resumes the session, or creates a new
         * one if there is none, the client asked for a clean start, or the old one has expired. A connection that owned
         * the session before is told to close. Nothing is delivered until Session->start(ConnId).
         */
        AttachResult attach(AttachRequest Request);

        /** The connection `ConnId` of the session has ended. */
        void detach(const std::shared_ptr<ClientSession> &Session, std::uint64_t ConnId);

        /** Destroys the sessions whose expiry has passed. Returns how many. */
        std::size_t sweepExpired(std::int64_t NowMs);

        /** Starts the timer that destroys expired sessions every Options.SweepInterval (once; no effect when already running or closed). */
        void startSweeper();
        void stopSweeper();

        /**
         * SUBSCRIBE of the connection `ConnId` (session.rs handle_packet, Subscribe): validates each filter, adds it to the
         * store and submits the SetSubscription op. See SubscribeOutcome for what the connection does with the result.
         * Failure codes: MQTT 5 specific ones, 3.1.1 the generic 0x80; "$share/" in MQTT 5: 0x9E.
         */
        SubscribeOutcome subscribe(ClientSession &Session, std::uint64_t ConnId, ProtocolVersion Version,
                                   const std::vector<SubscribeEntry> &Entries);
        /** UNSUBSCRIBE of the connection `ConnId`. */
        UnsubscribeOutcome unsubscribe(ClientSession &Session, std::uint64_t ConnId, const std::vector<std::string> &Filters);

        // --- introspection (3b logs, tests) ---
        std::size_t clientCount() const;
        std::size_t subscriptionCount() const;
        std::shared_ptr<ClientSession> findSession(SessionId Id) const;
        /** The subscription store, for tests that add subscriptions directly (like locking `core.store` in Rust). */
        SubscriptionStore &subscriptions() { return Subscriptions; }

    private:
        BrokerCore(boost::asio::any_io_executor Executor, BrokerCoreOptions &Options);

        void removeLocked(const std::shared_ptr<ClientSession> &Session);
        void scheduleSweep();

        const BrokerLimits Limits;
        const ProtocolMode Protocol;
        const bool EnforceSessionOwner;
        std::shared_ptr<SessionStore> Persist;
        std::shared_ptr<ConnectionTracker> Tracker;
        boost::asio::any_io_executor Executor;
        std::function<std::int64_t()> Clock;
        std::chrono::milliseconds SweepInterval;
        SessionLimits SessionLimitsValue;
        ThreadChecker Thread;

        std::unordered_map<SessionId, std::shared_ptr<ClientSession>> ById;
        std::unordered_map<std::string, SessionId> ByClientId;
        SubscriptionStore Subscriptions;
        std::shared_ptr<BrokerHub> Bus;

        std::atomic<SessionId> NextSessionId{1};
        std::atomic<std::uint64_t> NextConnId{1};
        std::atomic<bool> Closed{false};

        boost::asio::steady_timer SweepTimer;
        bool SweeperRunning = false;
        std::uint64_t SweepGeneration = 0;
    };
}
