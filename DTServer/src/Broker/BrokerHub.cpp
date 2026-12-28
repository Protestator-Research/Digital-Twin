#include "Broker/BrokerHub.h"

#include <algorithm>
#include <optional>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>

#include "Broker/Codec.h"
#include "Broker/Topic.h"

namespace DIGITAL_TWIN_SERVER
{
    BrokerHub::BrokerHub(BrokerLimits Limits, ProtocolMode Protocol, boost::asio::any_io_executor Executor, DeliverFn Deliver)
        : Limits(Limits), Protocol(Protocol), Executor(std::move(Executor)), Deliver(std::move(Deliver))
    {
    }

    SubscribeResult BrokerHub::subscribe(std::string_view Filter, std::size_t Capacity, bool ClientsOnly)
    {
        SubscribeResult Result;
        if (Capacity == 0)
        {
            Result.Error = HubError::ZeroCapacity;
            return Result;
        }
        if (!isValidFilter(Filter))
        {
            Result.Error = HubError::InvalidFilter;
            return Result;
        }
        auto Channel = std::make_shared<HubChannel>(Capacity);
        std::lock_guard Lock(SubsMutex);
        // checked under the lock: close() sets the flag first and clears the list afterwards
        if (isClosed())
        {
            Result.Error = HubError::Closed;
            return Result;
        }
        Subscribers.push_back(Subscriber{std::string(Filter), ClientsOnly, Channel});
        Result.Subscription.emplace(std::move(Channel));
        return Result;
    }

    std::optional<HubError> BrokerHub::publish(std::string_view Topic, Bytes Payload)
    {
        if (!isValidTopicName(Topic))
            return HubError::InvalidTopic;
        if (!topicWithinLimits(Topic, Limits))
            return HubError::TopicTooLong;
        if (isClosed())
            return HubError::Closed;
        // sized for the largest encoding any allowed client gets (MQTT 5 adds a property length byte), with the packet
        // id of the QoS 1 delivery
        const ProtocolVersion Version =
            protocolModeAllows(Protocol, ProtocolVersion::V5) ? ProtocolVersion::V5 : ProtocolVersion::V311;
        const auto Len = publishEncodedLen(Version, Topic.size(), Payload.size(), ServerPublishQos);
        if (!Len || *Len > static_cast<std::size_t>(Limits.MaxPacketSize))
            return HubError::PayloadTooLarge;
        Message Item;
        Item.MessageOrigin = Origin::Server;
        Item.Topic = makeTopic(Topic);
        Item.Payload = std::move(Payload);
        Item.ReceivedAtMs = nowUnixMs();
        // always posted, never run inline: one FIFO path for all publishes
        boost::asio::post(Executor, [Fn = Deliver, Item = std::move(Item)]() mutable { Fn(std::move(Item)); });
        return std::nullopt;
    }

    namespace
    {
        /** True if the calling thread is running the io_context (or strand) that `Executor` posts to. */
        bool onExecutorThread(const boost::asio::any_io_executor &Executor)
        {
            if (const auto *Plain = Executor.target<boost::asio::io_context::executor_type>())
                return Plain->running_in_this_thread();
            using Strand = boost::asio::strand<boost::asio::io_context::executor_type>;
            if (const auto *Serial = Executor.target<Strand>())
                return Serial->running_in_this_thread();
            return false;
        }
    }

    bool BrokerHub::flush(std::chrono::milliseconds Timeout)
    {
        if (isClosed() || onExecutorThread(Executor))
            return false;
        auto Done = std::make_shared<bool>(false);
        // the handler holds the sync object and the flag, not the hub: it may run (or be destroyed) after the hub is gone
        boost::asio::post(Executor, [Sync = Sync, Done] {
            {
                std::lock_guard<std::mutex> Lock(Sync->Mutex);
                *Done = true;
            }
            Sync->Condition.notify_all();
        });
        std::unique_lock<std::mutex> Lock(Sync->Mutex);
        Sync->Condition.wait_for(Lock, Timeout, [&] { return *Done || isClosed(); });
        return *Done;
    }

    std::uint64_t BrokerHub::droppedTotal() const
    {
        return DroppedTotal.load(std::memory_order_relaxed);
    }

    void BrokerHub::offer(const Message &Item)
    {
        Thread.check("BrokerHub::offer");
        const std::string_view Topic = Item.topicView();
        std::lock_guard Lock(SubsMutex);
        Subscribers.erase(std::remove_if(Subscribers.begin(), Subscribers.end(),
                                         [&](Subscriber &Sub) {
                                             if (Sub.Channel->consumerClosed())
                                                 return true;
                                             if ((Sub.ClientsOnly && Item.MessageOrigin == Origin::Server) ||
                                                 !matchFilter(Sub.Filter, Topic))
                                                 return false;
                                             switch (Sub.Channel->offer(Item))
                                             {
                                             case HubChannel::OfferResult::Queued:
                                                 return false;
                                             case HubChannel::OfferResult::Dropped:
                                                 DroppedTotal.fetch_add(1, std::memory_order_relaxed);
                                                 return false;
                                             case HubChannel::OfferResult::Closed:
                                                 return true;
                                             }
                                             return false;
                                         }),
                          Subscribers.end());
    }

    void BrokerHub::close()
    {
        Closed.store(true, std::memory_order_release);
        {
            // wakes the flush() waiters (taking the mutex orders the flag before their next check)
            std::lock_guard<std::mutex> Lock(Sync->Mutex);
        }
        Sync->Condition.notify_all();
        std::vector<Subscriber> Taken;
        {
            std::lock_guard Lock(SubsMutex);
            Taken.swap(Subscribers);
        }
        for (Subscriber &Sub : Taken)
            Sub.Channel->closeProducer();
    }

    bool BrokerHub::isEmpty() const
    {
        std::lock_guard Lock(SubsMutex);
        return Subscribers.empty();
    }

    std::size_t BrokerHub::subscriberCount() const
    {
        std::lock_guard Lock(SubsMutex);
        return Subscribers.size();
    }
}
