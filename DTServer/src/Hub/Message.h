#pragma once

// A message as the in-process hub hands it to internal subscribers. Port of the types at the top of
// DTServerRust/src/hub.rs. Plain data: copying a Message is cheap (topic and payload are shared, immutable buffers),
// so it can be queued for many subscribers and sessions.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace DIGITAL_TWIN_SERVER
{
    /** Where a message entered the broker. */
    enum class Origin
    {
        /** Published by an MQTT client. */
        Client,
        /**
         * Published by the server itself through Hub::publish (initial values, registration requests). These are not
         * measurements, so the twin logic does not hand them to the backend.
         */
        Server
    };

    /** Immutable, cheaply copyable byte buffer (shared). An empty buffer is valid and has size 0. */
    class Bytes
    {
    public:
        Bytes() = default;
        explicit Bytes(std::vector<std::uint8_t> Octets)
            : Data(std::make_shared<const std::vector<std::uint8_t>>(std::move(Octets)))
        {
        }
        explicit Bytes(std::string_view Text)
            : Data(std::make_shared<const std::vector<std::uint8_t>>(
                  reinterpret_cast<const std::uint8_t *>(Text.data()),
                  reinterpret_cast<const std::uint8_t *>(Text.data()) + Text.size()))
        {
        }
        Bytes(const std::uint8_t *Begin, std::size_t Size)
            : Data(std::make_shared<const std::vector<std::uint8_t>>(Begin, Begin + Size))
        {
        }

        std::size_t size() const { return Data ? Data->size() : 0; }
        bool empty() const { return size() == 0; }
        const std::uint8_t *data() const { return Data ? Data->data() : nullptr; }
        std::span<const std::uint8_t> span() const { return {data(), size()}; }
        /** The bytes as text (no validation, no copy). */
        std::string_view view() const { return {reinterpret_cast<const char *>(data()), size()}; }

        friend bool operator==(const Bytes &A, const Bytes &B)
        {
            return A.size() == B.size() && (A.size() == 0 || std::equal(A.data(), A.data() + A.size(), B.data()));
        }

    private:
        std::shared_ptr<const std::vector<std::uint8_t>> Data;
    };

    /** Shared immutable topic name (the Rust `Arc<str>`). */
    using SharedTopic = std::shared_ptr<const std::string>;

    inline SharedTopic makeTopic(std::string_view Topic)
    {
        return std::make_shared<const std::string>(Topic);
    }

    /** The current time as Unix milliseconds (UTC), the unit of Message::ReceivedAtMs. */
    inline std::int64_t nowUnixMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    /** A message delivered to an internal subscriber. */
    struct Message
    {
        Origin MessageOrigin = Origin::Client;
        SharedTopic Topic;
        Bytes Payload;
        /**
         * When the broker accepted the message: Unix time in milliseconds (UTC). Taken when the PUBLISH has been
         * decoded (or Hub::publish is called), before any queueing for subscribers, so a slow subscriber does not shift
         * it. Not monotonic: it follows the system clock.
         */
        std::int64_t ReceivedAtMs = 0;

        /** The topic as text; empty if there is none. */
        std::string_view topicView() const { return Topic ? std::string_view(*Topic) : std::string_view(); }

        friend bool operator==(const Message &A, const Message &B)
        {
            return A.MessageOrigin == B.MessageOrigin && A.topicView() == B.topicView() && A.Payload == B.Payload &&
                   A.ReceivedAtMs == B.ReceivedAtMs;
        }
    };
}
