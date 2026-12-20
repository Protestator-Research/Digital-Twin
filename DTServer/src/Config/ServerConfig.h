#pragma once

// Configuration and command line of the server. Port of DTServerRust/src/config.rs.
//
// Precedence: default < command line < configuration file < environment (DT_* variables). A key that is present in
// the file overrides the command line. Missing keys keep their previous value. Command line values that are invalid
// only count as errors in Config::validate() if the file did not override them.
//
// Typical use:
//     Config C = Config::fromArgs(Args);        // reads the file named by instance.config, applies the environment
// Tests and tools can do the steps themselves: fromCliMap(parseCli(Args)), applyJson(Text), applyEnv(Lookup),
// validate(). All of them throw ConfigError.
//
// Secrets (passwords, application key, database URLs) are never part of an error message and are shown as
// "<redacted>" by operator<< and describe().

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "Auth/Authenticator.h"
#include "Auth/SysmlAuthOptions.h"
#include "Auth/ThrottleConfig.h"
#include "Broker/Limits.h"
#include "Broker/Protocol.h"

namespace DIGITAL_TWIN_SERVER
{
    /** The command line keys, in the order of the C++ `ARGUMENTS` enum of the former server. */
    enum class Argument
    {
        SysmlUrl,
        SysmlPort,
        SysmlUsername,
        SysmlPassword,
        InstanceMqttPort,
        InstanceMqttProtocolVersion,
        InstanceMqttAuthentication,
        InstanceMqttCertChain,
        InstanceMqttCertPrivateKey,
        InstanceConfig,
        /** An application key instead of user name and password. */
        SysmlApplicationKey
    };

    /** Every argument, in declaration order. */
    const std::vector<Argument> &allArguments();
    /** The key as it appears on the command line ("sysml.url", ...). */
    const char *argumentKey(Argument Key);
    /** The default value ("localhost", "8088", ...); empty for the keys without default. */
    const char *argumentDefault(Argument Key);

    /** Error of reading or checking the configuration. */
    class ConfigError : public std::runtime_error
    {
    public:
        enum class Kind
        {
            /** The configuration file cannot be read. */
            Read,
            /** The configuration file is not valid JSON or has a value of the wrong type. */
            Parse,
            /** A value is invalid (not a number, out of range, not allowed). */
            Invalid
        };

        /** "cannot read configuration file <path>: <reason>" */
        static ConfigError read(const std::string &Path, const std::string &Reason);
        /** "invalid configuration file: <detail>" */
        static ConfigError parse(const std::string &Detail);
        /** "invalid value for <key>: <message>" */
        static ConfigError invalid(const std::string &Key, const std::string &Message);

        Kind kind() const { return ErrorKind; }
        /** The configuration key (Invalid only) or the file path (Read only); empty otherwise. */
        const std::string &key() const { return ErrorKey; }

    private:
        ConfigError(Kind ErrorKind, std::string Key, const std::string &Message);

        Kind ErrorKind;
        std::string ErrorKey;
    };

    /**
     * Maps command line arguments like the former C++ server: for every key, an argument that CONTAINS the key as
     * substring provides the next argument as value; the first match wins. The first element (program name) is
     * skipped. An argument that is the last one has no value.
     */
    std::map<Argument, std::string> parseCli(const std::vector<std::string> &Args);

    /** Looks up an environment variable; nullopt if it is not set. */
    using EnvLookup = std::function<std::optional<std::string>(const std::string &Name)>;
    /** The lookup of the real process environment. */
    EnvLookup systemEnvironment();

    /** Smallest accepted `run.mqtt.limits.max_packet_size` in bytes. */
    inline constexpr std::uint32_t MIN_MAX_PACKET_SIZE = 64;

    /** Parses the text form of a boolean setting: true/yes/on/1 and false/no/off/0, case insensitive, blanks ignored. */
    std::optional<bool> parseBool(std::string_view Text);

    /**
     * Seconds to milliseconds without overflow: a value above `Max` (or whose milliseconds would not fit into the
     * duration) becomes `Max`. Rust accepts any u64 of seconds.
     */
    constexpr std::chrono::milliseconds secondsToMillisecondsSaturating(std::uint64_t Seconds,
                                                                        std::chrono::milliseconds Max)
    {
        const std::uint64_t MaxMs = static_cast<std::uint64_t>(Max.count());
        if (Seconds > MaxMs / 1000)
            return Max;
        return std::chrono::milliseconds(static_cast<std::int64_t>(Seconds * 1000));
    }

    struct SysmlConfig
    {
        std::string Url;
        std::uint16_t Port = 0;
        std::string Username;
        std::string Password;
        /**
         * Application key of the SysMLv2 server (`sysml.application_key`, env `DT_SYSML_APPLICATION_KEY`). If it is
         * not empty it is used INSTEAD of Username and Password for the server's own session (the MQTT client
         * logins are not affected). A secret: never logged. Config::validate() removes surrounding whitespace and
         * rejects what cannot be sent in a header.
         */
        std::string ApplicationKey;

        friend bool operator==(const SysmlConfig &, const SysmlConfig &) = default;
    };

    struct MqttConfig
    {
        std::uint16_t Port = 0;
        /** MQTT versions the broker accepts (`run.mqtt.protocol_version`: "3.1.1", "5" or "both"). */
        ProtocolMode Protocol = ProtocolMode::V311;
        /** How MQTT clients are authenticated (`run.mqtt.authentication`: "none" or "sysml", default "sysml"). */
        AuthMode Authentication = AuthMode::Sysml;
        /** Seconds a successful login is remembered (`run.mqtt.auth_cache_s`, default 300, 0 = no cache). */
        std::uint64_t AuthCacheSeconds = DEFAULT_AUTH_CACHE_TTL_S;
        /** Maximum number of simultaneous login requests to the SysML backend (`auth_max_concurrent`, at least 1). */
        std::size_t AuthMaxConcurrent = DEFAULT_AUTH_MAX_CONCURRENT;
        /** `auth_max_failures` 5, `auth_failure_window_s` 60, `auth_block_s` 10, `auth_max_pending_per_ip` 4. */
        ThrottleConfig AuthThrottle;
        std::string CertChain;
        std::string CertPrivateKey;
        /**
         * Database that keeps the sessions of clients that outlive their connection (`run.mqtt.session_database_url`,
         * `DT_MQTT_SESSION_DATABASE_URL`). May contain a password, never logged. Empty (the default): the sessions
         * are kept in memory only. There is no fallback to the history database.
         */
        std::string SessionDatabaseUrl;
        BrokerLimits Limits;

        /**
         * The options of the SysML authenticator, as DTServerRust/src/main.rs builds them: cache TTL from
         * `AuthCacheSeconds` (saturating at MAX_AUTH_DURATION, no overflow), `MaxConcurrent` from `AuthMaxConcurrent`,
         * everything else default.
         */
        SysmlAuthOptions sysmlAuthOptions() const
        {
            SysmlAuthOptions Options;
            Options.CacheTtl = secondsToMillisecondsSaturating(AuthCacheSeconds, MAX_AUTH_DURATION);
            Options.MaxConcurrent = AuthMaxConcurrent;
            return Options;
        }

        friend bool operator==(const MqttConfig &, const MqttConfig &) = default;
    };

    /** `run.rest.*`. Parsed but not used yet. */
    struct RestConfig
    {
        std::uint16_t Port = 8090;
        std::string CertChain;
        std::string CertPrivateKey;

        friend bool operator==(const RestConfig &, const RestConfig &) = default;
    };

    /** `run.history.*`. The values are passed to the history store as they are. */
    struct HistoryConfig
    {
        /** May contain a password, never logged. Empty: no history. */
        std::string DatabaseUrl;
        /** 0 keeps the data forever. */
        std::uint32_t RetentionDays = 0;
        /** Seconds between two checkpoints of the full state. 0 switches the interval checkpoints off. */
        std::uint32_t CheckpointIntervalSeconds = 600;
        /** Rows (not change sets) that may wait for the writer. */
        std::uint32_t QueueCapacity = 10'000;
        /** Rows per insert. */
        std::uint32_t BatchSize = 500;
        std::uint32_t FlushIntervalMs = 200;

        friend bool operator==(const HistoryConfig &, const HistoryConfig &) = default;
    };

    /** `run.api.*`: the read-only REST API over the history database. */
    struct ApiConfig
    {
        /** Socket address to listen on (`127.0.0.1:8080`). Empty (default): the API is disabled. */
        std::string Listen;
        /** May contain a password, never logged. Empty: the history database URL is used. */
        std::string DatabaseUrl;
        /**
         * The API is only reachable through a reverse proxy that sets or appends `X-Forwarded-For` (default false).
         * Then the client address for the login throttling is the last entry of that header. Switch it on only if
         * nothing but the proxy can reach the API port.
         */
        bool BehindProxy = false;

        /** The database URL the API connects with: its own, or else the history URL. */
        const std::string &effectiveDatabaseUrl(const HistoryConfig &History) const
        {
            return DatabaseUrl.empty() ? History.DatabaseUrl : DatabaseUrl;
        }

        friend bool operator==(const ApiConfig &, const ApiConfig &) = default;
    };

    /** `run.twin.*`: the behaviour of the twin logic. */
    struct TwinConfig
    {
        /** Publish the values of variables the model changed as a consequence of a client update (default true). */
        bool PublishDerivedValues = true;
        /** Load the twin again on every `connectToTwin` (default false). */
        bool ReloadOnConnect = false;

        friend bool operator==(const TwinConfig &, const TwinConfig &) = default;
    };

    class Config
    {
    public:
        SysmlConfig Sysml;
        MqttConfig Mqtt;
        RestConfig Rest;
        HistoryConfig History;
        ApiConfig Api;
        TwinConfig Twin;
        /** Path given by `instance.config`, if any. */
        std::optional<std::string> ConfigFile;

        /** A value that is invalid and only counts as error if nothing overrides it (public for operator==). */
        struct Deferred
        {
            /** Key in the JSON file that overrides the command line value. */
            std::string FileKey;
            std::string CliKey;
            std::string Message;

            friend bool operator==(const Deferred &, const Deferred &) = default;
        };

        /** Settings from defaults and command line only (no file). Invalid ports are reported by validate(). */
        static Config fromCliMap(const std::map<Argument, std::string> &Cli);

        /**
         * Builds the configuration from the process arguments (first element is the program name), reads the file
         * named by `instance.config`, applies the environment overrides and validates. Throws ConfigError.
         */
        static Config fromArgs(const std::vector<std::string> &Args, const EnvLookup &Env = systemEnvironment());

        /** Same as fromArgs() for the arguments of main(). */
        static Config fromMain(int Argc, const char *const *Argv, const EnvLookup &Env = systemEnvironment());

        /**
         * Applies the JSON configuration file on top of the current values. Missing keys keep their value. Throws
         * ConfigError (Parse or Invalid); values read before the error stay applied.
         */
        void applyJson(std::string_view Json);

        /**
         * Environment overrides, they beat the file and the command line: DT_SYSML_PASSWORD,
         * DT_SYSML_APPLICATION_KEY, DT_HISTORY_DATABASE_URL, DT_MQTT_SESSION_DATABASE_URL, DT_API_LISTEN,
         * DT_API_DATABASE_URL, DT_API_BEHIND_PROXY, DT_TWIN_PUBLISH_DERIVED_VALUES, DT_TWIN_RELOAD_ON_CONNECT. Empty
         * values are ignored; an invalid boolean is reported by validate().
         */
        void applyEnv(const EnvLookup &Env);

        /**
         * Fails (ConfigError::Invalid) if a command line or environment value is still invalid after the file was
         * applied, or the application key is unusable. Returns the configuration with the key trimmed.
         */
        Config validate() const;

        /** The configuration as text, secrets replaced by "<redacted>" (same as operator<<). */
        std::string describe() const;

        const std::vector<Deferred> &deferred() const { return DeferredErrors; }

        friend bool operator==(const Config &, const Config &) = default;

    private:
        /** Invalid command line values, see validate(). */
        std::vector<Deferred> DeferredErrors;
    };

    // Redacted descriptions, like the Rust Debug impls: passwords, application key and database URLs are shown as
    // "<redacted>" (an empty application key / URL as an empty string).
    std::ostream &operator<<(std::ostream &Out, const SysmlConfig &Value);
    std::ostream &operator<<(std::ostream &Out, const ThrottleConfig &Value);
    std::ostream &operator<<(std::ostream &Out, const MqttConfig &Value);
    std::ostream &operator<<(std::ostream &Out, const RestConfig &Value);
    std::ostream &operator<<(std::ostream &Out, const HistoryConfig &Value);
    std::ostream &operator<<(std::ostream &Out, const ApiConfig &Value);
    std::ostream &operator<<(std::ostream &Out, const TwinConfig &Value);
    std::ostream &operator<<(std::ostream &Out, const Config &Value);
}
