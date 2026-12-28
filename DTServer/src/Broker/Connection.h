#pragma once

// One client connection: reader, writer and the handling of every packet. Port of the connection part of
// DTServerRust/src/broker/session.rs (`run_session`, `writer_task`, `drive`, `handle_connect`, `handle_packet`).
//
// THREADING: everything of a connection runs on the broker's single io_context thread as Asio C++20 coroutines (no
// strand, no locks): the connection coroutine ("drive": decoding, handling, keep alive, CONNECT), a read pump that
// appends to the receive buffer, and the writer coroutine fed by the sink queue. The only code that runs elsewhere is
// Authenticator::check(), which runs on the worker pool of the broker (ConnectionEnv::AuthExecutor) and posts its
// result back. The wake-ups between the coroutines are WakeSignals (a timer that is cancelled): a signal sent while
// nobody waits is remembered, so a wake-up is never lost (like tokio `Notify::notify_one`).
//
// OWNERSHIP (see SessionOut.h): Connection -> SessionOut -> QueueSink -> WriterQueue. The sink owns only the queue and
// the wake-up objects, never the socket, the connection or the SessionOut; once the writer is done the sink refuses
// items. Barrier handlers of the session store keep the SessionOut (and so the sink) alive after the connection ended.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>

#include "Auth/Authenticator.h"
#include "Auth/LoginThrottle.h"
#include "Broker/BrokerCore.h"
#include "Broker/Codec.h"
#include "Broker/SessionOut.h"
#include "Broker/Tls.h"
#include "Broker/Tracker.h"

namespace DIGITAL_TWIN_SERVER
{
    /** A string from the network for the log: in quotes, with quote, backslash and control characters escaped (no log injection). */
    std::string quotedForLog(std::string_view Text);

    /**
     * Wake-up between coroutines on one io_context thread. notify() wakes the waiter, or, if nobody waits, makes the next
     * wait() return at once (a single remembered wake-up). wait() returns after a notify() or when `Until` has passed;
     * the caller re-checks its conditions in a loop.
     */
    class WakeSignal
    {
    public:
        using Clock = std::chrono::steady_clock;

        explicit WakeSignal(const boost::asio::any_io_executor &Executor) : Timer(Executor) {}

        void notify()
        {
            Pending = true;
            Timer.cancel();
        }

        boost::asio::awaitable<void> wait(std::optional<Clock::time_point> Until = std::nullopt)
        {
            if (Pending)
            {
                Pending = false;
                co_return;
            }
            Timer.expires_at(Until ? *Until : Clock::time_point::max());
            boost::system::error_code Ignored;
            co_await Timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, Ignored));
            Pending = false;
        }

    private:
        boost::asio::steady_timer Timer;
        bool Pending = false;
    };

    /** The queue between the sink and the writer coroutine. */
    class WriterQueue
    {
    public:
        explicit WriterQueue(const boost::asio::any_io_executor &Executor) : Wake(Executor) {}

        /** False if the writer is gone (the item is not queued). */
        bool push(Outgoing Item)
        {
            if (Done)
                return false;
            Items.push_back(std::move(Item));
            Wake.notify();
            return true;
        }

        bool empty() const { return Items.empty(); }
        Outgoing pop()
        {
            Outgoing Item = std::move(Items.front());
            Items.pop_front();
            return Item;
        }

        /** The writer ended: later sends are refused. */
        void markDone()
        {
            Done = true;
            Items.clear();
            Wake.notify();
        }
        bool done() const { return Done; }

        /** Waits until an item is queued (or the queue is done). */
        boost::asio::awaitable<void> waitForItem()
        {
            while (Items.empty() && !Done)
                co_await Wake.wait();
        }

    private:
        std::deque<Outgoing> Items;
        bool Done = false;
        WakeSignal Wake;
    };

    /** ConnectionSink over a WriterQueue; `OnEvent` (optional) is called for kicks and decreases of the deferred acks. */
    class QueueSink final : public ConnectionSink
    {
    public:
        explicit QueueSink(std::shared_ptr<WriterQueue> Queue, std::function<void()> OnEvent = {})
            : Queue(std::move(Queue)), OnEvent(std::move(OnEvent))
        {
        }

        bool send(Outgoing Item) override { return Queue->push(std::move(Item)); }
        void kicked(KickReason) override
        {
            if (OnEvent)
                OnEvent();
        }
        void deferredDecreased() override
        {
            if (OnEvent)
                OnEvent();
        }

    private:
        std::shared_ptr<WriterQueue> Queue;
        std::function<void()> OnEvent;
    };

    /**
     * The writer coroutine of a connection (Rust `writer_task`). `Writer` provides
     *   awaitable<bool> write(std::span<const std::uint8_t>)   false = failed
     *   awaitable<bool> flush()                                  false = failed
     *   awaitable<void> shutdown()
     * It writes everything that is queued, flushes before it waits for more (otherwise the tail of a burst could sit in
     * a buffering stream until another packet is sent; the bytes are released from the pending counter after the write,
     * not the flush), writes the goodbye of an OutClose and ends.
     */
    template <typename Writer>
    boost::asio::awaitable<void> runWriter(Writer &Wr, std::shared_ptr<SessionOut> Out, std::shared_ptr<WriterQueue> Queue)
    {
        WireBytes Encoded;
        Encoded.reserve(1024);
        for (;;)
        {
            if (Queue->empty())
            {
                if (!co_await Wr.flush())
                    break;
                co_await Queue->waitForItem();
                if (Queue->empty())
                    break;
            }
            Outgoing Item = Queue->pop();
            bool Ok = true;
            bool Stop = false;
            if (auto *Q0 = std::get_if<OutPublishQos0>(&Item))
            {
                Encoded.clear();
                encodePublish(Out->version().value_or(ProtocolVersion::V311), Encoded, Q0->Item.topicView(),
                              Q0->Item.Payload.span(), QoS::AtMostOnce, 0, false);
                Ok = co_await Wr.write(Encoded);
                Out->releasePending(messageSize(Q0->Item));
            }
            else if (auto *Q = std::get_if<OutPublishQos>(&Item))
            {
                Encoded.clear();
                encodePublish(Out->version().value_or(ProtocolVersion::V311), Encoded, Q->Item.topicView(),
                              Q->Item.Payload.span(), Q->Qos, Q->PacketId, Q->Dup);
                Ok = co_await Wr.write(Encoded);
            }
            else if (auto *Raw = std::get_if<OutRaw>(&Item))
            {
                const std::size_t Size = Raw->Packet.size();
                Ok = co_await Wr.write(Raw->Packet);
                Out->releasePending(Size);
            }
            else if (auto *Close = std::get_if<OutClose>(&Item))
            {
                if (Close->Goodbye)
                    (void)co_await Wr.write(*Close->Goodbye);
                Stop = true;
            }
            if (Stop || !Ok)
                break;
        }
        Queue->markDone();
        co_await Wr.shutdown();
    }

    /** Tells the connections that the broker shuts down. Io thread only. */
    class StopSignal
    {
    public:
        bool stopped() const { return Stopped; }

        /** Registers a callback that is called by stop() (and right away if already stopped is NOT done: check stopped()). */
        void add(std::uint64_t Key, std::function<void()> Wake) { Waiters[Key] = std::move(Wake); }
        void remove(std::uint64_t Key) { Waiters.erase(Key); }

        void stop()
        {
            Stopped = true;
            auto Copy = Waiters;
            for (auto &[Key, Wake] : Copy)
                Wake();
        }

    private:
        bool Stopped = false;
        std::map<std::uint64_t, std::function<void()>> Waiters;
    };

    /** Counts the live connections so that the broker can wait for them. Any thread. */
    class AliveCounter
    {
    public:
        class Token
        {
        public:
            explicit Token(std::shared_ptr<AliveCounter> Counter) : Counter(std::move(Counter)) { this->Counter->enter(); }
            Token(const Token &) = delete;
            Token &operator=(const Token &) = delete;
            Token(Token &&) = delete;
            ~Token() { Counter->leave(); }

        private:
            std::shared_ptr<AliveCounter> Counter;
        };

        /** Number of live tokens. */
        std::size_t count()
        {
            std::lock_guard Lock(Mutex);
            return Count;
        }

        /** True if the count dropped to 0 within `Limit`. */
        bool waitForZero(std::chrono::milliseconds Limit)
        {
            std::unique_lock Lock(Mutex);
            return Cv.wait_for(Lock, Limit, [this] { return Count == 0; });
        }

    private:
        void enter()
        {
            std::lock_guard Lock(Mutex);
            ++Count;
        }
        void leave()
        {
            std::lock_guard Lock(Mutex);
            if (--Count == 0)
                Cv.notify_all();
        }

        std::mutex Mutex;
        std::condition_variable Cv;
        std::size_t Count = 0;
    };

    /** What the connections of one broker share. */
    struct ConnectionEnv
    {
        std::shared_ptr<BrokerCore> Core;
        /** Null: every client is accepted. */
        std::shared_ptr<Authenticator> Auth;
        std::shared_ptr<LoginThrottle> Throttle;
        /** Where the blocking Authenticator::check runs. */
        boost::asio::any_io_executor AuthExecutor;
        std::shared_ptr<StopSignal> Stop;
        std::shared_ptr<AliveCounter> Alive;
        /** Null: plain TCP. */
        std::optional<BrokerTls> Tls;
    };

    /**
     * Serves one accepted socket until the connection ends: the TLS handshake (if Env->Tls is set; it counts against the
     * CONNECT deadline), then the MQTT connection. Never throws. `Permit` is released at the end.
     */
    boost::asio::awaitable<void> serveConnection(boost::asio::ip::tcp::socket Socket, boost::asio::ip::tcp::endpoint Peer,
                                                 std::shared_ptr<const ConnectionEnv> Env, ConnectionPermit Permit,
                                                 std::chrono::steady_clock::time_point ConnectDeadline);
}
