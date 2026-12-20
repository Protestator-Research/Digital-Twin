// Port of the unit tests of DTServerRust/src/config.rs.
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "Config/ServerConfig.h"

using namespace DIGITAL_TWIN_SERVER;

namespace
{
    std::vector<std::string> args(const std::vector<std::string> &List)
    {
        std::vector<std::string> Result{"dt-server"};
        Result.insert(Result.end(), List.begin(), List.end());
        return Result;
    }

    Config config(const std::vector<std::string> &List = {})
    {
        return Config::fromCliMap(parseCli(args(List))).validate();
    }

    /** An environment that only knows one variable. */
    EnvLookup envWith(const std::string &Name, const std::string &Value)
    {
        return [Name, Value](const std::string &Asked) -> std::optional<std::string>
        {
            if (Asked == Name)
                return Value;
            return std::nullopt;
        };
    }

    bool contains(const std::string &Text, const std::string &Part)
    {
        return Text.find(Part) != std::string::npos;
    }

    std::size_t countOf(const std::string &Text, const std::string &Part)
    {
        std::size_t Count = 0;
        for (std::size_t Pos = Text.find(Part); Pos != std::string::npos; Pos = Text.find(Part, Pos + Part.size()))
            ++Count;
        return Count;
    }

    /** True if `Action` throws a ConfigError of the given kind (or any kind if `AnyKind`). */
    template <typename F>
    bool throwsKind(F Action, ConfigError::Kind Kind)
    {
        try
        {
            Action();
        }
        catch (const ConfigError &E)
        {
            return E.kind() == Kind;
        }
        return false;
    }

    template <typename F>
    bool throwsConfigError(F Action)
    {
        try
        {
            Action();
        }
        catch (const ConfigError &)
        {
            return true;
        }
        return false;
    }

    template <typename F>
    std::string errorText(F Action)
    {
        try
        {
            Action();
        }
        catch (const ConfigError &E)
        {
            return E.what();
        }
        return "<no error>";
    }

    const char *FILE_JSON = R"({
        "sysml": { "url": "backend", "port": "8089", "username": "u", "password": "secret" },
        "run": {
            "mqtt": {
                "port": "2883",
                "protocol_version": "5",
                "authentication": "none",
                "auth_cache_s": 0,
                "auth_max_concurrent": "3",
                "cert_chain": "c.pem",
                "cert_private_key": "k.pem",
                "limits": {
                    "max_packet_size": 1000,
                    "max_connections": 5,
                    "max_connections_per_ip": 2,
                    "max_subscriptions_per_session": 3,
                    "max_pending_send_bytes": 4096,
                    "connect_timeout_s": 1
                }
            },
            "rest": { "port": "8091", "cert_chain": "rc", "cert_private_key": "rk" },
            "history": {
                "database_url": "postgres://u:p@h/db",
                "retention_days": 30,
                "checkpoint_interval_s": "60",
                "queue_capacity": 11,
                "batch_size": 12,
                "flush_interval_ms": 13
            },
            "api": { "listen": "127.0.0.1:8081", "database_url": "postgres://ro:pw@h/db" }
        }
    })";
}

TEST(ServerConfigTest, DefaultsWithoutArguments)
{
    const Config C = config();
    EXPECT_EQ(C.Sysml.Url, "localhost");
    EXPECT_EQ(C.Sysml.Port, 8088);
    EXPECT_EQ(C.Sysml.Username, "admin");
    EXPECT_EQ(C.Sysml.Password, "admin");
    EXPECT_EQ(C.Mqtt.Port, 1883);
    EXPECT_EQ(C.Mqtt.Protocol, ProtocolMode::V311);
    EXPECT_EQ(C.Mqtt.Authentication, AuthMode::Sysml);
    EXPECT_EQ(C.Mqtt.AuthCacheSeconds, 300u);
    EXPECT_EQ(C.Mqtt.AuthMaxConcurrent, 8u);
    EXPECT_EQ(C.Mqtt.CertChain, "");
    EXPECT_EQ(C.Mqtt.CertPrivateKey, "");
    EXPECT_EQ(C.ConfigFile, std::nullopt);
    EXPECT_EQ(C.Mqtt.Limits, BrokerLimits{});
    EXPECT_EQ(C.Rest.Port, 8090);
    EXPECT_EQ(C.History.QueueCapacity, 10'000u);
    EXPECT_EQ(C.History.BatchSize, 500u);
    EXPECT_EQ(C.History.FlushIntervalMs, 200u);
    EXPECT_EQ(C.History.RetentionDays, 0u);
    EXPECT_EQ(C.History.CheckpointIntervalSeconds, 600u);
    EXPECT_EQ(C.History.DatabaseUrl, "");
    // the API is disabled by default
    EXPECT_EQ(C.Api.Listen, "");
    EXPECT_EQ(C.Api.DatabaseUrl, "");
    EXPECT_FALSE(C.Api.BehindProxy);
    EXPECT_TRUE(C.Twin.PublishDerivedValues);
    EXPECT_EQ(C.Mqtt.SessionDatabaseUrl, "");
}

TEST(ServerConfigTest, TheApplicationKeyComesFromCommandLineFileAndEnvironment)
{
    // default: none, the user name and password are used
    EXPECT_EQ(config().Sysml.ApplicationKey, "");
    // command line
    Config C = config({"--sysml.application_key", "key-from-cli"});
    EXPECT_EQ(C.Sysml.ApplicationKey, "key-from-cli");
    // the file beats the command line, like the other sysml keys
    C = config({"--sysml.application_key", "key-from-cli"});
    C.applyJson(R"({"sysml":{"application_key":"key-from-file"}})");
    EXPECT_EQ(C.Sysml.ApplicationKey, "key-from-file");
    // a file without the key keeps the command line value
    C.applyJson(R"({"sysml":{"url":"x"}})");
    EXPECT_EQ(C.Sysml.ApplicationKey, "key-from-file");
    // the environment beats both, empty is ignored
    C.applyEnv(envWith("DT_SYSML_APPLICATION_KEY", "key-from-env"));
    EXPECT_EQ(C.Sysml.ApplicationKey, "key-from-env");
    C.applyEnv(envWith("DT_SYSML_APPLICATION_KEY", ""));
    EXPECT_EQ(C.Sysml.ApplicationKey, "key-from-env");
    // the user name and password are untouched (they are simply not used when a key is set)
    EXPECT_EQ(C.Sysml.Username, "admin");
    EXPECT_EQ(C.validate().Sysml.ApplicationKey, "key-from-env");
}

TEST(ServerConfigTest, TheApplicationKeyIsTrimmedAndCheckedWithoutEchoingIt)
{
    const auto valid = [](const std::string &Key)
    {
        Config C = config();
        C.Sysml.ApplicationKey = Key;
        return C.validate();
    };
    // surrounding whitespace (a newline from a file) is removed
    EXPECT_EQ(valid("  abc123\n").Sysml.ApplicationKey, "abc123");
    // only whitespace is an error (not "no key"), empty is no key
    EXPECT_TRUE(throwsConfigError([&] { valid(" \t\n"); }));
    EXPECT_EQ(valid("").Sysml.ApplicationKey, "");
    EXPECT_EQ(valid("sysml_ak_0123.456-789~_+/=").Sysml.ApplicationKey, "sysml_ak_0123.456-789~_+/=");
    const std::vector<std::string> Bad = {
        "secret key",
        "secret\nkey",
        "secret\r\nX-Injected: 1",
        "secret\tkey",
        "secret\x7f",
        "secr\xC3\xA9t",
        std::string("secret\0", 7),
    };
    for (const std::string &Key : Bad)
    {
        const std::string Shown = errorText([&] { valid(Key); });
        EXPECT_NE(Shown, "<no error>") << Key;
        EXPECT_TRUE(contains(Shown, "sysml.application_key")) << Shown;
        EXPECT_FALSE(contains(Shown, "secr")) << "the key is echoed: " << Shown;
    }
}

TEST(ServerConfigTest, AWhitespaceOnlyKeyNeverFallsBackToUserNameAndPassword)
{
    // command line
    const std::string FromCli = errorText([] { Config::fromCliMap(parseCli(args({"--sysml.application_key", "  "}))).validate(); });
    EXPECT_TRUE(contains(FromCli, "sysml.application_key")) << FromCli;
    // file
    Config C = config();
    C.applyJson(R"({"sysml":{"application_key":"\n "}})");
    const std::string FromFile = errorText([&] { C.validate(); });
    EXPECT_TRUE(contains(FromFile, "sysml.application_key")) << FromFile;
    // explicitly empty (here in the file over a command line key) means no key
    C = config({"--sysml.application_key", "from-cli"});
    C.applyJson(R"({"sysml":{"application_key":""}})");
    EXPECT_EQ(C.validate().Sysml.ApplicationKey, "");
    // environment: a blank value is ignored like an empty one, it does not replace a key from elsewhere
    for (const std::string &Blank : {std::string(" "), std::string("\n"), std::string(" \t\r\n")})
    {
        Config D = config({"--sysml.application_key", "from-cli"});
        D.applyEnv(envWith("DT_SYSML_APPLICATION_KEY", Blank));
        EXPECT_EQ(D.validate().Sysml.ApplicationKey, "from-cli");
    }
}

TEST(ServerConfigTest, TheApplicationKeyIsRedactedInDebugOutput)
{
    Config C = config();
    C.Sysml.ApplicationKey = "sysml_ak_topsecret";
    std::ostringstream Both;
    Both << C << " " << C.Sysml;
    const std::string Shown = Both.str();
    EXPECT_FALSE(contains(Shown, "topsecret")) << Shown;
    EXPECT_TRUE(contains(Shown, "application_key"));
    // an empty key is not shown as redacted (only the password is)
    std::ostringstream Empty;
    Empty << config().Sysml;
    EXPECT_EQ(countOf(Empty.str(), "<redacted>"), 1u) << Empty.str();
    std::ostringstream WithKey;
    WithKey << C.Sysml;
    EXPECT_EQ(countOf(WithKey.str(), "<redacted>"), 2u);
}

TEST(ServerConfigTest, BehindProxyIsParsedFromFileAndEnvironment)
{
    Config C = config();
    const std::vector<std::pair<std::string, bool>> Cases = {
        {R"({"run":{"api":{"behind_proxy":true}}})", true},
        {R"({"run":{"api":{"behind_proxy":"false"}}})", false},
        {R"({"run":{"api":{"behind_proxy":"Yes"}}})", true},
        {R"({"run":{"api":{"behind_proxy":"0"}}})", false},
        {R"({"run":{"api":{}}})", false},
    };
    for (const auto &[Json, Expected] : Cases)
    {
        C.applyJson(Json);
        EXPECT_EQ(C.Api.BehindProxy, Expected) << Json;
    }
    for (const std::string Bad : {R"({"run":{"api":{"behind_proxy":"maybe"}}})", R"({"run":{"api":{"behind_proxy":2}}})"})
        EXPECT_TRUE(throwsConfigError([&] { C.applyJson(Bad); })) << Bad;
    // the environment beats the file
    C = config();
    C.applyJson(R"({"run":{"api":{"behind_proxy":false}}})");
    C.applyEnv(envWith("DT_API_BEHIND_PROXY", "true"));
    EXPECT_TRUE(C.Api.BehindProxy);
    C.applyEnv(envWith("DT_API_BEHIND_PROXY", ""));
    EXPECT_TRUE(C.Api.BehindProxy) << "empty is ignored";
    EXPECT_FALSE(throwsConfigError([&] { C.validate(); }));
    // an invalid value is an error, not silently false
    C = config();
    C.applyEnv(envWith("DT_API_BEHIND_PROXY", "perhaps"));
    EXPECT_FALSE(C.Api.BehindProxy);
    EXPECT_TRUE(throwsConfigError([&] { C.validate(); }));
}

TEST(ServerConfigTest, PublishDerivedValuesIsParsedFromTheFile)
{
    Config C = config();
    EXPECT_TRUE(C.Twin.PublishDerivedValues) << "on by default";
    const std::vector<std::pair<std::string, bool>> Cases = {
        {R"({"run":{"twin":{"publish_derived_values":false}}})", false},
        {R"({"run":{"twin":{"publish_derived_values":"yes"}}})", true},
        {R"({"run":{"twin":{"publish_derived_values":"Off"}}})", false},
        {R"({"run":{"twin":{"publish_derived_values":"1"}}})", true},
        {R"({"run":{"twin":{"publish_derived_values":true}}})", true},
    };
    for (const auto &[Json, Expected] : Cases)
    {
        C.applyJson(Json);
        EXPECT_EQ(C.Twin.PublishDerivedValues, Expected) << Json;
    }
    // a file without the key leaves the value alone
    C.applyJson(R"({"run":{"twin":{"publish_derived_values":false}}})");
    C.applyJson(R"({"run":{"twin":{}}})");
    C.applyJson(R"({"run":{}})");
    EXPECT_FALSE(C.Twin.PublishDerivedValues);
    for (const std::string Bad : {R"({"run":{"twin":{"publish_derived_values":"maybe"}}})",
                                  R"({"run":{"twin":{"publish_derived_values":2}}})"})
        EXPECT_TRUE(throwsConfigError([&] { C.applyJson(Bad); })) << Bad;
    EXPECT_TRUE(contains(C.describe(), "publish_derived_values: false"));
}

TEST(ServerConfigTest, ReloadOnConnectIsParsedFromFileAndEnvironment)
{
    Config C = config();
    EXPECT_FALSE(C.Twin.ReloadOnConnect) << "off by default";
    const std::vector<std::pair<std::string, bool>> Cases = {
        {R"({"run":{"twin":{"reload_on_connect":true}}})", true},
        {R"({"run":{"twin":{"reload_on_connect":"off"}}})", false},
        {R"({"run":{"twin":{"reload_on_connect":"Yes"}}})", true},
        {R"({"run":{"twin":{}}})", true},
    };
    for (const auto &[Json, Expected] : Cases)
    {
        C.applyJson(Json);
        EXPECT_EQ(C.Twin.ReloadOnConnect, Expected) << Json;
    }
    for (const std::string Bad : {R"({"run":{"twin":{"reload_on_connect":"maybe"}}})",
                                  R"({"run":{"twin":{"reload_on_connect":2}}})"})
        EXPECT_TRUE(throwsConfigError([&] { C.applyJson(Bad); })) << Bad;
    EXPECT_TRUE(contains(C.describe(), "reload_on_connect: true"));
    // independent of the other key
    EXPECT_TRUE(C.Twin.PublishDerivedValues);
    // the environment beats the file
    C = config();
    C.applyJson(R"({"run":{"twin":{"reload_on_connect":false}}})");
    C.applyEnv(envWith("DT_TWIN_RELOAD_ON_CONNECT", "true"));
    EXPECT_TRUE(C.Twin.ReloadOnConnect);
    C.applyEnv(envWith("DT_TWIN_RELOAD_ON_CONNECT", ""));
    EXPECT_TRUE(C.Twin.ReloadOnConnect) << "empty is ignored";
    EXPECT_FALSE(throwsConfigError([&] { C.validate(); }));
    C = config();
    C.applyEnv(envWith("DT_TWIN_RELOAD_ON_CONNECT", "perhaps"));
    EXPECT_FALSE(C.Twin.ReloadOnConnect);
    EXPECT_TRUE(throwsConfigError([&] { C.validate(); }));
}

TEST(ServerConfigTest, PublishDerivedValuesEnvironmentBeatsTheFile)
{
    Config C = config();
    C.applyJson(R"({"run":{"twin":{"publish_derived_values":true}}})");
    C.applyEnv(envWith("DT_TWIN_PUBLISH_DERIVED_VALUES", "off"));
    EXPECT_FALSE(C.Twin.PublishDerivedValues);
    C.applyEnv(envWith("DT_TWIN_PUBLISH_DERIVED_VALUES", ""));
    EXPECT_FALSE(C.Twin.PublishDerivedValues) << "empty is ignored";
    EXPECT_FALSE(throwsConfigError([&] { C.validate(); }));
    C = config();
    C.applyJson(R"({"run":{"twin":{"publish_derived_values":false}}})");
    C.applyEnv(envWith("DT_TWIN_PUBLISH_DERIVED_VALUES", "1"));
    EXPECT_TRUE(C.Twin.PublishDerivedValues);
    // an invalid value is an error, not silently the default
    C = config();
    C.applyEnv(envWith("DT_TWIN_PUBLISH_DERIVED_VALUES", "perhaps"));
    EXPECT_TRUE(C.Twin.PublishDerivedValues);
    EXPECT_TRUE(throwsConfigError([&] { C.validate(); }));
}

TEST(ServerConfigTest, DefaultLimitsMatchTheCppHeader)
{
    const BrokerLimits L;
    EXPECT_EQ(L.MaxPacketSize, 262'144u);
    EXPECT_EQ(L.MaxConnections, 1000u);
    EXPECT_EQ(L.MaxConnectionsPerIp, 20u);
    EXPECT_EQ(L.MaxSubscriptionsPerSession, 100u);
    EXPECT_EQ(L.MaxPendingSendBytes, 4u * 1024 * 1024);
    EXPECT_EQ(L.MaxTopicLength, 512u);
    EXPECT_EQ(L.MaxTopicLevels, 16u);
    EXPECT_EQ(L.MaxConsecutiveSendOverflows, 3u);
    EXPECT_EQ(L.ConnectTimeoutSeconds, 10u);
}

TEST(ServerConfigTest, CliKeys)
{
    const Config C = config({
        "--sysml.url", "structura.example",
        "--sysml.port", "9000",
        "--sysml.username", "bob",
        "--sysml.password", "pw",
        "--instance.mqtt.port", "1884",
        "--instance.mqtt.protocol_version", "both",
        "--instance.mqtt.cert_chain", "chain.pem",
        "--instance.mqtt.cert_private_key", "key.pem",
        "--instance.config", "x.cfg",
    });
    EXPECT_EQ(C.Sysml.Url, "structura.example");
    EXPECT_EQ(C.Sysml.Port, 9000);
    EXPECT_EQ(C.Sysml.Username, "bob");
    EXPECT_EQ(C.Sysml.Password, "pw");
    EXPECT_EQ(C.Mqtt.Port, 1884);
    EXPECT_EQ(C.Mqtt.Protocol, ProtocolMode::Both);
    EXPECT_EQ(C.Mqtt.CertChain, "chain.pem");
    EXPECT_EQ(C.Mqtt.CertPrivateKey, "key.pem");
    ASSERT_TRUE(C.ConfigFile.has_value());
    EXPECT_EQ(*C.ConfigFile, "x.cfg");
}

TEST(ServerConfigTest, CliMatchingIsSubstringBasedFirstWinsAndNeedsAValue)
{
    auto M = parseCli(args({"sysml.url=ignored", "first", "--sysml.url", "second"}));
    EXPECT_EQ(M[Argument::SysmlUrl], "first");
    // key as last argument has no value
    M = parseCli(args({"--sysml.url"}));
    EXPECT_EQ(M.count(Argument::SysmlUrl), 0u);
    // the program name is not interpreted
    M = parseCli({"sysml.url", "x"});
    EXPECT_EQ(M.count(Argument::SysmlUrl), 0u);
}

TEST(ServerConfigTest, InvalidCliPortIsAnError)
{
    auto Cli = parseCli(args({"--instance.mqtt.port", "abc"}));
    EXPECT_TRUE(throwsKind([&] { Config::fromCliMap(Cli).validate(); }, ConfigError::Kind::Invalid));
    Cli = parseCli(args({"--instance.mqtt.port", "70000"}));
    EXPECT_TRUE(throwsConfigError([&] { Config::fromCliMap(Cli).validate(); }));
}

TEST(ServerConfigTest, FileValueWinsOverAnInvalidCliPort)
{
    const auto Cli = parseCli(args({"--instance.mqtt.port", "abc", "--sysml.port", "x"}));
    Config C = Config::fromCliMap(Cli);
    C.applyJson(R"({"run":{"mqtt":{"port":"1999"}}})");
    // the sysml port is still invalid
    EXPECT_TRUE(throwsConfigError([&] { Config(C).validate(); }));
    C.applyJson(R"({"sysml":{"port":8000}})");
    const Config V = C.validate();
    EXPECT_EQ(std::make_tuple(V.Mqtt.Port, V.Sysml.Port), std::make_tuple(std::uint16_t{1999}, std::uint16_t{8000}));
}

TEST(ServerConfigTest, ProtocolVersionFromCli)
{
    const std::vector<std::pair<std::string, ProtocolMode>> Cases = {
        {"3.1.1", ProtocolMode::V311}, {"5", ProtocolMode::V5}, {"both", ProtocolMode::Both}};
    for (const auto &[Value, Mode] : Cases)
    {
        const Config C = config({"--instance.mqtt.protocol_version", Value});
        EXPECT_EQ(C.Mqtt.Protocol, Mode) << Value;
    }
    // does not collide with the port key, which is a substring match
    const Config C = config({"--instance.mqtt.port", "1884"});
    EXPECT_EQ(C.Mqtt.Protocol, ProtocolMode::V311);
}

TEST(ServerConfigTest, ProtocolVersionFromFileWinsOverCli)
{
    Config C = config({"--instance.mqtt.protocol_version", "5"});
    C.applyJson(R"({"run":{"mqtt":{"protocol_version":"both"}}})");
    EXPECT_EQ(C.Mqtt.Protocol, ProtocolMode::Both);
    // a file without the key keeps the command line value
    C = config({"--instance.mqtt.protocol_version", "5"});
    C.applyJson(R"({"run":{"mqtt":{"port":1999}}})");
    EXPECT_EQ(C.Mqtt.Protocol, ProtocolMode::V5);
    // a number is accepted for 5
    C = config();
    C.applyJson(R"({"run":{"mqtt":{"protocol_version":5}}})");
    EXPECT_EQ(C.Mqtt.Protocol, ProtocolMode::V5);
}

TEST(ServerConfigTest, TooSmallMaxPacketSizeIsAnError)
{
    for (const std::string Bad : {"0", "63"})
    {
        Config C = config();
        const std::string Json = R"({"run":{"mqtt":{"limits":{"max_packet_size":)" + Bad + "}}}}";
        EXPECT_TRUE(throwsKind([&] { C.applyJson(Json); }, ConfigError::Kind::Invalid)) << Bad;
    }
    Config C = config();
    C.applyJson(R"({"run":{"mqtt":{"limits":{"max_packet_size":64}}}})");
    EXPECT_EQ(C.Mqtt.Limits.MaxPacketSize, 64u);
}

TEST(ServerConfigTest, InvalidProtocolVersionIsAnError)
{
    const auto Cli = parseCli(args({"--instance.mqtt.protocol_version", "4"}));
    EXPECT_TRUE(throwsKind([&] { Config::fromCliMap(Cli).validate(); }, ConfigError::Kind::Invalid));
    // ... unless the file overrides it
    Config C = Config::fromCliMap(Cli);
    C.applyJson(R"({"run":{"mqtt":{"protocol_version":"both"}}})");
    EXPECT_EQ(C.validate().Mqtt.Protocol, ProtocolMode::Both);
    // an invalid value in the file is an error right away
    C = config();
    for (const std::string Bad : {R"("3.1")", R"("")", "4", "true"})
    {
        const std::string Json = R"({"run":{"mqtt":{"protocol_version":)" + Bad + "}}}";
        EXPECT_TRUE(throwsConfigError([&] { C.applyJson(Json); })) << Bad;
    }
}

TEST(ServerConfigTest, AuthenticationFromCliAndFile)
{
    const std::vector<std::pair<std::string, AuthMode>> Cases = {{"none", AuthMode::None}, {"SysML", AuthMode::Sysml}};
    for (const auto &[Value, Mode] : Cases)
    {
        const Config C = config({"--instance.mqtt.authentication", Value});
        EXPECT_EQ(C.Mqtt.Authentication, Mode) << Value;
    }
    // the file wins over the command line
    Config C = config({"--instance.mqtt.authentication", "sysml"});
    C.applyJson(R"({"run":{"mqtt":{"authentication":"none"}}})");
    EXPECT_EQ(C.Mqtt.Authentication, AuthMode::None);
    // missing key keeps the value
    C.applyJson(R"({"run":{"mqtt":{}}})");
    EXPECT_EQ(C.Mqtt.Authentication, AuthMode::None);
}

TEST(ServerConfigTest, InvalidAuthenticationIsAnError)
{
    const auto Cli = parseCli(args({"--instance.mqtt.authentication", "ldap"}));
    EXPECT_TRUE(throwsKind([&] { Config::fromCliMap(Cli).validate(); }, ConfigError::Kind::Invalid));
    // ... unless the file overrides it
    Config C = Config::fromCliMap(Cli);
    C.applyJson(R"({"run":{"mqtt":{"authentication":"none"}}})");
    EXPECT_EQ(C.validate().Mqtt.Authentication, AuthMode::None);
    // an invalid value in the file is an error right away
    C = config();
    for (const std::string Bad : {R"("ldap")", R"("")", "true", "1"})
    {
        const std::string Json = R"({"run":{"mqtt":{"authentication":)" + Bad + "}}}";
        EXPECT_TRUE(throwsConfigError([&] { C.applyJson(Json); })) << Bad;
    }
}

TEST(ServerConfigTest, AuthThrottleDefaultsAndFile)
{
    Config C = config();
    const auto Tuple = [&C]
    {
        const ThrottleConfig &T = C.Mqtt.AuthThrottle;
        return std::make_tuple(T.MaxFailures, T.Window.count(), T.Block.count(), T.MaxPendingPerIp);
    };
    EXPECT_EQ(Tuple(), std::make_tuple(5u, std::int64_t{60'000}, std::int64_t{10'000}, std::size_t{4}));
    C.applyJson(
        R"({"run":{"mqtt":{"auth_max_failures":"3","auth_failure_window_s":30,"auth_block_s":2,"auth_max_pending_per_ip":0}}})");
    EXPECT_EQ(Tuple(), std::make_tuple(3u, std::int64_t{30'000}, std::int64_t{2'000}, std::size_t{0}));
    EXPECT_TRUE(throwsConfigError([&] { C.applyJson(R"({"run":{"mqtt":{"auth_block_s":"x"}}})"); }));
}

TEST(ServerConfigTest, SecondsToMillisecondsSaturates)
{
    constexpr auto Max = THROTTLE_MAX_DURATION;
    EXPECT_EQ(secondsToMillisecondsSaturating(0, Max).count(), 0);
    EXPECT_EQ(secondsToMillisecondsSaturating(60, Max).count(), 60'000);
    EXPECT_EQ(secondsToMillisecondsSaturating(Max.count() / 1000, Max), Max / 1000 * 1000);
    EXPECT_EQ(secondsToMillisecondsSaturating(Max.count() / 1000 + 1, Max), Max);
    EXPECT_EQ(secondsToMillisecondsSaturating(9'223'372'036'854'775ull, Max), Max);
    EXPECT_EQ(secondsToMillisecondsSaturating(9'223'372'036'854'776ull, Max), Max); // x1000 would overflow int64
    EXPECT_EQ(secondsToMillisecondsSaturating(18446744073709551615ull, Max), Max);
}

TEST(ServerConfigTest, HugeAuthSecondsAreClamped)
{
    Config C = config();
    C.applyJson(R"({"run":{"mqtt":{"auth_failure_window_s":"18446744073709551615","auth_block_s":18446744073709551615,
                   "auth_cache_s":"18446744073709551615"}}})");
    EXPECT_EQ(C.Mqtt.AuthThrottle.Window, THROTTLE_MAX_DURATION);
    EXPECT_EQ(C.Mqtt.AuthThrottle.Block, THROTTLE_MAX_DURATION);
    EXPECT_EQ(C.Mqtt.AuthCacheSeconds, 18446744073709551615ull);
    EXPECT_EQ(C.Mqtt.sysmlAuthOptions().CacheTtl, MAX_AUTH_DURATION);
    // too large for u64: still an error
    EXPECT_TRUE(throwsConfigError([&] { C.applyJson(R"({"run":{"mqtt":{"auth_block_s":"18446744073709551616"}}})"); }));
}

TEST(ServerConfigTest, SysmlAuthOptionsFromConfig)
{
    Config C = config();
    SysmlAuthOptions Defaults = C.Mqtt.sysmlAuthOptions();
    EXPECT_EQ(Defaults.CacheTtl, std::chrono::seconds(300));
    EXPECT_EQ(Defaults.MaxConcurrent, 8u);
    EXPECT_EQ(Defaults.Timeout, SysmlAuthOptions{}.Timeout);
    C.applyJson(R"({"run":{"mqtt":{"auth_cache_s":"60","auth_max_concurrent":2}}})");
    const SysmlAuthOptions O = C.Mqtt.sysmlAuthOptions();
    EXPECT_EQ(O.CacheTtl, std::chrono::seconds(60));
    EXPECT_EQ(O.MaxConcurrent, 2u);
    C.applyJson(R"({"run":{"mqtt":{"auth_cache_s":0}}})");
    EXPECT_EQ(C.Mqtt.sysmlAuthOptions().CacheTtl.count(), 0);
}

TEST(ServerConfigTest, AuthCacheAndConcurrencyFromFile)
{
    Config C = config();
    C.applyJson(R"({"run":{"mqtt":{"auth_cache_s":"60","auth_max_concurrent":2}}})");
    EXPECT_EQ(C.Mqtt.AuthCacheSeconds, 60u);
    EXPECT_EQ(C.Mqtt.AuthMaxConcurrent, 2u);
    EXPECT_TRUE(throwsConfigError([&] { C.applyJson(R"({"run":{"mqtt":{"auth_max_concurrent":0}}})"); }));
    EXPECT_TRUE(throwsConfigError([&] { C.applyJson(R"({"run":{"mqtt":{"auth_cache_s":"x"}}})"); }));
}

TEST(ServerConfigTest, EnvironmentBeatsFileAndCli)
{
    Config C = config({"--sysml.password", "cli"});
    C.applyJson(R"({"sysml":{"password":"file"},"run":{"history":{"database_url":"postgres://file"}}})");
    C.applyEnv(
        [](const std::string &Name) -> std::optional<std::string>
        {
            if (Name == "DT_SYSML_PASSWORD")
                return "env-secret";
            if (Name == "DT_HISTORY_DATABASE_URL")
                return "postgres://env";
            return std::nullopt;
        });
    EXPECT_EQ(C.Sysml.Password, "env-secret");
    EXPECT_EQ(C.History.DatabaseUrl, "postgres://env");
    C = config();
    C.applyJson(R"({"run":{"api":{"listen":"file:1","database_url":"postgres://file"}}})");
    C.applyEnv(
        [](const std::string &Name) -> std::optional<std::string>
        {
            if (Name == "DT_API_LISTEN")
                return "127.0.0.1:9000";
            if (Name == "DT_API_DATABASE_URL")
                return "postgres://api-env";
            return std::nullopt;
        });
    EXPECT_EQ(C.Api.Listen, "127.0.0.1:9000");
    EXPECT_EQ(C.Api.DatabaseUrl, "postgres://api-env");
    // empty variables change nothing
    C.applyEnv([](const std::string &) -> std::optional<std::string> { return std::string(); });
    EXPECT_EQ(C.Api.Listen, "127.0.0.1:9000");
    // unset or empty variables change nothing
    C = config({"--sysml.password", "cli"});
    C.applyEnv(envWith("DT_SYSML_PASSWORD", ""));
    EXPECT_EQ(C.Sysml.Password, "cli");
    EXPECT_FALSE(contains(C.describe(), "env-secret"));
}

TEST(ServerConfigTest, FullFileOverridesEverything)
{
    Config C = config({"--sysml.url", "cli-url"});
    C.applyJson(FILE_JSON);
    // the file wins over the command line, as in C++
    EXPECT_EQ(C.Sysml.Url, "backend");
    EXPECT_EQ(C.Sysml.Port, 8089);
    EXPECT_EQ(C.Sysml.Username, "u");
    EXPECT_EQ(C.Sysml.Password, "secret");
    EXPECT_EQ(C.Mqtt.Port, 2883);
    EXPECT_EQ(C.Mqtt.Protocol, ProtocolMode::V5);
    EXPECT_EQ(C.Mqtt.Authentication, AuthMode::None);
    EXPECT_EQ(C.Mqtt.AuthCacheSeconds, 0u);
    EXPECT_EQ(C.Mqtt.AuthMaxConcurrent, 3u);
    EXPECT_EQ(C.Mqtt.CertChain, "c.pem");
    EXPECT_EQ(C.Mqtt.CertPrivateKey, "k.pem");
    const BrokerLimits &L = C.Mqtt.Limits;
    EXPECT_EQ(L.MaxPacketSize, 1000u);
    EXPECT_EQ(L.MaxConnections, 5u);
    EXPECT_EQ(L.MaxConnectionsPerIp, 2u);
    EXPECT_EQ(L.MaxSubscriptionsPerSession, 3u);
    EXPECT_EQ(L.MaxPendingSendBytes, 4096u);
    EXPECT_EQ(L.ConnectTimeoutSeconds, 1u);
    // not configurable in C++, stay at their defaults
    EXPECT_EQ(L.MaxTopicLength, 512u);
    EXPECT_EQ(C.Rest.Port, 8091);
    EXPECT_EQ(C.Rest.CertChain, "rc");
    EXPECT_EQ(C.Rest.CertPrivateKey, "rk");
    EXPECT_EQ(C.History.DatabaseUrl, "postgres://u:p@h/db");
    EXPECT_EQ(C.History.RetentionDays, 30u);
    EXPECT_EQ(C.History.QueueCapacity, 11u);
    EXPECT_EQ(C.History.BatchSize, 12u);
    EXPECT_EQ(C.History.FlushIntervalMs, 13u);
    EXPECT_EQ(C.History.CheckpointIntervalSeconds, 60u);
    EXPECT_EQ(C.Api.Listen, "127.0.0.1:8081");
    EXPECT_EQ(C.Api.DatabaseUrl, "postgres://ro:pw@h/db");
}

TEST(ServerConfigTest, ApiDatabaseUrlDefaultsToTheHistoryUrl)
{
    Config C = config();
    C.applyJson(R"({"run":{"history":{"database_url":"postgres://h"}}})");
    EXPECT_EQ(C.Api.effectiveDatabaseUrl(C.History), "postgres://h");
    C.applyJson(R"({"run":{"api":{"database_url":"postgres://ro"}}})");
    EXPECT_EQ(C.Api.effectiveDatabaseUrl(C.History), "postgres://ro");
}

TEST(ServerConfigTest, SessionDatabaseUrlComesFromFileAndEnvironmentAndIgnoresTheHistoryUrl)
{
    Config C = config();
    EXPECT_EQ(C.Mqtt.SessionDatabaseUrl, "");
    // no fallback to the history database
    C.applyJson(R"({"run":{"history":{"database_url":"postgres://h"}}})");
    EXPECT_EQ(C.Mqtt.SessionDatabaseUrl, "");
    C.applyJson(R"({"run":{"mqtt":{"session_database_url":"postgres://file"}}})");
    EXPECT_EQ(C.Mqtt.SessionDatabaseUrl, "postgres://file");
    // the environment beats the file; an empty variable changes nothing
    C.applyEnv(envWith("DT_MQTT_SESSION_DATABASE_URL", "postgres://env"));
    EXPECT_EQ(C.Mqtt.SessionDatabaseUrl, "postgres://env");
    C.applyEnv([](const std::string &) -> std::optional<std::string> { return std::string(); });
    EXPECT_EQ(C.Mqtt.SessionDatabaseUrl, "postgres://env");
    // never shown
    const std::string Shown = C.describe();
    EXPECT_FALSE(contains(Shown, "postgres://env")) << Shown;
    EXPECT_TRUE(contains(Shown, "<redacted>"));
    std::ostringstream Plain;
    Plain << config().Mqtt;
    EXPECT_FALSE(contains(Plain.str(), "redacted"));
}

TEST(ServerConfigTest, SessionLimitsAreParsedAndValidated)
{
    Config C = config();
    C.applyJson(R"({"run":{"mqtt":{"limits":{"receive_maximum":"7","max_queued_messages":65535,
                "session_expiry_max_s":600,"max_persistent_sessions":"12"}}}})");
    const BrokerLimits &L = C.Mqtt.Limits;
    EXPECT_EQ(L.ReceiveMaximum, 7u);
    EXPECT_EQ(L.MaxQueuedMessages, 65535u);
    EXPECT_EQ(L.SessionExpiryMaxSeconds, 600u);
    EXPECT_EQ(L.MaxPersistentSessions, 12u);
    for (const std::string Bad : {R"({"receive_maximum":0})",
                                  R"({"receive_maximum":65536})",
                                  R"({"receive_maximum":"x"})",
                                  R"({"max_queued_messages":0})",
                                  R"({"max_queued_messages":65536})",
                                  R"({"session_expiry_max_s":4294967296})",
                                  R"({"max_persistent_sessions":-1})"})
    {
        const std::string Json = R"({"run":{"mqtt":{"limits":)" + Bad + "}}}";
        Config Fresh = config();
        EXPECT_TRUE(throwsConfigError([&] { Fresh.applyJson(Json); })) << Bad;
    }
    // 0 persistent sessions is allowed: every client then needs a session that ends with its connection
    C = config();
    C.applyJson(R"({"run":{"mqtt":{"limits":{"max_persistent_sessions":0}}}})");
    EXPECT_EQ(C.Mqtt.Limits.MaxPersistentSessions, 0u);
}

TEST(ServerConfigTest, HistoryValuesMustFitTheBridge)
{
    Config C = config();
    for (const std::string Key : {"checkpoint_interval_s", "queue_capacity", "batch_size", "flush_interval_ms", "retention_days"})
    {
        std::string Json = R"({"run":{"history":{")" + Key + R"(":4294967296}}})";
        EXPECT_TRUE(throwsKind([&] { C.applyJson(Json); }, ConfigError::Kind::Invalid)) << Key;
        Json = R"({"run":{"history":{")" + Key + R"(":"x"}}})";
        EXPECT_TRUE(throwsKind([&] { C.applyJson(Json); }, ConfigError::Kind::Invalid)) << Key;
    }
}

TEST(ServerConfigTest, PortsAcceptStringAndNumber)
{
    Config C = config();
    C.applyJson(R"({"sysml":{"port":8000},"run":{"mqtt":{"port":1999},"rest":{"port":"8100"}}})");
    EXPECT_EQ(C.Sysml.Port, 8000);
    EXPECT_EQ(C.Mqtt.Port, 1999);
    EXPECT_EQ(C.Rest.Port, 8100);
}

TEST(ServerConfigTest, MissingSectionsAndKeysKeepDefaults)
{
    for (const std::string Json : {"{}", R"({"sysml":{}})", R"({"run":{}})", R"({"run":{"mqtt":{}}})",
                                   R"({"run":{"mqtt":{"limits":{}}}})"})
    {
        Config C = config();
        C.applyJson(Json);
        EXPECT_EQ(C, config()) << Json;
    }
    Config C = config({"--instance.mqtt.port", "1884"});
    C.applyJson(R"({"run":{"mqtt":{"limits":{"max_connections":7}}}})");
    EXPECT_EQ(C.Mqtt.Port, 1884);
    EXPECT_EQ(C.Mqtt.Limits.MaxConnections, 7u);
    EXPECT_EQ(C.Mqtt.Limits.MaxConnectionsPerIp, 20u);
}

TEST(ServerConfigTest, UnknownKeysAreIgnored)
{
    Config C = config();
    C.applyJson(R"({"other":1,"run":{"mqtt":{"future":true}}})");
    EXPECT_EQ(C, config());
}

TEST(ServerConfigTest, InvalidFilesAreErrors)
{
    Config C = config();
    EXPECT_TRUE(throwsKind([&] { C.applyJson("not json"); }, ConfigError::Kind::Parse));
    EXPECT_TRUE(throwsKind([&] { C.applyJson(""); }, ConfigError::Kind::Parse));
    EXPECT_TRUE(throwsKind([&] { C.applyJson(R"({"run":{"mqtt":{"port":"x"}}})"); }, ConfigError::Kind::Invalid));
    EXPECT_TRUE(throwsKind([&] { C.applyJson(R"({"run":{"mqtt":{"port":70000}}})"); }, ConfigError::Kind::Invalid));
}

TEST(ServerConfigTest, MissingConfigFileIsAnError)
{
    EXPECT_TRUE(throwsKind([] { Config::fromArgs(args({"--instance.config", "/nonexistent/dir/config.cfg"})); },
                           ConfigError::Kind::Read));
}

TEST(ServerConfigTest, DebugOutputHidesSecrets)
{
    Config C = config({"--sysml.password", "hunter2"});
    C.applyJson(FILE_JSON);
    const std::string Shown = C.describe();
    EXPECT_FALSE(contains(Shown, "secret"));
    EXPECT_FALSE(contains(Shown, "hunter2"));
    EXPECT_FALSE(contains(Shown, "u:p@h"));
    EXPECT_FALSE(contains(Shown, "ro:pw@h"));
    EXPECT_TRUE(contains(Shown, "<redacted>"));
}

// ---- parse errors never quote the file ----

TEST(ServerConfigTest, ParseErrorsDoNotQuoteTheFile)
{
    // an invalid escape inside the password
    {
        Config C = config();
        const std::string Shown = errorText([&] { C.applyJson(R"({"sysml":{"password":"s3cr\et"}})"); });
        EXPECT_TRUE(contains(Shown, "invalid configuration file")) << Shown;
        EXPECT_TRUE(contains(Shown, "line 1 column")) << Shown;
        EXPECT_FALSE(contains(Shown, "s3cr")) << Shown;
        EXPECT_FALSE(contains(Shown, "cr\\e")) << Shown;
        EXPECT_FALSE(contains(Shown, "last read")) << Shown;
    }
    // a raw control character inside database_url (line numbers count)
    {
        Config C = config();
        const std::string Shown =
            errorText([&] { C.applyJson("{\n\"run\":{\"api\":{\"database_url\":\"postgres://u:pw0rd@h/\x01" "db\"}}}"); });
        EXPECT_TRUE(contains(Shown, "line 2 column")) << Shown;
        EXPECT_FALSE(contains(Shown, "pw0rd")) << Shown;
        EXPECT_FALSE(contains(Shown, "postgres")) << Shown;
        EXPECT_FALSE(contains(Shown, "u:p")) << Shown;
    }
    // truncated and trailing text
    {
        Config C = config();
        EXPECT_TRUE(throwsKind([&] { C.applyJson(R"({"sysml":{"password":"abc)"); }, ConfigError::Kind::Parse));
        const std::string Shown = errorText([&] { C.applyJson(R"({"sysml":{"password":"abc"}} hunter2)"); });
        EXPECT_FALSE(contains(Shown, "hunter2")) << Shown;
    }
}

TEST(ServerConfigTest, ByteOrderMarkInTheFileIsAnError)
{
    Config C = config();
    EXPECT_TRUE(throwsKind([&] { C.applyJson("\xEF\xBB\xBF{}"); }, ConfigError::Kind::Parse));
    C.applyJson("{}");
}

namespace
{
    std::filesystem::path writeTemp(const std::string &Name, const std::string &Content)
    {
        const auto Path = std::filesystem::temp_directory_path() / Name;
        std::ofstream(Path, std::ios::binary) << Content;
        return Path;
    }
} // namespace

TEST(ServerConfigTest, FileThatIsNotUtf8IsAReadError)
{
    for (const std::string &Content : {std::string("{\"sysml\":{\"url\":\"\xFF\"}}"), std::string("{\"a\":\"\xC3\"}"),
                                       std::string("{\"a\":\"\xC0\xAF\"}"), std::string("{\"a\":\"\xED\xA0\x80\"}")})
    {
        const auto Path = writeTemp("dt_config_not_utf8.json", Content);
        const std::string PathText = Path.string();
        EXPECT_TRUE(throwsKind([&] { Config::fromArgs(args({"--instance.config", PathText})); }, ConfigError::Kind::Read))
            << Content;
        std::filesystem::remove(Path);
    }
    // valid multi-byte text and a BOM through the whole fromArgs path
    const auto Good = writeTemp("dt_config_utf8.json", "{\"sysml\":{\"url\":\"h\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80\"}}");
    const std::string GoodText = Good.string();
    EXPECT_NO_THROW(Config::fromArgs(args({"--instance.config", GoodText})));
    std::filesystem::remove(Good);
    const auto Bom = writeTemp("dt_config_bom.json", "\xEF\xBB\xBF{}");
    const std::string BomText = Bom.string();
    EXPECT_TRUE(throwsKind([&] { Config::fromArgs(args({"--instance.config", BomText})); }, ConfigError::Kind::Parse));
    std::filesystem::remove(Bom);
}

TEST(ServerConfigTest, UnicodeWhiteSpaceIsTrimmedLikeRust)
{
    // key made of NBSP only is "only whitespace", also from the environment (ignored there)
    {
        Config C = config();
        C.Sysml.ApplicationKey = "\xC2\xA0\xE3\x80\x80";
        EXPECT_TRUE(contains(errorText([&] { C.validate(); }), "only whitespace"));
    }
    {
        Config C = config({"--sysml.application_key", "key-from-cli"});
        C.applyEnv(envWith("DT_SYSML_APPLICATION_KEY", "\xC2\xA0"));
        EXPECT_EQ(C.Sysml.ApplicationKey, "key-from-cli");
    }
    // trailing NBSP of a key is removed
    {
        Config C = config();
        C.Sysml.ApplicationKey = "abc123\xC2\xA0";
        EXPECT_EQ(C.validate().Sysml.ApplicationKey, "abc123");
    }
    // port with trailing NBSP, boolean with surrounding NBSP
    EXPECT_EQ(config({"--sysml.port", "80\xC2\xA0"}).Sysml.Port, 80);
    EXPECT_EQ(parseBool("\xC2\xA0yes\xE2\x80\x83"), std::optional<bool>(true));
    EXPECT_EQ(config({"--instance.mqtt.protocol_version", "\xC2\xA0" "both\xC2\xA0"}).Mqtt.Protocol, ProtocolMode::Both);
}

TEST(ServerConfigTest, ModeErrorsUseTheRustWording)
{
    Config C = config();
    std::string Shown = errorText([&] { C.applyJson(R"({"run":{"mqtt":{"protocol_version":"4"}}})"); });
    EXPECT_TRUE(contains(Shown, "\"4\" is not a valid MQTT protocol version (expected \"3.1.1\", \"5\" or \"both\")")) << Shown;
    Shown = errorText([&] { C.applyJson(R"({"run":{"mqtt":{"authentication":"ldap"}}})"); });
    EXPECT_TRUE(contains(Shown, "\"ldap\" is not a valid MQTT authentication mode (expected \"none\" or \"sysml\")")) << Shown;
}
