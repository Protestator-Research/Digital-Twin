#include "Hub/Hub.h"

#include <boost/asio/post.hpp>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>

namespace DIGITAL_TWIN_SERVER
{
    HubChannel::HubChannel(std::size_t Capacity) : Capacity(Capacity) {}

    void HubChannel::complete(std::optional<Waiter> &&Pending, WaitStatus Status)
    {
        if (!Pending)
            return;
        // Posted, never run inline and never destroyed un-invoked. The slot is cleared on the executor (the thread
        // that owns the slot), so a stale cancellation handler never points to a finished wait.
        boost::asio::post(Pending->Executor,
                          [Slot = Pending->Slot, Handler = std::move(Pending->Handler), Status]() mutable {
                              if (Slot.is_connected())
                                  Slot.clear();
                              std::move(Handler)(Status);
                          });
    }

    HubChannel::OfferResult HubChannel::offer(Message Item)
    {
        std::optional<Waiter> Pending;
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            if (ConsumerClosed)
                return OfferResult::Closed;
            if (Queue.size() >= Capacity)
            {
                Dropped.fetch_add(1, std::memory_order_relaxed);
                return OfferResult::Dropped;
            }
            Queue.push_back(std::move(Item));
            Pending = std::move(PendingWaiter);
            PendingWaiter.reset();
        }
        Condition.notify_one();
        complete(std::move(Pending), WaitStatus::Ready);
        return OfferResult::Queued;
    }

    void HubChannel::closeProducer()
    {
        std::optional<Waiter> Pending;
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            ProducerClosed = true;
            Pending = std::move(PendingWaiter);
            PendingWaiter.reset();
        }
        Condition.notify_all();
        complete(std::move(Pending), WaitStatus::Ready);
    }

    bool HubChannel::consumerClosed() const
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return ConsumerClosed;
    }

    void HubChannel::closeConsumer()
    {
        std::optional<Waiter> Pending;
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            ConsumerClosed = true;
            Queue.clear();
            Pending = std::move(PendingWaiter);
            PendingWaiter.reset();
        }
        Condition.notify_all();
        // The coroutine waiting in asyncRecv completes with end-of-stream on its own executor.
        complete(std::move(Pending), WaitStatus::Ready);
    }

    void HubChannel::interrupt()
    {
        std::optional<Waiter> Pending;
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            Interrupted = true;
            Pending = std::move(PendingWaiter);
            PendingWaiter.reset();
        }
        Condition.notify_all();
        complete(std::move(Pending), WaitStatus::Ready);
    }

    void HubChannel::resetInterrupt()
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        Interrupted = false;
    }

    std::optional<Message> HubChannel::tryPop()
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        if (Queue.empty())
            return std::nullopt;
        Message Item = std::move(Queue.front());
        Queue.pop_front();
        return Item;
    }

    HubChannel::RecvStatus HubChannel::pop(Message &Out, std::chrono::milliseconds Timeout)
    {
        std::unique_lock<std::mutex> Lock(Mutex);
        const auto Ready = [this] { return Interrupted || !Queue.empty() || ProducerClosed || ConsumerClosed; };
        if (Timeout.count() < 0)
            Condition.wait(Lock, Ready);
        else if (!Condition.wait_for(Lock, Timeout, Ready))
            return RecvStatus::Timeout;
        if (Interrupted)
            return RecvStatus::Interrupted;
        if (!Queue.empty())
        {
            Out = std::move(Queue.front());
            Queue.pop_front();
            return RecvStatus::Message;
        }
        return RecvStatus::Closed;
    }

    namespace
    {
        /** Cancellation handler installed in the slot of a pending async wait. */
        struct WaiterCancel
        {
            HubChannel *Channel;
            void operator()(boost::asio::cancellation_type_t) const { Channel->cancelWaiter(); }
        };
    }

    void HubChannel::cancelWaiter()
    {
        std::optional<Waiter> Pending;
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            Pending = std::move(PendingWaiter);
            PendingWaiter.reset();
        }
        complete(std::move(Pending), WaitStatus::Cancelled);
    }

    void HubChannel::armWaiter(boost::asio::any_io_executor Executor,
                               boost::asio::any_completion_handler<void(WaitStatus)> Handler,
                               boost::asio::cancellation_slot Slot)
    {
        std::optional<Waiter> Replaced;
        std::optional<Waiter> Immediate;
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            if (Interrupted || !Queue.empty() || ProducerClosed || ConsumerClosed)
            {
                // Already readable (or closed / interrupted): complete at once, but not inline.
                Immediate.emplace(Waiter{std::move(Executor), std::move(Handler), Slot});
            }
            else
            {
                // One waiter at a time is the contract. If it is violated, complete the old waiter rather than
                // overwrite (destroy) it.
                assert(!PendingWaiter && "HubChannel: more than one pending asyncRecv/asyncWaitReadable");
                Replaced = std::move(PendingWaiter);
                PendingWaiter.emplace(Waiter{std::move(Executor), std::move(Handler), Slot});
                if (Slot.is_connected())
                    Slot.emplace<WaiterCancel>(WaiterCancel{this});
            }
        }
        complete(std::move(Replaced), WaitStatus::Ready);
        complete(std::move(Immediate), WaitStatus::Ready);
    }
}
