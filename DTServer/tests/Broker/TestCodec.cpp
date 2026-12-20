// Port of the unit tests of DTServerRust/src/broker/codec.rs (same hand-computed bytes and assertions).

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "Broker/Codec.h"

using namespace DIGITAL_TWIN_SERVER;

namespace
{
    constexpr ProtocolVersion V5 = ProtocolVersion::V5;
    constexpr ProtocolVersion V311 = ProtocolVersion::V311;
    constexpr QoS AllQos[] = {QoS::AtMostOnce, QoS::AtLeastOnce, QoS::ExactlyOnce};

    /** Byte list from ints (so that computed values need no casts). */
    WireBytes B(std::initializer_list<int> Values)
    {
        WireBytes Out;
        for (const int V : Values)
            Out.push_back(static_cast<std::uint8_t>(V));
        return Out;
    }

    WireBytes cat(WireBytes A, const WireBytes &Other)
    {
        A.insert(A.end(), Other.begin(), Other.end());
        return A;
    }

    WireBytes text(const std::string &S)
    {
        return WireBytes(S.begin(), S.end());
    }

    ByteBuffer buf(const WireBytes &Data)
    {
        return ByteBuffer(Data);
    }

    /** MQTT 3.1.1 decode, as before the connection has negotiated anything else. */
    DecodeResult decode311(ByteBuffer &Buffer, std::uint32_t Max)
    {
        return decode(Buffer, Max, V311);
    }

    DecodeResult decode5(ByteBuffer &Buffer, std::uint32_t Max)
    {
        return decode(Buffer, Max, V5);
    }

    /** One-shot decode of the given bytes. */
    DecodeResult d311(const WireBytes &Raw, std::uint32_t Max)
    {
        auto Buffer = buf(Raw);
        return decode311(Buffer, Max);
    }

    DecodeResult d5(const WireBytes &Raw, std::uint32_t Max)
    {
        auto Buffer = buf(Raw);
        return decode5(Buffer, Max);
    }

    DecodeResult dv(const WireBytes &Raw, std::uint32_t Max, ProtocolVersion Version)
    {
        auto Buffer = buf(Raw);
        return decode(Buffer, Max, Version);
    }

    DecodeResult ok(Packet P)
    {
        return P;
    }

    DecodeResult err(DecodeError E)
    {
        return E;
    }

    bool isMalformed(const DecodeResult &R)
    {
        const auto *E = errorOf(R);
        return E != nullptr && E->Kind == DecodeErrorKind::Malformed;
    }

    bool isProtocolError(const DecodeResult &R)
    {
        const auto *E = errorOf(R);
        return E != nullptr && E->Kind == DecodeErrorKind::ProtocolError;
    }

    bool isPacket(const DecodeResult &R)
    {
        return packetOf(R) != nullptr;
    }

    template <typename T>
    const T *as(const DecodeResult &R)
    {
        const Packet *P = packetOf(R);
        return P == nullptr ? nullptr : std::get_if<T>(P);
    }

    WireBytes connectBytes(const std::string &ClientId, std::uint16_t KeepAlive)
    {
        WireBytes Body = B({0, 4, 'M', 'Q', 'T', 'T', 4, 0b10});
        Body = cat(Body, B({KeepAlive >> 8, KeepAlive & 0xFF}));
        Body = cat(Body, B({static_cast<int>(ClientId.size()) >> 8, static_cast<int>(ClientId.size()) & 0xFF}));
        Body = cat(Body, text(ClientId));
        return cat(B({0x10, static_cast<int>(Body.size())}), Body);
    }

    /** CONNECT with arbitrary flags and payload (after the client id "a"), for the given protocol level. */
    WireBytes connectWith(int Level, int Flags, const WireBytes &Props, const WireBytes &Payload)
    {
        WireBytes Body = B({0, 4, 'M', 'Q', 'T', 'T', Level, Flags, 0, 5});
        if (Level == 5)
        {
            Body.push_back(static_cast<std::uint8_t>(Props.size()));
            Body = cat(Body, Props);
        }
        Body = cat(Body, B({0, 1, 'a'}));
        Body = cat(Body, Payload);
        return cat(B({0x10, static_cast<int>(Body.size())}), Body);
    }

    /** MQTT 5 CONNECT with the given client id, clean start and the given property bytes. */
    WireBytes connect5Bytes(const std::string &ClientId, std::uint16_t KeepAlive, const WireBytes &Props)
    {
        WireBytes Body = B({0, 4, 'M', 'Q', 'T', 'T', 5, 0b10});
        Body = cat(Body, B({KeepAlive >> 8, KeepAlive & 0xFF}));
        Body.push_back(static_cast<std::uint8_t>(Props.size()));
        Body = cat(Body, Props);
        Body = cat(Body, B({static_cast<int>(ClientId.size()) >> 8, static_cast<int>(ClientId.size()) & 0xFF}));
        Body = cat(Body, text(ClientId));
        return cat(B({0x10, static_cast<int>(Body.size())}), Body);
    }

    Connect plainConnect(const std::string &Id, std::uint16_t KeepAlive, bool Clean, ProtocolVersion Version,
                         std::uint32_t SessionExpiry = 0)
    {
        Connect C;
        C.ClientId = Id;
        C.KeepAlive = KeepAlive;
        C.CleanSession = Clean;
        C.Protocol = Version;
        C.SessionExpiry = SessionExpiry;
        return C;
    }

    Publish makePublish(const std::string &Topic, const WireBytes &Payload, QoS Qos, std::optional<std::uint16_t> Id, bool Dup)
    {
        Publish P;
        P.Topic = Topic;
        P.Payload = Payload;
        P.Qos = Qos;
        P.PacketId = Id;
        P.Dup = Dup;
        return P;
    }

    /** MQTT 5 CONNECT decoded: the Connect or the error. */
    std::variant<Connect, DecodeError> decodeConnect5(const WireBytes &Props)
    {
        auto Buffer = buf(connect5Bytes("c", 10, Props));
        const DecodeResult R = decode5(Buffer, 1024);
        if (const auto *C = as<Connect>(R))
            return *C;
        if (const auto *E = errorOf(R))
            return *E;
        ADD_FAILURE() << "neither a CONNECT nor an error";
        return DecodeError::malformed("test");
    }

    const Connect &connectOrFail(const std::variant<Connect, DecodeError> &V)
    {
        static const Connect Empty;
        const auto *C = std::get_if<Connect>(&V);
        EXPECT_NE(C, nullptr);
        return C ? *C : Empty;
    }

    bool connectError(const std::variant<Connect, DecodeError> &V, DecodeErrorKind Kind)
    {
        const auto *E = std::get_if<DecodeError>(&V);
        return E != nullptr && E->Kind == Kind;
    }

    /** Property block with the given content, run through the walker; returns the reported numbers. Throws on errors. */
    std::vector<std::pair<int, std::uint32_t>> walk(const WireBytes &Content)
    {
        WireBytes Data;
        putVarint(Data, Content.size());
        Data = cat(Data, Content);
        Data.push_back(0xEE); // trailing byte of the packet, must stay unread
        ByteReader R(Data);
        std::vector<std::pair<int, std::uint32_t>> Seen;
        R.readProperties([&](std::uint8_t Id, std::uint32_t Value) { Seen.emplace_back(Id, Value); });
        EXPECT_EQ(R.u8(), 0xEE);
        return Seen;
    }

    using Seen = std::vector<std::pair<int, std::uint32_t>>;
}

TEST(Codec, DecodeConnectPacket)
{
    auto Buffer = buf(connectBytes("abc", 30));
    const auto R = decode311(Buffer, 1024);
    EXPECT_EQ(R, ok(plainConnect("abc", 30, true, V311)));
    EXPECT_TRUE(Buffer.empty());
}

TEST(Codec, ConnectWithoutCleanSessionAndEmptyClientId)
{
    // flags 0 = no clean session; the codec reports it, the session decides what to do with it
    const auto Raw = B({0x10, 12, 0, 4, 'M', 'Q', 'T', 'T', 4, 0, 0, 10, 0, 0});
    EXPECT_EQ(d311(Raw, 1024), ok(plainConnect("", 10, false, V311)));
}

TEST(Codec, ConnectDecodesWillUserNameAndPassword)
{
    // flags: user name, password, will flag, clean session; payload: will topic/message, user, pass
    const auto Payload = B({0, 1, 'w', 0, 1, 'm', 0, 1, 'u', 0, 2, 'p', 0xFF});
    const auto Raw = connectWith(4, 0b1100'0110, {}, Payload);
    Connect Expected = plainConnect("a", 5, true, V311);
    Expected.Username = "u";
    Expected.Password = B({'p', 0xFF});
    EXPECT_EQ(d311(Raw, 1024), ok(Expected));
}

TEST(Codec, ConnectV5DecodesWillPropertiesUserNameAndPassword)
{
    // will properties: will delay interval (0x18, 4 bytes)
    const auto Payload = B({5, 0x18, 0, 0, 0, 1, 0, 1, 'w', 0, 1, 'm', 0, 3, 'a', 'b', 'c', 0, 1, 'p'});
    const auto Raw = connectWith(5, 0b1100'0110, B({0x11, 0, 0, 0, 60}), Payload);
    const auto R = d5(Raw, 1024);
    const auto *C = as<Connect>(R);
    ASSERT_NE(C, nullptr);
    EXPECT_EQ(C->Protocol, V5);
    EXPECT_EQ(C->SessionExpiry, 60u);
    EXPECT_EQ(C->Username, std::optional<std::string>("abc"));
    EXPECT_EQ(C->Password, std::optional<WireBytes>(B({'p'})));
}

TEST(Codec, ConnectUserNameWithoutPasswordAndEmptyPassword)
{
    auto Raw = connectWith(4, 0b1000'0010, {}, B({0, 1, 'u'}));
    auto R = d311(Raw, 1024);
    const auto *C = as<Connect>(R);
    ASSERT_NE(C, nullptr);
    EXPECT_EQ(C->Username, std::optional<std::string>("u"));
    EXPECT_EQ(C->Password, std::nullopt);
    Raw = connectWith(4, 0b1100'0010, {}, B({0, 1, 'u', 0, 0}));
    R = d311(Raw, 1024);
    C = as<Connect>(R);
    ASSERT_NE(C, nullptr);
    EXPECT_EQ(C->Password, std::optional<WireBytes>(WireBytes{}));
}

TEST(Codec, ConnectWithTruncatedOrExtraPayloadFieldsIsMalformed)
{
    struct Case
    {
        int Flags;
        WireBytes Payload;
    };
    const std::vector<Case> Cases = {
        // will flag, but no will topic; will topic without payload; user name flag without a user name
        {0b0000'0110, {}},
        {0b0000'0110, B({0, 1, 'w'})},
        {0b0000'0110, B({0, 1, 'w', 0, 5, 'm'})},
        {0b1000'0010, {}},
        {0b1000'0010, B({0, 3, 'u'})},
        {0b1100'0010, B({0, 1, 'u'})},
        {0b1100'0010, B({0, 1, 'u', 0, 4, 'p'})},
        // data behind the password
        {0b1100'0010, B({0, 1, 'u', 0, 1, 'p', 0})},
        // data although no user name / password flag
        {0b0000'0010, B({0, 1, 'u'})},
        // user name that is not UTF-8
        {0b1000'0010, B({0, 1, 0xFF})},
    };
    for (const int Version : {4, 5})
    {
        for (const auto &[Flags, Payload] : Cases)
        {
            const auto Raw = connectWith(Version, Flags, {}, Payload);
            EXPECT_TRUE(isMalformed(d311(Raw, 1024))) << "level " << Version << " flags " << Flags;
        }
    }
}

TEST(Codec, ConnectV5AllowsAPasswordWithoutUserName)
{
    auto Raw = connectWith(5, 0b0100'0010, {}, B({0, 1, 'p'}));
    auto R = d5(Raw, 1024);
    const auto *C = as<Connect>(R);
    ASSERT_NE(C, nullptr);
    EXPECT_EQ(C->Username, std::nullopt);
    EXPECT_EQ(C->Password, std::optional<WireBytes>(B({'p'})));
    // 3.1.1 still refuses it
    Raw = connectWith(4, 0b0100'0010, {}, B({0, 1, 'p'}));
    EXPECT_TRUE(isMalformed(d311(Raw, 1024)));
}

TEST(Codec, ConnectDebugDoesNotShowThePassword)
{
    const auto Raw = connectWith(4, 0b1100'0010, {}, B({0, 1, 'u', 0, 6, 's', 'e', 'c', 'r', 'e', 't'}));
    const auto R = d311(Raw, 1024);
    const auto *C = as<Connect>(R);
    ASSERT_NE(C, nullptr);
    const std::string Text = describe(*C);
    EXPECT_EQ(Text.find("secret"), std::string::npos) << Text;
    EXPECT_EQ(Text.find("115"), std::string::npos) << Text;
    EXPECT_NE(Text.find("redacted"), std::string::npos) << Text;
    EXPECT_NE(Text.find("\"u\""), std::string::npos) << Text;
}

TEST(Codec, ConnectDebugEscapesClientIdAndUserName)
{
    Connect C;
    C.ClientId = "id\"x\\y";
    C.Username = std::string("evil\nINFO fake line\"\r\x01\x7f");
    const std::string Text = describe(C);
    EXPECT_EQ(Text.find('\n'), std::string::npos) << Text;
    EXPECT_EQ(Text.find('\r'), std::string::npos) << Text;
    EXPECT_NE(Text.find("client_id: \"id\\\"x\\\\y\""), std::string::npos) << Text;
    EXPECT_NE(Text.find("Some(\"evil\\nINFO fake line\\\"\\r\\u{1}\\u{7f}\")"), std::string::npos) << Text;
}

TEST(Codec, ConnackCodesForCredentials)
{
    EXPECT_EQ(ConnackCode::badCredentials(V311), 0x04);
    EXPECT_EQ(ConnackCode::badCredentials(V5), 0x86);
    EXPECT_EQ(ConnackCode::serverUnavailable(V311), 0x03);
    EXPECT_EQ(ConnackCode::serverUnavailable(V5), 0x88);
}

TEST(Codec, ConnectRejectsOtherProtocols)
{
    // level 3 and level 6 with name "MQTT"
    for (const int Level : {3, 6})
    {
        const auto Raw = B({0x10, 12, 0, 4, 'M', 'Q', 'T', 'T', Level, 2, 0, 10, 0, 0});
        EXPECT_EQ(d311(Raw, 1024), err(DecodeError::unacceptableProtocolLevel())) << "level " << Level;
    }
    // MQTT 3.1 (level 3, name "MQIsdp"): wrong name
    auto Raw = B({0x10, 14, 0, 6, 'M', 'Q', 'I', 's', 'd', 'p', 3, 2, 0, 10, 0, 0});
    EXPECT_EQ(d311(Raw, 1024), err(DecodeError::unsupportedProtocol()));
    // wrong protocol name
    Raw = B({0x10, 12, 0, 4, 'X', 'Q', 'T', 'T', 4, 2, 0, 10, 0, 0});
    EXPECT_EQ(d311(Raw, 1024), err(DecodeError::unsupportedProtocol()));
}

TEST(Codec, ConnectInvalidFlagCombinationsAreMalformed)
{
    const auto WithFlags = [](int Flags) { return B({0x10, 12, 0, 4, 'M', 'Q', 'T', 'T', 4, Flags, 0, 10, 0, 0}); };
    // will QoS 3 (with will flag), will QoS 1 / will retain without will flag, password without user name
    for (const int Flags : {0b0001'1110, 0b0000'1010, 0b0010'0010, 0b0100'0010})
        EXPECT_TRUE(isMalformed(d311(WithFlags(Flags), 1024))) << "flags " << Flags;
    // valid: will flag with QoS 1 and retain; user name alone; user name and password
    const auto WithPayload = [&](int Flags, const WireBytes &Payload)
    {
        auto Raw = WithFlags(Flags);
        Raw[1] = static_cast<std::uint8_t>(Raw[1] + Payload.size());
        return cat(Raw, Payload);
    };
    const auto Will = B({0, 1, 'w', 0, 1, 'm'});
    const std::vector<std::pair<int, WireBytes>> Valid = {
        {0b0010'1110, Will},
        {0b1000'0010, B({0, 1, 'u'})},
        {0b1100'0010, B({0, 1, 'u', 0, 1, 'p'})},
    };
    for (const auto &[Flags, Payload] : Valid)
        EXPECT_NE(as<Connect>(d311(WithPayload(Flags, Payload), 1024)), nullptr) << "flags " << Flags;
}

TEST(Codec, PublishWithDupFlagAtQos0IsMalformed)
{
    EXPECT_TRUE(isMalformed(d311(B({0x38, 3, 0, 1, 'a'}), 64)));
}

TEST(Codec, ConnectReservedFlagIsMalformed)
{
    const auto Raw = B({0x10, 12, 0, 4, 'M', 'Q', 'T', 'T', 4, 3, 0, 10, 0, 0});
    EXPECT_TRUE(isMalformed(d311(Raw, 1024)));
}

TEST(Codec, IncompleteInputConsumesNothing)
{
    const auto Full = connectBytes("abc", 30);
    for (std::size_t Cut = 0; Cut < Full.size(); ++Cut)
    {
        auto Buffer = buf(WireBytes(Full.begin(), Full.begin() + static_cast<std::ptrdiff_t>(Cut)));
        EXPECT_EQ(decode311(Buffer, 1024), DecodeResult{NeedMore{}}) << "cut " << Cut;
        EXPECT_EQ(Buffer.size(), Cut);
    }
}

TEST(Codec, TwoPacketsInOneBuffer)
{
    auto Buffer = buf(B({0xC0, 0x00, 0xE0, 0x00}));
    EXPECT_EQ(decode311(Buffer, 16), ok(PingReq{}));
    EXPECT_EQ(decode311(Buffer, 16), ok(Disconnect{std::nullopt}));
    EXPECT_EQ(decode311(Buffer, 16), DecodeResult{NeedMore{}});
}

TEST(Codec, PublishQos0)
{
    // topic "a/b", payload "hi"
    const auto Raw = B({0x30, 7, 0, 3, 'a', '/', 'b', 'h', 'i'});
    EXPECT_EQ(d311(Raw, 1024), ok(makePublish("a/b", B({'h', 'i'}), QoS::AtMostOnce, std::nullopt, false)));
}

TEST(Codec, PublishWithRetainFlag)
{
    // retain bit set; the payload starts right after the topic (there are no properties in 3.1.1)
    const auto Raw = B({0x31, 6, 0, 1, 'a', 2, 0x01, 1});
    EXPECT_EQ(d311(Raw, 1024), ok(makePublish("a", B({2, 0x01, 1}), QoS::AtMostOnce, std::nullopt, false)));
}

TEST(Codec, PublishQos1AndQos2CarryAPacketId)
{
    // 3.1.1: topic "a", packet id 0x0102, payload [0, 1]
    for (const auto &[First, Qos] : {std::pair{0x32, QoS::AtLeastOnce}, std::pair{0x34, QoS::ExactlyOnce}})
    {
        const auto Raw = B({First, 7, 0, 1, 'a', 1, 2, 0, 1});
        EXPECT_EQ(d311(Raw, 1024), ok(makePublish("a", B({0, 1}), Qos, std::uint16_t{0x0102}, false))) << "flags " << First;
    }
    // the retain flag is still ignored
    const auto R = d311(B({0x33, 5, 0, 1, 'a', 0, 9}), 64);
    const auto *P = as<Publish>(R);
    ASSERT_NE(P, nullptr);
    EXPECT_EQ(P->Qos, QoS::AtLeastOnce);
    EXPECT_EQ(P->PacketId, std::optional<std::uint16_t>(9));
}

TEST(Codec, PublishDupIsAllowedAboveQos0AndPacketId0IsMalformed)
{
    for (const int First : {0x3A, 0x3C})
    {
        const auto R = d311(B({First, 5, 0, 1, 'a', 0, 4}), 64);
        const auto *P = as<Publish>(R);
        ASSERT_NE(P, nullptr) << "flags " << First;
        EXPECT_TRUE(P->Dup && P->PacketId == std::optional<std::uint16_t>(4)) << "flags " << First;
    }
    for (const int First : {0x32, 0x34})
    {
        EXPECT_TRUE(isMalformed(d311(B({First, 5, 0, 1, 'a', 0, 0}), 64))) << "flags " << First;
        // packet id missing or cut in half
        EXPECT_TRUE(isMalformed(d311(B({First, 3, 0, 1, 'a'}), 64)));
        EXPECT_TRUE(isMalformed(d311(B({First, 4, 0, 1, 'a', 0}), 64)));
    }
    // QoS 3, with and without DUP
    for (const int First : {0x36, 0x3E})
        EXPECT_TRUE(isMalformed(d311(B({First, 5, 0, 1, 'a', 0, 1}), 64)));
}

TEST(Codec, SubscribeRequestedQos)
{
    // id 7, "a/#" qos 0, "b" qos 1, "c" qos 2
    const auto Raw = B({0x82, 16, 0, 7, 0, 3, 'a', '/', '#', 0, 0, 1, 'b', 1, 0, 1, 'c', 2});
    Subscribe S;
    S.PacketId = 7;
    S.Entries = {{"a/#", false, QoS::AtMostOnce}, {"b", false, QoS::AtLeastOnce}, {"c", false, QoS::ExactlyOnce}};
    EXPECT_EQ(d311(Raw, 1024), ok(S));
}

TEST(Codec, SubscribeWithoutFiltersOrWithBadOptionsIsMalformed)
{
    EXPECT_TRUE(isMalformed(d311(B({0x82, 2, 0, 1}), 64)));
    // QoS 3, and every reserved bit 2-7 set
    for (const int Options : {0x03, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0xFC})
        EXPECT_TRUE(isMalformed(d311(B({0x82, 6, 0, 1, 0, 1, 'a', Options}), 64))) << "options " << Options;
}

TEST(Codec, Unsubscribe)
{
    const auto Raw = B({0xA2, 7, 0, 9, 0, 3, 'a', '/', 'b'});
    Unsubscribe U;
    U.PacketId = 9;
    U.Filters = {"a/b"};
    EXPECT_EQ(d311(Raw, 64), ok(U));
    EXPECT_TRUE(isMalformed(d311(B({0xA2, 2, 0, 9}), 64)));
}

TEST(Codec, OversizeIsDetectedFromTheHeader)
{
    // announces 300 bytes remaining, only the header is present
    auto Buffer = buf(B({0x30, 0xAC, 0x02}));
    EXPECT_EQ(decode311(Buffer, 256), err(DecodeError::packetTooLarge(303, 256)));
    // exactly the limit is fine
    Buffer = buf(B({0x30, 0xAC, 0x02}));
    EXPECT_EQ(decode311(Buffer, 303), DecodeResult{NeedMore{}});
}

TEST(Codec, MalformedRemainingLength)
{
    EXPECT_TRUE(isMalformed(d311(B({0x30, 0x80, 0x80, 0x80, 0x80, 0x01}), std::numeric_limits<std::uint32_t>::max())));
}

TEST(Codec, TruncatedBodyIsMalformed)
{
    // PUBLISH whose topic length points behind the packet
    EXPECT_TRUE(isMalformed(d311(B({0x30, 3, 0, 9, 'a'}), 64)));
    // invalid UTF-8 topic
    EXPECT_TRUE(isMalformed(d311(B({0x30, 3, 0, 1, 0xFF}), 64)));
}

TEST(Codec, ANulCharacterInAStringIsMalformed)
{
    // topic of a PUBLISH
    EXPECT_TRUE(isMalformed(d311(B({0x30, 4, 0, 2, 'a', 0}), 64)));
    // filter of a SUBSCRIBE
    EXPECT_TRUE(isMalformed(d311(B({0x82, 8, 0, 1, 0, 3, 'a', 0, 'b', 0}), 64)));
    // client identifier of a CONNECT
    auto Raw = connectBytes("abc", 30);
    Raw[Raw.size() - 2] = 0;
    EXPECT_TRUE(isMalformed(d311(Raw, 1024)));
    // the same strings without it are fine
    EXPECT_TRUE(isPacket(d311(B({0x30, 4, 0, 2, 'a', 'b'}), 64)));
}

TEST(Codec, ReservedAndUnknownTypes)
{
    EXPECT_TRUE(isMalformed(d311(B({0x00, 0}), 64)));
    // type 15 is reserved in 3.1.1 (AUTH only exists in MQTT 5)
    EXPECT_TRUE(isMalformed(d311(B({0xF0, 0}), 64)));
    // PUBACK is decoded now; SUBACK (9) and the like are only reported
    EXPECT_EQ(d311(B({0x90, 3, 0, 1, 0}), 64), ok(Ignored{9}));
}

TEST(Codec, ConnackBytes)
{
    EXPECT_EQ(encodeConnack(V311, ConnackCode::Accepted), B({0x20, 0x02, 0x00, 0x00}));
    EXPECT_EQ(encodeConnack(V311, ConnackCode::IdentifierRejected), B({0x20, 0x02, 0x00, 0x02}));
    ConnackAccepted Info;
    Info.SessionPresent = false;
    Info.MaxPacketSize = 1000;
    Info.ReceiveMaximum = 7;
    Info.SessionExpiry = 3;
    Info.AssignedClientId = "ignored";
    EXPECT_EQ(encodeConnackAccepted(V311, Info), B({0x20, 0x02, 0x00, 0x00}));
    ConnackAccepted Present = Info;
    Present.SessionPresent = true;
    EXPECT_EQ(encodeConnackAccepted(V311, Present), B({0x20, 0x02, 0x01, 0x00}));
}

TEST(Codec, PublishBytesAndLongRemainingLength)
{
    WireBytes Out;
    encodePublish(V311, Out, "a/b", text("hi"), QoS::AtMostOnce, 99, false);
    EXPECT_EQ(Out, B({0x30, 7, 0, 3, 'a', '/', 'b', 'h', 'i'}));

    const WireBytes Payload(300, 7);
    Out.clear();
    encodePublish(V311, Out, "t", Payload, QoS::AtMostOnce, 0, false);
    // remaining = 2 + 1 + 300 = 303 = 0xAF 0x02
    EXPECT_EQ(WireBytes(Out.begin(), Out.begin() + 3), B({0x30, 0xAF, 0x02}));
    auto Buffer = ByteBuffer(Out);
    EXPECT_EQ(decode311(Buffer, 1024), ok(makePublish("t", Payload, QoS::AtMostOnce, std::nullopt, false)));
}

TEST(Codec, PublishEncodedLenMatchesEncoder)
{
    for (const auto &[T, L] : {std::pair<std::size_t, std::size_t>{1, 0}, {3, 300}, {10, 20'000}})
    {
        for (const auto Version : {V311, V5})
        {
            for (const auto Qos : AllQos)
            {
                WireBytes Out;
                encodePublish(Version, Out, std::string(T, 't'), WireBytes(L, 2), Qos, 5, false);
                EXPECT_EQ(publishEncodedLen(Version, T, L, Qos), std::optional<std::size_t>(Out.size()));
            }
        }
    }
    EXPECT_EQ(publishEncodedLen(V311, 1, 268'435'455, QoS::AtMostOnce), std::nullopt);
    // topic length does not fit into the 16 bit length field
    EXPECT_TRUE(publishEncodedLen(V311, 65'535, 0, QoS::AtMostOnce).has_value());
    EXPECT_EQ(publishEncodedLen(V311, 65'536, 0, QoS::AtMostOnce), std::nullopt);
    // MQTT 5 needs one byte more, QoS 1 and 2 two bytes more
    const std::size_t Base = *publishEncodedLen(V311, 3, 10, QoS::AtMostOnce);
    EXPECT_EQ(publishEncodedLen(V5, 3, 10, QoS::AtMostOnce), std::optional<std::size_t>(Base + 1));
    EXPECT_EQ(publishEncodedLen(V311, 3, 10, QoS::AtLeastOnce), std::optional<std::size_t>(Base + 2));
    EXPECT_EQ(publishEncodedLen(V5, 3, 10, QoS::ExactlyOnce), std::optional<std::size_t>(Base + 3));
    // the packet identifier can push the packet over the largest remaining length
    EXPECT_TRUE(publishEncodedLen(V311, 1, 268'435'455 - 3, QoS::AtMostOnce).has_value());
    EXPECT_EQ(publishEncodedLen(V311, 1, 268'435'455 - 3, QoS::AtLeastOnce), std::nullopt);
}

TEST(Codec, SmallPackets)
{
    const WireBytes SubackCodes = B({SubackCode::GrantedQos0, SubackCode::Failure});
    EXPECT_EQ(encodeSuback(V311, 7, SubackCodes), B({0x90, 4, 0, 7, 0x00, 0x80}));
    const WireBytes UnsubCodes = B({UnsubackCode::Success});
    EXPECT_EQ(encodeUnsuback(V311, 9, UnsubCodes), B({0xB0, 2, 0, 9}));
    EXPECT_EQ(encodePingresp(), B({0xD0, 0}));
}

TEST(Codec, VarintBoundaries)
{
    const std::vector<std::pair<std::size_t, WireBytes>> Cases = {
        {0, B({0})},
        {127, B({0x7F})},
        {128, B({0x80, 0x01})},
        {16'383, B({0xFF, 0x7F})},
        {16'384, B({0x80, 0x80, 0x01})},
        {268'435'455, B({0xFF, 0xFF, 0xFF, 0x7F})},
    };
    for (const auto &[Value, Expected] : Cases)
    {
        WireBytes Out;
        putVarint(Out, Value);
        EXPECT_EQ(Out, Expected) << "value " << Value;
        EXPECT_EQ(varintLen(Value), Expected.size()) << "value " << Value;
    }
}

// ---- MQTT 5 ----

TEST(Codec, ConnectV5WithoutAndWithProperties)
{
    // the CONNECT is decoded by its own level, whatever version the connection had before
    for (const auto Version : {V311, V5})
    {
        auto Buffer = buf(connect5Bytes("abc", 30, {}));
        EXPECT_EQ(decode(Buffer, 1024, Version), ok(plainConnect("abc", 30, true, V5, 0)));
        EXPECT_TRUE(Buffer.empty());
    }
    // session expiry interval (0x11, 4 bytes), user property (0x26, two strings)
    const auto Props = B({0x11, 0, 0, 0, 60, 0x26, 0, 1, 'k', 0, 2, 'v', 'v'});
    EXPECT_EQ(d311(connect5Bytes("", 30, Props), 1024), ok(plainConnect("", 30, true, V5, 60)));
}

TEST(Codec, ConnectV5WithTruncatedPropertiesIsMalformed)
{
    // property length 5, but only the client id follows
    auto Raw = connect5Bytes("a", 30, {});
    Raw[12] = 5; // property length byte (fixed header 2 + name 6 + level + flags + keep alive 2 = 12)
    EXPECT_TRUE(isMalformed(d311(Raw, 1024)));
}

TEST(Codec, IncompleteV5ConnectConsumesNothing)
{
    const auto Full = connect5Bytes("abc", 30, B({0x11, 0, 0, 0, 60}));
    for (std::size_t Cut = 0; Cut < Full.size(); ++Cut)
    {
        auto Buffer = buf(WireBytes(Full.begin(), Full.begin() + static_cast<std::ptrdiff_t>(Cut)));
        EXPECT_EQ(decode311(Buffer, 1024), DecodeResult{NeedMore{}}) << "cut " << Cut;
        EXPECT_EQ(Buffer.size(), Cut);
    }
}

TEST(Codec, PublishV5SkipsProperties)
{
    // topic "a", properties: message expiry (0x02, 4 bytes) + content type (0x03, "x"), payload "hi"
    const auto Raw = B({0x30, 15, 0, 1, 'a', 9, 0x02, 0, 0, 0, 5, 0x03, 0, 1, 'x', 'h', 'i'});
    EXPECT_EQ(d5(Raw, 1024), ok(makePublish("a", B({'h', 'i'}), QoS::AtMostOnce, std::nullopt, false)));
    // empty properties, empty payload
    EXPECT_EQ(d5(B({0x30, 4, 0, 1, 'a', 0}), 1024), ok(makePublish("a", {}, QoS::AtMostOnce, std::nullopt, false)));
    // property length behind the packet
    EXPECT_TRUE(isMalformed(d5(B({0x30, 4, 0, 1, 'a', 9}), 1024)));
    // missing property length
    EXPECT_TRUE(isMalformed(d5(B({0x30, 3, 0, 1, 'a'}), 1024)));
}

TEST(Codec, PublishV5PacketIdComesBeforeTheProperties)
{
    // topic "a", packet id 7, properties: message expiry (0x02, 4 bytes), payload "hi"
    const auto Raw = B({0x3A, 13, 0, 1, 'a', 0, 7, 5, 0x02, 0, 0, 0, 5, 'h', 'i'});
    EXPECT_EQ(d5(Raw, 64), ok(makePublish("a", B({'h', 'i'}), QoS::AtLeastOnce, std::uint16_t{7}, true)));
    // empty properties, QoS 2, id 0 is malformed
    const auto R = d5(B({0x34, 6, 0, 1, 'a', 0, 1, 0}), 64);
    const auto *P = as<Publish>(R);
    ASSERT_NE(P, nullptr);
    EXPECT_EQ(P->Qos, QoS::ExactlyOnce);
    EXPECT_EQ(P->PacketId, std::optional<std::uint16_t>(1));
    EXPECT_TRUE(isMalformed(d5(B({0x34, 6, 0, 1, 'a', 0, 0, 0}), 64)));
    // DUP at QoS 0 and QoS 3 stay malformed
    for (const int First : {0x38, 0x36})
        EXPECT_TRUE(isMalformed(d5(B({First, 6, 0, 1, 'a', 0, 1, 0}), 64)));
}

TEST(Codec, SubscribeV5Options)
{
    // id 7, no properties, "a" with QoS 1 + No Local (0b101), "b" with retain handling 2 + RAP (0b10_1_0_00)
    const auto Raw = B({0x82, 11, 0, 7, 0, 0, 1, 'a', 0b101, 0, 1, 'b', 0b10'1000});
    Subscribe S;
    S.PacketId = 7;
    S.Entries = {{"a", true, QoS::AtLeastOnce}, {"b", false, QoS::AtMostOnce}};
    EXPECT_EQ(d5(Raw, 64), ok(S));
    // with a subscription identifier property (0x0B, varint 5)
    // (remaining length: id 2 + properties 3 + filter 3 + options 1 = 9)
    const auto R = d5(B({0x82, 9, 0, 7, 2, 0x0B, 5, 0, 1, 'a', 0}), 64);
    const auto *Sub = as<Subscribe>(R);
    ASSERT_NE(Sub, nullptr);
    EXPECT_EQ(Sub->PacketId, 7);
}

TEST(Codec, SubscribeV5InvalidOptionsAndMissingFiltersAreMalformed)
{
    // QoS 3, retain handling 3, reserved bits 6 and 7
    for (const int Options : {0x03, 0x30, 0x40, 0x80, 0xC0})
        EXPECT_TRUE(isMalformed(d5(B({0x82, 7, 0, 1, 0, 0, 1, 'a', Options}), 64))) << "options " << Options;
    // bits 2, 3 and retain handling 0-2 are fine
    for (const int Options : {0x04, 0x08, 0x10, 0x20, 0x2C})
        EXPECT_NE(as<Subscribe>(d5(B({0x82, 7, 0, 1, 0, 0, 1, 'a', Options}), 64)), nullptr) << "options " << Options;
    // only packet id and properties
    EXPECT_TRUE(isMalformed(d5(B({0x82, 3, 0, 1, 0}), 64)));
}

TEST(Codec, SubscribeV311HasNoPropertiesOrNoLocal)
{
    // in 3.1.1 bit 2 is reserved: the same bytes that MQTT 5 accepts are malformed
    EXPECT_TRUE(isMalformed(d311(B({0x82, 6, 0, 1, 0, 1, 'a', 0b100}), 64)));
}

TEST(Codec, UnsubscribeV5)
{
    Unsubscribe U;
    U.PacketId = 9;
    U.Filters = {"a/b"};
    EXPECT_EQ(d5(B({0xA2, 8, 0, 9, 0, 0, 3, 'a', '/', 'b'}), 64), ok(U));
    EXPECT_TRUE(isMalformed(d5(B({0xA2, 3, 0, 9, 0}), 64)));
}

TEST(Codec, DisconnectV5Variants)
{
    // no reason code, reason code only, reason code with properties (reason string 0x1F "x")
    const std::vector<WireBytes> Raws = {B({0xE0, 0}), B({0xE0, 1, 0x04}), B({0xE0, 2, 0x04, 0}),
                                     B({0xE0, 6, 0x04, 4, 0x1F, 0, 1, 'x'})};
    for (const auto &Raw : Raws)
        EXPECT_EQ(d5(Raw, 64), ok(Disconnect{std::nullopt}));
    // property length behind the packet
    EXPECT_TRUE(isMalformed(d5(B({0xE0, 3, 0x04, 5, 0}), 64)));
}

TEST(Codec, ConnackV5Bytes)
{
    EXPECT_EQ(encodeConnack(V5, ConnackCode::V5UnsupportedProtocolVersion), B({0x20, 3, 0, 0x84, 0}));
    EXPECT_EQ(ConnackCode::unsupportedProtocol(V311), ConnackCode::UnacceptableProtocolVersion);
    EXPECT_EQ(ConnackCode::identifierRejected(V5), 0x85);
    EXPECT_EQ(ConnackCode::identifierRejected(V311), 0x02);

    // accepted: receive maximum 100, retain not available, max packet size 0x00040000, no subscription identifiers, no
    // shared subscriptions; no Maximum QoS property
    ConnackAccepted Info;
    Info.SessionPresent = false;
    Info.MaxPacketSize = 262'144;
    Info.ReceiveMaximum = 100;
    const auto BaseProps = B({0x21, 0, 100, 0x25, 0, 0x27, 0, 4, 0, 0, 0x29, 0, 0x2A, 0});
    const auto Frame = [](int Flag, const WireBytes &Props)
    { return cat(B({0x20, 2 + 1 + static_cast<int>(Props.size()), Flag, 0, static_cast<int>(Props.size())}), Props); };
    EXPECT_EQ(encodeConnackAccepted(V5, Info), Frame(0, BaseProps));

    // session present sets the acknowledge flag
    ConnackAccepted Present = Info;
    Present.SessionPresent = true;
    EXPECT_EQ(encodeConnackAccepted(V5, Present), Frame(1, BaseProps));

    // session expiry (0x11) comes after the standard properties, the assigned identifier (0x12) last
    const auto WithExpiry = cat(BaseProps, B({0x11, 0, 0, 0x0E, 0x10}));
    ConnackAccepted Expiry = Info;
    Expiry.SessionExpiry = 3600;
    EXPECT_EQ(encodeConnackAccepted(V5, Expiry), Frame(0, WithExpiry));
    const auto WithBoth = cat(WithExpiry, B({0x12, 0, 3, 'd', 't', '1'}));
    ConnackAccepted Both = Expiry;
    Both.SessionPresent = true;
    Both.AssignedClientId = "dt1";
    EXPECT_EQ(encodeConnackAccepted(V5, Both), Frame(1, WithBoth));

    // only the assigned identifier
    const auto WithId = cat(BaseProps, B({0x12, 0, 3, 'd', 't', '1'}));
    ConnackAccepted IdOnly = Info;
    IdOnly.AssignedClientId = "dt1";
    EXPECT_EQ(encodeConnackAccepted(V5, IdOnly), Frame(0, WithId));
}

TEST(Codec, ConnackV5CanBeDecodedByThePropertyLayout)
{
    // a long assigned id pushes the property length over one byte: the varint must be right
    const std::string Id(200, 'x');
    ConnackAccepted Info;
    Info.SessionPresent = false;
    Info.MaxPacketSize = 1;
    Info.ReceiveMaximum = 100;
    Info.AssignedClientId = Id;
    const auto Ack = encodeConnackAccepted(V5, Info);
    // fixed header: type, remaining length (2 bytes); body: flags, reason, property length (2 bytes)
    EXPECT_EQ(Ack[0], 0x20);
    ByteReader R(std::span<const std::uint8_t>(Ack).subspan(1));
    const std::size_t Remaining = R.varint();
    EXPECT_EQ(Remaining, R.remaining());
    EXPECT_EQ(R.u8(), 0);
    EXPECT_EQ(R.u8(), 0);
    const std::size_t Props = R.varint();
    EXPECT_EQ(Props, R.remaining());
    EXPECT_EQ(Props, 3u + 2 + 5 + 2 + 2 + 3 + 200);
}

TEST(Codec, PublishV5Bytes)
{
    WireBytes Out;
    encodePublish(V5, Out, "a/b", text("hi"), QoS::AtMostOnce, 0, false);
    EXPECT_EQ(Out, B({0x30, 8, 0, 3, 'a', '/', 'b', 0, 'h', 'i'}));
    // what the encoder writes is what the decoder reads
    auto Buffer = ByteBuffer(Out);
    EXPECT_EQ(decode5(Buffer, 64), ok(makePublish("a/b", B({'h', 'i'}), QoS::AtMostOnce, std::nullopt, false)));
}

TEST(Codec, SmallPacketsV5)
{
    EXPECT_EQ(encodeSuback(V5, 7, B({SubackCode::GrantedQos0, SubackCode::V5QuotaExceeded})),
              B({0x90, 5, 0, 7, 0, 0x00, 0x97}));
    EXPECT_EQ(encodeUnsuback(V5, 9, B({UnsubackCode::Success, UnsubackCode::NoSubscriptionExisted})),
              B({0xB0, 5, 0, 9, 0, 0x00, 0x11}));
    EXPECT_EQ(encodeDisconnect(DisconnectReason::ServerShuttingDown), B({0xE0, 2, 0x8B, 0}));
}

TEST(Codec, AuthIsAProtocolErrorInV5AndMalformedIn311)
{
    EXPECT_TRUE(isProtocolError(d5(B({0xF0, 0}), 64)));
    EXPECT_TRUE(isMalformed(d311(B({0xF0, 0}), 64)));
}

TEST(Codec, VarintReader)
{
    const std::vector<std::pair<WireBytes, std::size_t>> Cases = {
        {B({0}), 0},
        {B({0x7F}), 127},
        {B({0x80, 0x01}), 128},
        {B({0xFF, 0xFF, 0xFF, 0x7F}), 268'435'455},
    };
    for (const auto &[Data, Expected] : Cases)
    {
        ByteReader R(Data);
        EXPECT_EQ(R.varint(), Expected);
    }
    // five bytes, and a truncated one
    const auto Five = B({0x80, 0x80, 0x80, 0x80, 0x01});
    ByteReader R1(Five);
    EXPECT_THROW(R1.varint(), DecodeError);
    const auto One = B({0x80});
    ByteReader R2(One);
    EXPECT_THROW(R2.varint(), DecodeError);
}

// ---- QoS 1 and 2 ----

namespace
{
    /** Reads back what `encodePublish` wrote. */
    Publish publishRoundtrip(ProtocolVersion Version, QoS Qos, std::uint16_t Id, bool Dup)
    {
        WireBytes Out;
        encodePublish(Version, Out, "a/b", text("payload"), Qos, Id, Dup);
        auto Buffer = ByteBuffer(Out);
        const auto R = decode(Buffer, 1024, Version);
        const auto *P = as<Publish>(R);
        EXPECT_NE(P, nullptr);
        EXPECT_TRUE(Buffer.empty());
        return P ? *P : Publish{};
    }
}

TEST(Codec, PublishEncodeDecodeRoundTripAtEveryQos)
{
    for (const auto Version : {V311, V5})
    {
        for (const auto Qos : AllQos)
        {
            for (const bool Dup : {false, true})
            {
                // DUP at QoS 0 is not a valid packet, so it is not part of the round trip
                if (Dup && Qos == QoS::AtMostOnce)
                    continue;
                const auto P = publishRoundtrip(Version, Qos, 0xABCD, Dup);
                EXPECT_EQ(P.Topic, "a/b");
                EXPECT_EQ(P.Payload, text("payload"));
                EXPECT_EQ(P.Qos, Qos);
                EXPECT_EQ(P.Dup, Dup);
                const std::optional<std::uint16_t> ExpectedId =
                    Qos != QoS::AtMostOnce ? std::optional<std::uint16_t>(0xABCD) : std::nullopt;
                EXPECT_EQ(P.PacketId, ExpectedId) << (Version == V5 ? "V5 " : "V311 ") << qosBits(Qos);
            }
        }
    }
}

TEST(Codec, PublishEncodingBytesForQosAndDup)
{
    const auto Enc = [](ProtocolVersion Version, QoS Qos, std::uint16_t Id, bool Dup)
    {
        WireBytes Out;
        encodePublish(Version, Out, "a", text("x"), Qos, Id, Dup);
        return Out;
    };
    // the packet id argument is ignored at QoS 0
    EXPECT_EQ(Enc(V311, QoS::AtMostOnce, 7, false), B({0x30, 4, 0, 1, 'a', 'x'}));
    EXPECT_EQ(Enc(V311, QoS::AtLeastOnce, 0x0102, false), B({0x32, 6, 0, 1, 'a', 1, 2, 'x'}));
    EXPECT_EQ(Enc(V311, QoS::ExactlyOnce, 9, true), B({0x3C, 6, 0, 1, 'a', 0, 9, 'x'}));
    // MQTT 5: packet id, then the empty property block, then the payload
    EXPECT_EQ(Enc(V5, QoS::AtLeastOnce, 9, true), B({0x3A, 7, 0, 1, 'a', 0, 9, 0, 'x'}));
}

namespace
{
    using AckMaker = std::function<Packet(std::uint16_t, std::uint8_t)>;
    using AckEncoder = WireBytes (*)(ProtocolVersion, std::uint16_t, std::uint8_t);
}

TEST(Codec, AckPacketsDecodeIn311)
{
    const std::vector<std::pair<int, AckMaker>> Cases = {
        {0x40, [](std::uint16_t Id, std::uint8_t Reason) -> Packet { return PubAck{Id, Reason}; }},
        {0x50, [](std::uint16_t Id, std::uint8_t Reason) -> Packet { return PubRec{Id, Reason}; }},
        {0x62, [](std::uint16_t Id, std::uint8_t Reason) -> Packet { return PubRel{Id, Reason}; }},
        {0x70, [](std::uint16_t Id, std::uint8_t Reason) -> Packet { return PubComp{Id, Reason}; }},
    };
    for (const auto &[First, Make] : Cases)
    {
        EXPECT_EQ(d311(B({First, 2, 0x12, 0x34}), 64), ok(Make(0x1234, 0))) << First;
        // nothing may follow the packet id in 3.1.1
        EXPECT_TRUE(isMalformed(d311(B({First, 3, 0x12, 0x34, 0}), 64))) << First;
        // missing or truncated packet id
        EXPECT_TRUE(isMalformed(d311(B({First, 0}), 64)));
        EXPECT_TRUE(isMalformed(d311(B({First, 1, 0x12}), 64)));
    }
}

TEST(Codec, AckPacketsHaveFixedHeaderFlags)
{
    // PUBACK, PUBREC, PUBCOMP need flags 0, PUBREL needs 0b0010
    for (const auto &[Kind, Required] : {std::pair{4, 0}, std::pair{5, 0}, std::pair{6, 0b0010}, std::pair{7, 0}})
    {
        for (int Flags = 0; Flags < 16; ++Flags)
        {
            for (const auto Version : {V311, V5})
            {
                const auto Result = dv(B({Kind << 4 | Flags, 2, 0, 1}), 64, Version);
                if (Flags == Required)
                    EXPECT_TRUE(isPacket(Result)) << Kind << " " << Flags;
                else
                    EXPECT_TRUE(isMalformed(Result)) << Kind << " " << Flags;
            }
        }
    }
}

TEST(Codec, AckPacketsDecodeInV5WithAndWithoutReasonAndProperties)
{
    // packet id only: success; with reason code; with reason code and empty properties; with a reason string property
    // (0x1F "x") and a user property
    const std::vector<std::pair<WireBytes, int>> Cases = {
        {B({0x50, 2, 0, 5}), 0x00},
        {B({0x50, 3, 0, 5, 0x00}), 0x00},
        {B({0x50, 3, 0, 5, 0x97}), 0x97},
        {B({0x50, 4, 0, 5, 0x91, 0}), 0x91},
        {B({0x50, 15, 0, 5, 0x92, 11, 0x1F, 0, 1, 'x', 0x26, 0, 1, 'k', 0, 1, 'v'}), 0x92},
    };
    for (const auto &[Raw, Reason] : Cases)
        EXPECT_EQ(d5(Raw, 64), ok(PubRec{5, static_cast<std::uint8_t>(Reason)}));
    EXPECT_EQ(d5(B({0x62, 3, 0, 5, 0x92}), 64), ok(PubRel{5, PubackReason::PacketIdentifierNotFound}));
    EXPECT_EQ(d5(B({0x40, 3, 0, 5, 0x10}), 64), ok(PubAck{5, 0x10}));
    EXPECT_EQ(d5(B({0x70, 2, 0, 5}), 64), ok(PubComp{5, 0}));
    // property length behind the packet, and data after the properties
    EXPECT_TRUE(isMalformed(d5(B({0x40, 4, 0, 5, 0, 9}), 64)));
    EXPECT_TRUE(isMalformed(d5(B({0x40, 5, 0, 5, 0, 0, 0}), 64)));
}

TEST(Codec, AckEncodingBytes)
{
    const std::vector<std::pair<int, AckEncoder>> Encoders = {
        {0x40, encodePuback}, {0x50, encodePubrec}, {0x62, encodePubrel}, {0x70, encodePubcomp}};
    for (const auto &[First, Encode] : Encoders)
    {
        // 3.1.1 ignores the reason
        EXPECT_EQ(Encode(V311, 0x0102, 0), B({First, 2, 1, 2}));
        EXPECT_EQ(Encode(V311, 0x0102, 0x97), B({First, 2, 1, 2}));
        // MQTT 5: success needs no reason code, others append it without a property length
        EXPECT_EQ(Encode(V5, 0x0102, 0), B({First, 2, 1, 2}));
        EXPECT_EQ(Encode(V5, 0x0102, 0x97), B({First, 3, 1, 2, 0x97}));
        // what is written can be read back
        for (const auto Version : {V311, V5})
        {
            const std::uint8_t Reason = Version == V5 ? 0x91 : 0;
            auto Buffer = ByteBuffer(Encode(Version, 77, Reason));
            const auto R = decode(Buffer, 64, Version);
            const Packet *P = packetOf(R);
            ASSERT_NE(P, nullptr);
            std::pair<std::uint16_t, std::uint8_t> Got{0, 0xFF};
            std::visit(
                [&](const auto &Value)
                {
                    using T = std::decay_t<decltype(Value)>;
                    if constexpr (std::is_same_v<T, PubAck> || std::is_same_v<T, PubRec> || std::is_same_v<T, PubRel> ||
                                  std::is_same_v<T, PubComp>)
                        Got = {Value.PacketId, Value.Reason};
                    else
                        ADD_FAILURE() << "not an acknowledgement";
                },
                *P);
            EXPECT_EQ(Got, (std::pair<std::uint16_t, std::uint8_t>{77, Reason}));
        }
    }
    EXPECT_EQ(PubackReason::Success, 0);
    EXPECT_EQ(SubackCode::GrantedQos1, 1);
    EXPECT_EQ(SubackCode::GrantedQos2, 2);
}

TEST(Codec, SubscribeQosInBothVersions)
{
    const std::vector<std::pair<int, QoS>> Cases = {{0, QoS::AtMostOnce}, {1, QoS::AtLeastOnce}, {2, QoS::ExactlyOnce}};
    for (const auto &[Bits, Qos] : Cases)
    {
        auto R = d311(B({0x82, 6, 0, 1, 0, 1, 'a', Bits}), 64);
        const auto *S = as<Subscribe>(R);
        ASSERT_NE(S, nullptr) << "3.1.1 " << Bits;
        EXPECT_EQ(S->Entries[0].Qos, Qos);
        // MQTT 5 with No Local, retain as published and retain handling 2 set
        const int Options = Bits | 0b100 | 0b1000 | 0b10'0000;
        R = d5(B({0x82, 7, 0, 1, 0, 0, 1, 'a', Options}), 64);
        S = as<Subscribe>(R);
        ASSERT_NE(S, nullptr) << "v5 " << Bits;
        EXPECT_EQ(S->Entries[0].Qos, Qos);
        EXPECT_TRUE(S->Entries[0].NoLocal);
    }
}

TEST(Codec, ConnectSessionExpiryAndReceiveMaximum)
{
    // defaults
    auto C = decodeConnect5({});
    EXPECT_EQ(connectOrFail(C).SessionExpiry, 0u);
    EXPECT_EQ(connectOrFail(C).ReceiveMaximum, 65'535);
    const auto R = d311(connectBytes("c", 1), 64);
    const auto *C311 = as<Connect>(R);
    ASSERT_NE(C311, nullptr);
    EXPECT_EQ(C311->SessionExpiry, 0u);
    EXPECT_EQ(C311->ReceiveMaximum, 65'535);
    // values, also behind other properties and in any order
    C = decodeConnect5(B({0x11, 0, 0, 0x0E, 0x10, 0x21, 0x01, 0x00}));
    EXPECT_EQ(connectOrFail(C).SessionExpiry, 3600u);
    EXPECT_EQ(connectOrFail(C).ReceiveMaximum, 256);
    const auto Props = B({0x26, 0, 1, 'k', 0, 1, 'v', 0x21, 0, 5, 0x27, 0, 0, 1, 0, 0x11, 0xFF, 0xFF, 0xFF, 0xFF});
    C = decodeConnect5(Props);
    EXPECT_EQ(connectOrFail(C).SessionExpiry, std::numeric_limits<std::uint32_t>::max());
    EXPECT_EQ(connectOrFail(C).ReceiveMaximum, 5);
    C = decodeConnect5(B({0x21, 0xFF, 0xFF}));
    EXPECT_EQ(connectOrFail(C).SessionExpiry, 0u);
    EXPECT_EQ(connectOrFail(C).ReceiveMaximum, 65'535);
}

TEST(Codec, ConnectDuplicateOrInvalidPropertiesAreErrors)
{
    const std::vector<WireBytes> Duplicates = {
        B({0x11, 0, 0, 0, 1, 0x11, 0, 0, 0, 2}),
        B({0x21, 0, 1, 0x21, 0, 2}),
        B({0x21, 0, 1, 0x11, 0, 0, 0, 0, 0x21, 0, 1}),
        // receive maximum 0
        B({0x21, 0, 0}),
    };
    for (const auto &Props : Duplicates)
        EXPECT_TRUE(connectError(decodeConnect5(Props), DecodeErrorKind::ProtocolError));
    // unknown property id, truncated values, string running over the block
    const std::vector<WireBytes> Broken = {
        B({0x7F, 0}), B({0x00, 0}), B({0x11, 0, 0, 0}), B({0x21, 0}), B({0x03, 0, 5, 'x'}), B({0x26, 0, 1, 'k'}),
        B({0x0B, 0x80}),
    };
    for (const auto &Props : Broken)
        EXPECT_TRUE(connectError(decodeConnect5(Props), DecodeErrorKind::Malformed));
}

TEST(Codec, ConnectDebugShowsSessionExpiryAndReceiveMaximum)
{
    const auto C = decodeConnect5(B({0x11, 0, 0, 0, 9, 0x21, 0, 3}));
    const std::string Text = describe(connectOrFail(C));
    EXPECT_NE(Text.find("session_expiry: 9"), std::string::npos) << Text;
    EXPECT_NE(Text.find("receive_maximum: 3"), std::string::npos) << Text;
}

TEST(Codec, DisconnectSessionExpiry)
{
    const auto Expiry = [](const WireBytes &Raw, ProtocolVersion Version) -> std::optional<std::uint32_t>
    {
        const auto R = dv(Raw, 64, Version);
        const auto *D = as<Disconnect>(R);
        EXPECT_NE(D, nullptr);
        return D ? D->SessionExpiry : std::nullopt;
    };
    // reason code 0, properties: session expiry 120
    EXPECT_EQ(Expiry(B({0xE0, 7, 0x00, 5, 0x11, 0, 0, 0, 120}), V5), std::optional<std::uint32_t>(120));
    // with a reason string before it; an explicit 0 is not the same as absent
    EXPECT_EQ(Expiry(B({0xE0, 11, 0x04, 9, 0x1F, 0, 1, 'x', 0x11, 0, 0, 0, 0}), V5), std::optional<std::uint32_t>(0));
    // absent: no body, reason only, empty properties, other properties
    const std::vector<WireBytes> Absent = {B({0xE0, 0}), B({0xE0, 1, 0x04}), B({0xE0, 2, 0x04, 0}),
                                       B({0xE0, 6, 0x04, 4, 0x1F, 0, 1, 'x'})};
    for (const auto &Raw : Absent)
        EXPECT_EQ(Expiry(Raw, V5), std::nullopt);
    // 3.1.1 has no body and always reports None
    EXPECT_EQ(Expiry(B({0xE0, 0}), V311), std::nullopt);
    // duplicate and unknown properties
    EXPECT_TRUE(isProtocolError(d5(B({0xE0, 12, 0, 10, 0x11, 0, 0, 0, 1, 0x11, 0, 0, 0, 2}), 64)));
    EXPECT_TRUE(isMalformed(d5(B({0xE0, 4, 0, 2, 0x7F, 0}), 64)));
}

TEST(Codec, PropertyWalkerKnowsEveryWireType)
{
    // byte properties
    for (const int Id : {0x01, 0x17, 0x19, 0x24, 0x25, 0x28, 0x29, 0x2A})
    {
        EXPECT_EQ(walk(B({Id, 0xAB})), (Seen{{Id, 0xAB}})) << Id;
        EXPECT_THROW(walk(B({Id})), DecodeError) << Id;
    }
    // two byte
    for (const int Id : {0x13, 0x21, 0x22, 0x23})
    {
        EXPECT_EQ(walk(B({Id, 0x01, 0x02})), (Seen{{Id, 0x0102}})) << Id;
        EXPECT_THROW(walk(B({Id, 1})), DecodeError) << Id;
    }
    // four byte
    for (const int Id : {0x02, 0x11, 0x18, 0x27})
    {
        EXPECT_EQ(walk(B({Id, 1, 2, 3, 4})), (Seen{{Id, 0x0102'0304}})) << Id;
        EXPECT_THROW(walk(B({Id, 1, 2, 3})), DecodeError) << Id;
    }
    // variable byte integer
    EXPECT_EQ(walk(B({0x0B, 0x80, 0x01})), (Seen{{0x0B, 128}}));
    EXPECT_THROW(walk(B({0x0B, 0x80})), DecodeError);
    // strings and binary data are skipped, not reported
    for (const int Id : {0x03, 0x08, 0x09, 0x12, 0x15, 0x16, 0x1A, 0x1C, 0x1F})
    {
        EXPECT_EQ(walk(B({Id, 0, 2, 'h', 'i'})), Seen{}) << Id;
        EXPECT_EQ(walk(B({Id, 0, 0})), Seen{}) << Id;
        EXPECT_THROW(walk(B({Id, 0, 3, 'h', 'i'})), DecodeError) << Id;
        EXPECT_THROW(walk(B({Id, 0})), DecodeError) << Id;
    }
    // string pair
    EXPECT_EQ(walk(B({0x26, 0, 1, 'k', 0, 2, 'v', 'v'})), Seen{});
    EXPECT_THROW(walk(B({0x26, 0, 1, 'k'})), DecodeError);
    EXPECT_THROW(walk(B({0x26, 0, 1, 'k', 0, 2, 'v'})), DecodeError);
}

TEST(Codec, PropertyWalkerHandlesMixedBlocksAndErrors)
{
    // empty block
    EXPECT_EQ(walk({}), Seen{});
    // several properties of different types, in order, user property in the middle
    const auto Content = B({0x01, 1, 0x26, 0, 1, 'k', 0, 1, 'v', 0x21, 0, 9, 0x02, 0, 0, 1, 0, 0x03, 0, 1, 'x'});
    EXPECT_EQ(walk(Content), (Seen{{0x01, 1}, {0x21, 9}, {0x02, 256}}));
    // unknown ids, including 0 and ids between the known ones
    for (const int Id : {0x00, 0x04, 0x05, 0x0A, 0x0C, 0x14, 0x1B, 0x2B, 0x80, 0xFF})
    {
        try
        {
            walk(B({Id, 0, 0}));
            ADD_FAILURE() << "id " << Id << " should be rejected";
        }
        catch (const DecodeError &E)
        {
            EXPECT_EQ(E.Kind, DecodeErrorKind::Malformed) << Id;
        }
    }
    // block longer than the data
    const auto Short = B({5, 0x01, 1});
    ByteReader R1(Short);
    EXPECT_THROW(R1.readProperties([](std::uint8_t, std::uint32_t) {}), DecodeError);
    // a value may not run into the bytes behind the block
    const auto Over = B({2, 0x11, 0, 0, 0, 1});
    ByteReader R2(Over);
    EXPECT_THROW(R2.readProperties([](std::uint8_t, std::uint32_t) {}), DecodeError);
    // errors of the callback are passed on
    const auto One = B({2, 0x01, 1});
    ByteReader R3(One);
    try
    {
        R3.readProperties([](std::uint8_t, std::uint32_t) { throw DecodeError::protocolError("stop"); });
        ADD_FAILURE() << "the callback error was swallowed";
    }
    catch (const DecodeError &E)
    {
        EXPECT_EQ(E, DecodeError::protocolError("stop"));
    }
}

TEST(Codec, NewReasonCodeConstants)
{
    EXPECT_EQ(DisconnectReason::SessionTakenOver, 0x8E);
    EXPECT_EQ(DisconnectReason::ReceiveMaximumExceeded, 0x93);
    EXPECT_EQ(PubackReason::PacketIdentifierInUse, 0x91);
    EXPECT_EQ(PubackReason::PacketIdentifierNotFound, 0x92);
    EXPECT_EQ(PubackReason::QuotaExceeded, 0x97);
}

TEST(Codec, ReviewFixes)
{
    // encodePublish never sets DUP at QoS 0
    WireBytes Out;
    encodePublish(V311, Out, "a", text("x"), QoS::AtMostOnce, 0, true);
    EXPECT_EQ(Out[0], 0x30);

    // DISCONNECT: data after the property block is malformed
    EXPECT_TRUE(isMalformed(d5(B({0xE0, 3, 0, 0, 0xFF}), 64)));

    // string properties must be UTF-8, binary ones need not
    for (const int Id : {0x03, 0x08, 0x12, 0x15, 0x1A, 0x1C, 0x1F})
    {
        try
        {
            walk(B({Id, 0, 1, 0xFF}));
            ADD_FAILURE() << "id " << Id << " accepted invalid UTF-8";
        }
        catch (const DecodeError &E)
        {
            EXPECT_EQ(E.Kind, DecodeErrorKind::Malformed) << Id;
        }
    }
    for (const int Id : {0x09, 0x16})
        EXPECT_EQ(walk(B({Id, 0, 1, 0xFF})), Seen{}) << Id;
    EXPECT_THROW(walk(B({0x26, 0, 1, 0xFF, 0, 1, 'v'})), DecodeError);
    EXPECT_THROW(walk(B({0x26, 0, 1, 'k', 0, 1, 0xFF})), DecodeError);

    // acknowledgements with packet id 0
    for (const int First : {0x40, 0x50, 0x62, 0x70})
    {
        for (const auto Version : {V311, V5})
            EXPECT_TRUE(isMalformed(dv(B({First, 2, 0, 0}), 64, Version)));
    }

    // v5 QoS 1 PUBLISH truncated after the packet id
    EXPECT_TRUE(isMalformed(d5(B({0x32, 5, 0, 1, 'a', 0, 1}), 64)));

    // Maximum Packet Size
    auto C = decodeConnect5({});
    EXPECT_EQ(connectOrFail(C).MaximumPacketSize, std::nullopt);
    C = decodeConnect5(B({0x27, 0, 0, 4, 0}));
    EXPECT_EQ(connectOrFail(C).MaximumPacketSize, std::optional<std::uint32_t>(1024));
    EXPECT_TRUE(connectError(decodeConnect5(B({0x27, 0, 0, 0, 0})), DecodeErrorKind::ProtocolError));
    EXPECT_TRUE(connectError(decodeConnect5(B({0x27, 0, 0, 0, 1, 0x27, 0, 0, 0, 2})), DecodeErrorKind::ProtocolError));
    const std::string Text = describe(connectOrFail(C));
    EXPECT_NE(Text.find("maximum_packet_size: Some(1024)"), std::string::npos) << Text;
    const auto R = d311(connectBytes("c", 1), 64);
    const auto *C311 = as<Connect>(R);
    ASSERT_NE(C311, nullptr);
    EXPECT_EQ(C311->MaximumPacketSize, std::nullopt);
}

// ---- additions of the C++ port (no Rust counterpart) ----

TEST(Codec, StringsAreValidatedAsStrictUtf8)
{
    // valid multi byte sequences: 2, 3 and 4 byte characters
    EXPECT_TRUE(isPacket(d311(B({0x30, 11, 0, 9, 0xC3, 0xA4, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80}), 64)));
    // overlong, surrogate, above U+10FFFF, truncated sequence, stray continuation byte
    const std::vector<WireBytes> Invalid = {B({0xC0, 0x80}), B({0xED, 0xA0, 0x80}), B({0xF4, 0x90, 0x80, 0x80}),
                                        B({0xE2, 0x82}), B({0x80}), B({0xE0, 0x80, 0x80}), B({0xF0, 0x80, 0x80, 0x80})};
    for (const auto &Topic : Invalid)
    {
        const auto Raw = cat(B({0x30, static_cast<int>(Topic.size()) + 2, 0, static_cast<int>(Topic.size())}), Topic);
        EXPECT_TRUE(isMalformed(d311(Raw, 64))) << Topic.size() << " bytes starting with " << int(Topic[0]);
    }
}

TEST(Codec, ByteBufferConsumesFromTheFront)
{
    ByteBuffer Buffer;
    Buffer.append(B({1, 2, 3}));
    Buffer.append(B({4}));
    EXPECT_EQ(Buffer.size(), 4u);
    Buffer.consume(2);
    EXPECT_EQ(Buffer.size(), 2u);
    EXPECT_EQ(Buffer[0], 3);
    EXPECT_EQ(Buffer.view().size(), 2u);
    Buffer.consume(100);
    EXPECT_TRUE(Buffer.empty());
}
