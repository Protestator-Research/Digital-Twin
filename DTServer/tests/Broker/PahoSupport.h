#pragma once

// An independent MQTT client for the integration tests: the Paho C++ library (3.1.1 and MQTT 5, plain and TLS). It
// takes the place of rumqttc in DTServerRust/tests/common/mod.rs (`Client`, `ClientV5`).

#include <mqtt/async_client.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "Broker/IntegrationSupport.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    /** A message a Paho client received. */
    struct PahoMessage
    {
        std::string Topic;
        std::string Payload;
        int Qos = 0;
        bool Dup = false;
    };

    class PahoClient
    {
    public:
        struct Settings
        {
            bool V5 = false;
            /** Clean session (3.1.1) / clean start (MQTT 5). */
            bool Clean = true;
            /** MQTT 5 Session Expiry Interval. */
            std::optional<std::uint32_t> SessionExpiry;
            int KeepAliveSeconds = 30;
            /** "tcp" or "ssl". */
            std::string Scheme = "tcp";
            /** Host name of the server URI. */
            std::string Host = "127.0.0.1";
            /** Called with the options before connecting (TLS settings, credentials). */
            std::function<void(mqtt::connect_options_builder &)> Customize;
            /** Where the verification of the server certificate gets its trust anchor; empty: not verified. */
            std::string TrustStore;
        };

        /** Connects and waits for the CONNACK; throws mqtt::exception if the connection is refused. */
        static std::unique_ptr<PahoClient> connect(std::uint16_t Port, const std::string &ClientId)
        {
            // (no default argument `= {}` for the nested Settings: GCC and Clang reject it, its member initializers are not
            // complete inside the enclosing class)
            return connect(Port, ClientId, Settings{});
        }

        static std::unique_ptr<PahoClient> connect(std::uint16_t Port, const std::string &ClientId, const Settings &Config)
        {
            std::unique_ptr<PahoClient> Client(new PahoClient(Port, ClientId, Config));
            Client->open(Config);
            return Client;
        }

        /** Tries to connect and returns the result of the attempt instead of throwing. */
        static std::unique_ptr<PahoClient> tryConnect(std::uint16_t Port, const std::string &ClientId, const Settings &Config,
                                                      std::string &Error)
        {
            std::unique_ptr<PahoClient> Client(new PahoClient(Port, ClientId, Config));
            try
            {
                Client->open(Config);
            }
            catch (const std::exception &Failure)
            {
                Error = Failure.what();
                return nullptr;
            }
            return Client;
        }

        PahoClient(const PahoClient &) = delete;
        PahoClient &operator=(const PahoClient &) = delete;

        ~PahoClient()
        {
            try
            {
                if (Client->is_connected())
                    Client->disconnect()->wait_for(std::chrono::seconds(2));
            }
            catch (...)
            {
            }
        }

        bool sessionPresent() const { return SessionPresentFlag; }
        /** The properties of the CONNACK (MQTT 5). */
        const mqtt::properties &connackProperties() const { return ConnackProps; }
        bool isConnected() const { return Client->is_connected(); }

        /**
         * Subscribes and waits for the SUBACK; returns the return/reason codes (granted QoS, or an error code such as
         * the 0x80 of MQTT 3.1.1: the Paho library reports a refused subscription of 3.1.1 as an exception, which is
         * turned into the code here).
         */
        std::vector<int> subscribe(const std::string &Filter, int Qos = 0)
        {
            auto Token = Client->subscribe(Filter, Qos);
            try
            {
                if (!Token->wait_for(WaitTime))
                    throw std::runtime_error("no SUBACK");
            }
            catch (const mqtt::exception &Failure)
            {
                // MQTT 5 keeps the reason codes of the SUBACK in the response, MQTT 3.1.1 only reports the failure
                std::vector<int> Codes;
                try
                {
                    Codes = reasonCodes(*Token);
                }
                catch (const mqtt::exception &)
                {
                    // the response of a failed action is not available
                }
                if (!Codes.empty())
                    return Codes;
                if (Failure.get_return_code() == 128)
                    return {0x80};
                if (Failure.get_reason_code() >= 0x80 || Failure.get_reason_code() == 0x97)
                    return {Failure.get_reason_code()};
                throw;
            }
            return reasonCodes(*Token);
        }

        void unsubscribe(const std::string &Filter)
        {
            if (!Client->unsubscribe(Filter)->wait_for(WaitTime))
                throw std::runtime_error("no UNSUBACK");
        }

        /** Publishes; for QoS 1 and 2 waits for the whole handshake. */
        void publish(const std::string &Topic, const std::string &Payload, int Qos = 0)
        {
            auto Token = Client->publish(Topic, Payload.data(), Payload.size(), Qos, false);
            if (!Token->wait_for(WaitTime))
                throw std::runtime_error("publish did not complete");
        }

        /** The next received message, nullopt if none arrives within `Limit`. */
        std::optional<PahoMessage> nextMessage(std::chrono::milliseconds Limit = Wait)
        {
            mqtt::const_message_ptr Message;
            if (!Client->try_consume_message_for(&Message, Limit) || !Message)
                return std::nullopt;
            return PahoMessage{Message->get_topic(), Message->get_payload_str(), Message->get_qos(), Message->is_duplicate()};
        }

        /** The next received message; fails the test (throws) if none arrives. */
        PahoMessage nextPublish()
        {
            auto Message = nextMessage();
            if (!Message)
                throw std::runtime_error("no PUBLISH arrived");
            return *Message;
        }

        /** True if no PUBLISH arrives within `Limit`. */
        bool noPublishWithin(std::chrono::milliseconds Limit)
        {
            return !nextMessage(Limit).has_value();
        }

        void disconnect()
        {
            Client->disconnect()->wait_for(WaitTime);
        }

        /** Waits until the client noticed that the connection is gone. */
        bool waitDisconnected(std::chrono::milliseconds Limit = Wait)
        {
            return eventually([&] { return !Client->is_connected(); }, Limit);
        }

        mqtt::async_client &raw() { return *Client; }

    private:
        static constexpr std::chrono::milliseconds WaitTime{5000};

        /** The codes of the SUBACK (the response is a temporary: it has to stay alive while the codes are read). */
        static std::vector<int> reasonCodes(const mqtt::token &Token)
        {
            const mqtt::subscribe_response Response = Token.get_subscribe_response();
            std::vector<int> Codes;
            for (const auto &Code : Response.get_reason_codes())
                Codes.push_back(static_cast<int>(Code));
            return Codes;
        }

        PahoClient(std::uint16_t Port, const std::string &ClientId, const Settings &Config)
        {
            const std::string Uri = Config.Scheme + "://" + Config.Host + ":" + std::to_string(Port);
            mqtt::create_options Create(Config.V5 ? MQTTVERSION_5 : MQTTVERSION_3_1_1);
            Client = std::make_unique<mqtt::async_client>(Uri, ClientId, Create);
            Client->start_consuming();
        }

        void open(const Settings &Config)
        {
            auto Builder = Config.V5 ? mqtt::connect_options_builder::v5() : mqtt::connect_options_builder::v3();
            Builder.keep_alive_interval(std::chrono::seconds(Config.KeepAliveSeconds)).automatic_reconnect(false);
            if (Config.V5)
            {
                Builder.clean_start(Config.Clean);
                if (Config.SessionExpiry)
                {
                    mqtt::properties Props;
                    Props.add({mqtt::property::SESSION_EXPIRY_INTERVAL, *Config.SessionExpiry});
                    Builder.properties(Props);
                }
            }
            else
                Builder.clean_session(Config.Clean);
            if (Config.Customize)
                Config.Customize(Builder);
            auto Token = Client->connect(Builder.finalize());
            if (!Token->wait_for(WaitTime))
                throw std::runtime_error("no CONNACK");
            SessionPresentFlag = Token->get_connect_response().is_session_present();
            ConnackProps = Token->get_connect_response().get_properties();
        }

        std::unique_ptr<mqtt::async_client> Client;
        bool SessionPresentFlag = false;
        mqtt::properties ConnackProps;
    };
}
