#include "Hub/Hub.h"

#include <utility>

#include <boost/asio/use_awaitable.hpp>

namespace DIGITAL_TWIN_SERVER
{
    const char *hubErrorMessage(HubError Error)
    {
        switch (Error)
        {
        case HubError::InvalidFilter:
            return "invalid topic filter";
        case HubError::InvalidTopic:
            return "invalid topic name";
        case HubError::TopicTooLong:
            return "topic exceeds the length or level limit";
        case HubError::ZeroCapacity:
            return "channel capacity must be greater than zero";
        case HubError::PayloadTooLarge:
            return "payload does not fit into the maximum packet size";
        case HubError::Closed:
            return "the broker has been shut down";
        }
        return "unknown hub error";
    }

    SubscribeResult Hub::subscribe(std::string_view Filter, std::size_t Capacity) const
    {
        if (!Backend)
            return {std::nullopt, HubError::Closed};
        return Backend->subscribe(Filter, Capacity, false);
    }

    SubscribeResult Hub::subscribeClients(std::string_view Filter, std::size_t Capacity) const
    {
        if (!Backend)
            return {std::nullopt, HubError::Closed};
        return Backend->subscribe(Filter, Capacity, true);
    }

    std::optional<HubError> Hub::publish(std::string_view Topic, Bytes Payload) const
    {
        if (!Backend)
            return HubError::Closed;
        return Backend->publish(Topic, std::move(Payload));
    }

    std::uint64_t Hub::droppedTotal() const
    {
        return Backend ? Backend->droppedTotal() : 0;
    }

    bool Hub::flush(std::chrono::milliseconds Timeout) const
    {
        return Backend && Backend->flush(Timeout);
    }

    HubSubscription &HubSubscription::operator=(HubSubscription &&Other) noexcept
    {
        if (this != &Other)
        {
            if (Channel)
                Channel->closeConsumer();
            Channel = std::move(Other.Channel);
        }
        return *this;
    }

    HubSubscription::~HubSubscription()
    {
        if (Channel)
            Channel->closeConsumer();
    }

    std::optional<Message> HubSubscription::tryRecv()
    {
        return Channel ? Channel->tryPop() : std::nullopt;
    }

    HubChannel::RecvStatus HubSubscription::recv(Message &Out, std::chrono::milliseconds Timeout)
    {
        if (!Channel)
            return HubChannel::RecvStatus::Closed;
        return Channel->pop(Out, Timeout);
    }

    std::optional<Message> HubSubscription::recvWait()
    {
        Message Out;
        if (Channel && Channel->pop(Out, std::chrono::milliseconds(-1)) == HubChannel::RecvStatus::Message)
            return Out;
        return std::nullopt;
    }

    void HubSubscription::interrupt()
    {
        if (Channel)
            Channel->interrupt();
    }

    void HubSubscription::resetInterrupt()
    {
        if (Channel)
            Channel->resetInterrupt();
    }

    namespace
    {
        // A free coroutine taking the channel by value: the channel is captured when asyncRecv() is called, so the
        // HubSubscription may be destroyed while this coroutine is suspended.
        boost::asio::awaitable<HubSubscription::RecvResult> receive(std::shared_ptr<HubChannel> Held)
        {
            HubSubscription::RecvResult Result;
            if (!Held)
                co_return Result;
            for (;;)
            {
                Result.Status = Held->pop(Result.Item, std::chrono::milliseconds(0));
                if (Result.Status != HubChannel::RecvStatus::Timeout)
                    co_return Result;
                const auto Waited = co_await Held->asyncWaitReadable(co_await boost::asio::this_coro::executor,
                                                                      boost::asio::use_awaitable);
                if (Waited == HubChannel::WaitStatus::Cancelled)
                {
                    Result.Status = HubChannel::RecvStatus::Interrupted;
                    co_return Result;
                }
            }
        }
    }

    boost::asio::awaitable<HubSubscription::RecvResult> HubSubscription::asyncRecv()
    {
        return receive(Channel);
    }
}
