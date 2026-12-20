#pragma once

// Helpers of the broker tests that talk to a real Broker over sockets: hand written MQTT packets (independent of the
// broker's own codec, port of DTServerRust/tests/common/mod.rs) and a raw client over plain TCP or TLS that pins bytes.
// The Paho based clients are in PahoSupport.h.

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/write.hpp>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <functional>
#include <span>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Broker/Broker.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    using Buf = std::vector<std::uint8_t>;
    using namespace std::chrono_literals;

    inline constexpr std::chrono::milliseconds Wait{5000};
    inline constexpr std::chrono::milliseconds Short{400};

    // --- starting a broker ---

    inline std::unique_ptr<Broker> startBroker(BrokerLimits Limits = {}, ProtocolMode Mode = ProtocolMode::V311)
    {
        BrokerOptions Options;
        Options.Limits = Limits;
        Options.Protocol = Mode;
        return Broker::start(0, std::move(Options));
    }

    inline std::unique_ptr<Broker> startBroker(BrokerOptions Options)
    {
        return Broker::start(0, std::move(Options));
    }

    /** Waits until the broker counts `Expected` connections. */
    inline void waitForConnections(const Broker &Server, std::size_t Expected)
    {
        for (int I = 0; I < 100; ++I)
        {
            if (Server.connectionCount() == Expected)
                return;
            std::this_thread::sleep_for(50ms);
        }
        FAIL() << "expected " << Expected << " connections, broker counts " << Server.connectionCount();
    }

    /** Polls until `Condition` holds (at most about 5 seconds). */
    template <typename Condition>
    inline bool eventually(Condition Check, std::chrono::milliseconds Limit = Wait)
    {
        const auto Until = std::chrono::steady_clock::now() + Limit;
        while (std::chrono::steady_clock::now() < Until)
        {
            if (Check())
                return true;
            std::this_thread::sleep_for(10ms);
        }
        return Check();
    }

    // --- small helpers ---

    inline BrokerLimits limitsOf(const std::function<void(BrokerLimits &)> &Change)
    {
        BrokerLimits Result;
        Change(Result);
        return Result;
    }

    inline std::string asText(const Buf &Bytes)
    {
        return std::string(Bytes.begin(), Bytes.end());
    }

    inline HubSubscription hubSubscribe(const Hub &Bus, std::string_view Filter, std::size_t Capacity)
    {
        SubscribeResult Result = Bus.subscribe(Filter, Capacity);
        if (!Result)
            throw std::runtime_error("hub subscribe failed");
        return std::move(*Result.Subscription);
    }

    inline Message hubReceive(HubSubscription &Subscription)
    {
        Message Item;
        if (Subscription.recv(Item, Wait) != HubChannel::RecvStatus::Message)
            throw std::runtime_error("no hub message");
        return Item;
    }

    inline std::optional<HubError> hubPublish(const Hub &Bus, std::string_view Topic, std::string_view Payload)
    {
        return Bus.publish(Topic, Bytes(Payload));
    }

    /** An Authenticator for tests: the verdict comes from a function, every call is counted. */
    class FakeAuthenticator final : public Authenticator
    {
    public:
        using Decide = std::function<AuthOutcome(std::string_view Username, std::span<const std::uint8_t> Password,
                                                 std::chrono::steady_clock::time_point Deadline)>;

        explicit FakeAuthenticator(Decide Rule = [](auto, auto, auto) { return AuthOutcome::accepted(); }) : Rule(std::move(Rule)) {}

        AuthOutcome check(std::string_view Username, std::span<const std::uint8_t> Password,
                          std::chrono::steady_clock::time_point Deadline) override
        {
            Calls.fetch_add(1);
            return Rule(Username, Password, Deadline);
        }

        std::atomic<std::size_t> Calls{0};

    private:
        Decide Rule;
    };

    // --- raw packets ---

    inline Buf varint(std::size_t Value)
    {
        Buf Out;
        for (;;)
        {
            auto Byte = static_cast<std::uint8_t>(Value % 128);
            Value /= 128;
            if (Value > 0)
                Byte |= 0x80;
            Out.push_back(Byte);
            if (Value == 0)
                return Out;
        }
    }

    inline void append(Buf &Out, const Buf &More)
    {
        Out.insert(Out.end(), More.begin(), More.end());
    }

    inline void append(Buf &Out, std::string_view Text)
    {
        Out.insert(Out.end(), Text.begin(), Text.end());
    }

    inline Buf packet(std::uint8_t First, const Buf &Body)
    {
        Buf Out{First};
        append(Out, varint(Body.size()));
        append(Out, Body);
        return Out;
    }

    inline Buf be16(std::uint16_t Value)
    {
        return {static_cast<std::uint8_t>(Value >> 8), static_cast<std::uint8_t>(Value & 0xFF)};
    }

    inline Buf be32(std::uint32_t Value)
    {
        return {static_cast<std::uint8_t>(Value >> 24), static_cast<std::uint8_t>((Value >> 16) & 0xFF),
                static_cast<std::uint8_t>((Value >> 8) & 0xFF), static_cast<std::uint8_t>(Value & 0xFF)};
    }

    /** A UTF-8 string with its two byte length. */
    inline Buf stringBytes(std::string_view Text)
    {
        Buf Out = be16(static_cast<std::uint16_t>(Text.size()));
        append(Out, Text);
        return Out;
    }

    inline Buf bytesOf(std::string_view Text)
    {
        return Buf(Text.begin(), Text.end());
    }

    /** CONNECT with arbitrary connect flags and extra payload bytes (will, user name, password). Protocol level 4. */
    inline Buf connectRaw(std::uint8_t Flags, std::uint16_t KeepAlive, std::string_view ClientId, const Buf &Tail = {})
    {
        Buf Body = stringBytes("MQTT");
        Body.push_back(4);
        Body.push_back(Flags);
        append(Body, be16(KeepAlive));
        append(Body, stringBytes(ClientId));
        append(Body, Tail);
        return packet(0x10, Body);
    }

    /** MQTT 3.1.1 CONNECT with clean session and keep alive 30. */
    inline Buf connectPacket(std::string_view ClientId)
    {
        return connectRaw(0b10, 30, ClientId);
    }

    inline Buf connectKeepAlive(std::string_view ClientId, std::uint16_t KeepAlive)
    {
        return connectRaw(0b10, KeepAlive, ClientId);
    }

    inline Buf connectSession(std::string_view ClientId, bool Clean)
    {
        return connectRaw(Clean ? 0b10 : 0, 30, ClientId);
    }

    /** CONNECT (3.1.1) with user name and password, clean session, keep alive 30. */
    inline Buf connectCredentials(std::string_view ClientId, std::string_view User, const Buf &Password)
    {
        Buf Tail = stringBytes(User);
        append(Tail, be16(static_cast<std::uint16_t>(Password.size())));
        append(Tail, Password);
        return connectRaw(0b1100'0010, 30, ClientId, Tail);
    }

    /** SUBSCRIBE for the filters, each with requested QoS 0. */
    inline Buf subscribePacket(std::uint16_t PacketId, const std::vector<std::string> &Filters)
    {
        Buf Body = be16(PacketId);
        for (const std::string &Filter : Filters)
        {
            append(Body, stringBytes(Filter));
            Body.push_back(0);
        }
        return packet(0x82, Body);
    }

    inline Buf subscribeQos(std::uint16_t PacketId, const std::vector<std::pair<std::string, std::uint8_t>> &Filters)
    {
        Buf Body = be16(PacketId);
        for (const auto &[Filter, Qos] : Filters)
        {
            append(Body, stringBytes(Filter));
            Body.push_back(Qos);
        }
        return packet(0x82, Body);
    }

    inline Buf unsubscribePacket(std::uint16_t PacketId, const std::vector<std::string> &Filters)
    {
        Buf Body = be16(PacketId);
        for (const std::string &Filter : Filters)
            append(Body, stringBytes(Filter));
        return packet(0xA2, Body);
    }

    inline Buf publishPacket(std::string_view Topic, const Buf &Payload)
    {
        Buf Body = stringBytes(Topic);
        append(Body, Payload);
        return packet(0x30, Body);
    }

    inline Buf publishPacket(std::string_view Topic, std::string_view Payload)
    {
        return publishPacket(Topic, bytesOf(Payload));
    }

    /** QoS 1 PUBLISH with packet identifier 1. */
    inline Buf publishQos1(std::string_view Topic, std::string_view Payload)
    {
        Buf Body = stringBytes(Topic);
        append(Body, Buf{0, 1});
        append(Body, Payload);
        return packet(0x32, Body);
    }

    /** PUBLISH (3.1.1) with QoS 1 or 2, the packet identifier and the DUP flag. */
    inline Buf publishWithId(std::string_view Topic, std::string_view Payload, std::uint8_t Qos, std::uint16_t PacketId,
                             bool Dup = false)
    {
        Buf Body = stringBytes(Topic);
        append(Body, be16(PacketId));
        append(Body, Payload);
        return packet(static_cast<std::uint8_t>(0x30 | (Dup ? 8 : 0) | (Qos << 1)), Body);
    }

    /** PUBLISH (MQTT 5, empty properties) with QoS 1 or 2. */
    inline Buf publish5WithId(std::string_view Topic, std::string_view Payload, std::uint8_t Qos, std::uint16_t PacketId)
    {
        Buf Body = stringBytes(Topic);
        append(Body, be16(PacketId));
        Body.push_back(0);
        append(Body, Payload);
        return packet(static_cast<std::uint8_t>(0x30 | (Qos << 1)), Body);
    }

    inline constexpr std::uint8_t PubackFirst = 0x40;
    inline constexpr std::uint8_t PubrecFirst = 0x50;
    inline constexpr std::uint8_t PubrelFirst = 0x62;
    inline constexpr std::uint8_t PubcompFirst = 0x70;

    /** PUBACK, PUBREC, PUBREL or PUBCOMP (`First` is the whole first byte) without reason code. */
    inline Buf ack(std::uint8_t First, std::uint16_t PacketId)
    {
        return packet(First, be16(PacketId));
    }

    /** The same with an MQTT 5 reason code. */
    inline Buf ack5(std::uint8_t First, std::uint16_t PacketId, std::uint8_t Reason)
    {
        Buf Body = be16(PacketId);
        Body.push_back(Reason);
        return packet(First, Body);
    }

    inline Buf pingreq()
    {
        return {0xC0, 0};
    }

    /** MQTT 5 CONNECT with arbitrary flags, CONNECT property bytes (without their length) and keep alive. */
    inline Buf connect5Raw(std::uint8_t Flags, std::uint16_t KeepAlive, const Buf &Props, std::string_view ClientId)
    {
        Buf Body = stringBytes("MQTT");
        Body.push_back(5);
        Body.push_back(Flags);
        append(Body, be16(KeepAlive));
        append(Body, varint(Props.size()));
        append(Body, Props);
        append(Body, stringBytes(ClientId));
        return packet(0x10, Body);
    }

    /** MQTT 5 CONNECT with clean start and keep alive 30. */
    inline Buf connect5(std::string_view ClientId)
    {
        return connect5Raw(0b10, 30, {}, ClientId);
    }

    /** MQTT 5 CONNECT with the given flags, a Session Expiry Interval and extra property bytes. */
    inline Buf connect5Session(std::string_view ClientId, bool Clean, std::uint32_t Expiry, const Buf &ExtraProps = {})
    {
        Buf Props{0x11};
        append(Props, be32(Expiry));
        append(Props, ExtraProps);
        return connect5Raw(Clean ? 0b10 : 0, 30, Props, ClientId);
    }

    /** MQTT 5 SUBSCRIBE; each filter comes with its subscription options byte. */
    inline Buf subscribe5Packet(std::uint16_t PacketId, const std::vector<std::pair<std::string, std::uint8_t>> &Filters)
    {
        Buf Body = be16(PacketId);
        Body.push_back(0);
        for (const auto &[Filter, Options] : Filters)
        {
            append(Body, stringBytes(Filter));
            Body.push_back(Options);
        }
        return packet(0x82, Body);
    }

    inline Buf unsubscribe5Packet(std::uint16_t PacketId, const std::vector<std::string> &Filters)
    {
        Buf Body = be16(PacketId);
        Body.push_back(0);
        for (const std::string &Filter : Filters)
            append(Body, stringBytes(Filter));
        return packet(0xA2, Body);
    }

    /** MQTT 5 PUBLISH (QoS 0) with the given property bytes (without their length). */
    inline Buf publish5Packet(std::string_view Topic, const Buf &Props, std::string_view Payload)
    {
        Buf Body = stringBytes(Topic);
        append(Body, varint(Props.size()));
        append(Body, Props);
        append(Body, Payload);
        return packet(0x30, Body);
    }

    // --- raw connection ---

    /** A PUBLISH as the broker sent it. */
    struct Received
    {
        std::string Topic;
        Buf Payload;
        std::uint8_t Qos = 0;
        bool Dup = false;
        std::uint16_t PacketId = 0;
    };

    /** What a read of a packet found. */
    struct PacketRead
    {
        enum class Kind
        {
            Packet,
            /** The peer closed the connection (or it was reset). */
            Closed,
            Timeout
        };

        Kind Result = Kind::Timeout;
        std::uint8_t First = 0;
        Buf Body;

        bool isPacket() const { return Result == Kind::Packet; }
        bool closed() const { return Result == Kind::Closed; }
        bool timedOut() const { return Result == Kind::Timeout; }
    };

    /** A packet (first byte and body) for comparisons. */
    struct Expected
    {
        std::uint8_t First;
        Buf Body;
    };

    /**
     * A hand written MQTT client over plain TCP or TLS. Synchronous for the test, with timeouts. A read that times out
     * stays pending, so no byte is ever lost between two reads.
     */
    class RawClient
    {
    public:
        /** Opens a TCP connection to the broker on 127.0.0.1. */
        static RawClient open(std::uint16_t Port)
        {
            RawClient Client;
            Client.Core->Plain.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), Port));
            Client.Core->Plain.set_option(boost::asio::ip::tcp::no_delay(true));
            return Client;
        }

        /**
         * Opens a TCP connection and runs the TLS handshake. With a `HostName` it is sent as SNI and checked against the
         * certificate. `ReceiveBuffer` (if not 0) is the size of the receive buffer of the socket, set before connecting.
         */
        static RawClient openTls(std::uint16_t Port, boost::asio::ssl::context &Context, boost::system::error_code &Ec,
                                 const std::string &HostName = {}, int ReceiveBuffer = 0)
        {
            RawClient Client;
            if (ReceiveBuffer > 0)
            {
                Client.Core->Plain.open(boost::asio::ip::tcp::v4());
                Client.Core->Plain.set_option(boost::asio::socket_base::receive_buffer_size(ReceiveBuffer));
            }
            Client.Core->Plain.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), Port));
            Client.Core->Secure = std::make_unique<boost::asio::ssl::stream<boost::asio::ip::tcp::socket>>(
                std::move(Client.Core->Plain), Context);
            if (!HostName.empty())
            {
                SSL_set_tlsext_host_name(Client.Core->Secure->native_handle(), HostName.c_str());
                SSL_set1_host(Client.Core->Secure->native_handle(), HostName.c_str());
            }
            Client.Core->Secure->handshake(boost::asio::ssl::stream_base::client, Ec);
            return Client;
        }

        /** The TLS session (certificates the server sent, protocol version); null for a plain connection. */
        SSL *sslHandle() { return Core->Secure ? Core->Secure->native_handle() : nullptr; }

        /** Opens a connection and completes the CONNECT / CONNACK handshake of MQTT 3.1.1. */
        static RawClient connected(std::uint16_t Port, std::string_view ClientId)
        {
            RawClient Client = open(Port);
            Client.send(connectPacket(ClientId));
            Client.expectConnack({0x00, 0x00});
            return Client;
        }

        static RawClient connectedKeepAlive(std::uint16_t Port, std::string_view ClientId, std::uint16_t KeepAlive)
        {
            return connectedWith(Port, connectKeepAlive(ClientId, KeepAlive)).first;
        }

        /** MQTT 5 CONNECT / CONNACK; returns the body of the CONNACK. */
        static std::pair<RawClient, Buf> connected5(std::uint16_t Port, std::string_view ClientId)
        {
            RawClient Client = open(Port);
            Client.send(connect5(ClientId));
            PacketRead Read = Client.readPacket();
            if (!Read.isPacket() || Read.First != 0x20 || Read.Body.size() < 2 || Read.Body[0] != 0 || Read.Body[1] != 0)
                throw std::runtime_error("expected an accepting MQTT 5 CONNACK");
            return {std::move(Client), std::move(Read.Body)};
        }

        /** Sends `Connect` and returns the connection with the body of the CONNACK (return code must be 0). */
        static std::pair<RawClient, Buf> connectedWith(std::uint16_t Port, const Buf &Connect)
        {
            RawClient Client = open(Port);
            Client.send(Connect);
            PacketRead Read = Client.readPacket();
            if (!Read.isPacket() || Read.First != 0x20 || Read.Body.size() < 2)
                throw std::runtime_error("expected a CONNACK");
            if (Read.Body[1] != 0)
                throw std::runtime_error("CONNACK return code " + std::to_string(Read.Body[1]));
            return {std::move(Client), std::move(Read.Body)};
        }

        /** Connects (3.1.1) with the clean session flag; returns the connection and the session present flag. */
        static std::pair<RawClient, bool> connectedSession(std::uint16_t Port, std::string_view ClientId, bool Clean)
        {
            auto [Client, Body] = connectedWith(Port, connectSession(ClientId, Clean));
            if (Body.size() != 2)
                throw std::runtime_error("CONNACK of 3.1.1 has 2 bytes");
            return {std::move(Client), Body[0] == 1};
        }

        /** MQTT 5 connect with Session Expiry Interval; returns the connection and the CONNACK body. */
        static std::pair<RawClient, Buf> connected5Session(std::uint16_t Port, std::string_view ClientId, bool Clean,
                                                           std::uint32_t Expiry, const Buf &ExtraProps = {})
        {
            return connectedWith(Port, connect5Session(ClientId, Clean, Expiry, ExtraProps));
        }

        RawClient(RawClient &&) noexcept = default;
        RawClient &operator=(RawClient &&) noexcept = default;
        ~RawClient() { close(); }

        /** Closes the connection (no DISCONNECT). */
        void close()
        {
            if (!Core)
                return;
            boost::system::error_code Ec;
            socket().close(Ec);
            Core->Ctx.restart();
            Core->Ctx.poll();
        }

        /** Sends the bytes; throws if that fails. */
        void send(const Buf &Bytes)
        {
            if (!trySend(Bytes))
                throw std::runtime_error("write failed");
        }

        /** Sends the bytes; false if that fails. */
        bool trySend(const Buf &Bytes)
        {
            boost::system::error_code Ec;
            if (Core->Secure)
                boost::asio::write(*Core->Secure, boost::asio::buffer(Bytes), Ec);
            else
                boost::asio::write(Core->Plain, boost::asio::buffer(Bytes), Ec);
            return !Ec;
        }

        enum class WriteOutcome
        {
            Done,
            Failed,
            TimedOut
        };

        /** Sends the bytes, at most `Limit` long (a peer that does not read blocks the write). */
        WriteOutcome sendWithin(const Buf &Bytes, std::chrono::milliseconds Limit)
        {
            bool Finished = false;
            boost::system::error_code Result;
            auto Handler = [&](boost::system::error_code Ec, std::size_t) {
                Result = Ec;
                Finished = true;
            };
            if (Core->Secure)
                boost::asio::async_write(*Core->Secure, boost::asio::buffer(Bytes), Handler);
            else
                boost::asio::async_write(Core->Plain, boost::asio::buffer(Bytes), Handler);
            Core->Ctx.restart();
            const auto Until = std::chrono::steady_clock::now() + Limit;
            while (!Finished && std::chrono::steady_clock::now() < Until)
                Core->Ctx.run_one_for(Until - std::chrono::steady_clock::now());
            if (!Finished)
            {
                // the pending write cannot be taken back: the connection is useless afterwards
                boost::system::error_code Ec;
                socket().close(Ec);
                Core->Ctx.restart();
                Core->Ctx.run();
                return WriteOutcome::TimedOut;
            }
            return Result ? WriteOutcome::Failed : WriteOutcome::Done;
        }

        /** The next packet within `Limit`; Closed if the peer closed the connection. */
        PacketRead readPacketWithin(std::chrono::milliseconds Limit)
        {
            const auto Until = std::chrono::steady_clock::now() + Limit;
            for (;;)
            {
                if (auto Parsed = parseBuffered())
                    return *Parsed;
                if (Core->Closed)
                    return PacketRead{PacketRead::Kind::Closed, 0, {}};
                if (!waitForBytes(Until))
                    return PacketRead{PacketRead::Kind::Timeout, 0, {}};
            }
        }

        /** The next packet; throws if nothing arrives within `Wait`. Check `closed()` for a closed connection. */
        PacketRead readPacket()
        {
            PacketRead Read = readPacketWithin(Wait);
            if (Read.timedOut())
                throw std::runtime_error("timed out waiting for a packet");
            return Read;
        }

        /** Reads packets until the connection is closed. Returns the last packet seen. */
        std::optional<Expected> readUntilClosed()
        {
            std::optional<Expected> Last;
            for (;;)
            {
                PacketRead Read = readPacketWithin(Wait);
                if (Read.isPacket())
                    Last = Expected{Read.First, std::move(Read.Body)};
                else if (Read.closed())
                    return Last;
                else
                    throw std::runtime_error("connection was not closed in time");
            }
        }

        /** True if nothing arrives within `Limit` (a closed connection is not silent). */
        bool isSilentFor(std::chrono::milliseconds Limit)
        {
            return readPacketWithin(Limit).timedOut();
        }

        /** Reads the CONNACK and compares its body (the first two bytes if `Body` is shorter than the packet). */
        void expectConnack(const Buf &Body)
        {
            PacketRead Read = readPacket();
            if (!Read.isPacket() || Read.First != 0x20)
                throw std::runtime_error("expected a CONNACK");
            if (Read.Body != Body)
                throw std::runtime_error("unexpected CONNACK body");
        }

        /** Subscribes (QoS 0 per filter) and waits for the SUBACK. Returns its return codes. */
        Buf subscribe(std::uint16_t PacketId, const std::vector<std::string> &Filters)
        {
            send(subscribePacket(PacketId, Filters));
            PacketRead Read = readPacket();
            if (!Read.isPacket() || Read.First != 0x90 || Read.Body.size() < 2 || Read.Body[0] != (PacketId >> 8) ||
                Read.Body[1] != (PacketId & 0xFF))
                throw std::runtime_error("expected a SUBACK");
            return Buf(Read.Body.begin() + 2, Read.Body.end());
        }

        Buf subscribeQosCodes(std::uint16_t PacketId, const std::vector<std::pair<std::string, std::uint8_t>> &Filters)
        {
            send(subscribeQos(PacketId, Filters));
            PacketRead Read = readPacket();
            if (!Read.isPacket() || Read.First != 0x90 || Read.Body.size() < 2)
                throw std::runtime_error("expected a SUBACK");
            return Buf(Read.Body.begin() + 2, Read.Body.end());
        }

        /** MQTT 5 subscribe with the given option bytes; waits for the SUBACK and returns its reason codes. */
        Buf subscribe5(std::uint16_t PacketId, const std::vector<std::pair<std::string, std::uint8_t>> &Filters)
        {
            send(subscribe5Packet(PacketId, Filters));
            PacketRead Read = readPacket();
            if (!Read.isPacket() || Read.First != 0x90 || Read.Body.size() < 3 || Read.Body[2] != 0)
                throw std::runtime_error("expected a SUBACK with empty properties");
            return Buf(Read.Body.begin() + 3, Read.Body.end());
        }

        /** Reads a PUBLISH of any QoS. `WithProperties`: the packet has a property block (it must be empty). */
        Received readAnyPublish(bool WithProperties)
        {
            PacketRead Read = readPacket();
            if (!Read.isPacket() || (Read.First & 0xF0) != 0x30)
                throw std::runtime_error("expected a PUBLISH");
            Received Item;
            Item.Qos = (Read.First >> 1) & 3;
            Item.Dup = (Read.First & 0x08) != 0;
            const std::size_t TopicLen = (Read.Body[0] << 8) | Read.Body[1];
            Item.Topic.assign(Read.Body.begin() + 2, Read.Body.begin() + 2 + TopicLen);
            std::size_t At = 2 + TopicLen;
            if (Item.Qos > 0)
            {
                Item.PacketId = static_cast<std::uint16_t>((Read.Body[At] << 8) | Read.Body[At + 1]);
                At += 2;
            }
            if (WithProperties)
            {
                if (Read.Body[At] != 0)
                    throw std::runtime_error("the broker sends no PUBLISH properties");
                ++At;
            }
            Item.Payload.assign(Read.Body.begin() + At, Read.Body.end());
            return Item;
        }

        /** Reads a PUBLISH and returns topic and payload (3.1.1 QoS 0). */
        std::pair<std::string, Buf> readPublish()
        {
            Received Item = readAnyPublish(false);
            return {std::move(Item.Topic), std::move(Item.Payload)};
        }

        /** Reads an MQTT 5 PUBLISH (empty properties expected) and returns topic and payload. */
        std::pair<std::string, Buf> readPublish5()
        {
            Received Item = readAnyPublish(true);
            return {std::move(Item.Topic), std::move(Item.Payload)};
        }

        /** Reads an acknowledgement with the given first byte; the packet identifier and the reason code if present. */
        std::pair<std::uint16_t, std::optional<std::uint8_t>> readAck(std::uint8_t First)
        {
            PacketRead Read = readPacket();
            if (!Read.isPacket() || Read.First != First)
                throw std::runtime_error("unexpected packet instead of the acknowledgement");
            std::optional<std::uint8_t> Reason;
            if (Read.Body.size() > 2)
                Reason = Read.Body[2];
            return {static_cast<std::uint16_t>((Read.Body[0] << 8) | Read.Body[1]), Reason};
        }

        boost::asio::ip::tcp::socket::lowest_layer_type &socket()
        {
            return Core->Secure ? Core->Secure->lowest_layer() : Core->Plain.lowest_layer();
        }

        /** The local port of the connection. */
        std::uint16_t localPort() { return socket().local_endpoint().port(); }

    private:
        struct Impl
        {
            boost::asio::io_context Ctx;
            boost::asio::ip::tcp::socket Plain{Ctx};
            std::unique_ptr<boost::asio::ssl::stream<boost::asio::ip::tcp::socket>> Secure;
            Buf In;
            std::array<std::uint8_t, 65536> Chunk{};
            bool ReadActive = false;
            bool Closed = false;
        };

        RawClient() : Core(std::make_unique<Impl>()) {}

        /** Parses one packet from the bytes read so far. */
        std::optional<PacketRead> parseBuffered()
        {
            Buf &In = Core->In;
            if (In.empty())
                return std::nullopt;
            std::size_t Len = 0;
            unsigned Shift = 0;
            std::size_t At = 1;
            for (;;)
            {
                if (At >= In.size())
                    return std::nullopt;
                const std::uint8_t Byte = In[At++];
                Len |= static_cast<std::size_t>(Byte & 0x7F) << Shift;
                if ((Byte & 0x80) == 0)
                    break;
                Shift += 7;
            }
            if (In.size() < At + Len)
                return std::nullopt;
            PacketRead Read;
            Read.Result = PacketRead::Kind::Packet;
            Read.First = In[0];
            Read.Body.assign(In.begin() + static_cast<std::ptrdiff_t>(At), In.begin() + static_cast<std::ptrdiff_t>(At + Len));
            In.erase(In.begin(), In.begin() + static_cast<std::ptrdiff_t>(At + Len));
            return Read;
        }

        /** Waits for more bytes (or the end of the connection) until `Until`. False on timeout. */
        bool waitForBytes(std::chrono::steady_clock::time_point Until)
        {
            Impl &C = *Core;
            const std::size_t Before = C.In.size();
            if (!C.ReadActive && !C.Closed)
            {
                C.ReadActive = true;
                auto Handler = [&C](boost::system::error_code Ec, std::size_t N) {
                    C.ReadActive = false;
                    if (Ec)
                        C.Closed = true;
                    else
                        C.In.insert(C.In.end(), C.Chunk.begin(), C.Chunk.begin() + static_cast<std::ptrdiff_t>(N));
                };
                if (C.Secure)
                    C.Secure->async_read_some(boost::asio::buffer(C.Chunk), Handler);
                else
                    C.Plain.async_read_some(boost::asio::buffer(C.Chunk), Handler);
            }
            C.Ctx.restart();
            while (C.In.size() == Before && !C.Closed)
            {
                const auto Now = std::chrono::steady_clock::now();
                if (Now >= Until)
                    return false;
                C.Ctx.run_one_for(Until - Now);
                C.Ctx.restart();
            }
            return true;
        }

        std::unique_ptr<Impl> Core;
    };
}
