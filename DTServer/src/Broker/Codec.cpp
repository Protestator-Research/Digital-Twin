#include "Broker/Codec.h"

#include <algorithm>
#include <limits>

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        constexpr std::uint8_t KindConnect = 1;
        constexpr std::uint8_t KindPublish = 3;
        constexpr std::uint8_t KindPubAck = 4;
        constexpr std::uint8_t KindPubRec = 5;
        constexpr std::uint8_t KindPubRel = 6;
        constexpr std::uint8_t KindPubComp = 7;
        constexpr std::uint8_t KindSubscribe = 8;
        constexpr std::uint8_t KindUnsubscribe = 10;
        constexpr std::uint8_t KindPingReq = 12;
        constexpr std::uint8_t KindDisconnect = 14;

        constexpr std::uint8_t PropSessionExpiryInterval = 0x11;
        constexpr std::uint8_t PropAssignedClientIdentifier = 0x12;
        constexpr std::uint8_t PropReceiveMaximum = 0x21;
        constexpr std::uint8_t PropRetainAvailable = 0x25;
        constexpr std::uint8_t PropMaximumPacketSize = 0x27;
        constexpr std::uint8_t PropSubscriptionIdentifiersAvailable = 0x29;
        constexpr std::uint8_t PropSharedSubscriptionAvailable = 0x2A;

        /** Largest value of the remaining length field. */
        constexpr std::size_t MaxRemainingLength = 268'435'455;

        /** Strict UTF-8 validation (no overlong forms, no surrogates, nothing above U+10FFFF), like Rust's from_utf8. */
        bool isValidUtf8(std::span<const std::uint8_t> Data)
        {
            std::size_t I = 0;
            const std::size_t N = Data.size();
            while (I < N)
            {
                const std::uint8_t B = Data[I];
                if (B < 0x80)
                {
                    ++I;
                    continue;
                }
                std::size_t Extra;
                std::uint8_t Lo = 0x80;
                std::uint8_t Hi = 0xBF;
                if (B >= 0xC2 && B <= 0xDF)
                    Extra = 1;
                else if (B >= 0xE0 && B <= 0xEF)
                {
                    Extra = 2;
                    if (B == 0xE0)
                        Lo = 0xA0;
                    else if (B == 0xED)
                        Hi = 0x9F;
                }
                else if (B >= 0xF0 && B <= 0xF4)
                {
                    Extra = 3;
                    if (B == 0xF0)
                        Lo = 0x90;
                    else if (B == 0xF4)
                        Hi = 0x8F;
                }
                else
                    return false;
                if (I + Extra >= N)
                    return false;
                // the first continuation byte has the special range, the others are 0x80..0xBF
                const std::uint8_t C1 = Data[I + 1];
                if (C1 < Lo || C1 > Hi)
                    return false;
                for (std::size_t K = 2; K <= Extra; ++K)
                {
                    const std::uint8_t C = Data[I + K];
                    if (C < 0x80 || C > 0xBF)
                        return false;
                }
                I += Extra + 1;
            }
            return true;
        }

        ProtocolVersion levelToVersion(std::uint8_t Level)
        {
            if (Level == 4)
                return ProtocolVersion::V311;
            if (Level == 5)
                return ProtocolVersion::V5;
            throw DecodeError::unacceptableProtocolLevel();
        }

        std::size_t propertiesLen(ProtocolVersion Version)
        {
            return Version == ProtocolVersion::V311 ? 0 : 1;
        }

        void putU16(WireBytes &Out, std::uint16_t Value)
        {
            Out.push_back(static_cast<std::uint8_t>(Value >> 8));
            Out.push_back(static_cast<std::uint8_t>(Value & 0xFF));
        }

        void putU32(WireBytes &Out, std::uint32_t Value)
        {
            Out.push_back(static_cast<std::uint8_t>(Value >> 24));
            Out.push_back(static_cast<std::uint8_t>((Value >> 16) & 0xFF));
            Out.push_back(static_cast<std::uint8_t>((Value >> 8) & 0xFF));
            Out.push_back(static_cast<std::uint8_t>(Value & 0xFF));
        }

        void putFixedHeader(WireBytes &Out, std::uint8_t First, std::size_t Remaining)
        {
            Out.push_back(First);
            putVarint(Out, Remaining);
        }

        /** Body of PUBACK, PUBREC, PUBREL and PUBCOMP: packet identifier, and in MQTT 5 an optional reason code. */
        std::pair<std::uint16_t, std::uint8_t> decodeAck(ByteReader &R, bool V5)
        {
            const std::uint16_t PacketId = R.u16();
            if (PacketId == 0)
                throw DecodeError::malformed("packet identifier 0");
            std::uint8_t Reason = 0;
            if (V5 && R.hasRemaining())
            {
                Reason = R.u8();
                if (R.hasRemaining())
                    R.skipProperties();
            }
            if (R.hasRemaining())
                throw DecodeError::malformed("data after the acknowledgement");
            return {PacketId, Reason};
        }

        Packet decodeConnect(ByteReader &R)
        {
            std::string Name;
            try
            {
                Name = R.string();
            }
            catch (const DecodeError &)
            {
                throw DecodeError::unsupportedProtocol();
            }
            if (Name != "MQTT")
                throw DecodeError::unsupportedProtocol();
            const ProtocolVersion Protocol = levelToVersion(R.u8());
            const std::uint8_t Flags = R.u8();
            if (Flags & 1)
                throw DecodeError::malformed("reserved connect flag");
            const bool WillFlag = (Flags & 0b100) != 0;
            const std::uint8_t WillQos = (Flags >> 3) & 0b11;
            const bool WillRetain = (Flags & 0b10'0000) != 0;
            // [MQTT-3.1.2-14]: will QoS 3 is invalid; [MQTT-3.1.2-13/-15]: will QoS and will retain must be 0 without
            // will flag; [MQTT-3.1.2-22]: a password needs a user name.
            if (WillQos == 3)
                throw DecodeError::malformed("will QoS 3");
            if (!WillFlag && (WillQos != 0 || WillRetain))
                throw DecodeError::malformed("will QoS or will retain without will flag");
            // [MQTT-3.1.2-22] is 3.1.1 only; MQTT 5 allows a password without user name
            if (Protocol == ProtocolVersion::V311 && (Flags & 0b1000'0000) == 0 && (Flags & 0b0100'0000) != 0)
                throw DecodeError::malformed("password flag without user name flag");
            Connect Result;
            Result.Protocol = Protocol;
            Result.KeepAlive = R.u16();
            if (Protocol == ProtocolVersion::V5)
            {
                // CONNECT properties: Session Expiry Interval, Receive Maximum and Maximum Packet Size are used, each at
                // most once; all others are validated and ignored.
                bool SeenExpiry = false;
                bool SeenReceive = false;
                R.readProperties(
                    [&](std::uint8_t Id, std::uint32_t Value)
                    {
                        switch (Id)
                        {
                        case PropSessionExpiryInterval:
                            if (SeenExpiry)
                                throw DecodeError::protocolError("duplicate Session Expiry Interval");
                            SeenExpiry = true;
                            Result.SessionExpiry = Value;
                            break;
                        case PropReceiveMaximum:
                            if (SeenReceive)
                                throw DecodeError::protocolError("duplicate Receive Maximum");
                            SeenReceive = true;
                            // the value is a u16 on the wire; 0 is a protocol error
                            if (Value == 0 || Value > 0xFFFF)
                                throw DecodeError::protocolError("Receive Maximum 0");
                            Result.ReceiveMaximum = static_cast<std::uint16_t>(Value);
                            break;
                        case PropMaximumPacketSize:
                            if (Value == 0)
                                throw DecodeError::protocolError("Maximum Packet Size 0");
                            if (Result.MaximumPacketSize.has_value())
                                throw DecodeError::protocolError("duplicate Maximum Packet Size");
                            Result.MaximumPacketSize = Value;
                            break;
                        default:
                            break;
                        }
                    });
            }
            Result.ClientId = R.string();
            if (WillFlag)
            {
                if (Protocol == ProtocolVersion::V5)
                    R.skipProperties();
                R.string(); // will topic
                R.binary(); // will payload
            }
            if (Flags & 0b1000'0000)
                Result.Username = R.string();
            if (Flags & 0b0100'0000)
                Result.Password = R.binary();
            if (R.hasRemaining())
                throw DecodeError::malformed("data after the CONNECT payload");
            Result.CleanSession = (Flags & 0b10) != 0;
            return Result;
        }

        Packet decodeBody(std::uint8_t First, std::span<const std::uint8_t> Body, ProtocolVersion Version)
        {
            const bool V5 = Version == ProtocolVersion::V5;
            const std::uint8_t Kind = First >> 4;
            const std::uint8_t Flags = First & 0x0F;
            ByteReader R(Body);
            std::optional<std::uint8_t> RequiredFlags;
            switch (Kind)
            {
            case KindConnect:
            case KindPingReq:
            case KindDisconnect:
            case KindPubAck:
            case KindPubRec:
            case KindPubComp:
                RequiredFlags = 0;
                break;
            case KindSubscribe:
            case KindUnsubscribe:
            case KindPubRel:
                RequiredFlags = 0b0010;
                break;
            default:
                break;
            }
            if (RequiredFlags.has_value() && *RequiredFlags != Flags)
                throw DecodeError::malformed("reserved fixed header flags");
            switch (Kind)
            {
            case KindConnect:
                return decodeConnect(R);
            case KindPublish:
            {
                // [MQTT-3.3.1-2]: DUP must be 0 for QoS 0
                if ((Flags & 0b1000) != 0 && ((Flags >> 1) & 0b11) == 0)
                    throw DecodeError::malformed("DUP flag on a QoS 0 PUBLISH");
                const auto Qos = qosFromBits((Flags >> 1) & 0b11);
                if (!Qos)
                    throw DecodeError::malformed("QoS 3");
                Publish P;
                P.Qos = *Qos;
                P.Topic = R.string();
                // the packet identifier follows the topic, before the MQTT 5 properties (MQTT 3.3.2)
                if (*Qos != QoS::AtMostOnce)
                {
                    const std::uint16_t Id = R.u16();
                    if (Id == 0)
                        throw DecodeError::malformed("packet identifier 0");
                    P.PacketId = Id;
                }
                if (V5)
                    R.skipProperties();
                P.Payload = R.takeRest();
                P.Dup = (Flags & 0b1000) != 0;
                return P;
            }
            case KindPubAck:
            case KindPubRec:
            case KindPubRel:
            case KindPubComp:
            {
                const auto [PacketId, Reason] = decodeAck(R, V5);
                if (Kind == KindPubAck)
                    return PubAck{PacketId, Reason};
                if (Kind == KindPubRec)
                    return PubRec{PacketId, Reason};
                if (Kind == KindPubRel)
                    return PubRel{PacketId, Reason};
                return PubComp{PacketId, Reason};
            }
            case KindSubscribe:
            {
                Subscribe S;
                S.PacketId = R.u16();
                if (V5)
                    R.skipProperties();
                while (R.hasRemaining())
                {
                    SubscribeEntry Entry;
                    Entry.Filter = R.string();
                    const std::uint8_t Options = R.u8();
                    // both versions: bits 0-1 are the requested QoS; 3 is rejected below
                    const auto Qos = qosFromBits(Options & 0b11);
                    if (!Qos)
                        throw DecodeError::malformed("subscription QoS 3");
                    Entry.Qos = *Qos;
                    if (V5)
                    {
                        // MQTT 5 subscription options: bits 0-1 QoS (3 is invalid), 2 No Local, 3 Retain As Published,
                        // 4-5 Retain Handling (3 is invalid), 6-7 reserved
                        if ((Options & 0xC0) != 0 || (Options & 0b11) == 0b11 || ((Options >> 4) & 0b11) == 0b11)
                            throw DecodeError::malformed("subscription options");
                        Entry.NoLocal = (Options & 0b100) != 0;
                    }
                    else
                    {
                        // 3.1.1: only bits 0-1 (requested QoS) are used, QoS 3 and any of bits 2-7 are malformed
                        if ((Options & 0xFC) != 0 || (Options & 0b11) == 0b11)
                            throw DecodeError::malformed("requested QoS byte");
                    }
                    S.Entries.push_back(std::move(Entry));
                }
                if (S.Entries.empty())
                    throw DecodeError::malformed("SUBSCRIBE without filters");
                return S;
            }
            case KindUnsubscribe:
            {
                Unsubscribe U;
                U.PacketId = R.u16();
                if (V5)
                    R.skipProperties();
                while (R.hasRemaining())
                    U.Filters.push_back(R.string());
                if (U.Filters.empty())
                    throw DecodeError::malformed("UNSUBSCRIBE without filters");
                return U;
            }
            case KindPingReq:
                return PingReq{};
            case KindDisconnect:
            {
                Disconnect D;
                if (V5 && R.hasRemaining())
                {
                    // optional reason code (the broker does not act on it), then optional properties
                    R.u8();
                    if (R.hasRemaining())
                    {
                        R.readProperties(
                            [&](std::uint8_t Id, std::uint32_t Value)
                            {
                                if (Id == PropSessionExpiryInterval)
                                {
                                    if (D.SessionExpiry.has_value())
                                        throw DecodeError::protocolError("duplicate Session Expiry Interval");
                                    D.SessionExpiry = Value;
                                }
                            });
                    }
                    if (R.hasRemaining())
                        throw DecodeError::malformed("data after the DISCONNECT properties");
                }
                return D;
            }
            case 15:
                // 15 is AUTH in MQTT 5; the broker has no enhanced authentication, so it is a protocol error there
                if (V5)
                    throw DecodeError::protocolError("AUTH without enhanced authentication");
                throw DecodeError::malformed("reserved packet type");
            case 0:
                throw DecodeError::malformed("reserved packet type");
            default:
                return Ignored{Kind};
            }
        }

        WireBytes encodeAck(ProtocolVersion Version, std::uint8_t First, std::uint16_t PacketId, std::uint8_t Reason)
        {
            const std::uint8_t Hi = static_cast<std::uint8_t>(PacketId >> 8);
            const std::uint8_t Lo = static_cast<std::uint8_t>(PacketId & 0xFF);
            if (Version == ProtocolVersion::V5 && Reason != 0)
                return {First, 3, Hi, Lo, Reason};
            return {First, 2, Hi, Lo};
        }
    }

    // ---- ByteBuffer ----

    ByteBuffer::ByteBuffer(std::span<const std::uint8_t> Data) : Storage(Data.begin(), Data.end()) {}

    void ByteBuffer::append(std::span<const std::uint8_t> Data)
    {
        Storage.insert(Storage.end(), Data.begin(), Data.end());
    }

    void ByteBuffer::reserve(std::size_t Additional)
    {
        Storage.reserve(Storage.size() + Additional);
    }

    void ByteBuffer::consume(std::size_t Count)
    {
        Head += std::min(Count, size());
        if (Head == Storage.size())
        {
            Storage.clear();
            Head = 0;
        }
        else if (Head >= 4096 && Head * 2 >= Storage.size())
        {
            Storage.erase(Storage.begin(), Storage.begin() + static_cast<std::ptrdiff_t>(Head));
            Head = 0;
        }
    }

    // ---- reason code helpers ----

    namespace ConnackCode
    {
        std::uint8_t quotaExceeded(ProtocolVersion Version)
        {
            return Version == ProtocolVersion::V311 ? ServerUnavailable : V5QuotaExceeded;
        }

        std::uint8_t badCredentials(ProtocolVersion Version)
        {
            return Version == ProtocolVersion::V311 ? BadUsernameOrPassword : V5BadUsernameOrPassword;
        }

        std::uint8_t serverUnavailable(ProtocolVersion Version)
        {
            return Version == ProtocolVersion::V311 ? ServerUnavailable : V5ServerUnavailable;
        }

        std::uint8_t unsupportedProtocol(ProtocolVersion Version)
        {
            return Version == ProtocolVersion::V311 ? UnacceptableProtocolVersion : V5UnsupportedProtocolVersion;
        }

        std::uint8_t identifierRejected(ProtocolVersion Version)
        {
            return Version == ProtocolVersion::V311 ? IdentifierRejected : V5ClientIdentifierNotValid;
        }
    }

    // ---- descriptions ----

    std::string describe(const DecodeError &Error)
    {
        switch (Error.Kind)
        {
        case DecodeErrorKind::PacketTooLarge:
            return "packet of " + std::to_string(Error.Size) + " bytes exceeds the maximum packet size of " +
                   std::to_string(Error.Max) + " bytes";
        case DecodeErrorKind::Malformed:
            return "malformed packet: " + std::string(Error.Message);
        case DecodeErrorKind::UnsupportedProtocol:
            return "unsupported protocol (only MQTT 3.1.1 and 5 are supported)";
        case DecodeErrorKind::UnacceptableProtocolLevel:
            return "unsupported protocol level (only MQTT 3.1.1, level 4, and MQTT 5, level 5, are supported)";
        case DecodeErrorKind::ProtocolError:
            return "protocol error: " + std::string(Error.Message);
        }
        return {};
    }

    namespace
    {
        /** Like Rust's `{:?}` of a str: quoted, `"` `\\` and the control characters escaped (no raw line breaks). */
        std::string debugQuoted(std::string_view S)
        {
            static constexpr char Hex[] = "0123456789abcdef";
            const auto Unicode = [&](std::string &Out, unsigned Cp)
            {
                Out += "\\u{";
                bool Started = false;
                for (int Shift = 20; Shift >= 0; Shift -= 4)
                {
                    const unsigned Digit = (Cp >> Shift) & 0xFu;
                    if (Digit != 0 || Started || Shift == 0)
                    {
                        Out += Hex[Digit];
                        Started = true;
                    }
                }
                Out += '}';
            };
            std::string Out = "\"";
            for (std::size_t I = 0; I < S.size(); ++I)
            {
                const auto C = static_cast<unsigned char>(S[I]);
                switch (C)
                {
                case '"': Out += "\\\""; continue;
                case '\\': Out += "\\\\"; continue;
                case '\n': Out += "\\n"; continue;
                case '\r': Out += "\\r"; continue;
                case '\t': Out += "\\t"; continue;
                case 0: Out += "\\0"; continue;
                default: break;
                }
                if (C < 0x20 || C == 0x7F)
                    Unicode(Out, C);
                else if (C == 0xC2 && I + 1 < S.size() && static_cast<unsigned char>(S[I + 1]) >= 0x80 &&
                         static_cast<unsigned char>(S[I + 1]) <= 0x9F)
                {
                    Unicode(Out, static_cast<unsigned char>(S[I + 1]));
                    ++I;
                }
                else if (C == 0xE2 && I + 2 < S.size() && static_cast<unsigned char>(S[I + 1]) == 0x80 &&
                         (static_cast<unsigned char>(S[I + 2]) == 0xA8 || static_cast<unsigned char>(S[I + 2]) == 0xA9))
                {
                    Unicode(Out, static_cast<unsigned char>(S[I + 2]) == 0xA8 ? 0x2028u : 0x2029u);
                    I += 2;
                }
                else
                    Out += static_cast<char>(C);
            }
            Out += '"';
            return Out;
        }
    } // namespace

    std::string describe(const Connect &Value)
    {
        std::string Text = "Connect { client_id: " + debugQuoted(Value.ClientId) + ", keep_alive: " + std::to_string(Value.KeepAlive) +
                           ", clean_session: " + (Value.CleanSession ? "true" : "false") +
                           ", protocol: " + (Value.Protocol == ProtocolVersion::V311 ? "V311" : "V5") + ", username: ";
        Text += Value.Username ? "Some(" + debugQuoted(*Value.Username) + ")" : "None";
        Text += ", password: ";
        Text += Value.Password ? "Some(\"<redacted>\")" : "None";
        Text += ", session_expiry: " + std::to_string(Value.SessionExpiry) +
                ", receive_maximum: " + std::to_string(Value.ReceiveMaximum) + ", maximum_packet_size: ";
        Text += Value.MaximumPacketSize ? "Some(" + std::to_string(*Value.MaximumPacketSize) + ")" : "None";
        Text += " }";
        return Text;
    }

    const Packet *packetOf(const DecodeResult &Result)
    {
        return std::get_if<Packet>(&Result);
    }

    const DecodeError *errorOf(const DecodeResult &Result)
    {
        return std::get_if<DecodeError>(&Result);
    }

    // ---- ByteReader ----

    std::span<const std::uint8_t> ByteReader::take(std::size_t Count, std::string_view Message)
    {
        if (Rest.size() < Count)
            throw DecodeError::malformed(Message);
        const auto Head = Rest.first(Count);
        Rest = Rest.subspan(Count);
        return Head;
    }

    std::uint8_t ByteReader::u8()
    {
        return take(1, "truncated")[0];
    }

    std::uint16_t ByteReader::u16()
    {
        const auto B = take(2, "truncated");
        return static_cast<std::uint16_t>((B[0] << 8) | B[1]);
    }

    std::size_t ByteReader::varint()
    {
        std::size_t Value = 0;
        for (int I = 0; I < 4; ++I)
        {
            const std::uint8_t B = u8();
            Value |= static_cast<std::size_t>(B & 0x7F) << (7 * I);
            if ((B & 0x80) == 0)
                return Value;
        }
        throw DecodeError::malformed("variable byte integer");
    }

    void ByteReader::skipProperties()
    {
        const std::size_t Len = varint();
        take(Len, "truncated properties");
    }

    void ByteReader::readProperties(const PropertyCallback &OnProperty)
    {
        const std::size_t Len = varint();
        ByteReader Block(take(Len, "truncated properties"));
        while (Block.hasRemaining())
        {
            const std::uint8_t Id = Block.u8();
            switch (Id)
            {
            // payload format, request problem information, request response information, maximum QoS, retain available,
            // wildcard / subscription identifier / shared subscription available
            case 0x01:
            case 0x17:
            case 0x19:
            case 0x24:
            case 0x25:
            case 0x28:
            case 0x29:
            case 0x2A:
                OnProperty(Id, Block.u8());
                break;
            // server keep alive, receive maximum, topic alias maximum, topic alias
            case 0x13:
            case 0x21:
            case 0x22:
            case 0x23:
                OnProperty(Id, Block.u16());
                break;
            // message expiry, session expiry, will delay, maximum packet size
            case 0x02:
            case 0x11:
            case 0x18:
            case 0x27:
            {
                const auto B = Block.take(4, "truncated property");
                OnProperty(Id, (static_cast<std::uint32_t>(B[0]) << 24) | (static_cast<std::uint32_t>(B[1]) << 16) |
                                   (static_cast<std::uint32_t>(B[2]) << 8) | static_cast<std::uint32_t>(B[3]));
                break;
            }
            // subscription identifier
            case 0x0B:
                OnProperty(Id, static_cast<std::uint32_t>(Block.varint()));
                break;
            // UTF-8 strings: content type, response topic, authentication method, assigned client id, response
            // information, server reference, reason string
            case 0x03:
            case 0x08:
            case 0x12:
            case 0x15:
            case 0x1A:
            case 0x1C:
            case 0x1F:
                Block.string();
                break;
            // correlation data, authentication data: binary
            case 0x09:
            case 0x16:
                Block.binary();
                break;
            // user property: a pair of UTF-8 strings
            case 0x26:
                Block.string();
                Block.string();
                break;
            default:
                throw DecodeError::malformed("unknown property");
            }
        }
    }

    WireBytes ByteReader::binary()
    {
        const std::size_t Len = u16();
        const auto B = take(Len, "truncated binary data");
        return WireBytes(B.begin(), B.end());
    }

    std::string ByteReader::string()
    {
        const std::size_t Len = u16();
        const auto B = take(Len, "truncated string");
        if (!isValidUtf8(B))
            throw DecodeError::malformed("invalid UTF-8");
        // MQTT 3.1.1 1.5.3 / MQTT 5 1.5.4 [MQTT-1.5.4-2]: U+0000 must not be in a UTF-8 string.
        if (std::find(B.begin(), B.end(), std::uint8_t{0}) != B.end())
            throw DecodeError::malformed("U+0000 in a UTF-8 string");
        return std::string(reinterpret_cast<const char *>(B.data()), B.size());
    }

    WireBytes ByteReader::takeRest()
    {
        WireBytes Result(Rest.begin(), Rest.end());
        Rest = {};
        return Result;
    }

    // ---- decode ----

    DecodeResult decode(ByteBuffer &Buffer, std::uint32_t MaxPacketSize, ProtocolVersion Version)
    {
        if (Buffer.empty())
            return NeedMore{};
        const auto View = Buffer.view();
        const std::uint8_t First = View[0];
        std::size_t Remaining = 0;
        std::size_t HeaderLen = 0;
        for (std::size_t I = 0; I < 4; ++I)
        {
            if (View.size() < 2 + I)
                return NeedMore{};
            const std::uint8_t B = View[1 + I];
            Remaining |= static_cast<std::size_t>(B & 0x7F) << (7 * I);
            if ((B & 0x80) == 0)
            {
                HeaderLen = 2 + I;
                break;
            }
        }
        if (HeaderLen == 0)
            return DecodeError::malformed("remaining length");
        const std::size_t Total = HeaderLen + Remaining;
        const std::size_t Max = MaxPacketSize;
        if (Total > Max)
            return DecodeError::packetTooLarge(Total, Max);
        if (View.size() < Total)
        {
            Buffer.reserve(Total - View.size());
            return NeedMore{};
        }
        DecodeResult Result = NeedMore{};
        try
        {
            Result = decodeBody(First, View.subspan(HeaderLen, Remaining), Version);
        }
        catch (const DecodeError &Error)
        {
            Result = Error;
        }
        Buffer.consume(Total);
        return Result;
    }

    // ---- encoders ----

    void putVarint(WireBytes &Out, std::size_t Value)
    {
        while (true)
        {
            std::uint8_t B = static_cast<std::uint8_t>(Value % 128);
            Value /= 128;
            if (Value > 0)
                B |= 0x80;
            Out.push_back(B);
            if (Value == 0)
                break;
        }
    }

    std::size_t varintLen(std::size_t Value)
    {
        if (Value <= 127)
            return 1;
        if (Value <= 16'383)
            return 2;
        if (Value <= 2'097'151)
            return 3;
        return 4;
    }

    WireBytes encodeConnack(ProtocolVersion Version, std::uint8_t Code)
    {
        if (Version == ProtocolVersion::V311)
            return {0x20, 0x02, 0x00, Code};
        return {0x20, 0x03, 0x00, Code, 0x00};
    }

    WireBytes encodeConnackAccepted(ProtocolVersion Version, const ConnackAccepted &Info)
    {
        if (Version == ProtocolVersion::V311)
            return {0x20, 0x02, static_cast<std::uint8_t>(Info.SessionPresent ? 1 : 0), ConnackCode::Accepted};
        WireBytes Props;
        Props.reserve(32);
        Props.push_back(PropReceiveMaximum);
        putU16(Props, Info.ReceiveMaximum);
        Props.push_back(PropRetainAvailable);
        Props.push_back(0);
        Props.push_back(PropMaximumPacketSize);
        putU32(Props, Info.MaxPacketSize);
        Props.push_back(PropSubscriptionIdentifiersAvailable);
        Props.push_back(0);
        Props.push_back(PropSharedSubscriptionAvailable);
        Props.push_back(0);
        if (Info.SessionExpiry)
        {
            Props.push_back(PropSessionExpiryInterval);
            putU32(Props, *Info.SessionExpiry);
        }
        if (Info.AssignedClientId && Info.AssignedClientId->size() <= std::numeric_limits<std::uint16_t>::max())
        {
            // the id is generated by the broker and short; a longer one is simply not announced
            Props.push_back(PropAssignedClientIdentifier);
            putU16(Props, static_cast<std::uint16_t>(Info.AssignedClientId->size()));
            Props.insert(Props.end(), Info.AssignedClientId->begin(), Info.AssignedClientId->end());
        }
        const std::size_t Remaining = 2 + varintLen(Props.size()) + Props.size();
        WireBytes Out;
        Out.reserve(1 + 4 + Remaining);
        putFixedHeader(Out, 0x20, Remaining);
        Out.push_back(Info.SessionPresent ? 1 : 0);
        Out.push_back(ConnackCode::Accepted);
        putVarint(Out, Props.size());
        Out.insert(Out.end(), Props.begin(), Props.end());
        return Out;
    }

    std::optional<std::size_t> publishEncodedLen(ProtocolVersion Version, std::size_t TopicLen, std::size_t PayloadLen,
                                                 QoS Qos)
    {
        // the topic length is a 16 bit field
        if (TopicLen > std::numeric_limits<std::uint16_t>::max())
            return std::nullopt;
        if (PayloadLen > MaxRemainingLength)
            return std::nullopt;
        const std::size_t Remaining =
            2 + TopicLen + (Qos == QoS::AtMostOnce ? 0 : 2) + propertiesLen(Version) + PayloadLen;
        if (Remaining > MaxRemainingLength)
            return std::nullopt;
        return 1 + varintLen(Remaining) + Remaining;
    }

    void encodePublish(ProtocolVersion Version, WireBytes &Out, std::string_view Topic, std::span<const std::uint8_t> Payload,
                       QoS Qos, std::uint16_t PacketId, bool Dup)
    {
        const std::size_t Props = propertiesLen(Version);
        const std::size_t IdLen = Qos == QoS::AtMostOnce ? 0 : 2;
        const std::size_t Remaining = 2 + Topic.size() + IdLen + Props + Payload.size();
        Out.reserve(Out.size() + 5 + Remaining);
        // DUP is only valid above QoS 0 [MQTT-3.3.1-2]
        const bool DupBit = Dup && Qos != QoS::AtMostOnce;
        putFixedHeader(Out, static_cast<std::uint8_t>(0x30 | (DupBit ? 1 << 3 : 0) | (qosBits(Qos) << 1)), Remaining);
        putU16(Out, static_cast<std::uint16_t>(Topic.size()));
        Out.insert(Out.end(), Topic.begin(), Topic.end());
        if (IdLen > 0)
            putU16(Out, PacketId);
        if (Props > 0)
            Out.push_back(0); // property length 0
        Out.insert(Out.end(), Payload.begin(), Payload.end());
    }

    WireBytes encodePuback(ProtocolVersion Version, std::uint16_t PacketId, std::uint8_t Reason)
    {
        return encodeAck(Version, 0x40, PacketId, Reason);
    }

    WireBytes encodePubrec(ProtocolVersion Version, std::uint16_t PacketId, std::uint8_t Reason)
    {
        return encodeAck(Version, 0x50, PacketId, Reason);
    }

    WireBytes encodePubrel(ProtocolVersion Version, std::uint16_t PacketId, std::uint8_t Reason)
    {
        return encodeAck(Version, 0x62, PacketId, Reason);
    }

    WireBytes encodePubcomp(ProtocolVersion Version, std::uint16_t PacketId, std::uint8_t Reason)
    {
        return encodeAck(Version, 0x70, PacketId, Reason);
    }

    WireBytes encodeSuback(ProtocolVersion Version, std::uint16_t PacketId, std::span<const std::uint8_t> ReturnCodes)
    {
        const std::size_t Props = propertiesLen(Version);
        WireBytes Out;
        Out.reserve(9 + ReturnCodes.size());
        putFixedHeader(Out, 0x90, 2 + Props + ReturnCodes.size());
        putU16(Out, PacketId);
        if (Props > 0)
            Out.push_back(0);
        Out.insert(Out.end(), ReturnCodes.begin(), ReturnCodes.end());
        return Out;
    }

    WireBytes encodeUnsuback(ProtocolVersion Version, std::uint16_t PacketId, std::span<const std::uint8_t> ReasonCodes)
    {
        const std::uint8_t Hi = static_cast<std::uint8_t>(PacketId >> 8);
        const std::uint8_t Lo = static_cast<std::uint8_t>(PacketId & 0xFF);
        if (Version == ProtocolVersion::V311)
            return {0xB0, 0x02, Hi, Lo};
        WireBytes Out;
        Out.reserve(9 + ReasonCodes.size());
        putFixedHeader(Out, 0xB0, 3 + ReasonCodes.size());
        Out.push_back(Hi);
        Out.push_back(Lo);
        Out.push_back(0); // property length 0
        Out.insert(Out.end(), ReasonCodes.begin(), ReasonCodes.end());
        return Out;
    }

    WireBytes encodeDisconnect(std::uint8_t Reason)
    {
        return {0xE0, 0x02, Reason, 0x00};
    }

    WireBytes encodePingresp()
    {
        return {0xD0, 0x00};
    }
}
