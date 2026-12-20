#pragma once

// Minimal MQTT codec for exactly the packets the broker needs, for MQTT 3.1.1 (protocol level 4) and MQTT 5 (level 5),
// with QoS 0, 1 and 2. Port of DTServerRust/src/broker/codec.rs.
//
// Decoded: CONNECT, PUBLISH (any QoS, with packet identifier and DUP flag), PUBACK, PUBREC, PUBREL, PUBCOMP, SUBSCRIBE
// (with the requested QoS of every filter), UNSUBSCRIBE, PINGREQ, DISCONNECT. All other packet types are reported as
// Ignored. Encoded: CONNACK, PUBLISH (any QoS), PUBACK, PUBREC, PUBREL, PUBCOMP, SUBACK, UNSUBACK, PINGRESP and, in
// MQTT 5 only, the server-sent DISCONNECT. The version of a connection is known after its CONNECT (Connect::Protocol);
// every later decode() and encode*() call takes it. In MQTT 5 the properties of CONNECT (Session Expiry Interval,
// Receive Maximum, Maximum Packet Size) and DISCONNECT (Session Expiry Interval) are walked with the wire type of every
// property and the numeric ones the broker acts on are reported; the properties of all other incoming packets are
// validated for length and skipped. Outgoing packets carry no properties except in CONNACK. Of a CONNECT the will is
// validated and skipped; user name and password are decoded for the authentication of the session.
//
// The size check happens on the fixed header, before the body is buffered.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "Broker/Protocol.h"

namespace DIGITAL_TWIN_SERVER
{
    using WireBytes = std::vector<std::uint8_t>;

    /**
     * Receive buffer of a connection: bytes are appended at the end by the reader, decode() consumes complete packets
     * from the front. Consuming is cheap (an offset) and the storage is compacted from time to time.
     */
    class ByteBuffer
    {
    public:
        ByteBuffer() = default;
        explicit ByteBuffer(std::span<const std::uint8_t> Data);

        void append(std::span<const std::uint8_t> Data);
        /** Reserves room for `Additional` more bytes behind the current content. */
        void reserve(std::size_t Additional);
        /** Removes `Count` bytes (at most size()) from the front. */
        void consume(std::size_t Count);

        std::size_t size() const { return Storage.size() - Head; }
        bool empty() const { return size() == 0; }
        /** The unconsumed bytes. The view is INVALIDATED by append(), reserve() and consume() (storage may move or shift). */
        std::span<const std::uint8_t> view() const { return {Storage.data() + Head, size()}; }
        std::uint8_t operator[](std::size_t Index) const { return Storage[Head + Index]; }

    private:
        std::vector<std::uint8_t> Storage;
        std::size_t Head = 0;
    };

    /** CONNACK return codes (MQTT 3.1.1, 3.2.2.3) and reason codes (MQTT 5, 3.2.2.2) used by the broker. */
    namespace ConnackCode
    {
        inline constexpr std::uint8_t Accepted = 0x00;
        /** Client identifier is correct UTF-8 but not allowed (here: empty id without clean session). */
        inline constexpr std::uint8_t IdentifierRejected = 0x02;
        /** The server does not support the protocol level requested by the client. */
        inline constexpr std::uint8_t UnacceptableProtocolVersion = 0x01;
        /** MQTT 5: Unsupported Protocol Version. */
        inline constexpr std::uint8_t V5UnsupportedProtocolVersion = 0x84;
        /** MQTT 5: Client Identifier not valid. */
        inline constexpr std::uint8_t V5ClientIdentifierNotValid = 0x85;
        /** MQTT 3.1.1: Server unavailable (here: the authentication backend cannot be reached). */
        inline constexpr std::uint8_t ServerUnavailable = 0x03;
        /** MQTT 3.1.1: Bad user name or password. */
        inline constexpr std::uint8_t BadUsernameOrPassword = 0x04;
        /** MQTT 5: Bad User Name or Password. */
        inline constexpr std::uint8_t V5BadUsernameOrPassword = 0x86;
        /** MQTT 5: Server unavailable. */
        inline constexpr std::uint8_t V5ServerUnavailable = 0x88;
        /** MQTT 5: Quota exceeded (here: too many sessions that outlive their connection). */
        inline constexpr std::uint8_t V5QuotaExceeded = 0x97;

        /** Code that refuses a CONNECT because no further persistent session may be created. */
        std::uint8_t quotaExceeded(ProtocolVersion Version);
        /** Code that refuses a CONNECT because of missing or wrong credentials. */
        std::uint8_t badCredentials(ProtocolVersion Version);
        /** Code that refuses a CONNECT because the authentication backend is not available. */
        std::uint8_t serverUnavailable(ProtocolVersion Version);
        /** Code that refuses a CONNECT because its protocol version is not served. */
        std::uint8_t unsupportedProtocol(ProtocolVersion Version);
        /** Code that refuses a CONNECT because of its client identifier. */
        std::uint8_t identifierRejected(ProtocolVersion Version);
    }

    /** SUBACK return codes (MQTT 3.1.1, 3.9.3) and reason codes (MQTT 5, 3.9.3). */
    namespace SubackCode
    {
        inline constexpr std::uint8_t GrantedQos0 = 0x00;
        inline constexpr std::uint8_t GrantedQos1 = 0x01;
        inline constexpr std::uint8_t GrantedQos2 = 0x02;
        /** MQTT 3.1.1 failure; MQTT 5 uses the more specific codes below. */
        inline constexpr std::uint8_t Failure = 0x80;
        inline constexpr std::uint8_t V5TopicFilterInvalid = 0x8F;
        inline constexpr std::uint8_t V5QuotaExceeded = 0x97;
        inline constexpr std::uint8_t V5SharedNotSupported = 0x9E;
    }

    /** UNSUBACK reason codes (MQTT 5, 3.11.3). MQTT 3.1.1 has none. */
    namespace UnsubackCode
    {
        inline constexpr std::uint8_t Success = 0x00;
        inline constexpr std::uint8_t NoSubscriptionExisted = 0x11;
    }

    /** DISCONNECT reason codes (MQTT 5, 3.14.2.1) the broker sends. */
    namespace DisconnectReason
    {
        /** Unspecified error: the broker cannot go on with this connection (e.g. the session store gave up). */
        inline constexpr std::uint8_t UnspecifiedError = 0x80;
        inline constexpr std::uint8_t MalformedPacket = 0x81;
        inline constexpr std::uint8_t ProtocolError = 0x82;
        inline constexpr std::uint8_t ServerShuttingDown = 0x8B;
        inline constexpr std::uint8_t KeepAliveTimeout = 0x8D;
        /** Another connection with the same client identifier took over the session. */
        inline constexpr std::uint8_t SessionTakenOver = 0x8E;
        inline constexpr std::uint8_t TopicNameInvalid = 0x90;
        inline constexpr std::uint8_t PacketTooLarge = 0x95;
        /** The client has more unacknowledged QoS 1/2 PUBLISH packets in flight than the broker allows. */
        inline constexpr std::uint8_t ReceiveMaximumExceeded = 0x93;
    }

    /** Reason codes shared by PUBACK, PUBREC, PUBREL and PUBCOMP (MQTT 5). MQTT 3.1.1 has none. */
    namespace PubackReason
    {
        inline constexpr std::uint8_t Success = 0x00;
        inline constexpr std::uint8_t PacketIdentifierInUse = 0x91;
        inline constexpr std::uint8_t PacketIdentifierNotFound = 0x92;
        inline constexpr std::uint8_t QuotaExceeded = 0x97;
    }

    enum class DecodeErrorKind
    {
        /** The packet is larger than allowed; Size and Max are set. */
        PacketTooLarge,
        /** The packet violates the encoding rules: the connection is closed (MQTT 5: DISCONNECT 0x81). */
        Malformed,
        /** Protocol name is not `MQTT` (e.g. MQTT 3.1 `MQIsdp`): the connection is just closed. */
        UnsupportedProtocol,
        /** Protocol name `MQTT` with a level other than 4 and 5: CONNACK 0x01, then close ([MQTT-3.1.2-2]). */
        UnacceptableProtocolLevel,
        /** A packet that is not allowed here (MQTT 5 AUTH: there is no enhanced authentication): DISCONNECT 0x82. */
        ProtocolError
    };

    /**
     * Why a packet cannot be decoded. Message is a view of a STRING LITERAL (static storage duration, never a temporary
     * or a buffer) or empty for the kinds without one; the error can therefore be copied and outlive the input.
     */
    struct DecodeError
    {
        DecodeErrorKind Kind = DecodeErrorKind::Malformed;
        std::string_view Message;
        std::size_t Size = 0;
        std::size_t Max = 0;

        static DecodeError packetTooLarge(std::size_t Size, std::size_t Max)
        {
            return {DecodeErrorKind::PacketTooLarge, {}, Size, Max};
        }
        static DecodeError malformed(std::string_view Message) { return {DecodeErrorKind::Malformed, Message, 0, 0}; }
        static DecodeError unsupportedProtocol() { return {DecodeErrorKind::UnsupportedProtocol, {}, 0, 0}; }
        static DecodeError unacceptableProtocolLevel()
        {
            return {DecodeErrorKind::UnacceptableProtocolLevel, {}, 0, 0};
        }
        static DecodeError protocolError(std::string_view Message) { return {DecodeErrorKind::ProtocolError, Message, 0, 0}; }

        friend bool operator==(const DecodeError &A, const DecodeError &B)
        {
            return A.Kind == B.Kind && A.Message == B.Message && A.Size == B.Size && A.Max == B.Max;
        }
    };

    /** Text of an error as the Rust implementation printed it. */
    std::string describe(const DecodeError &Error);

    struct Connect
    {
        std::string ClientId;
        std::uint16_t KeepAlive = 0;
        /** Clean Session (3.1.1) or Clean Start (MQTT 5). */
        bool CleanSession = false;
        ProtocolVersion Protocol = ProtocolVersion::V311;
        /** User name of the CONNECT, if the flag was set. */
        std::optional<std::string> Username;
        /** Password of the CONNECT (binary data), if the flag was set. Never log it. */
        std::optional<WireBytes> Password;
        /**
         * The raw MQTT 5 Session Expiry Interval in seconds (property 0x11): 0 when absent and always 0 in 3.1.1. The
         * session layer derives the effective expiry of a 3.1.1 client from CleanSession.
         */
        std::uint32_t SessionExpiry = 0;
        /**
         * MQTT 5 Receive Maximum (property 0x21): how many unacknowledged QoS 1/2 PUBLISH packets the client accepts
         * from the broker; 65535 if absent and always in 3.1.1.
         */
        std::uint16_t ReceiveMaximum = 65535;
        /** MQTT 5 Maximum Packet Size the client accepts (property 0x27); nullopt when absent and always in 3.1.1. */
        std::optional<std::uint32_t> MaximumPacketSize;

        friend bool operator==(const Connect &, const Connect &) = default;
    };

    /** Debug text of a CONNECT in the format of the Rust Debug output; the password is only shown as "<redacted>". */
    std::string describe(const Connect &Value);

    struct Publish
    {
        std::string Topic;
        WireBytes Payload;
        QoS Qos = QoS::AtMostOnce;
        /** Packet identifier, set exactly for QoS 1 and 2 (never 0). */
        std::optional<std::uint16_t> PacketId;
        /** DUP flag: the sender repeats an earlier attempt to send this packet (only possible above QoS 0). */
        bool Dup = false;

        friend bool operator==(const Publish &, const Publish &) = default;
    };

    struct SubscribeEntry
    {
        std::string Filter;
        /** MQTT 5 No Local option. Always false in 3.1.1. */
        bool NoLocal = false;
        /** QoS the client asks for (bits 0-1 of the subscription options, both versions). */
        QoS Qos = QoS::AtMostOnce;

        friend bool operator==(const SubscribeEntry &, const SubscribeEntry &) = default;
    };

    struct Subscribe
    {
        std::uint16_t PacketId = 0;
        std::vector<SubscribeEntry> Entries;

        friend bool operator==(const Subscribe &, const Subscribe &) = default;
    };

    struct Unsubscribe
    {
        std::uint16_t PacketId = 0;
        std::vector<std::string> Filters;

        friend bool operator==(const Unsubscribe &, const Unsubscribe &) = default;
    };

    struct PingReq
    {
        friend bool operator==(const PingReq &, const PingReq &) = default;
    };

    struct Disconnect
    {
        /** MQTT 5 Session Expiry Interval (property 0x11) of the DISCONNECT, nullopt if absent or in 3.1.1. */
        std::optional<std::uint32_t> SessionExpiry;

        friend bool operator==(const Disconnect &, const Disconnect &) = default;
    };

    /** Body of PUBACK, PUBREC, PUBREL and PUBCOMP. `Reason` is 0 in 3.1.1 and when MQTT 5 omits it. */
    template <int Kind>
    struct AckPacket
    {
        std::uint16_t PacketId = 0;
        std::uint8_t Reason = 0;

        friend bool operator==(const AckPacket &, const AckPacket &) = default;
    };

    /** PUBACK: acknowledges a QoS 1 PUBLISH. */
    using PubAck = AckPacket<4>;
    /** PUBREC: first answer to a QoS 2 PUBLISH. */
    using PubRec = AckPacket<5>;
    /** PUBREL: release of a QoS 2 message, answer to PUBREC. */
    using PubRel = AckPacket<6>;
    /** PUBCOMP: end of the QoS 2 handshake, answer to PUBREL. */
    using PubComp = AckPacket<7>;

    /** A well formed packet of a type the broker does not act on (SUBACK, ...); Type is the packet type number. */
    struct Ignored
    {
        std::uint8_t Type = 0;

        friend bool operator==(const Ignored &, const Ignored &) = default;
    };

    using Packet = std::variant<Connect, Publish, Subscribe, Unsubscribe, PingReq, Disconnect, PubAck, PubRec, PubRel,
                                PubComp, Ignored>;

    /** decode() found no complete packet yet; nothing was consumed. */
    struct NeedMore
    {
        friend bool operator==(const NeedMore &, const NeedMore &) = default;
    };

    /** NeedMore (Ok(None) in Rust), a decoded packet (Ok(Some)) or the error (Err). */
    using DecodeResult = std::variant<NeedMore, Packet, DecodeError>;

    /** The packet of a result, nullptr if it is NeedMore or an error. */
    const Packet *packetOf(const DecodeResult &Result);
    /** The error of a result, nullptr if it is NeedMore or a packet. */
    const DecodeError *errorOf(const DecodeResult &Result);

    /**
     * Tries to decode one packet from the front of `Buffer`. Returns NeedMore if more bytes are needed; nothing is
     * consumed in that case. A decoded packet and a malformed packet are consumed. `MaxPacketSize` is checked as soon
     * as the length is known (a PacketTooLarge error consumes nothing: the connection is closed). `Version` is the
     * version negotiated by the CONNECT of this connection (V311 before it); a CONNECT itself carries its own level and
     * is decoded independently of `Version`.
     */
    DecodeResult decode(ByteBuffer &Buffer, std::uint32_t MaxPacketSize, ProtocolVersion Version);

    /**
     * Cursor over the body of a packet. Every read that runs over the end throws a DecodeError (Malformed). Public
     * because the tests exercise the property walker directly.
     */
    class ByteReader
    {
    public:
        using PropertyCallback = std::function<void(std::uint8_t Id, std::uint32_t Value)>;

        explicit ByteReader(std::span<const std::uint8_t> Data) : Rest(Data) {}

        std::size_t remaining() const { return Rest.size(); }
        bool hasRemaining() const { return !Rest.empty(); }

        std::uint8_t u8();
        std::uint16_t u16();
        /** Variable byte integer (at most 4 bytes). */
        std::size_t varint();
        /** Skips an MQTT 5 property block (length prefix and content). Only the length is validated. */
        void skipProperties();
        /**
         * Walks an MQTT 5 property block. Every property id has a fixed wire type (MQTT 2.2.2.2); numeric properties are
         * reported to `OnProperty` as (id, value), strings, binary data and user properties are only skipped (strings
         * must be valid UTF-8). An unknown id or a value running over the end of the block is malformed. Exceptions of
         * the callback are passed on.
         */
        void readProperties(const PropertyCallback &OnProperty);
        /** Binary data: two byte length, then the bytes. */
        WireBytes binary();
        /** UTF-8 string: two byte length, then the bytes; invalid UTF-8 and U+0000 are malformed. */
        std::string string();
        /** The rest of the data (consumed). */
        WireBytes takeRest();

    private:
        std::span<const std::uint8_t> take(std::size_t Count, std::string_view Message);

        std::span<const std::uint8_t> Rest;
    };

    /** Appends a variable byte integer. */
    void putVarint(WireBytes &Out, std::size_t Value);
    /** Number of bytes of a variable byte integer. */
    std::size_t varintLen(std::size_t Value);

    /** CONNACK that refuses the connection: session present false, the given code and, in MQTT 5, no properties. */
    WireBytes encodeConnack(ProtocolVersion Version, std::uint8_t Code);

    /** What a CONNACK that accepts the connection announces. */
    struct ConnackAccepted
    {
        /** An earlier session of the client is continued. */
        bool SessionPresent = false;
        std::uint32_t MaxPacketSize = 0;
        /** Receive Maximum the broker announces (MQTT 5 property 0x21). */
        std::uint16_t ReceiveMaximum = 0;
        /** Session Expiry Interval the broker uses, announced (0x11) only when set (it differs from the client's). */
        std::optional<std::uint32_t> SessionExpiry;
        /** The identifier the broker made up if the client sent an empty one. */
        std::optional<std::string_view> AssignedClientId;
    };

    /**
     * CONNACK that accepts the connection. In MQTT 5 it announces what the broker does and does not do: Receive
     * Maximum, Retain Available 0, the maximum packet size, Subscription Identifiers and Shared Subscriptions not
     * available, the Session Expiry Interval if the broker changed it, and the assigned client identifier. Maximum QoS
     * is not sent: absent means QoS 2 (MQTT 3.2.2.3.4).
     */
    WireBytes encodeConnackAccepted(ProtocolVersion Version, const ConnackAccepted &Info);

    /** Size in bytes of an encoded PUBLISH, nullopt if it cannot be encoded at all. */
    std::optional<std::size_t> publishEncodedLen(ProtocolVersion Version, std::size_t TopicLen, std::size_t PayloadLen,
                                                 QoS Qos);

    /**
     * Appends a PUBLISH to `Out`. The caller makes sure the packet fits (see publishEncodedLen). `PacketId` is written
     * after the topic for QoS 1 and 2 and ignored for QoS 0; `Dup` marks a retransmission (never set at QoS 0). The
     * retain flag is never set.
     */
    void encodePublish(ProtocolVersion Version, WireBytes &Out, std::string_view Topic, std::span<const std::uint8_t> Payload,
                       QoS Qos, std::uint16_t PacketId, bool Dup);

    /** PUBACK (PubackReason codes; `Reason` is ignored in 3.1.1). */
    WireBytes encodePuback(ProtocolVersion Version, std::uint16_t PacketId, std::uint8_t Reason);
    WireBytes encodePubrec(ProtocolVersion Version, std::uint16_t PacketId, std::uint8_t Reason);
    /** PUBREL; the fixed header flags are 0b0010 (MQTT 3.6.1). */
    WireBytes encodePubrel(ProtocolVersion Version, std::uint16_t PacketId, std::uint8_t Reason);
    WireBytes encodePubcomp(ProtocolVersion Version, std::uint16_t PacketId, std::uint8_t Reason);

    /** SUBACK with one return code (SubackCode) per requested filter. */
    WireBytes encodeSuback(ProtocolVersion Version, std::uint16_t PacketId, std::span<const std::uint8_t> ReturnCodes);
    /** UNSUBACK. MQTT 5 carries one reason code (UnsubackCode) per filter, 3.1.1 only the packet id. */
    WireBytes encodeUnsuback(ProtocolVersion Version, std::uint16_t PacketId, std::span<const std::uint8_t> ReasonCodes);
    /** Server-sent DISCONNECT with a reason code (DisconnectReason). Only exists in MQTT 5. */
    WireBytes encodeDisconnect(std::uint8_t Reason);
    WireBytes encodePingresp();
}
