#pragma once

// In-process hub. Every PUBLISH accepted by the broker is also offered to internal subscribers, and internal code can
// publish into the broker. Port of DTServerRust/src/hub.rs.
//
// Internal subscribers get a bounded channel. If a subscriber is too slow, messages for it are dropped and counted;
// the broker never waits for it.
//
// THREADING CONTRACT
//  * The broker state lives on one boost::asio::io_context thread. The broker's dispatch code calls
//    HubChannel::offer() from that thread (offer never blocks and is safe from any thread).
//  * Hub::subscribe / subscribeClients / publish / droppedTotal may be called from ANY thread (twin service threads,
//    main). Hub::publish never blocks and does not wait for the session store; it hands the message to the io_context
//    thread (the implementation behind HubBackend posts it) and returns. Its result only reports argument errors
//    and "closed", never the delivery.
//  * HubSubscription is consumed either
//      - from a plain thread: tryRecv() / recv(timeout) (blocking, condition variable), or
//      - from a coroutine on any io_context: co_await asyncRecv().
//    Use one consumer at a time per subscription (one thread OR one coroutine). Mixed use of blocking and async
//    receive on the same subscription at the same time is not supported.
//  * Destroying a HubSubscription (any thread) ends the subscription: the broker removes it at the next offer. A
//    coroutine that is awaiting asyncRecv() at that moment is completed with RecvStatus::Closed (never destroyed
//    un-invoked, never on the destroying thread's stack: it is posted to its executor).
//  * Stopping a consumer: call HubSubscription::interrupt() from any thread. A blocking recv() and a pending
//    asyncRecv() return RecvStatus::Interrupted; the flag is sticky (every later receive returns Interrupted at once)
//    until resetInterrupt(). tryRecv() ignores the flag, so the stopping consumer drains what is queued with tryRecv()
//    and ends.
//  * Cancellation: asyncRecv() honours the cancellation slot of the awaiting coroutine, so
//    `co_await (Sub.asyncRecv() || Timer.async_wait(use_awaitable))` stops waiting when the timer fires (the receive
//    completes with RecvStatus::Interrupted, nothing is lost: a message that arrives later stays queued).
//
// LIFETIME CONTRACT (important)
//  * Coroutine handlers that are parked OUTSIDE the io_context (a pending asyncRecv waiter inside a HubChannel) are
//    completed by posting them to their executor. They must all be completed while that io_context is still alive.
//    Shutdown order: (1) closeProducer() on every channel (the broker core does this when it stops; this wakes every
//    pending waiter with end-of-stream), (2) let io_context::run() drain the posted handlers, (3) only then destroy the
//    io_context (and the objects the coroutines use). Destroying a parked handler after its io_context is gone is
//    undefined behaviour; this applies to HubSubscription destruction too (closeConsumer posts the waiter).
//
// Phase 3 implements HubBackend inside the broker core and constructs Hub(shared_ptr<HubBackend>).

#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/associated_cancellation_slot.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancellation_signal.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#include "Hub/Message.h"

namespace DIGITAL_TWIN_SERVER
{
    enum class HubError
    {
        /** The topic filter is not valid. */
        InvalidFilter,
        /** The topic name is not valid (empty or with wildcards). */
        InvalidTopic,
        /** The topic exceeds the length or level limit. */
        TopicTooLong,
        /** The channel capacity must be greater than zero. */
        ZeroCapacity,
        /** The payload does not fit into the maximum packet size. */
        PayloadTooLarge,
        /** The broker has been shut down. */
        Closed
    };

    /** The text of the Rust `HubError`. */
    const char *hubErrorMessage(HubError Error);

    class HubSubscription;

    /**
     * The bounded, thread-safe queue behind a HubSubscription. The producer side (broker) uses offer() and
     * closeProducer(); the consumer side is HubSubscription. Public so that the broker core and tests can create
     * channels; not meant for other code.
     */
    class HubChannel
    {
    public:
        enum class OfferResult
        {
            Queued,
            /** The queue was full: the message was not queued and counted as dropped. */
            Dropped,
            /** The consumer is gone (HubSubscription destroyed): the broker removes the subscription. */
            Closed
        };

        enum class RecvStatus
        {
            Message,
            /** recv(timeout) only: nothing arrived in time. */
            Timeout,
            /** The broker is gone and the queue is empty (or the subscription was destroyed): end of the stream. */
            Closed,
            /**
             * interrupt() was called (sticky until resetInterrupt()), or, for asyncRecv() only, the wait was cancelled
             * through the coroutine's cancellation slot. The queue is left untouched.
             */
            Interrupted
        };

        /** Result of asyncWaitReadable. */
        enum class WaitStatus
        {
            /** Look at the channel again (message, closed or interrupted). May be spurious. */
            Ready,
            /** The wait was cancelled through the cancellation slot of the handler. */
            Cancelled
        };

        /** `Capacity` must be greater than zero (Hub::subscribe checks this). */
        explicit HubChannel(std::size_t Capacity);

        // --- producer side (broker); any thread, never blocks ---
        OfferResult offer(Message Item);
        /** The broker is gone: the receiver reads what is queued, then sees Closed. */
        void closeProducer();
        bool consumerClosed() const;

        // --- consumer side; used through HubSubscription ---
        /** Takes the next message if there is one. */
        std::optional<Message> tryPop();
        /**
         * Blocks up to `Timeout` for a message (negative: forever). Order of the checks: Interrupted (even if messages
         * are queued), Message, Closed (producer closed or consumer closed, queue empty), else Timeout.
         */
        RecvStatus pop(Message &Out, std::chrono::milliseconds Timeout);
        /**
         * Closes the consumer side (subscription destroyed). Wakes blocked pop() calls and completes (posts, not
         * destroys) a pending async waiter.
         */
        void closeConsumer();
        /** Completes the pending async waiter (if any) with WaitStatus::Cancelled. Called by the cancellation slot. */
        void cancelWaiter();
        /** Thread-safe. Makes pop() / asyncRecv return Interrupted from now on and wakes the current waiter(s). */
        void interrupt();
        /** Clears the sticky interrupt flag. */
        void resetInterrupt();
        std::uint64_t dropped() const { return Dropped.load(std::memory_order_relaxed); }
        std::size_t capacity() const { return Capacity; }

        /**
         * Completes (posted to `Executor`, never inline) with WaitStatus::Ready as soon as the queue is not empty, the
         * producer or consumer is closed, or interrupt() was called. May complete spuriously: the caller loops. With
         * WaitStatus::Cancelled when the cancellation slot associated with the handler fires first. One waiter at a
         * time. The handler is always completed, never destroyed un-invoked, as long as the channel's owner follows the
         * lifetime contract at the top of this file.
         */
        template <typename CompletionToken>
        auto asyncWaitReadable(boost::asio::any_io_executor Executor, CompletionToken &&Token)
        {
            return boost::asio::async_initiate<CompletionToken, void(WaitStatus)>(
                [this, Executor](auto Handler) {
                    const boost::asio::cancellation_slot Slot = boost::asio::get_associated_cancellation_slot(Handler);
                    armWaiter(Executor, boost::asio::any_completion_handler<void(WaitStatus)>(std::move(Handler)),
                              Slot);
                },
                Token);
        }

    private:
        struct Waiter
        {
            boost::asio::any_io_executor Executor;
            boost::asio::any_completion_handler<void(WaitStatus)> Handler;
            boost::asio::cancellation_slot Slot;
        };

        void armWaiter(boost::asio::any_io_executor Executor, boost::asio::any_completion_handler<void(WaitStatus)> Handler,
                       boost::asio::cancellation_slot Slot);
        /** Posts the waiter's handler to its executor (call WITHOUT holding the mutex). */
        static void complete(std::optional<Waiter> &&Pending, WaitStatus Status);

        const std::size_t Capacity;
        mutable std::mutex Mutex;
        std::condition_variable Condition;
        std::deque<Message> Queue;
        bool ProducerClosed = false;
        bool ConsumerClosed = false;
        bool Interrupted = false;
        std::optional<Waiter> PendingWaiter;
        std::atomic<std::uint64_t> Dropped{0};
    };

    /** Receiving end of an internal subscription. Move-only. Destroying it ends the subscription. */
    class HubSubscription
    {
    public:
        explicit HubSubscription(std::shared_ptr<HubChannel> Channel) : Channel(std::move(Channel)) {}
        HubSubscription(HubSubscription &&Other) noexcept = default;
        HubSubscription &operator=(HubSubscription &&Other) noexcept;
        HubSubscription(const HubSubscription &) = delete;
        HubSubscription &operator=(const HubSubscription &) = delete;
        ~HubSubscription();

        /** The next message if one is queued, else nullopt. Never blocks. */
        std::optional<Message> tryRecv();

        /**
         * Blocking receive for threads (not for the io_context thread). Waits up to `Timeout` for a message. Status
         * Closed: the broker is gone and everything queued has been read. Status Interrupted: interrupt() was called.
         */
        HubChannel::RecvStatus recv(Message &Out, std::chrono::milliseconds Timeout);

        /**
         * Blocks without a time limit; nullopt if the broker is gone or interrupt() was called (use only where a stop
         * is guaranteed).
         */
        std::optional<Message> recvWait();

        /** Result of asyncRecv(). `Item` is only valid for Status == Message. */
        struct RecvResult
        {
            HubChannel::RecvStatus Status = HubChannel::RecvStatus::Closed;
            Message Item;
            bool hasMessage() const { return Status == HubChannel::RecvStatus::Message; }
        };

        /**
         * For coroutines: the next message (Status Message), end of stream (Closed: broker gone or subscription
         * destroyed), Interrupted (interrupt() was called, or the wait was cancelled through the coroutine's
         * cancellation slot, e.g. by `||` with a timer). The channel is captured when asyncRecv() is CALLED, so the
         * subscription object may be destroyed while the coroutine is suspended. One consumer at a time.
         */
        boost::asio::awaitable<RecvResult> asyncRecv();

        /**
         * Thread-safe (callable from any thread, also while the subscription is being used by another thread).
         * Wakes a blocking recv() and a pending asyncRecv() with RecvStatus::Interrupted. Sticky: later receives
         * return Interrupted too until resetInterrupt(). tryRecv() is not affected, so a stopping consumer drains the
         * queue with tryRecv() and then ends.
         */
        void interrupt();
        /** Clears the sticky flag set by interrupt(). */
        void resetInterrupt();

        /** Number of messages dropped because this subscriber's channel was full. */
        std::uint64_t dropped() const { return Channel ? Channel->dropped() : 0; }

    private:
        std::shared_ptr<HubChannel> Channel;
    };

    /** Result of Hub::subscribe: either a subscription or the error. */
    struct SubscribeResult
    {
        std::optional<HubSubscription> Subscription;
        std::optional<HubError> Error;

        explicit operator bool() const { return Subscription.has_value(); }
    };

    /**
     * What the broker core provides to Hub (implemented in phase 3 by the broker core, and by a fake in tests).
     * All methods are thread-safe.
     */
    class HubBackend
    {
    public:
        virtual ~HubBackend() = default;
        /**
         * Validates (filter, capacity > 0, broker not closed) and registers the channel's producer side, synchronously
         * on the calling thread (see the contract at publish()).
         */
        virtual SubscribeResult subscribe(std::string_view Filter, std::size_t Capacity, bool ClientsOnly) = 0;
        /**
         * Validates (topic name, limits, packet size, not closed) and dispatches as Origin::Server.
         *
         * CONTRACT for the broker core (Rust hub.rs l.211-245; the ordering need comes from twin/mod.rs ~l.960-975,
         * where the twin publishes derived values in the order it produced them):
         *  (a) Validation and the "closed" check happen SYNCHRONOUSLY on the calling thread (the closed state is an
         *      atomic flag), so the result reports argument errors and Closed exactly, whatever thread calls.
         *  (b) `ReceivedAtMs = nowUnixMs()` is taken on the calling thread BEFORE the message is posted.
         *  (c) Delivery is always `post`ed to the broker's io_context, never `dispatch`ed or run inline, even when
         *      publish is called on the io thread itself. All publishes therefore share one FIFO queue and are
         *      delivered in the order of the publish calls (per calling thread).
         *  (d) subscribe() registers synchronously on the calling thread (before it returns).
         * Consequence (difference to Rust): a publish() followed by a subscribe() from the same thread can still
         * reach the new subscriber, because the publish is delivered later on the io thread, after the registration.
         */
        virtual std::optional<HubError> publish(std::string_view Topic, Bytes Payload) = 0;
        /** Total number of messages dropped for slow internal subscribers. */
        virtual std::uint64_t droppedTotal() const = 0;
        /**
         * Barrier: returns true once everything that the calling thread published (publish()) before this call has been
         * delivered to the subscribers. Returns false at once if the hub is closed, and false on `Timeout` (delivery
         * may still be pending). MUST NOT be called from the delivery thread (the broker's io thread): an
         * implementation detects that and returns false immediately instead of deadlocking. Thread-safe otherwise.
         */
        virtual bool flush(std::chrono::milliseconds Timeout) = 0;
    };

    /** Handle to the hub of a running broker. Cheap to copy; thread-safe. A default constructed Hub is closed. */
    class Hub
    {
    public:
        Hub() = default;
        explicit Hub(std::shared_ptr<HubBackend> Backend) : Backend(std::move(Backend)) {}

        /**
         * Subscribes to all messages matching `Filter` (same wildcard rules as the broker). `Capacity` is the size of
         * the bounded channel.
         */
        SubscribeResult subscribe(std::string_view Filter, std::size_t Capacity) const;

        /**
         * Like subscribe(), but messages of Origin::Server are never offered to this subscription, so the server's own
         * publications do not take room in its channel (and cannot push client messages out of it).
         */
        SubscribeResult subscribeClients(std::string_view Filter, std::size_t Capacity) const;

        /**
         * Publishes into the broker as the server itself (Origin::Server): delivered to all matching client sessions
         * and to all matching internal subscribers (including the caller's own, there is no no-local for internal code).
         *
         * Client sessions get the message at SERVER_PUBLISH_QOS, lowered to the QoS of their subscription; internal
         * subscribers see no QoS. A session whose client is not connected does NOT get it (nothing is retained, and
         * queued server messages would replay outdated values); one that has a connection (even one that has not been
         * accepted yet) gets it queued, and a message already queued stays for a resume. Never blocks and does not wait
         * for the session store; the result of the dispatch is deliberately ignored. After a broker crash a server
         * message of the last commit window may therefore be missing.
         * Returns nullopt on success.
         */
        std::optional<HubError> publish(std::string_view Topic, Bytes Payload) const;

        /** Total number of messages dropped for slow internal subscribers. */
        std::uint64_t droppedTotal() const;

        /**
         * Returns once everything this thread published before the call has been delivered (Rust's `publish` delivers
         * synchronously; here it only posts, so code that needs "published, and delivered" calls this). Returns false
         * immediately if the hub is closed (or this Hub has no backend), and false if `Timeout` passed first. MUST NOT
         * be called from the hub's delivery (io) thread: the broker implementation returns false at once there.
         */
        bool flush(std::chrono::milliseconds Timeout) const;

    private:
        std::shared_ptr<HubBackend> Backend;
    };
}
