#pragma once

// Configurable limits of the MQTT broker. Port of DTServerRust/src/broker/limits.rs (which is the port of the former
// DTServer/src/BrokerLimits.h). Plain data, every value has a default so missing configuration keys are not an error.

#include <cstddef>
#include <cstdint>

namespace DIGITAL_TWIN_SERVER
{
    struct BrokerLimits
    {
        /**
         * Maximum size of a received packet in bytes (fixed header included). A larger packet closes the connection
         * (MQTT 5 clients get DISCONNECT 0x95 and are told the limit in CONNACK; MQTT 3.1.1 cannot announce it).
         */
        std::uint32_t MaxPacketSize = 262'144;
        /** Maximum number of open connections in total. */
        std::size_t MaxConnections = 1000;
        /** Maximum number of open connections per remote IP address. */
        std::size_t MaxConnectionsPerIp = 20;
        /** Maximum number of distinct subscription filters per session. */
        std::size_t MaxSubscriptionsPerSession = 100;
        /** Maximum number of bytes (topic + payload) queued for one session. */
        std::size_t MaxPendingSendBytes = 4 * 1024 * 1024;
        /** Maximum length of a topic name or filter in bytes. */
        std::size_t MaxTopicLength = 512;
        /** Maximum number of levels of a topic name or filter. */
        std::size_t MaxTopicLevels = 16;
        /** A session is disconnected after this many consecutive dropped messages. */
        std::size_t MaxConsecutiveSendOverflows = 3;
        /** Seconds a new connection may take until it sends CONNECT. */
        std::uint32_t ConnectTimeoutSeconds = 10;
        /**
         * Receive Maximum the broker announces to clients: how many QoS 2 PUBLISH packets of one client may await their
         * PUBREL at the same time. MQTT 5 clients that send more are disconnected (0x93); MQTT 3.1.1 has no such
         * limit. What the broker sends to a client is bounded by the client's own Receive Maximum.
         */
        std::uint16_t ReceiveMaximum = 100;
        /**
         * Maximum number of QoS 1/2 messages queued or unacknowledged for one session. Every entry owns a packet
         * identifier, so values above 65535 are treated as 65535.
         */
        std::size_t MaxQueuedMessages = 1000;
        /**
         * Longest time in seconds an offline session is kept. A client that asks for more (MQTT 5 Session Expiry
         * Interval) is told the shorter value; MQTT 3.1.1 sessions without clean session use exactly this value.
         */
        std::uint32_t SessionExpiryMaxSeconds = 86'400;
        /**
         * Maximum number of sessions that outlive their connection (expiry above 0), online or offline. A CONNECT that
         * would create one more is refused.
         */
        std::size_t MaxPersistentSessions = 1000;

        friend bool operator==(const BrokerLimits &, const BrokerLimits &) = default;
    };
}
