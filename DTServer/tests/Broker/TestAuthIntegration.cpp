// Login at the broker: the credentials of the CONNECT are checked by an Authenticator before the connection is accepted.
// A fake authenticator stands in for the SysML backend. Port of DTServerRust/tests/auth_integration.rs.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "Broker/IntegrationSupport.h"
#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    namespace
    {
        /**
         * Decides by user name: `good` with password `secret` is accepted, `down` is unavailable, `hang` does not answer
         * until it is released or its deadline passes, `gated` is accepted once the gate is opened (or unavailable at the
         * deadline), everything else is rejected. check() is blocking, as the interface says.
         */
        class Fake final : public Authenticator
        {
        public:
            AuthOutcome check(std::string_view Username, std::span<const std::uint8_t> Password,
                              std::chrono::steady_clock::time_point Deadline) override
            {
                Calls.fetch_add(1);
                if (Username == "good" && std::string(Password.begin(), Password.end()) == "secret")
                    return AuthOutcome::accepted();
                if (Username == "down")
                    return AuthOutcome::unavailable("backend down");
                if (Username == "hang")
                {
                    std::unique_lock Lock(Mutex);
                    if (!Changed.wait_until(Lock, Deadline, [this] { return Released; }))
                        return AuthOutcome::unavailable("login check timed out");
                    return AuthOutcome::rejected();
                }
                if (Username == "gated")
                {
                    std::unique_lock Lock(Mutex);
                    if (!Changed.wait_until(Lock, Deadline, [this] { return Permits > 0 || Released; }))
                        return AuthOutcome::unavailable("login check timed out");
                    if (Permits > 0)
                        --Permits;
                    return AuthOutcome::accepted();
                }
                return AuthOutcome::rejected();
            }

            /** Opens the gate for `Count` checks. */
            void addPermits(int Count)
            {
                {
                    std::lock_guard Lock(Mutex);
                    Permits += Count;
                }
                Changed.notify_all();
            }

            /** Lets every waiting check go (the test is over). */
            void release()
            {
                {
                    std::lock_guard Lock(Mutex);
                    Released = true;
                }
                Changed.notify_all();
            }

            std::atomic<std::size_t> Calls{0};

        private:
            std::mutex Mutex;
            std::condition_variable Changed;
            int Permits = 0;
            bool Released = false;
        };

        /** A broker with the fake, and the fake released before the broker goes away. */
        struct AuthServer
        {
            std::shared_ptr<Fake> Backend = std::make_shared<Fake>();
            std::unique_ptr<Broker> Instance;

            AuthServer(ProtocolMode Mode = ProtocolMode::Both, BrokerLimits Limits = {},
                       std::optional<ThrottleConfig> Throttle = std::nullopt)
            {
                BrokerOptions Options;
                Options.Limits = Limits;
                Options.Protocol = Mode;
                Options.Auth = Backend;
                // no blocking here, the throttle has its own tests
                ThrottleConfig Config;
                Config.MaxFailures = 0;
                Config.MaxPendingPerIp = 0;
                Options.Throttle = Throttle.value_or(Config);
                Instance = Broker::start(0, std::move(Options));
            }

            ~AuthServer()
            {
                Backend->release();
                Instance.reset();
            }

            std::uint16_t port() const { return Instance->port(); }
            Broker *operator->() const { return Instance.get(); }
        };

        /** CONNECT of the given protocol level (4 or 5) with credentials. */
        Buf connectWith(int Level, std::string_view Id, std::optional<std::string> User, std::optional<Buf> Password)
        {
            std::uint8_t Flags = 0b10; // clean session / clean start
            Buf Tail;
            if (User)
            {
                Flags |= 0b1000'0000;
                append(Tail, stringBytes(*User));
            }
            if (Password)
            {
                Flags |= 0b0100'0000;
                append(Tail, be16(static_cast<std::uint16_t>(Password->size())));
                append(Tail, *Password);
            }
            if (Level == 4)
                return connectRaw(Flags, 30, Id, Tail);
            Buf Body = stringBytes("MQTT");
            append(Body, Buf{5, Flags});
            append(Body, be16(30));
            Body.push_back(0); // no properties
            append(Body, stringBytes(Id));
            append(Body, Tail);
            return packet(0x10, Body);
        }

        Buf pw(std::string_view Text)
        {
            return bytesOf(Text);
        }

        /** Sends the CONNECT, returns the code of the CONNACK and checks that the connection is closed afterwards. */
        std::uint8_t refused(std::uint16_t Port, const Buf &Connect)
        {
            RawClient Raw = RawClient::open(Port);
            Raw.send(Connect);
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20);
            EXPECT_FALSE(Raw.readUntilClosed().has_value()) << "the connection is closed after the refusal";
            return Read.Body.size() > 1 ? Read.Body[1] : 0xFF;
        }
    }

    TEST(AuthIntegration, CorrectCredentialsAreAccepted)
    {
        AuthServer Server;
        for (const int Level : {4, 5})
        {
            RawClient Raw = RawClient::open(Server.port());
            Raw.send(connectWith(Level, "c", "good", pw("secret")));
            PacketRead Read = Raw.readPacket();
            EXPECT_EQ(Read.First, 0x20) << "level " << Level;
            EXPECT_EQ(Read.Body[1], 0) << "level " << Level;
            // and the session works
            if (Level == 4)
                EXPECT_EQ(Raw.subscribe(1, {"a/b"}), (Buf{0}));
            else
                EXPECT_EQ(Raw.subscribe5(1, {{"a/b", 0}}), (Buf{0}));
        }
        EXPECT_EQ(Server.Backend->Calls.load(), 2u);
        Server->shutdown();
    }

    TEST(AuthIntegration, WrongCredentialsAreRefusedWithBadUserNameOrPassword)
    {
        AuthServer Server;
        for (const auto &[Level, Expected] : {std::pair<int, std::uint8_t>{4, 0x04}, {5, 0x86}})
        {
            // wrong password, unknown user
            EXPECT_EQ(refused(Server.port(), connectWith(Level, "c", "good", pw("wrong"))), Expected) << "level " << Level;
            EXPECT_EQ(refused(Server.port(), connectWith(Level, "c", "nobody", pw("secret"))), Expected) << "level " << Level;
            EXPECT_TRUE(eventually([&] { return Server->connectionCount() == 0; }));
        }
        Server->shutdown();
    }

    TEST(AuthIntegration, MissingCredentialsAreRefusedWithoutAskingTheBackend)
    {
        AuthServer Server;
        for (const auto &[Level, Expected] : {std::pair<int, std::uint8_t>{4, 0x04}, {5, 0x86}})
        {
            EXPECT_EQ(refused(Server.port(), connectWith(Level, "c", std::nullopt, std::nullopt)), Expected);
            // user name without password
            EXPECT_EQ(refused(Server.port(), connectWith(Level, "c", "good", std::nullopt)), Expected);
        }
        EXPECT_EQ(Server.Backend->Calls.load(), 0u);
        Server->shutdown();
    }

    TEST(AuthIntegration, UnavailableBackendIsServerUnavailable)
    {
        AuthServer Server;
        for (const auto &[Level, Expected] : {std::pair<int, std::uint8_t>{4, 0x03}, {5, 0x88}})
            EXPECT_EQ(refused(Server.port(), connectWith(Level, "c", "down", pw("x"))), Expected);
        Server->shutdown();
    }

    TEST(AuthIntegration, ShutdownDuringAPendingCheckClosesTheConnection)
    {
        AuthServer Server;
        RawClient Raw = RawClient::open(Server.port());
        Raw.send(connectWith(4, "c", "hang", pw("x")));
        // the check is running, nothing is answered
        EXPECT_TRUE(Raw.isSilentFor(300ms));
        EXPECT_TRUE(eventually([&] { return Server.Backend->Calls.load() == 1; }));
        const auto Started = std::chrono::steady_clock::now();
        Server->shutdown();
        EXPECT_LT(std::chrono::steady_clock::now() - Started, 3s);
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
    }

    TEST(AuthIntegration, ACheckThatOutlastsTheConnectTimeoutIsAnsweredWithServerUnavailable)
    {
        BrokerLimits Limits;
        Limits.ConnectTimeoutSeconds = 2;
        AuthServer Server(ProtocolMode::Both, Limits);
        for (const auto &[Level, Expected] : {std::pair<int, std::uint8_t>{4, 0x03}, {5, 0x88}})
        {
            const auto Started = std::chrono::steady_clock::now();
            EXPECT_EQ(refused(Server.port(), connectWith(Level, "c", "hang", pw("x"))), Expected);
            // before the CONNECT deadline of 2 s
            EXPECT_LT(std::chrono::steady_clock::now() - Started, 2000ms) << "level " << Level;
        }
        Server->shutdown();
    }

    TEST(AuthIntegration, RepeatedFailuresBlockTheUserWithoutAskingTheBackend)
    {
        ThrottleConfig Throttle;
        Throttle.MaxFailures = 2;
        Throttle.Window = std::chrono::seconds(60);
        Throttle.Block = std::chrono::seconds(30);
        Throttle.MaxPendingPerIp = 0;
        AuthServer Server(ProtocolMode::Both, {}, Throttle);
        for (int I = 0; I < 2; ++I)
            EXPECT_EQ(refused(Server.port(), connectWith(4, "c", "good", pw("wrong"))), 0x04);
        EXPECT_EQ(Server.Backend->Calls.load(), 2u);
        // now blocked, even with the right password, in both versions, and the backend is not asked
        for (const auto &[Level, Expected] : {std::pair<int, std::uint8_t>{4, 0x04}, {5, 0x86}})
            EXPECT_EQ(refused(Server.port(), connectWith(Level, "c", "good", pw("secret"))), Expected);
        EXPECT_EQ(Server.Backend->Calls.load(), 2u);
        Server->shutdown();
    }

    TEST(AuthIntegration, AnUnavailableBackendDoesNotCountTowardsTheLoginBlock)
    {
        // Only a rejected login is a failure of the user: a backend that is down must not lock the users out.
        ThrottleConfig Throttle;
        Throttle.MaxFailures = 2;
        Throttle.Window = std::chrono::seconds(60);
        Throttle.Block = std::chrono::seconds(30);
        Throttle.MaxPendingPerIp = 0;
        AuthServer Server(ProtocolMode::Both, {}, Throttle);
        for (int I = 0; I < 5; ++I)
            EXPECT_EQ(refused(Server.port(), connectWith(4, "c", "down", pw("x"))), 0x03) << "attempt " << I;
        // every attempt reached the backend: nothing was blocked ("bad user name or password" would be 0x04)
        EXPECT_EQ(Server.Backend->Calls.load(), 5u);
        EXPECT_EQ(refused(Server.port(), connectWith(5, "c", "down", pw("x"))), 0x88);
        EXPECT_EQ(Server.Backend->Calls.load(), 6u);
        // and the user "good" is not blocked either
        RawClient Raw = RawClient::open(Server.port());
        Raw.send(connectWith(4, "c", "good", pw("secret")));
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0x20);
        EXPECT_EQ(Read.Body[1], 0);
        Server->shutdown();
    }

    TEST(AuthIntegration, TooManyPendingChecksOfOneAddressAreRefused)
    {
        ThrottleConfig Throttle;
        Throttle.MaxFailures = 0;
        Throttle.MaxPendingPerIp = 1;
        AuthServer Server(ProtocolMode::Both, {}, Throttle);
        RawClient First = RawClient::open(Server.port());
        First.send(connectWith(4, "c1", "gated", pw("x")));
        EXPECT_TRUE(First.isSilentFor(300ms));
        // the second check of the same address is not started
        EXPECT_EQ(refused(Server.port(), connectWith(5, "c2", "good", pw("secret"))), 0x88);
        EXPECT_EQ(Server.Backend->Calls.load(), 1u);
        Server.Backend->addPermits(1);
        PacketRead Read = First.readPacket();
        EXPECT_EQ(Read.First, 0x20);
        EXPECT_EQ(Read.Body[1], 0);
        Server->shutdown();
    }

    TEST(AuthIntegration, PipelinedPacketsWaitForTheVerdict)
    {
        AuthServer Server;
        RawClient Raw = RawClient::open(Server.port());
        // CONNECT, SUBSCRIBE and PINGREQ in one write
        Buf Bytes = connectWith(4, "c", "gated", pw("x"));
        append(Bytes, subscribePacket(7, {"t/#"}));
        append(Bytes, pingreq());
        Raw.send(Bytes);
        EXPECT_TRUE(Raw.isSilentFor(300ms));
        EXPECT_EQ(Server->subscriptionCount(), 0u) << "nothing is processed yet";
        Server.Backend->addPermits(1);
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0x20);
        EXPECT_EQ(Read.Body[1], 0);
        Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0x90);
        EXPECT_EQ(Buf(Read.Body.begin(), Read.Body.begin() + 2), (Buf{0, 7}));
        EXPECT_EQ(Raw.readPacket().First, 0xD0);
        EXPECT_EQ(Server->subscriptionCount(), 1u);
        Server->shutdown();
    }

    TEST(AuthIntegration, PipelinedPacketsBehindARefusedConnectAreNotProcessed)
    {
        AuthServer Server;
        RawClient Raw = RawClient::open(Server.port());
        Buf Bytes = connectWith(4, "c", "good", pw("wrong"));
        append(Bytes, subscribePacket(7, {"t/#"}));
        Raw.send(Bytes);
        PacketRead Read = Raw.readPacket();
        EXPECT_EQ(Read.First, 0x20);
        EXPECT_EQ(Read.Body[1], 0x04);
        EXPECT_FALSE(Raw.readUntilClosed().has_value());
        EXPECT_EQ(Server->subscriptionCount(), 0u);
        Server->shutdown();
    }

    TEST(AuthIntegration, WithoutAnAuthenticatorCredentialsAreNotRequired)
    {
        auto Server = startBroker();
        RawClient Anonymous = RawClient::connected(Server->port(), "anon");
        // credentials that are present are ignored
        auto [Raw, Body] = RawClient::connectedWith(Server->port(), connectWith(4, "c", "whoever", pw("x")));
        Server->shutdown();
    }

    TEST(AuthIntegration, ThePasswordIsNeverLogged)
    {
        ScopedLogCapture Log;
        AuthServer Server;
        const std::string Secret = "very-secret-password-0815";
        refused(Server.port(), connectWith(4, "c", "good", pw(Secret)));
        {
            RawClient Raw = RawClient::open(Server.port());
            Raw.send(connectWith(4, "c", "good", pw("secret")));
            EXPECT_EQ(Raw.readPacket().First, 0x20);
        }
        Server->shutdown();
        EXPECT_FALSE(Log.contains(Secret));
        // the user name and the result are logged
        EXPECT_TRUE(Log.contains("login rejected"));
        EXPECT_TRUE(Log.contains("login accepted"));
        EXPECT_TRUE(Log.contains("\"good\""));
    }

    TEST(AuthIntegration, ControlCharactersInTheUserNameAreEscapedInTheLog)
    {
        ScopedLogCapture Log;
        AuthServer Server;
        refused(Server.port(), connectWith(4, "c", std::string("evil\nINFO fake line"), pw("x")));
        Server->shutdown();
        for (const std::string &Line : Log.lines())
            EXPECT_EQ(Line.find('\n'), std::string::npos) << Line;
        EXPECT_TRUE(Log.contains("evil\\x0aINFO fake line"));
    }
}
