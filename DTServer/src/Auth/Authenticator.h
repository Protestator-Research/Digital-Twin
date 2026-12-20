#pragma once

// Authentication of MQTT clients: the user name and password of the CONNECT packet are verified before the broker
// accepts the connection. Port of DTServerRust/src/auth/mod.rs. The only real implementation checks them against the
// SysMLv2 backend (SysmlAuthenticator, `POST <base>/login`, implemented in phase 2 in this module).
//
// Threading contract: Authenticator::check() is a BLOCKING call (HTTP request via libcurl, may take seconds). The
// broker lives on a single io_context thread and must never call it there: it runs check() on a worker thread pool and
// posts the AuthOutcome back to the io_context. Implementations must therefore be callable from several threads at the
// same time. A caller that gives up (client gone, shutdown) simply ignores the result; check() itself cannot be
// cancelled, so implementations must bound their runtime with the deadline they are given (see check()).
//
// libcurl: the SysML implementation uses libcurl, whose `curl_global_init` is NOT thread-safe. It is called exactly once
// in `main`, before any thread (io_context thread, worker pool, twin threads) is started, and `curl_global_cleanup`
// after all of them are joined. Implementations and tests that use curl outside `main` must do the same.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace DIGITAL_TWIN_SERVER
{
    /** Default `run.mqtt.auth_cache_s`: seconds a successful login is remembered. */
    inline constexpr std::uint64_t DEFAULT_AUTH_CACHE_TTL_S = 300;
    /** Default `run.mqtt.auth_max_concurrent`: simultaneous login requests to the backend. */
    inline constexpr std::size_t DEFAULT_AUTH_MAX_CONCURRENT = 8;

    /** Result of checking one set of credentials. */
    struct AuthOutcome
    {
        enum class Kind
        {
            /** The credentials are valid. */
            Accepted,
            /** The credentials are wrong (or unusable). */
            Rejected,
            /** The check could not be done (backend down, throttled, unexpected answer). */
            Unavailable
        };

        Kind Result = Kind::Rejected;
        /** Only for Unavailable: text for the log. Never contains the password or a token. */
        std::string Message;

        static AuthOutcome accepted() { return {Kind::Accepted, {}}; }
        static AuthOutcome rejected() { return {Kind::Rejected, {}}; }
        static AuthOutcome unavailable(std::string Reason) { return {Kind::Unavailable, std::move(Reason)}; }

        bool isAccepted() const { return Result == Kind::Accepted; }
        bool isRejected() const { return Result == Kind::Rejected; }
        bool isUnavailable() const { return Result == Kind::Unavailable; }

        friend bool operator==(const AuthOutcome &A, const AuthOutcome &B)
        {
            return A.Result == B.Result && A.Message == B.Message;
        }
    };

    /** Checks the credentials of a connecting MQTT client. */
    class Authenticator
    {
    public:
        virtual ~Authenticator() = default;

        /**
         * Verifies the credentials. Blocking, thread-safe (see the threading contract above). `Password` is the binary
         * password field of the CONNECT. Must never log or return the password.
         *
         * `Deadline` is the end of the login window of the connection (Rust session.rs ~l.780-795: the whole check,
         * including the wait in the queue, must fit into it). An implementation
         *  - returns `AuthOutcome::unavailable("login check timed out")` if the deadline has already passed when it
         *    starts (without making any request),
         *  - bounds every internal wait (the concurrency limiter, `run.mqtt.auth_max_concurrent`) by the deadline and
         *    returns the same Unavailable outcome if it expires while waiting,
         *  - bounds the HTTP request by the REMAINING time (Rust auth/sysml.rs ~l.194-196), also Unavailable on timeout.
         * The call stays blocking and thread-safe; the caller still ignores the result if it gave up earlier.
         */
        virtual AuthOutcome check(std::string_view Username, std::span<const std::uint8_t> Password,
                                  std::chrono::steady_clock::time_point Deadline) = 0;
    };

    /** How MQTT clients are authenticated (`run.mqtt.authentication`). */
    enum class AuthMode
    {
        /** Every client is accepted. */
        None,
        /** User name and password are checked against the SysMLv2 backend (default). */
        Sysml
    };

    /** The configuration value of a mode: "none" or "sysml". */
    inline const char *authModeToString(AuthMode Mode)
    {
        switch (Mode)
        {
        case AuthMode::None:
            return "none";
        case AuthMode::Sysml:
            return "sysml";
        }
        return "none";
    }

    /** Parses "none" or "sysml": surrounding blanks and letter case are ignored. Anything else is nullopt. */
    inline std::optional<AuthMode> parseAuthMode(std::string_view Text)
    {
        while (!Text.empty() && std::isspace(static_cast<unsigned char>(Text.front())))
            Text.remove_prefix(1);
        while (!Text.empty() && std::isspace(static_cast<unsigned char>(Text.back())))
            Text.remove_suffix(1);
        std::string Value(Text);
        std::transform(Value.begin(), Value.end(), Value.begin(),
                       [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
        if (Value == "none")
            return AuthMode::None;
        if (Value == "sysml")
            return AuthMode::Sysml;
        return std::nullopt;
    }
}
