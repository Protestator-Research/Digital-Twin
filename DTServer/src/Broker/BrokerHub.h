#pragma once

// The broker's side of the in-process hub: the list of internal subscribers and the HubBackend that Hub (Hub/Hub.h)
// talks to. Port of DTServerRust/src/hub.rs (`InternalBus` and the logic of `Hub`; the channel and subscription classes
// are in Hub/).
//
// THREADING CONTRACT
//  * offer() is the delivery of a message to the internal subscribers. It is called by BrokerCore::dispatch on the
//    broker's io_context thread (debug builds check this) and never blocks.
//  * subscribe(), publish() and droppedTotal() (HubBackend) may be called from ANY thread and follow the contract
//    documented at HubBackend::publish in Hub/Hub.h:
//      - subscribe() validates and registers synchronously. The subscriber list is the only broker state that other
//        threads touch, so it has its own mutex (SubsMutex): subscribe() and close() take it, offer() holds it while it
//        iterates (HubChannel::offer is short and never blocks). Lock order: SubsMutex, then the mutex of one channel.
//        The "closed" flag is checked under SubsMutex, close() sets the flag first and clears the list afterwards, so a
//        subscription is either refused with Closed or ends with the list (never left behind).
//      - publish() validates and checks "closed" synchronously (atomic flag), stamps ReceivedAtMs on the calling
//        thread, and then ALWAYS posts the delivery to the io_context (never inline, even on the io thread), so every
//        publish takes the same FIFO path. The posted handler holds only a weak reference to the core; if the core is
//        gone the message is dropped.
//  * close() (any thread) ends all internal subscriptions: the channels are closed on the producer side (receivers read
//    what is queued, then see Closed), the list is cleared, later subscribe()/publish() return Closed.
//  * Messages dropped for slow subscribers are counted per channel (HubChannel::dropped) and in total.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/any_io_executor.hpp>

#include "Broker/Limits.h"
#include "Broker/Protocol.h"
#include "Broker/ThreadChecker.h"
#include "Hub/Hub.h"
#include "Hub/Message.h"

namespace DIGITAL_TWIN_SERVER
{
    /**
     * The QoS the server's own publishes (Hub::publish) are distributed at. A subscriber gets the lower of this and
     * the QoS granted to its subscription, so QoS 0 subscribers see no difference. At QoS 1 the message is only queued
     * for sessions that have a connection (one still waiting for its CONNACK included): an offline session does not
     * get it (see ClientSession::deliver).
     */
    inline constexpr QoS ServerPublishQos = QoS::AtLeastOnce;

    class BrokerHub final : public HubBackend
    {
    public:
        /** Called on the io_context thread for every accepted publish() (BrokerCore::dispatch with no publisher). */
        using DeliverFn = std::function<void(Message)>;

        BrokerHub(BrokerLimits Limits, ProtocolMode Protocol, boost::asio::any_io_executor Executor, DeliverFn Deliver);

        // --- HubBackend (any thread) ---
        SubscribeResult subscribe(std::string_view Filter, std::size_t Capacity, bool ClientsOnly) override;
        std::optional<HubError> publish(std::string_view Topic, Bytes Payload) override;
        std::uint64_t droppedTotal() const override;
        /**
         * Posts a no-op to the executor the publishes use and waits for it: when it returns true, everything the calling
         * thread published before has been delivered. false: closed (also while waiting), timeout, or called on the io
         * thread (the delivery thread would wait for itself; returns false at once). Holds no reference to the hub in
         * the posted handler, so it is safe if the io_context goes away meanwhile (then it ends by timeout or close()).
         */
        bool flush(std::chrono::milliseconds Timeout) override;

        // --- broker side ---
        /** Offers a message to every matching subscriber without blocking. Subscribers whose receiver is gone are removed. io thread. */
        void offer(const Message &Item);
        /** Ends all internal subscriptions (see the top of this file). Any thread. */
        void close();
        bool isClosed() const { return Closed.load(std::memory_order_acquire); }

        /** True if no subscriber is registered (tests). */
        bool isEmpty() const;
        std::size_t subscriberCount() const;

    private:
        struct Subscriber
        {
            std::string Filter;
            /** Messages of Origin::Server are not offered to this subscriber. */
            bool ClientsOnly = false;
            std::shared_ptr<HubChannel> Channel;
        };

        const BrokerLimits Limits;
        const ProtocolMode Protocol;
        boost::asio::any_io_executor Executor;
        DeliverFn Deliver;
        ThreadChecker Thread;

        mutable std::mutex SubsMutex;
        std::vector<Subscriber> Subscribers;
        std::atomic<bool> Closed{false};
        std::atomic<std::uint64_t> DroppedTotal{0};

        /** The mutex and condition variable of flush() waiters; shared with the posted handlers (they outlive the hub). */
        struct FlushSync
        {
            std::mutex Mutex;
            std::condition_variable Condition;
        };
        std::shared_ptr<FlushSync> Sync = std::make_shared<FlushSync>();
    };
}
