#include "Config/ServerConfig.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <system_error>
#include <fstream>
#include <limits>
#include <sstream>
#include <variant>

#include <nlohmann/json.hpp>

#include "Logging/Redact.h"
#include "Logging/Text.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        using Json = nlohmann::json;

        // ---------------------------------------------------------------------------------------------------------
        // Text helpers
        // ---------------------------------------------------------------------------------------------------------

        /** Removes leading and trailing Unicode white space like Rust's str::trim. */
        std::string trimmed(std::string_view Text)
        {
            return std::string(Text::trim(Text));
        }

        /** True if the text is valid UTF-8 (no overlong forms, no surrogates, nothing above U+10FFFF), like Rust's str. */
        bool isValidUtf8(std::string_view S)
        {
            std::size_t I = 0;
            const auto B = [&](std::size_t K) { return static_cast<unsigned char>(S[K]); };
            while (I < S.size())
            {
                const unsigned char C = B(I);
                std::size_t Extra = 0;
                unsigned Min = 0, Cp = 0;
                if (C < 0x80)
                {
                    ++I;
                    continue;
                }
                if (C >= 0xC2 && C <= 0xDF)
                    Extra = 1, Min = 0x80, Cp = C & 0x1Fu;
                else if (C >= 0xE0 && C <= 0xEF)
                    Extra = 2, Min = 0x800, Cp = C & 0x0Fu;
                else if (C >= 0xF0 && C <= 0xF4)
                    Extra = 3, Min = 0x10000, Cp = C & 0x07u;
                else
                    return false;
                if (I + Extra >= S.size())
                    return false;
                for (std::size_t K = 1; K <= Extra; ++K)
                {
                    if ((B(I + K) & 0xC0) != 0x80)
                        return false;
                    Cp = (Cp << 6) | (B(I + K) & 0x3Fu);
                }
                if (Cp < Min || Cp > 0x10FFFF || (Cp >= 0xD800 && Cp <= 0xDFFF))
                    return false;
                I += Extra + 1;
            }
            return true;
        }

        /** Text in double quotes with the usual escapes (like `{:?}` of a Rust string). */
        std::string debugQuote(std::string_view Text)
        {
            std::string Out = "\"";
            for (const char C : Text)
            {
                switch (C)
                {
                case '"': Out += "\\\""; break;
                case '\\': Out += "\\\\"; break;
                case '\n': Out += "\\n"; break;
                case '\r': Out += "\\r"; break;
                case '\t': Out += "\\t"; break;
                default:
                    if (static_cast<unsigned char>(C) < 0x20 || C == 0x7F)
                    {
                        static const char *Hex = "0123456789abcdef";
                        Out += "\\u{";
                        Out += Hex[(static_cast<unsigned char>(C) >> 4) & 0xF];
                        Out += Hex[static_cast<unsigned char>(C) & 0xF];
                        Out += '}';
                    }
                    else
                        Out += C;
                }
            }
            Out += '"';
            return Out;
        }

        /** Unsigned decimal number like Rust's `str::parse::<u64>()`: optional '+', digits only, no overflow. */
        std::optional<std::uint64_t> parseU64(std::string_view Text)
        {
            if (!Text.empty() && Text.front() == '+')
                Text.remove_prefix(1);
            if (Text.empty())
                return std::nullopt;
            std::uint64_t Value = 0;
            for (const char C : Text)
            {
                if (C < '0' || C > '9')
                    return std::nullopt;
                const std::uint64_t Digit = static_cast<std::uint64_t>(C - '0');
                if (Value > (std::numeric_limits<std::uint64_t>::max() - Digit) / 10)
                    return std::nullopt;
                Value = Value * 10 + Digit;
            }
            return Value;
        }

        std::optional<std::uint16_t> parsePort(std::string_view Text)
        {
            const auto Value = parseU64(Text);
            if (!Value || *Value > std::numeric_limits<std::uint16_t>::max())
                return std::nullopt;
            return static_cast<std::uint16_t>(*Value);
        }

        std::string notABoolean(const std::string &Value)
        {
            return debugQuote(Value) + " is not a boolean (true or false)";
        }

        std::string protocolModeError(const std::string &Text)
        {
            return debugQuote(Text) + " is not a valid MQTT protocol version (expected \"3.1.1\", \"5\" or \"both\")";
        }

        std::string authModeError(const std::string &Text)
        {
            return debugQuote(Text) + " is not a valid MQTT authentication mode (expected \"none\" or \"sysml\")";
        }

        // ---------------------------------------------------------------------------------------------------------
        // File layout: a JSON value that may be written as string or as number, or as boolean or text
        // ---------------------------------------------------------------------------------------------------------

        using StrNum = std::variant<std::string, std::uint64_t>;
        using OptStrNum = std::optional<StrNum>;
        using BoolValue = std::variant<bool, std::string>;
        using OptBool = std::optional<BoolValue>;
        using OptString = std::optional<std::string>;

        /** Member of an object; nullptr if missing or null (like an absent Option). */
        const Json *member(const Json &Object, const char *Name)
        {
            const auto It = Object.find(Name);
            if (It == Object.end() || It->is_null())
                return nullptr;
            return &*It;
        }

        [[noreturn]] void wrongType(const char *Name, const char *Expected)
        {
            throw ConfigError::parse(std::string("invalid type for `") + Name + "`, expected " + Expected);
        }

        /** A section: object or absent. */
        const Json *section(const Json &Parent, const char *Name)
        {
            const Json *Value = member(Parent, Name);
            if (Value && !Value->is_object())
                wrongType(Name, "an object");
            return Value;
        }

        OptString readString(const Json &Object, const char *Name)
        {
            const Json *Value = member(Object, Name);
            if (!Value)
                return std::nullopt;
            if (!Value->is_string())
                wrongType(Name, "a string");
            return Value->get<std::string>();
        }

        OptStrNum readNumber(const Json &Object, const char *Name)
        {
            const Json *Value = member(Object, Name);
            if (!Value)
                return std::nullopt;
            if (Value->is_string())
                return StrNum(Value->get<std::string>());
            if (Value->is_number_unsigned())
                return StrNum(Value->get<std::uint64_t>());
            wrongType(Name, "a string or a non-negative integer");
        }

        OptBool readBool(const Json &Object, const char *Name)
        {
            const Json *Value = member(Object, Name);
            if (!Value)
                return std::nullopt;
            if (Value->is_boolean())
                return BoolValue(Value->get<bool>());
            if (Value->is_string())
                return BoolValue(Value->get<std::string>());
            wrongType(Name, "a boolean or a string");
        }

        std::uint64_t toU64(const std::string &Key, const StrNum &Value)
        {
            if (const auto *Number = std::get_if<std::uint64_t>(&Value))
                return *Number;
            const std::string &Text = std::get<std::string>(Value);
            const auto Parsed = parseU64(trimmed(Text));
            if (!Parsed)
                throw ConfigError::invalid(Key, debugQuote(Text) + " is not a number");
            return *Parsed;
        }

        bool toBool(const std::string &Key, const BoolValue &Value)
        {
            if (const auto *Flag = std::get_if<bool>(&Value))
                return *Flag;
            const std::string &Text = std::get<std::string>(Value);
            const auto Parsed = parseBool(Text);
            if (!Parsed)
                throw ConfigError::invalid(Key, notABoolean(Text));
            return *Parsed;
        }

        template <typename T>
        void convert(const std::string &Key, const OptStrNum &Value, T &Target)
        {
            if (!Value)
                return;
            const std::uint64_t Number = toU64(Key, *Value);
            if (Number > static_cast<std::uint64_t>(std::numeric_limits<T>::max()))
                throw ConfigError::invalid(Key, std::to_string(Number) + " is out of range");
            Target = static_cast<T>(Number);
        }

        /** Seconds from the file into a duration; any u64 is accepted and saturates at THROTTLE_MAX_DURATION. */
        void convertSeconds(const std::string &Key, const OptStrNum &Value, std::chrono::milliseconds &Target)
        {
            if (!Value)
                return;
            Target = secondsToMillisecondsSaturating(toU64(Key, *Value), THROTTLE_MAX_DURATION);
        }

        void setString(const OptString &Value, std::string &Target)
        {
            if (Value)
                Target = *Value;
        }

        // The file as read: every value optional; the types are checked before anything is applied.

        struct FileSysml
        {
            OptString Url;
            OptStrNum Port;
            OptString Username, Password, ApplicationKey;
        };

        struct FileLimits
        {
            OptStrNum MaxPacketSize, MaxConnections, MaxConnectionsPerIp, MaxSubscriptionsPerSession,
                MaxPendingSendBytes, ConnectTimeoutS, ReceiveMaximum, MaxQueuedMessages, SessionExpiryMaxS,
                MaxPersistentSessions;
        };

        struct FileMqtt
        {
            OptStrNum Port, ProtocolVersion;
            OptString Authentication;
            OptStrNum AuthCacheS, AuthMaxConcurrent, AuthMaxFailures, AuthFailureWindowS, AuthBlockS,
                AuthMaxPendingPerIp;
            OptString CertChain, CertPrivateKey, SessionDatabaseUrl;
            std::optional<FileLimits> Limits;
        };

        struct FileRest
        {
            OptStrNum Port;
            OptString CertChain, CertPrivateKey;
        };

        struct FileHistory
        {
            OptString DatabaseUrl;
            OptStrNum RetentionDays, CheckpointIntervalS, QueueCapacity, BatchSize, FlushIntervalMs;
        };

        struct FileApi
        {
            OptString Listen, DatabaseUrl;
            OptBool BehindProxy;
        };

        struct FileTwin
        {
            OptBool PublishDerivedValues, ReloadOnConnect;
        };

        struct FileRun
        {
            std::optional<FileMqtt> Mqtt;
            std::optional<FileRest> Rest;
            std::optional<FileApi> Api;
            std::optional<FileHistory> History;
            std::optional<FileTwin> Twin;
        };

        struct FileConfig
        {
            std::optional<FileSysml> Sysml;
            std::optional<FileRun> Run;
        };

        FileSysml readSysml(const Json &J)
        {
            FileSysml F;
            F.Url = readString(J, "url");
            F.Port = readNumber(J, "port");
            F.Username = readString(J, "username");
            F.Password = readString(J, "password");
            F.ApplicationKey = readString(J, "application_key");
            return F;
        }

        FileLimits readLimits(const Json &J)
        {
            FileLimits F;
            F.MaxPacketSize = readNumber(J, "max_packet_size");
            F.MaxConnections = readNumber(J, "max_connections");
            F.MaxConnectionsPerIp = readNumber(J, "max_connections_per_ip");
            F.MaxSubscriptionsPerSession = readNumber(J, "max_subscriptions_per_session");
            F.MaxPendingSendBytes = readNumber(J, "max_pending_send_bytes");
            F.ConnectTimeoutS = readNumber(J, "connect_timeout_s");
            F.ReceiveMaximum = readNumber(J, "receive_maximum");
            F.MaxQueuedMessages = readNumber(J, "max_queued_messages");
            F.SessionExpiryMaxS = readNumber(J, "session_expiry_max_s");
            F.MaxPersistentSessions = readNumber(J, "max_persistent_sessions");
            return F;
        }

        FileMqtt readMqtt(const Json &J)
        {
            FileMqtt F;
            F.Port = readNumber(J, "port");
            F.ProtocolVersion = readNumber(J, "protocol_version");
            F.Authentication = readString(J, "authentication");
            F.AuthCacheS = readNumber(J, "auth_cache_s");
            F.AuthMaxConcurrent = readNumber(J, "auth_max_concurrent");
            F.AuthMaxFailures = readNumber(J, "auth_max_failures");
            F.AuthFailureWindowS = readNumber(J, "auth_failure_window_s");
            F.AuthBlockS = readNumber(J, "auth_block_s");
            F.AuthMaxPendingPerIp = readNumber(J, "auth_max_pending_per_ip");
            F.CertChain = readString(J, "cert_chain");
            F.CertPrivateKey = readString(J, "cert_private_key");
            F.SessionDatabaseUrl = readString(J, "session_database_url");
            if (const Json *L = section(J, "limits"))
                F.Limits = readLimits(*L);
            return F;
        }

        FileConfig readFile(const Json &Root)
        {
            if (!Root.is_object())
                throw ConfigError::parse("invalid type: the configuration must be a JSON object");
            FileConfig File;
            if (const Json *S = section(Root, "sysml"))
                File.Sysml = readSysml(*S);
            if (const Json *R = section(Root, "run"))
            {
                FileRun Run;
                if (const Json *M = section(*R, "mqtt"))
                    Run.Mqtt = readMqtt(*M);
                if (const Json *X = section(*R, "rest"))
                {
                    FileRest F;
                    F.Port = readNumber(*X, "port");
                    F.CertChain = readString(*X, "cert_chain");
                    F.CertPrivateKey = readString(*X, "cert_private_key");
                    Run.Rest = F;
                }
                if (const Json *X = section(*R, "api"))
                {
                    FileApi F;
                    F.Listen = readString(*X, "listen");
                    F.DatabaseUrl = readString(*X, "database_url");
                    F.BehindProxy = readBool(*X, "behind_proxy");
                    Run.Api = F;
                }
                if (const Json *X = section(*R, "history"))
                {
                    FileHistory F;
                    F.DatabaseUrl = readString(*X, "database_url");
                    F.RetentionDays = readNumber(*X, "retention_days");
                    F.CheckpointIntervalS = readNumber(*X, "checkpoint_interval_s");
                    F.QueueCapacity = readNumber(*X, "queue_capacity");
                    F.BatchSize = readNumber(*X, "batch_size");
                    F.FlushIntervalMs = readNumber(*X, "flush_interval_ms");
                    Run.History = F;
                }
                if (const Json *X = section(*R, "twin"))
                {
                    FileTwin F;
                    F.PublishDerivedValues = readBool(*X, "publish_derived_values");
                    F.ReloadOnConnect = readBool(*X, "reload_on_connect");
                    Run.Twin = F;
                }
                File.Run = Run;
            }
            return File;
        }

        /** Removes the deferred errors that the file value overrides. */
        void dropDeferred(std::vector<Config::Deferred> &List, const std::string &FileKey)
        {
            List.erase(std::remove_if(List.begin(), List.end(),
                                      [&](const Config::Deferred &D) { return D.FileKey == FileKey; }),
                       List.end());
        }

        /** Checks an application key (already trimmed): visible ASCII only. The message never contains the key. */
        const char *checkApplicationKey(const std::string &Key)
        {
            for (const char C : Key)
            {
                const auto B = static_cast<unsigned char>(C);
                if (B < 0x21 || B > 0x7E)
                    return "contains characters that cannot be sent in an HTTP header (only visible ASCII "
                           "characters are allowed, no spaces or control characters)";
            }
            return nullptr;
        }

        // ---------------------------------------------------------------------------------------------------------
        // Output
        // ---------------------------------------------------------------------------------------------------------

        /** An empty secret is shown as empty, a given one as <redacted>. */
        const char *redacted(const std::string &Secret)
        {
            return Secret.empty() ? "" : "<redacted>";
        }

        std::ostream &printLimits(std::ostream &Out, const BrokerLimits &L)
        {
            return Out << "BrokerLimits { max_packet_size: " << L.MaxPacketSize << ", max_connections: " << L.MaxConnections
                       << ", max_connections_per_ip: " << L.MaxConnectionsPerIp
                       << ", max_subscriptions_per_session: " << L.MaxSubscriptionsPerSession
                       << ", max_pending_send_bytes: " << L.MaxPendingSendBytes
                       << ", max_topic_length: " << L.MaxTopicLength << ", max_topic_levels: " << L.MaxTopicLevels
                       << ", max_consecutive_send_overflows: " << L.MaxConsecutiveSendOverflows
                       << ", connect_timeout_s: " << L.ConnectTimeoutSeconds
                       << ", receive_maximum: " << L.ReceiveMaximum
                       << ", max_queued_messages: " << L.MaxQueuedMessages
                       << ", session_expiry_max_s: " << L.SessionExpiryMaxSeconds
                       << ", max_persistent_sessions: " << L.MaxPersistentSessions << " }";
        }
    }

    // -------------------------------------------------------------------------------------------------------------
    // Arguments
    // -------------------------------------------------------------------------------------------------------------

    const std::vector<Argument> &allArguments()
    {
        static const std::vector<Argument> All = {
            Argument::SysmlUrl,
            Argument::SysmlPort,
            Argument::SysmlUsername,
            Argument::SysmlPassword,
            Argument::InstanceMqttPort,
            Argument::InstanceMqttProtocolVersion,
            Argument::InstanceMqttAuthentication,
            Argument::InstanceMqttCertChain,
            Argument::InstanceMqttCertPrivateKey,
            Argument::InstanceConfig,
            Argument::SysmlApplicationKey};
        return All;
    }

    const char *argumentKey(Argument Key)
    {
        switch (Key)
        {
        case Argument::SysmlUrl: return "sysml.url";
        case Argument::SysmlPort: return "sysml.port";
        case Argument::SysmlUsername: return "sysml.username";
        case Argument::SysmlPassword: return "sysml.password";
        case Argument::InstanceMqttPort: return "instance.mqtt.port";
        case Argument::InstanceMqttProtocolVersion: return "instance.mqtt.protocol_version";
        case Argument::InstanceMqttAuthentication: return "instance.mqtt.authentication";
        case Argument::InstanceMqttCertChain: return "instance.mqtt.cert_chain";
        case Argument::InstanceMqttCertPrivateKey: return "instance.mqtt.cert_private_key";
        case Argument::InstanceConfig: return "instance.config";
        case Argument::SysmlApplicationKey: return "sysml.application_key";
        }
        return "";
    }

    const char *argumentDefault(Argument Key)
    {
        switch (Key)
        {
        case Argument::SysmlUrl: return "localhost";
        case Argument::SysmlPort: return "8088";
        case Argument::SysmlUsername:
        case Argument::SysmlPassword: return "admin";
        case Argument::InstanceMqttPort: return "1883";
        case Argument::InstanceMqttProtocolVersion: return "3.1.1";
        case Argument::InstanceMqttAuthentication: return "sysml";
        case Argument::InstanceMqttCertChain:
        case Argument::InstanceMqttCertPrivateKey:
        case Argument::InstanceConfig:
        case Argument::SysmlApplicationKey: return "";
        }
        return "";
    }

    // -------------------------------------------------------------------------------------------------------------
    // ConfigError
    // -------------------------------------------------------------------------------------------------------------

    ConfigError::ConfigError(Kind ErrorKind, std::string Key, const std::string &Message)
        : std::runtime_error(Message), ErrorKind(ErrorKind), ErrorKey(std::move(Key))
    {
    }

    ConfigError ConfigError::read(const std::string &Path, const std::string &Reason)
    {
        return ConfigError(Kind::Read, Path, "cannot read configuration file " + Path + ": " + Reason);
    }

    ConfigError ConfigError::parse(const std::string &Detail)
    {
        return ConfigError(Kind::Parse, {}, "invalid configuration file: " + Detail);
    }

    ConfigError ConfigError::invalid(const std::string &Key, const std::string &Message)
    {
        return ConfigError(Kind::Invalid, Key, "invalid value for " + Key + ": " + Message);
    }

    // -------------------------------------------------------------------------------------------------------------
    // Command line, environment
    // -------------------------------------------------------------------------------------------------------------

    std::map<Argument, std::string> parseCli(const std::vector<std::string> &Args)
    {
        std::map<Argument, std::string> Result;
        for (const Argument Key : allArguments())
        {
            for (std::size_t J = 1; J < Args.size(); ++J)
            {
                if (Args[J].find(argumentKey(Key)) != std::string::npos && J + 1 < Args.size())
                    Result.emplace(Key, Args[J + 1]); // emplace keeps the first value
            }
        }
        return Result;
    }

    EnvLookup systemEnvironment()
    {
        return [](const std::string &Name) -> std::optional<std::string>
        {
#ifdef _WIN32
            char *Buffer = nullptr;
            std::size_t Length = 0;
            if (_dupenv_s(&Buffer, &Length, Name.c_str()) != 0 || Buffer == nullptr)
                return std::nullopt;
            std::string Result(Buffer);
            std::free(Buffer);
            return Result;
#else
            const char *Value = std::getenv(Name.c_str());
            if (!Value)
                return std::nullopt;
            return std::string(Value);
#endif
        };
    }

    std::optional<bool> parseBool(std::string_view Text)
    {
        std::string Lower = trimmed(Text);
        for (char &C : Lower)
        {
            if (C >= 'A' && C <= 'Z')
                C = static_cast<char>(C - 'A' + 'a');
        }
        if (Lower == "true" || Lower == "yes" || Lower == "on" || Lower == "1")
            return true;
        if (Lower == "false" || Lower == "no" || Lower == "off" || Lower == "0")
            return false;
        return std::nullopt;
    }

    // -------------------------------------------------------------------------------------------------------------
    // Config
    // -------------------------------------------------------------------------------------------------------------

    Config Config::fromCliMap(const std::map<Argument, std::string> &Cli)
    {
        const auto Get = [&Cli](Argument A)
        {
            const auto It = Cli.find(A);
            return It == Cli.end() ? std::string(argumentDefault(A)) : It->second;
        };

        Config C;
        const auto PortOf = [&C, &Get](Argument A, const char *FileKey) -> std::uint16_t
        {
            const std::string V = Get(A);
            if (const auto Port = parsePort(trimmed(V)))
                return *Port;
            C.DeferredErrors.push_back({FileKey, argumentKey(A), debugQuote(V) + " is not a valid port"});
            return 0;
        };

        C.Sysml.Port = PortOf(Argument::SysmlPort, "sysml.port");
        C.Mqtt.Port = PortOf(Argument::InstanceMqttPort, "run.mqtt.port");

        const std::string Protocol = Get(Argument::InstanceMqttProtocolVersion);
        if (const auto Mode = parseProtocolMode(Protocol))
            C.Mqtt.Protocol = *Mode;
        else
        {
            C.DeferredErrors.push_back({"run.mqtt.protocol_version", argumentKey(Argument::InstanceMqttProtocolVersion),
                                        protocolModeError(Protocol)});
            C.Mqtt.Protocol = ProtocolMode::V311;
        }

        const std::string Authentication = Get(Argument::InstanceMqttAuthentication);
        if (const auto Mode = parseAuthMode(Authentication))
            C.Mqtt.Authentication = *Mode;
        else
        {
            C.DeferredErrors.push_back({"run.mqtt.authentication", argumentKey(Argument::InstanceMqttAuthentication),
                                        authModeError(Authentication)});
            C.Mqtt.Authentication = AuthMode::Sysml;
        }

        C.Sysml.Url = Get(Argument::SysmlUrl);
        C.Sysml.Username = Get(Argument::SysmlUsername);
        C.Sysml.Password = Get(Argument::SysmlPassword);
        C.Sysml.ApplicationKey = Get(Argument::SysmlApplicationKey);
        C.Mqtt.CertChain = Get(Argument::InstanceMqttCertChain);
        C.Mqtt.CertPrivateKey = Get(Argument::InstanceMqttCertPrivateKey);
        // the other sections keep their member initializers
        const std::string ConfigFile = Get(Argument::InstanceConfig);
        if (!ConfigFile.empty())
            C.ConfigFile = ConfigFile;
        return C;
    }

    Config Config::fromArgs(const std::vector<std::string> &Args, const EnvLookup &Env)
    {
        Config C = fromCliMap(parseCli(Args));
        if (C.ConfigFile)
        {
            const std::string &Path = *C.ConfigFile;
            errno = 0;
            std::ifstream In(Path, std::ios::binary);
            if (!In)
                throw ConfigError::read(Path, errno != 0 ? std::generic_category().message(errno) : "cannot open the file");
            std::ostringstream Text;
            Text << In.rdbuf();
            if (In.bad())
                throw ConfigError::read(Path, "read error");
            const std::string Content = Text.str();
            if (!isValidUtf8(Content)) // like Rust's read_to_string
                throw ConfigError::read(Path, "stream did not contain valid UTF-8");
            C.applyJson(Content);
        }
        C.applyEnv(Env);
        return C.validate();
    }

    Config Config::fromMain(int Argc, const char *const *Argv, const EnvLookup &Env)
    {
        std::vector<std::string> Args;
        for (int I = 0; I < Argc; ++I)
            Args.emplace_back(Argv[I]);
        return fromArgs(Args, Env);
    }

    Config Config::validate() const
    {
        if (!DeferredErrors.empty())
            throw ConfigError::invalid(DeferredErrors.front().CliKey, DeferredErrors.front().Message);

        Config Result = *this;
        // Whitespace around the key is almost always an accident (a trailing newline in a file or a variable) and is
        // removed; whitespace inside is an error. A key that is given but only whitespace is a mistake, not "no key":
        // the server would silently use the user name and password instead. An explicitly empty value is "no key".
        const std::string &Key = Sysml.ApplicationKey;
        if (!Key.empty() && trimmed(Key).empty())
            throw ConfigError::invalid("sysml.application_key",
                                       "is only whitespace (leave it empty for no application key)");
        Result.Sysml.ApplicationKey = trimmed(Key);
        if (const char *Why = checkApplicationKey(Result.Sysml.ApplicationKey))
            throw ConfigError::invalid("sysml.application_key", Why);
        return Result;
    }

    void Config::applyEnv(const EnvLookup &Env)
    {
        const auto NonEmpty = [&Env](const char *Name) -> std::optional<std::string>
        {
            auto Value = Env(Name);
            if (Value && Value->empty())
                return std::nullopt;
            return Value;
        };
        const auto ApplyBool = [this, &NonEmpty](const char *Name, const char *FileKey, bool &Target)
        {
            if (const auto V = NonEmpty(Name))
            {
                if (const auto B = parseBool(*V))
                    Target = *B;
                else // reported by validate(), like an invalid command line value
                    DeferredErrors.push_back({FileKey, Name, notABoolean(*V)});
            }
        };

        if (const auto V = NonEmpty("DT_SYSML_PASSWORD"))
            Sysml.Password = *V;
        // An empty mounted secret may be a newline or a space: that is "not set" as well, and must not replace a key
        // from the file or the command line.
        if (const auto V = NonEmpty("DT_SYSML_APPLICATION_KEY"); V && !trimmed(*V).empty())
            Sysml.ApplicationKey = *V;
        if (const auto V = NonEmpty("DT_HISTORY_DATABASE_URL"))
            History.DatabaseUrl = *V;
        if (const auto V = NonEmpty("DT_MQTT_SESSION_DATABASE_URL"))
            Mqtt.SessionDatabaseUrl = *V;
        if (const auto V = NonEmpty("DT_API_LISTEN"))
            Api.Listen = *V;
        if (const auto V = NonEmpty("DT_API_DATABASE_URL"))
            Api.DatabaseUrl = *V;
        ApplyBool("DT_API_BEHIND_PROXY", "run.api.behind_proxy", Api.BehindProxy);
        ApplyBool("DT_TWIN_PUBLISH_DERIVED_VALUES", "run.twin.publish_derived_values", Twin.PublishDerivedValues);
        ApplyBool("DT_TWIN_RELOAD_ON_CONNECT", "run.twin.reload_on_connect", Twin.ReloadOnConnect);
    }

    void Config::applyJson(std::string_view Text)
    {
        // serde_json rejects a byte order mark; nlohmann would skip it silently.
        if (Text.starts_with("\xEF\xBB\xBF"))
            throw ConfigError::parse("expected value at line 1 column 1");
        Json Root;
        try
        {
            Root = Json::parse(Text.begin(), Text.end());
        }
        catch (const Json::parse_error &E)
        {
            // Never E.what(): it quotes the text read last (`last read: '...'`), which may be part of a password.
            // Only the position is reported.
            const std::size_t Byte = std::min<std::size_t>(E.byte, Text.size());
            std::size_t Line = 1, Column = 1;
            for (std::size_t I = 0; I < Byte; ++I)
            {
                if (Text[I] == '\n')
                {
                    ++Line;
                    Column = 1;
                }
                else if ((static_cast<unsigned char>(Text[I]) & 0xC0) != 0x80)
                    ++Column;
            }
            throw ConfigError::parse("syntax error at line " + std::to_string(Line) + " column " + std::to_string(Column));
        }
        catch (const Json::exception &)
        {
            throw ConfigError::parse("invalid JSON");
        }
        const FileConfig File = readFile(Root);

        if (File.Sysml)
        {
            const FileSysml &S = *File.Sysml;
            setString(S.Url, Sysml.Url);
            convert("sysml.port", S.Port, Sysml.Port);
            if (S.Port)
                dropDeferred(DeferredErrors, "sysml.port");
            setString(S.Username, Sysml.Username);
            setString(S.Password, Sysml.Password);
            setString(S.ApplicationKey, Sysml.ApplicationKey);
        }
        if (!File.Run)
            return;
        const FileRun &Run = *File.Run;

        if (Run.Mqtt)
        {
            const FileMqtt &M = *Run.Mqtt;
            convert("run.mqtt.port", M.Port, Mqtt.Port);
            if (M.Port)
                dropDeferred(DeferredErrors, "run.mqtt.port");
            if (M.ProtocolVersion)
            {
                const StrNum &V = *M.ProtocolVersion;
                const std::string VersionText = std::holds_alternative<std::string>(V)
                                                    ? std::get<std::string>(V)
                                                    : std::to_string(std::get<std::uint64_t>(V));
                const auto Mode = parseProtocolMode(VersionText);
                if (!Mode)
                    throw ConfigError::invalid("run.mqtt.protocol_version", protocolModeError(VersionText));
                Mqtt.Protocol = *Mode;
                dropDeferred(DeferredErrors, "run.mqtt.protocol_version");
            }
            if (M.Authentication)
            {
                const auto Mode = parseAuthMode(*M.Authentication);
                if (!Mode)
                    throw ConfigError::invalid("run.mqtt.authentication", authModeError(*M.Authentication));
                Mqtt.Authentication = *Mode;
                dropDeferred(DeferredErrors, "run.mqtt.authentication");
            }
            convert("run.mqtt.auth_cache_s", M.AuthCacheS, Mqtt.AuthCacheSeconds);
            convert("run.mqtt.auth_max_concurrent", M.AuthMaxConcurrent, Mqtt.AuthMaxConcurrent);
            if (M.AuthMaxConcurrent && Mqtt.AuthMaxConcurrent == 0)
                throw ConfigError::invalid("run.mqtt.auth_max_concurrent", "must be at least 1");
            convert("run.mqtt.auth_max_failures", M.AuthMaxFailures, Mqtt.AuthThrottle.MaxFailures);
            convertSeconds("run.mqtt.auth_failure_window_s", M.AuthFailureWindowS, Mqtt.AuthThrottle.Window);
            convertSeconds("run.mqtt.auth_block_s", M.AuthBlockS, Mqtt.AuthThrottle.Block);
            convert("run.mqtt.auth_max_pending_per_ip", M.AuthMaxPendingPerIp, Mqtt.AuthThrottle.MaxPendingPerIp);
            setString(M.CertChain, Mqtt.CertChain);
            setString(M.CertPrivateKey, Mqtt.CertPrivateKey);
            setString(M.SessionDatabaseUrl, Mqtt.SessionDatabaseUrl);
            if (M.Limits)
            {
                const FileLimits &L = *M.Limits;
                BrokerLimits &Limits = Mqtt.Limits;
                convert("run.mqtt.limits.max_packet_size", L.MaxPacketSize, Limits.MaxPacketSize);
                // announced to MQTT 5 clients as Maximum Packet Size, where 0 is a protocol error; and a CONNECT has
                // to fit
                if (L.MaxPacketSize && Limits.MaxPacketSize < MIN_MAX_PACKET_SIZE)
                    throw ConfigError::invalid("run.mqtt.limits.max_packet_size",
                                               "must be at least " + std::to_string(MIN_MAX_PACKET_SIZE));
                convert("run.mqtt.limits.max_connections", L.MaxConnections, Limits.MaxConnections);
                convert("run.mqtt.limits.max_connections_per_ip", L.MaxConnectionsPerIp, Limits.MaxConnectionsPerIp);
                convert("run.mqtt.limits.max_subscriptions_per_session", L.MaxSubscriptionsPerSession,
                        Limits.MaxSubscriptionsPerSession);
                convert("run.mqtt.limits.max_pending_send_bytes", L.MaxPendingSendBytes, Limits.MaxPendingSendBytes);
                convert("run.mqtt.limits.connect_timeout_s", L.ConnectTimeoutS, Limits.ConnectTimeoutSeconds);
                convert("run.mqtt.limits.receive_maximum", L.ReceiveMaximum, Limits.ReceiveMaximum);
                // 0 is a protocol error as a Receive Maximum; every queued entry owns one of 65535 packet ids
                if (L.ReceiveMaximum && Limits.ReceiveMaximum == 0)
                    throw ConfigError::invalid("run.mqtt.limits.receive_maximum", "must be at least 1");
                convert("run.mqtt.limits.max_queued_messages", L.MaxQueuedMessages, Limits.MaxQueuedMessages);
                if (L.MaxQueuedMessages && (Limits.MaxQueuedMessages < 1 || Limits.MaxQueuedMessages > 65535))
                    throw ConfigError::invalid("run.mqtt.limits.max_queued_messages", "must be between 1 and 65535");
                convert("run.mqtt.limits.session_expiry_max_s", L.SessionExpiryMaxS, Limits.SessionExpiryMaxSeconds);
                convert("run.mqtt.limits.max_persistent_sessions", L.MaxPersistentSessions,
                        Limits.MaxPersistentSessions);
            }
        }
        if (Run.Rest)
        {
            convert("run.rest.port", Run.Rest->Port, Rest.Port);
            setString(Run.Rest->CertChain, Rest.CertChain);
            setString(Run.Rest->CertPrivateKey, Rest.CertPrivateKey);
        }
        if (Run.History)
        {
            const FileHistory &H = *Run.History;
            setString(H.DatabaseUrl, History.DatabaseUrl);
            convert("run.history.retention_days", H.RetentionDays, History.RetentionDays);
            convert("run.history.checkpoint_interval_s", H.CheckpointIntervalS, History.CheckpointIntervalSeconds);
            convert("run.history.queue_capacity", H.QueueCapacity, History.QueueCapacity);
            convert("run.history.batch_size", H.BatchSize, History.BatchSize);
            convert("run.history.flush_interval_ms", H.FlushIntervalMs, History.FlushIntervalMs);
        }
        if (Run.Api)
        {
            setString(Run.Api->Listen, Api.Listen);
            setString(Run.Api->DatabaseUrl, Api.DatabaseUrl);
            if (Run.Api->BehindProxy)
                Api.BehindProxy = toBool("run.api.behind_proxy", *Run.Api->BehindProxy);
        }
        if (Run.Twin)
        {
            if (Run.Twin->PublishDerivedValues)
                Twin.PublishDerivedValues = toBool("run.twin.publish_derived_values", *Run.Twin->PublishDerivedValues);
            if (Run.Twin->ReloadOnConnect)
                Twin.ReloadOnConnect = toBool("run.twin.reload_on_connect", *Run.Twin->ReloadOnConnect);
        }
    }

    std::string Config::describe() const
    {
        std::ostringstream Out;
        Out << *this;
        return Out.str();
    }

    // -------------------------------------------------------------------------------------------------------------
    // Redacted output
    // -------------------------------------------------------------------------------------------------------------

    std::ostream &operator<<(std::ostream &Out, const SysmlConfig &V)
    {
        // user:password@ in the URL is a secret (Rust prints the URL as it is)
        return Out << "SysmlConfig { url: " << debugQuote(redactUrl(V.Url)) << ", port: " << V.Port
                   << ", username: " << debugQuote(V.Username) << ", password: \"<redacted>\", application_key: \""
                   << redacted(V.ApplicationKey) << "\" }";
    }

    std::ostream &operator<<(std::ostream &Out, const ThrottleConfig &V)
    {
        return Out << "ThrottleConfig { max_failures: " << V.MaxFailures << ", window_ms: " << V.Window.count()
                   << ", block_ms: " << V.Block.count() << ", max_pending_per_ip: " << V.MaxPendingPerIp << " }";
    }

    std::ostream &operator<<(std::ostream &Out, const MqttConfig &V)
    {
        Out << "MqttConfig { port: " << V.Port << ", protocol: " << protocolModeToString(V.Protocol)
            << ", authentication: " << authModeToString(V.Authentication) << ", auth_cache_s: " << V.AuthCacheSeconds
            << ", auth_max_concurrent: " << V.AuthMaxConcurrent << ", auth_throttle: " << V.AuthThrottle
            << ", cert_chain: " << debugQuote(V.CertChain) << ", cert_private_key: " << debugQuote(V.CertPrivateKey)
            << ", session_database_url: \"" << redacted(V.SessionDatabaseUrl) << "\", limits: ";
        printLimits(Out, V.Limits);
        return Out << " }";
    }

    std::ostream &operator<<(std::ostream &Out, const RestConfig &V)
    {
        return Out << "RestConfig { port: " << V.Port << ", cert_chain: " << debugQuote(V.CertChain)
                   << ", cert_private_key: " << debugQuote(V.CertPrivateKey) << " }";
    }

    std::ostream &operator<<(std::ostream &Out, const HistoryConfig &V)
    {
        return Out << "HistoryConfig { database_url: \"" << redacted(V.DatabaseUrl)
                   << "\", retention_days: " << V.RetentionDays
                   << ", checkpoint_interval_s: " << V.CheckpointIntervalSeconds
                   << ", queue_capacity: " << V.QueueCapacity << ", batch_size: " << V.BatchSize
                   << ", flush_interval_ms: " << V.FlushIntervalMs << " }";
    }

    std::ostream &operator<<(std::ostream &Out, const ApiConfig &V)
    {
        return Out << "ApiConfig { listen: " << debugQuote(V.Listen) << ", database_url: \"" << redacted(V.DatabaseUrl)
                   << "\", behind_proxy: " << (V.BehindProxy ? "true" : "false") << " }";
    }

    std::ostream &operator<<(std::ostream &Out, const TwinConfig &V)
    {
        return Out << "TwinConfig { publish_derived_values: " << (V.PublishDerivedValues ? "true" : "false")
                   << ", reload_on_connect: " << (V.ReloadOnConnect ? "true" : "false") << " }";
    }

    std::ostream &operator<<(std::ostream &Out, const Config &V)
    {
        Out << "Config { sysml: " << V.Sysml << ", mqtt: " << V.Mqtt << ", rest: " << V.Rest
            << ", history: " << V.History << ", api: " << V.Api << ", twin: " << V.Twin << ", config_file: ";
        if (V.ConfigFile)
            Out << "Some(" << debugQuote(*V.ConfigFile) << ")";
        else
            Out << "None";
        Out << ", deferred: [";
        bool First = true;
        for (const Config::Deferred &D : V.deferred())
        {
            Out << (First ? "" : ", ") << "Deferred { file_key: " << debugQuote(D.FileKey)
                << ", cli_key: " << debugQuote(D.CliKey) << ", message: " << debugQuote(D.Message) << " }";
            First = false;
        }
        return Out << "] }";
    }
}
