// A client for a server that was started from outside (the smoke test of the real executable): publish / subscribe at QoS 0,
// 1 and 2 in MQTT 3.1.1 and 5. Runs only when DT_SMOKE_MQTT_PORT is set; DT_SMOKE_HOST (default 127.0.0.1) and, for a server
// with TLS, DT_SMOKE_TLS_CA (the certificate to trust; the host name must then be the one of the certificate, "localhost")
// are optional.

#include "Server/ServerTestSupport.h"

#include <cstdint>
#include <iostream>
#include <ostream>
#include <string>
#include <vector>

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::ServerTest;

namespace
{
    Testing::PahoClient::Settings externalSettings(bool V5)
    {
        Testing::PahoClient::Settings Settings = plainSettings(V5);
        const std::string Host = environment("DT_SMOKE_HOST");
        if (!Host.empty())
            Settings.Host = Host;
        const std::string Ca = environment("DT_SMOKE_TLS_CA");
        if (!Ca.empty())
        {
            Settings.Scheme = "ssl";
            Settings.Customize = [Ca](mqtt::connect_options_builder &Builder) {
                Builder.ssl(mqtt::ssl_options_builder().trust_store(Ca).enable_server_cert_auth(true).verify(true).finalize());
            };
        }
        return Settings;
    }
}

TEST(ExternalServer, PublishAndSubscribeInBothProtocolVersions)
{
    const std::string PortText = environment("DT_SMOKE_MQTT_PORT");
    if (PortText.empty())
        GTEST_SKIP() << "SKIPPED PublishAndSubscribeInBothProtocolVersions: DT_SMOKE_MQTT_PORT is not set (no external server)";
    const auto Port = static_cast<std::uint16_t>(std::stoi(PortText));
    for (const bool V5 : {false, true})
    {
        const std::string Version = V5 ? "5" : "311";
        auto Sub = Testing::PahoClient::connect(Port, "smoke-sub-" + Version, externalSettings(V5));
        auto Pub = Testing::PahoClient::connect(Port, "smoke-pub-" + Version, externalSettings(V5));
        ASSERT_EQ(Sub->subscribe("smoke/" + Version + "/#", 2), std::vector<int>{2});
        for (int Qos = 0; Qos <= 2; ++Qos)
        {
            const std::string Topic = "smoke/" + Version + "/q" + std::to_string(Qos);
            Pub->publish(Topic, "hello " + Topic, Qos);
            const Testing::PahoMessage Got = Sub->nextPublish();
            EXPECT_EQ(Got.Topic, Topic);
            EXPECT_EQ(Got.Payload, "hello " + Topic);
            EXPECT_EQ(Got.Qos, Qos);
            std::cout << "[smoke] MQTT " << (V5 ? "5" : "3.1.1") << " QoS " << Qos << " ok: " << Topic << std::endl;
        }
    }
}
