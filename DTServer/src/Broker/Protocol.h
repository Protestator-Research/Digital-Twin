#pragma once

// MQTT protocol versions the broker can speak and the configurable mode that selects them.
// Port of DTServerRust/src/broker/protocol.rs. Also holds the basic types shared by the broker modules.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "Logging/Text.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Identifier of a session inside the broker (starts at 1 and counts up); used by the subscriptions and the store. */
    using SessionId = std::uint64_t;

    /** The protocol version of one connection, taken from the protocol level of its CONNECT. */
    enum class ProtocolVersion
    {
        /** MQTT 3.1.1, protocol level 4. */
        V311,
        /** MQTT 5.0, protocol level 5. */
        V5
    };

    /** Quality of service level of a PUBLISH or a subscription (MQTT 3.1.1 4.3, MQTT 5 4.3). */
    enum class QoS : std::uint8_t
    {
        /** At most once: no acknowledgement, no retransmission. */
        AtMostOnce = 0,
        /** At least once: acknowledged with PUBACK. */
        AtLeastOnce = 1,
        /** Exactly once: PUBREC / PUBREL / PUBCOMP handshake. */
        ExactlyOnce = 2
    };

    /** The QoS of the two wire bits; 3 (and anything above) is not a valid level and gives nullopt. */
    inline std::optional<QoS> qosFromBits(std::uint8_t Bits)
    {
        if (Bits > 2)
            return std::nullopt;
        return static_cast<QoS>(Bits);
    }

    /** The value of the two wire bits. */
    inline std::uint8_t qosBits(QoS Level)
    {
        return static_cast<std::uint8_t>(Level);
    }

    /** The smaller of two levels (the QoS a subscriber gets is the lower of publish and subscription QoS). */
    inline QoS minQos(QoS A, QoS B)
    {
        return qosBits(A) < qosBits(B) ? A : B;
    }

    /** Which protocol versions the broker accepts (`run.mqtt.protocol_version`). */
    enum class ProtocolMode
    {
        /** Only MQTT 3.1.1 (default, the behaviour before MQTT 5 was added). */
        V311,
        /** Only MQTT 5. */
        V5,
        /** MQTT 3.1.1 and MQTT 5, decided per connection. */
        Both
    };

    /** True if a client speaking `Version` may connect in `Mode`. */
    inline bool protocolModeAllows(ProtocolMode Mode, ProtocolVersion Version)
    {
        return Mode == ProtocolMode::Both || (Mode == ProtocolMode::V311 && Version == ProtocolVersion::V311) ||
               (Mode == ProtocolMode::V5 && Version == ProtocolVersion::V5);
    }

    /** The configuration value of a mode: "3.1.1", "5" or "both". */
    inline const char *protocolModeToString(ProtocolMode Mode)
    {
        switch (Mode)
        {
        case ProtocolMode::V311:
            return "3.1.1";
        case ProtocolMode::V5:
            return "5";
        case ProtocolMode::Both:
            return "both";
        }
        return "3.1.1";
    }

    /** Parses "3.1.1", "5" or "both": surrounding (Unicode) white space and ASCII letter case are ignored. Anything else is nullopt. */
    inline std::optional<ProtocolMode> parseProtocolMode(std::string_view Text)
    {
        const std::string_view Trimmed = Text::trim(Text);
        std::string Value(Trimmed);
        for (char &C : Value)
        {
            if (C >= 'A' && C <= 'Z')
                C = static_cast<char>(C - 'A' + 'a');
        }
        if (Value == "3.1.1")
            return ProtocolMode::V311;
        if (Value == "5")
            return ProtocolMode::V5;
        if (Value == "both")
            return ProtocolMode::Both;
        return std::nullopt;
    }
}
