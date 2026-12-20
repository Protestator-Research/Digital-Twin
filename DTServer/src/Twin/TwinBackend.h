#pragma once

// The interface between the twin logic and the model backend (the C++ libraries DigitalTwinLib, DigitalTwinStore,
// BackendCommunication). Port of DTServerRust/src/twin/backend.rs. The real implementation, FacadeBackend (the logic
// of DTServerRust/ffi/dt_facade.cpp), follows in phase 2 in this module.
//
// THREADING CONTRACT
//  * Every call BLOCKS (HTTP via libcurl, model parsing, database). The broker's io_context thread must never call
//    them: the twin service calls them from its own worker threads (download pool, forwarder threads).
//  * Implementations must be callable from several threads at the same time (up to the size of the download pool).
//  * SECRETS: passwords, application keys and database URLs never appear in a BackendError, in a log line or in the
//    output of describe() / operator<< of the types below. Use these helpers instead of formatting members yourself.

#include <chrono>
#include <cstdint>
#include <iosfwd>
#include <ostream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace DIGITAL_TWIN_SERVER
{
    /** A UUID in its canonical lower-case text form (`xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`); validated by the caller. */
    using Uuid = std::string;

    /** How the server's own session at the SysMLv2 server is established. */
    struct Credentials
    {
        enum class Kind
        {
            /**
             * User name and password: a login request is made and the returned token is used. A refused session
             * (HTTP 401) means the token expired; logging in again helps.
             */
            Password,
            /**
             * An application key, used directly as the bearer token. No request is made, so a wrong key is only noticed
             * by the first request. A refused session (HTTP 401) means the key is wrong, revoked or lacks rights; there
             * is nothing to renew.
             */
            ApplicationKey
        };

        Kind CredentialKind = Kind::Password;
        std::string Username;
        std::string Password;
        std::string ApplicationKey;

        static Credentials password(std::string Username, std::string Password)
        {
            return {Kind::Password, std::move(Username), std::move(Password), {}};
        }
        static Credentials applicationKey(std::string Key)
        {
            return {Kind::ApplicationKey, {}, {}, std::move(Key)};
        }

        bool isApplicationKey() const { return CredentialKind == Kind::ApplicationKey; }

        /** For logs: `Password(username="bob", password=<redacted>)` / `ApplicationKey(<redacted>)`. */
        std::string describe() const;

        friend bool operator==(const Credentials &, const Credentials &) = default;
    };
    std::ostream &operator<<(std::ostream &Stream, const Credentials &Value);

    /** A variable of a twin with the value it is published with after the load. */
    struct TwinElement
    {
        /** Topic path relative to the twin name (`Component/part/variable`). */
        std::string Path;
        /** `ValueEntity::getJson()` of the variable's type: `{"time_point": ..., "value": ...}`. */
        std::string InitialJson;

        friend bool operator==(const TwinElement &, const TwinElement &) = default;
    };

    /** Result of loading a twin: the topic base name and the variables below it. */
    struct TwinInfo
    {
        /** `DigitalTwinModel::digitalTwinName()`, the first topic level of everything the twin publishes. */
        std::string Name;
        /**
         * `DigitalTwinModel::getElementValueEntities()`. Functions are not part of it: their MQTT interface exists only
         * after `registerFunction`.
         */
        std::vector<TwinElement> Elements;

        friend bool operator==(const TwinInfo &, const TwinInfo &) = default;
    };

    /** How TwinBackend::connectTwin treats a twin whose model is already loaded. */
    enum class ConnectMode
    {
        /** Return the current state if the twin still references the commit the model was built from; otherwise load. */
        Auto,
        /** Load again whatever is loaded (the behaviour of loadTwin). */
        Reload,
        /**
         * Return the current state if a model is loaded. Makes no request to the server and never loads: without a model
         * the outcome is ConnectOutcome::Kind::NotLoaded.
         */
        Republish
    };

    /** What a TwinBackend::connectTwin call did. */
    struct ConnectOutcome
    {
        enum class Kind
        {
            /** The twin was loaded now; the elements are the initial values. */
            Loaded,
            /** A model was loaded already and the commit is unchanged; the elements are its current values. */
            Republished,
            /**
             * A model was loaded already; the check of the commit failed (`Reason`) and the model was kept. The
             * elements are its current values.
             */
            RepublishedUnchecked,
            /**
             * ConnectMode::Republish found no model (released or replaced meanwhile); nothing was done, the elements are
             * empty.
             */
            NotLoaded
        };

        Kind OutcomeKind = Kind::Loaded;
        /** Only for RepublishedUnchecked: why the check failed (no secrets). */
        std::string Reason;

        friend bool operator==(const ConnectOutcome &, const ConnectOutcome &) = default;
    };

    /** Result of TwinBackend::connectTwin. */
    struct TwinConnection
    {
        TwinInfo Info;
        ConnectOutcome Outcome;

        friend bool operator==(const TwinConnection &, const TwinConnection &) = default;
    };

    /** Settings of the history store of the backend (`run.history.*`). */
    struct StoreSettings
    {
        /** PostgreSQL URL, may contain a password: never logged. */
        std::string DatabaseUrl;
        /** 0 keeps the data forever. */
        std::uint32_t RetentionDays = 0;
        /**
         * Seconds between two checkpoints of the full state. 0 switches the interval checkpoints off (the checkpoints
         * at load, in a new month, after data loss and at shutdown remain).
         */
        std::uint32_t CheckpointIntervalSeconds = 0;
        /**
         * Maximum number of rows (not change sets) waiting for the writer; further ones are dropped and counted. 0
         * selects the default of the store, like for BatchSize and FlushIntervalMs.
         */
        std::uint32_t QueueCapacity = 0;
        /** Maximum number of rows per insert. */
        std::uint32_t BatchSize = 0;
        /** Maximum time rows wait before they are written. */
        std::uint32_t FlushIntervalMs = 0;

        /** For logs: the URL is shown as `<redacted>` (or empty if not set). */
        std::string describe() const;

        friend bool operator==(const StoreSettings &, const StoreSettings &) = default;
    };
    std::ostream &operator<<(std::ostream &Stream, const StoreSettings &Value);

    /** Counters of the history store of the backend. All zero and `Enabled == false` if it is not configured. */
    struct StoreStats
    {
        /** The store has been configured. */
        bool Enabled = false;
        /** The writer currently has a database connection. */
        bool Connected = false;
        /** Rows waiting for the writer (not change sets: one update can write several rows). */
        std::uint64_t Pending = 0;
        /** Rows written. */
        std::uint64_t Written = 0;
        /** Rows dropped because the queue was full. */
        std::uint64_t Dropped = 0;
        /** Repeated write attempts after errors. */
        std::uint64_t Retries = 0;
        /** Checkpoints written. */
        std::uint64_t Checkpoints = 0;

        friend bool operator==(const StoreStats &, const StoreStats &) = default;
    };

    /** What a client update of a variable caused in the model, see TwinBackend::updateVariable. */
    struct UpdateOutcome
    {
        /**
         * The variables the model changed besides the addressed one (linked variables, and the other paths of the
         * addressed variable if it is reachable under several). `Path` is the variable path relative to the twin name
         * (not necessarily a topic of the interface), `InitialJson` a value payload that carries the `time_point` of the
         * triggering payload.
         */
        std::vector<TwinElement> Derived;
        /** The functions the update triggered: `Path` is `<variablePath>/<functionName>`, `InitialJson` the payload. */
        std::vector<TwinElement> FunctionCalls;

        friend bool operator==(const UpdateOutcome &, const UpdateOutcome &) = default;
    };

    struct BackendError
    {
        enum class Kind
        {
            /** No real backend is linked into this binary. */
            NotAvailable,
            /**
             * The session at the backend is missing or expired (HTTP 401, not logged in). The twin logic logs in again
             * and retries once.
             */
            Unauthorized,
            /**
             * TwinBackend::connectTwin only: the project has no twin with this id (the listing worked). Nothing was
             * changed.
             */
            NotFound,
            /** The backend reported an error (HTTP error, parse error, unknown twin, ...). Never contains secrets. */
            Failed
        };

        Kind ErrorKind = Kind::Failed;
        std::string Message;

        /** The text of the error: "twin backend not available" for NotAvailable, else the message. */
        std::string what() const;

        friend bool operator==(const BackendError &, const BackendError &) = default;
    };

    /**
     * Either a value or a BackendError (C++20 has no std::expected). Created only through the factories ok(...) /
     * fail(...), so `return {};` or a bare value / error can never be mistaken for the other alternative.
     */
    template <typename T>
    class BackendResult
    {
    public:
        static BackendResult ok(T Value) { return BackendResult(std::move(Value), ValueTag{}); }
        static BackendResult fail(BackendError Error) { return BackendResult(std::move(Error), ErrorTag{}); }

        bool ok() const { return Content.index() == 0; }
        explicit operator bool() const { return ok(); }
        /** Precondition: ok(). */
        T &value() & { return std::get<0>(Content); }
        const T &value() const & { return std::get<0>(Content); }
        T &&value() && { return std::get<0>(std::move(Content)); }
        /** Precondition: !ok(). */
        const BackendError &error() const { return std::get<1>(Content); }

    private:
        struct ValueTag
        {
        };
        struct ErrorTag
        {
        };
        BackendResult(T Value, ValueTag) : Content(std::in_place_index<0>, std::move(Value)) {}
        BackendResult(BackendError Error, ErrorTag) : Content(std::in_place_index<1>, std::move(Error)) {}

        std::variant<T, BackendError> Content;
    };

    /** Result of a call without a value. */
    using BackendStatus = BackendResult<std::monostate>;

    inline BackendStatus backendOk()
    {
        return BackendStatus::ok(std::monostate{});
    }

    /** What the twin logic needs from the model library. Threading contract: see the top of this file. */
    class TwinBackend
    {
    public:
        virtual ~TwinBackend() = default;

        /**
         * Sets up the session at the Structura server and replaces the current one. With a password a login request is
         * made; with an application key nothing is sent (see Credentials). The password and the key must never be
         * logged or be part of an error.
         */
        virtual BackendStatus login(const std::string &Url, std::uint16_t Port, const Credentials &Login) = 0;

        /**
         * Downloads and parses the model of a twin and keeps it for registerFunction. Loading a twin that is already
         * loaded replaces the old model.
         */
        virtual BackendResult<TwinInfo> loadTwin(const Uuid &ProjectId, const Uuid &TwinId) = 0;

        /**
         * Answers a `connectToTwin` request with one call, so that the decision "is the twin loaded" and the values come
         * from one place. See ConnectMode. If a model of the twin is loaded and its commit is unchanged, nothing is
         * loaded: the result is the current state of the model (every variable, `<variable>/return`, function payloads,
         * including what registerFunction added), with payloads that carry the time of the call, and the model, the
         * history and everything else stay as they are. Otherwise (or with ConnectMode::Reload) it does what loadTwin
         * does; a project listing without the twin is NotFound. A refused session is Unauthorized, for a load as well
         * as for the check of the commit; any other failure of the check keeps the model
         * (ConnectOutcome::Kind::RepublishedUnchecked).
         */
        virtual BackendResult<TwinConnection> connectTwin(const Uuid &ProjectId, const Uuid &TwinId,
                                                          ConnectMode Mode) = 0;

        /**
         * Hands a `registerFunction` payload (valid JSON) to the model of the twin. Returns the delta: the elements the
         * registration newly created (paths relative to the twin name, like TwinInfo::Elements); only additions, empty
         * if nothing was created. The twin logic publishes them.
         */
        virtual BackendResult<std::vector<TwinElement>> registerFunction(const Uuid &TwinId,
                                                                         const std::string &RequestJson) = 0;

        /** Frees the model of the twin. Unknown twins are not an error. */
        virtual BackendStatus releaseTwin(const Uuid &TwinId) = 0;

        /**
         * Hands a client update of the value of a variable (`Path` relative to the twin name, valid value payload) to the
         * model. `ReceivedAtMs` is when the broker accepted the message (Unix time in milliseconds, UTC); the history
         * is ordered by it. Returns what the update caused (UpdateOutcome): the other variables the model changed as a
         * consequence and the function payloads that the update triggered. The twin logic publishes both. Both lists
         * are empty if the update had no consequences. With `Derive == false` the backend does not build the derived
         * values (`Derived` is empty).
         */
        virtual BackendResult<UpdateOutcome> updateVariable(const Uuid &TwinId, const std::string &Path,
                                                            const std::string &PayloadJson, std::int64_t ReceivedAtMs,
                                                            bool Derive) = 0;

        /**
         * Creates the history store and its housekeeping thread. Can be done once: a second call is an error. Twins
         * loaded before the call are not recorded. It does not touch the database and does not fail because it is down:
         * the store connects (and applies the schema) in the background, so success says nothing about the database.
         * `storeStats().Connected` tells whether there is a connection.
         */
        virtual BackendStatus configureStore(const StoreSettings &Settings) = 0;

        /** The counters of the history store; all zero if it is not configured. */
        virtual StoreStats storeStats() = 0;

        /** Writes the queued changes and a last checkpoint and stops the store, waiting at most `Timeout`. Blocks. */
        virtual BackendStatus shutdownStore(std::chrono::milliseconds Timeout) = 0;
    };

    /** Backend of a binary without a real backend: every request fails with "twin backend not available". */
    class UnavailableBackend final : public TwinBackend
    {
    public:
        BackendStatus login(const std::string &, std::uint16_t, const Credentials &) override;
        BackendResult<TwinInfo> loadTwin(const Uuid &, const Uuid &) override;
        BackendResult<TwinConnection> connectTwin(const Uuid &, const Uuid &, ConnectMode) override;
        BackendResult<std::vector<TwinElement>> registerFunction(const Uuid &, const std::string &) override;
        BackendStatus releaseTwin(const Uuid &) override;
        BackendResult<UpdateOutcome> updateVariable(const Uuid &, const std::string &, const std::string &,
                                                    std::int64_t, bool) override;
        BackendStatus configureStore(const StoreSettings &) override;
        StoreStats storeStats() override;
        BackendStatus shutdownStore(std::chrono::milliseconds) override;
    };
}
