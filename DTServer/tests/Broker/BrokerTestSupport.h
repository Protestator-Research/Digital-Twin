#pragma once

// Test doubles and helpers shared by the broker tests (and reusable by the tests of phase 3b):
//
//  * RecordingSessionStore  in-memory SessionStore: records the ops, parks barriers on request (hold() / release()),
//                           like `RecordingStore` of DTServerRust/src/broker/persist.rs `testing`. Thread safe.
//                           Barriers complete by POSTING to their executor, so a test drives the io_context
//                           (`Context.poll()`) after release() or after a barrier without hold().
//  * RecordingSink          ConnectionSink that collects what the writer would be asked to write (Outgoing items),
//                           the kicks and the number of deferredDecreased() calls; can simulate a gone writer.
//  * Sent / drain()         the items in a form tests can compare (like `Sent` in the Rust client tests).
//  * message(), the Q0/Q1/Q2 constants.

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "Broker/Codec.h"
#include "Broker/SessionOut.h"
#include "Broker/SessionStore.h"
#include "Hub/Message.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    inline constexpr QoS Q0 = QoS::AtMostOnce;
    inline constexpr QoS Q1 = QoS::AtLeastOnce;
    inline constexpr QoS Q2 = QoS::ExactlyOnce;
    inline constexpr ProtocolVersion V311 = ProtocolVersion::V311;
    inline constexpr ProtocolVersion V5 = ProtocolVersion::V5;

    /** A client message with the given topic and payload (`ReceivedAtMs` 7 like the Rust tests). */
    inline Message message(std::string_view Topic, std::string_view Payload = "x", Origin From = Origin::Client)
    {
        Message Item;
        Item.MessageOrigin = From;
        Item.Topic = makeTopic(Topic);
        Item.Payload = Bytes(Payload);
        Item.ReceivedAtMs = 7;
        return Item;
    }

    inline Message messageOfSize(std::string_view Topic, std::size_t PayloadSize)
    {
        Message Item = message(Topic, "");
        Item.Payload = Bytes(std::vector<std::uint8_t>(PayloadSize, 0));
        return Item;
    }

    /** Store for unit tests: records the ops and, once hold() was called, parks the barriers until release(). */
    class RecordingSessionStore final : public SessionStore
    {
    public:
        void submit(Op Change) override
        {
            std::lock_guard Lock(Mutex);
            Ops.push_back(std::move(Change));
        }

        void barrier(boost::asio::any_io_executor Executor, BarrierHandler Done) override
        {
            if (ThrowOnBarrier.load())
                throw std::runtime_error("RecordingSessionStore: injected fault in barrier()");
            std::unique_lock Lock(Mutex);
            if (Closed)
            {
                Lock.unlock();
                complete(std::move(Executor), std::move(Done), false);
                return;
            }
            if (Hold || !Parked.empty())
            {
                // A barrier never overtakes an earlier one.
                Parked.push_back({std::move(Executor), std::move(Done)});
                return;
            }
            Lock.unlock();
            complete(std::move(Executor), std::move(Done), true);
        }

        /**
         * Like the real store: every parked barrier and every later one completes with `false` (posted), idempotent.
         * `Timeout` is ignored (nothing to flush).
         */
        void shutdown(std::chrono::milliseconds) override
        {
            {
                std::lock_guard Lock(Mutex);
                Closed = true;
                ++ShutdownCalls;
            }
            finishParked(false);
        }

        /** How often shutdown() was called. */
        std::size_t shutdownCalls() const
        {
            std::lock_guard Lock(Mutex);
            return ShutdownCalls;
        }

        /** While true barrier() throws (fault injection for the tests of the connection). */
        void failBarriersWithAnException(bool On) { ThrowOnBarrier = On; }

        /** From now on barriers wait for release(). */
        void hold()
        {
            std::lock_guard Lock(Mutex);
            Hold = true;
        }

        /** Completes the parked barriers in order (posted to their executors) and stops holding. */
        void release() { finishParked(true); }

        /** Completes the parked barriers with `false` (the store gave up) and stops holding. */
        void fail() { finishParked(false); }

        /** Number of parked barriers. */
        std::size_t held() const
        {
            std::lock_guard Lock(Mutex);
            return Parked.size();
        }

        std::vector<Op> ops() const
        {
            std::lock_guard Lock(Mutex);
            return Ops;
        }

        /** The recorded ops, which are forgotten. */
        std::vector<Op> takeOps()
        {
            std::lock_guard Lock(Mutex);
            return std::exchange(Ops, {});
        }

    private:
        using Pending = std::pair<boost::asio::any_io_executor, BarrierHandler>;

        static void complete(boost::asio::any_io_executor Executor, BarrierHandler Done, bool Durable)
        {
            boost::asio::post(Executor, [Handler = std::move(Done), Durable]() mutable { std::move(Handler)(Durable); });
        }

        void finishParked(bool Durable)
        {
            std::vector<Pending> Taken;
            {
                std::lock_guard Lock(Mutex);
                Hold = false;
                Taken = std::exchange(Parked, {});
            }
            for (Pending &Entry : Taken)
                complete(std::move(Entry.first), std::move(Entry.second), Durable);
        }

        mutable std::mutex Mutex;
        std::vector<Op> Ops;
        bool Hold = false;
        bool Closed = false;
        std::size_t ShutdownCalls = 0;
        std::atomic<bool> ThrowOnBarrier{false};
        std::vector<Pending> Parked;
    };

    /** What the writer task would be asked to write, in a form tests can compare. */
    struct Sent
    {
        enum class Kind
        {
            Publish,
            Qos0,
            Raw
        };

        Kind Type = Kind::Raw;
        std::string Topic;
        std::uint8_t Qos = 0;
        std::uint16_t Id = 0;
        bool Dup = false;
        WireBytes Packet;

        friend bool operator==(const Sent &, const Sent &) = default;
    };

    inline Sent sentPublish(std::string Topic, QoS Qos, std::uint16_t Id, bool Dup)
    {
        return {Sent::Kind::Publish, std::move(Topic), qosBits(Qos), Id, Dup, {}};
    }
    inline Sent sentQos0(std::string Topic)
    {
        return {Sent::Kind::Qos0, std::move(Topic), 0, 0, false, {}};
    }
    inline Sent sentRaw(WireBytes Packet)
    {
        return {Sent::Kind::Raw, {}, 0, 0, false, std::move(Packet)};
    }

    inline void PrintTo(const Sent &Item, std::ostream *Out)
    {
        switch (Item.Type)
        {
        case Sent::Kind::Publish:
            *Out << "Publish{" << Item.Topic << ", qos " << int(Item.Qos) << ", id " << Item.Id << (Item.Dup ? ", dup}" : "}");
            break;
        case Sent::Kind::Qos0:
            *Out << "Qos0{" << Item.Topic << "}";
            break;
        case Sent::Kind::Raw:
            *Out << "Raw{" << Item.Packet.size() << " bytes}";
            break;
        }
    }

    /** ConnectionSink that records everything. */
    class RecordingSink final : public ConnectionSink
    {
    public:
        bool send(Outgoing Item) override
        {
            if (WriterGone)
                return false;
            Items.push_back(std::move(Item));
            return true;
        }
        void kicked(KickReason Reason) override { Kicks.push_back(Reason); }
        void deferredDecreased() override { ++DeferredDecreases; }

        /** Takes what was queued so far. */
        std::vector<Outgoing> take() { return std::exchange(Items, {}); }

        /** Takes what was queued so far as Sent (an OutClose is a test failure: tests never close). */
        std::vector<Sent> drain()
        {
            std::vector<Sent> Result;
            for (Outgoing &Item : take())
            {
                if (const auto *Q0Item = std::get_if<OutPublishQos0>(&Item))
                    Result.push_back(sentQos0(std::string(Q0Item->Item.topicView())));
                else if (const auto *QItem = std::get_if<OutPublishQos>(&Item))
                    Result.push_back(
                        sentPublish(std::string(QItem->Item.topicView()), QItem->Qos, QItem->PacketId, QItem->Dup));
                else if (auto *Raw = std::get_if<OutRaw>(&Item))
                    Result.push_back(sentRaw(std::move(Raw->Packet)));
                else
                    ADD_FAILURE() << "tests never close the connection";
            }
            return Result;
        }

        std::vector<Outgoing> Items;
        std::vector<KickReason> Kicks;
        std::size_t DeferredDecreases = 0;
        /** While true send() refuses (the queue towards the writer is closed). */
        bool WriterGone = false;
    };

    /** A SessionOut over a RecordingSink, like a connection. */
    struct TestConnection
    {
        std::shared_ptr<RecordingSink> Sink;
        std::shared_ptr<SessionOut> Out;

        std::vector<Sent> drain() { return Sink->drain(); }
    };

    inline TestConnection makeConnection(boost::asio::any_io_executor Executor, std::size_t MaxPending = 1 << 20,
                                         std::size_t MaxOverflows = 3)
    {
        TestConnection Conn;
        Conn.Sink = std::make_shared<RecordingSink>();
        Conn.Out = SessionOut::create(Conn.Sink, MaxPending, MaxOverflows, std::move(Executor));
        return Conn;
    }
}
