#pragma once

// Interface between the broker and a durable copy of its client sessions. Port of the types at the top of
// DTServerRust/src/broker/persist.rs (the PostgreSQL implementation PgSessionStore comes in phase 4; phase 3 brings an
// in-memory one).
//
// The broker keeps all session state in memory and mirrors the part that has to survive a restart through a
// SessionStore: every change is submitted as an Op, in the order of the state changes. Ops are applied write-behind.
// Where the broker promises durability to a client (CONNACK, SUBACK, PUBACK, ...), it waits for a barrier submitted
// after the ops and sends the packet when the barrier completes.
//
// Only sessions that outlive their connection produce ops (expiry > 0).
//
// THREADING CONTRACT
//  * submit() and barrier() NEVER block (they enqueue). They are called from the broker's io_context thread, but
//    implementations must be thread-safe (shutdown and tests call from other threads).
//  * Ops and barriers are applied in the order they were submitted. The completion handlers of barriers are invoked
//    in the order of the barriers (the broker relies on this to keep acknowledgements in order).
//  * barrier(Executor, Handler): once everything submitted before it is durable the implementation POSTS the handler
//    to `Executor` (it never runs it inline on the writer thread, and never while holding a lock). The handler gets
//    `true` = durable. EVERY barrier handler is invoked exactly once: when the store is shut down or gives up before
//    the data is durable, the handler is invoked with `false` (a deliberate difference to the Rust closure, which is
//    dropped unrun: a coroutine waiting on a barrier must never hang). The broker treats `false` like Rust treats the
//    dropped closure (refuses the CONNECT that waits, drops the acknowledgement).
//  * The blocking database work happens on the store's own writer thread; the broker never waits for it.
//  * Coroutines use asyncBarrier():
//      BarrierResult R = co_await asyncBarrier(Store, Executor, boost::asio::use_awaitable);
//    where Executor is `co_await boost::asio::this_coro::executor`. R is Durable, Failed (the store handler got
//    `false`) or Cancelled. asyncBarrier honours the cancellation slot of the awaiting coroutine, so
//    `co_await (asyncBarrier(...) || Timer.async_wait(use_awaitable))` stops waiting when the timer fires; the store
//    still invokes its handler exactly once later (the late result is ignored). Rust races this wait with a timeout
//    in the same way (session.rs wait_for_store).
//  * A connection whose barrier completes unsuccessfully (Failed, or Cancelled by a timeout) first checks the broker's
//    shutdown flag: if the server is shutting down it answers "server shutting down"; only otherwise it refuses with
//    "server unavailable".
//
// LIFETIME CONTRACT (important)
//  * A barrier handler that is still queued inside a store (or its writer thread) is parked OUTSIDE the io_context. It
//    is completed by posting it to its executor, so every such handler must be completed while that io_context is
//    still alive. Shutdown order: (1) stop the broker's sessions, (2) shut the store down: every queued barrier handler
//    is invoked with `false` (this is the "store shutdown" step; closeProducer() on the hub channels belongs to the
//    same step, see Hub/Hub.h), (3) let io_context::run() drain the posted handlers, (4) only then destroy the
//    io_context. Destroying a queued handler after its io_context is gone is undefined behaviour.

#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/associated_cancellation_slot.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/post.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string_view>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

#include "Broker/Protocol.h"
#include "Hub/Message.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Topics compare by content (the shared pointers may differ); a null topic equals an empty one. */
    inline bool sameTopic(const SharedTopic &A, const SharedTopic &B)
    {
        return (A ? std::string_view(*A) : std::string_view()) == (B ? std::string_view(*B) : std::string_view());
    }

    /** A message in the outbound queue of a session. */
    struct StoredEntry
    {
        /** Position in the queue of the session, strictly increasing. */
        std::uint64_t Seq = 0;
        std::uint16_t PacketId = 0;
        /** QoS the message is delivered with (1 or 2). */
        QoS EntryQos = QoS::AtLeastOnce;
        /** QoS 2 only: PUBREC arrived, the PUBLISH must not be sent again. */
        bool PubrecReceived = false;
        Origin EntryOrigin = Origin::Client;
        SharedTopic Topic;
        Bytes Payload;
        std::int64_t ReceivedAtMs = 0;

        friend bool operator==(const StoredEntry &A, const StoredEntry &B)
        {
            return A.Seq == B.Seq && A.PacketId == B.PacketId && A.EntryQos == B.EntryQos &&
                   A.PubrecReceived == B.PubrecReceived && A.EntryOrigin == B.EntryOrigin &&
                   sameTopic(A.Topic, B.Topic) && A.Payload == B.Payload && A.ReceivedAtMs == B.ReceivedAtMs;
        }
    };

    /** One subscription of a stored session. */
    struct StoredSubscription
    {
        std::string Filter;
        QoS GrantedQos = QoS::AtMostOnce;
        bool NoLocal = false;

        friend bool operator==(const StoredSubscription &, const StoredSubscription &) = default;
    };

    /** Everything the broker needs to bring a session back after a restart. */
    struct SessionSnapshot
    {
        SessionId Id = 0;
        std::string ClientId;
        /** User name that created the session (only meaningful with authentication). */
        std::optional<std::string> Username;
        ProtocolVersion Version = ProtocolVersion::V311;
        std::uint32_t ExpirySeconds = 0;
        /** When the connection ended (Unix milliseconds); nullopt while a client is connected. */
        std::optional<std::int64_t> DisconnectedAtMs;
        std::vector<StoredSubscription> Subscriptions;
        /** The outbound queue in order. */
        std::vector<StoredEntry> Outbound;
        /** Packet identifiers of QoS 2 PUBLISH packets received and not yet released. */
        std::vector<std::uint16_t> InboundQos2;

        friend bool operator==(const SessionSnapshot &, const SessionSnapshot &) = default;
    };

    // --- the changes (Rust `Op`) ---

    /** Full state of a session: replaces whatever is stored for this id / client id. */
    struct PutSession
    {
        SessionSnapshot Snapshot;

        friend bool operator==(const PutSession &, const PutSession &) = default;
    };
    /** New expiry and (dis)connect time of a stored session. */
    struct UpdateSession
    {
        SessionId Id = 0;
        std::uint32_t ExpirySeconds = 0;
        /** When the connection ended (Unix milliseconds); nullopt while a client is connected. */
        std::optional<std::int64_t> DisconnectedAtMs;

        friend bool operator==(const UpdateSession &, const UpdateSession &) = default;
    };
    /** The session ended (expired, replaced by a clean start, or its expiry became 0). */
    struct DeleteSession
    {
        SessionId Id = 0;

        friend bool operator==(const DeleteSession &, const DeleteSession &) = default;
    };
    struct SetSubscription
    {
        SessionId Id = 0;
        std::string Filter;
        QoS GrantedQos = QoS::AtMostOnce;
        bool NoLocal = false;

        friend bool operator==(const SetSubscription &, const SetSubscription &) = default;
    };
    struct RemoveSubscription
    {
        SessionId Id = 0;
        std::string Filter;

        friend bool operator==(const RemoveSubscription &, const RemoveSubscription &) = default;
    };
    /** A message was queued for the session (QoS 1 or 2). */
    struct Enqueue
    {
        SessionId Id = 0;
        StoredEntry Entry;

        friend bool operator==(const Enqueue &, const Enqueue &) = default;
    };
    /** The subscriber acknowledged the QoS 2 PUBLISH with PUBREC; the entry is now in the PUBREL state. */
    struct OutboundPubrec
    {
        SessionId Id = 0;
        std::uint64_t Seq = 0;

        friend bool operator==(const OutboundPubrec &, const OutboundPubrec &) = default;
    };
    /** The subscriber finished the entry (PUBACK, PUBCOMP, or a PUBREC with an error). */
    struct DeleteOutbound
    {
        SessionId Id = 0;
        std::uint64_t Seq = 0;

        friend bool operator==(const DeleteOutbound &, const DeleteOutbound &) = default;
    };
    /** The session received a QoS 2 PUBLISH with this packet identifier and waits for the PUBREL. */
    struct AddInbound
    {
        SessionId Id = 0;
        std::uint16_t PacketId = 0;

        friend bool operator==(const AddInbound &, const AddInbound &) = default;
    };
    struct RemoveInbound
    {
        SessionId Id = 0;
        std::uint16_t PacketId = 0;

        friend bool operator==(const RemoveInbound &, const RemoveInbound &) = default;
    };

    /** One change of the durable copy. */
    using Op = std::variant<PutSession, UpdateSession, DeleteSession, SetSubscription, RemoveSubscription, Enqueue,
                            OutboundPubrec, DeleteOutbound, AddInbound, RemoveInbound>;

    /** What the store reports to a barrier handler: `true` = everything submitted before it is durable, `false` = the store gave up. */
    using BarrierHandler = boost::asio::any_completion_handler<void(bool)>;

    /** Result of asyncBarrier. */
    enum class BarrierResult
    {
        /** Everything submitted before the barrier is durable. */
        Durable,
        /** The store was shut down or gave up before the data was durable. */
        Failed,
        /** The wait was cancelled (cancellation slot of the awaiting operation) before the store completed. */
        Cancelled
    };

    /** Durable mirror of the session state. See the threading contract at the top of this file. */
    class SessionStore
    {
    public:
        virtual ~SessionStore() = default;

        /** Enqueues a change. Never blocks. */
        virtual void submit(Op Change) = 0;

        /**
         * Completes `Done` (posted to `Executor`, exactly once, in barrier order) when everything submitted before is
         * durable (`true`), or with `false` if the store is shut down / gives up first. Never blocks.
         */
        virtual void barrier(boost::asio::any_io_executor Executor, BarrierHandler Done) = 0;

        /**
         * Ends the store. Blocks for at most about `Timeout` while what was submitted is flushed; afterwards every barrier
         * that is still parked, and every barrier submitted later, completes with `false` (posted to its executor, never
         * inline). Idempotent (a second call returns at once). Not to be called on the io thread of the broker whose
         * handlers it completes: it blocks.
         *
         * The broker calls this in Broker::shutdown() before its io_context drains. That is part of the LIFETIME
         * CONTRACT below: a parked handler owns timers and executors of the io_context and must not outlive it.
         */
        virtual void shutdown(std::chrono::milliseconds Timeout) = 0;

        /**
         * True if shutdown() had to detach a thread that may still be inside a blocking driver call (valid after
         * shutdown()). Stores without threads of their own return false.
         */
        virtual bool abandonedThreads() const { return false; }
    };

    namespace detail
    {
        struct BarrierState;
        /** Cancellation handler of a pending barrier. Weak: it lives in the slot and must not keep the state (and thereby the coroutine's handler) alive. */
        struct BarrierCancel
        {
            explicit BarrierCancel(const std::shared_ptr<BarrierState> &State) : Weak(State) {}
            void operator()(boost::asio::cancellation_type_t) const;
            std::weak_ptr<BarrierState> Weak;
        };

        /** Shared between the store's handler and the cancellation handler: the first to arrive wins. */
        struct BarrierState
        {
            std::atomic<bool> Finished{false};
            boost::asio::any_io_executor Executor;
            boost::asio::cancellation_slot Slot;
            boost::asio::any_completion_handler<void(BarrierResult)> Handler;

            /** Completes the handler once (posted to Executor); later calls are ignored. */
            void finish(BarrierResult Result)
            {
                if (Finished.exchange(true))
                    return;
                boost::asio::post(Executor, [Self = std::move(Handler), Slot = Slot, Result]() mutable {
                    if (Slot.is_connected())
                        Slot.clear();
                    std::move(Self)(Result);
                });
            }
        };

        inline void BarrierCancel::operator()(boost::asio::cancellation_type_t) const
        {
            if (auto Locked = Weak.lock())
                Locked->finish(BarrierResult::Cancelled);
        }
    }

    /**
     * Barrier with a completion token (use_awaitable, use_future, callbacks). Completes with a BarrierResult on
     * `Executor` (always posted, never inline). The cancellation slot associated with the handler is honoured: when it
     * fires before the store completed, the operation completes with BarrierResult::Cancelled; the store's own handler
     * is still invoked exactly once by the store and its result is then ignored. The store must outlive the pending
     * barrier or be shut down first (see the lifetime contract above).
     */
    template <typename CompletionToken>
    auto asyncBarrier(SessionStore &Store, boost::asio::any_io_executor Executor, CompletionToken &&Token)
    {
        return boost::asio::async_initiate<CompletionToken, void(BarrierResult)>(
            [&Store, Executor](auto Handler) {
                auto State = std::make_shared<detail::BarrierState>();
                State->Executor = Executor;
                State->Slot = boost::asio::get_associated_cancellation_slot(Handler);
                State->Handler = boost::asio::any_completion_handler<void(BarrierResult)>(std::move(Handler));
                if (State->Slot.is_connected())
                {
                    // Weak: the cancellation handler lives in the slot and must not keep the state (and thereby the
                    // coroutine's handler) alive after the operation is over.
                    State->Slot.template emplace<detail::BarrierCancel>(State);
                }
                Store.barrier(Executor, BarrierHandler([State](bool Durable) {
                                  State->finish(Durable ? BarrierResult::Durable : BarrierResult::Failed);
                              }));
            },
            Token);
    }

    /** Where the sessions are stored (`run.mqtt.session_database_url`). */
    struct SessionDatabase
    {
        /** PostgreSQL connection URL. May contain a password: never logged, never part of an error. */
        std::string Url;
        /**
         * Schema the tables live in, set as the `search_path` of every connection (the tests use one schema per test).
         * nullopt: the default of the database role.
         */
        std::optional<std::string> Schema;

        /**
         * Text for logs, exactly like the Rust `Debug` of this type: the URL is ALWAYS `<redacted>` (empty if no URL
         * is set), plus the schema. The URL is never printed in any form (passwords also hide in `?password=` query
         * parameters and in libpq `key=value` strings), so do not pass it through redactUrl either.
         */
        std::string describe() const;
    };

    /**
     * Why the session store could not be opened. The messages never contain the URL, the password or the message of
     * the server (which can name the user): only the kind of failure and the SQLSTATE.
     */
    class SessionStoreError : public std::runtime_error
    {
    public:
        enum class Kind
        {
            /** The session database URL is not a valid PostgreSQL URL. */
            InvalidUrl,
            /** The session database did not answer in time (connect timeout 10 s). */
            Timeout,
            /** The session database cannot be reached; the detail is a SQLSTATE / kind of failure. */
            Unreachable,
            /** The session database refused the request; the detail is a SQLSTATE. */
            Database,
            /** The tables are missing and the role may not create them. */
            MissingTables,
            /** Another broker uses this session database (schema). */
            InUse
        };

        SessionStoreError(Kind ErrorKind, std::string Detail = {});
        Kind kind() const { return ErrorKind; }

        static std::string messageFor(Kind ErrorKind, const std::string &Detail);

    private:
        Kind ErrorKind;
    };
}
