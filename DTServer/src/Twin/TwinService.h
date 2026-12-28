#pragma once

// Twin logic of the server (DigitalTwinServerInstanceManager::createDTTopicAndCallback and
// DigitalTwinManager::generateMQTTInterface of the old C++ server), written against TwinBackend and Hub. Port of
// DTServerRust/src/twin/mod.rs; the behaviour is specified in DTServerRust/README.md, "Twin logic".
//
// - Subscribes to `connectToTwin` on the hub. Every valid payload starts a download on a pool (default 4 worker threads).
//   Blocking backend calls never run on the broker's io_context thread: this service has its own threads.
// - At most one download per twin id at a time (a repeated request while one is queued or running is skipped and
//   logged), at most TwinOptions::MaxPending distinct twins pending. Errors are logged and counted, never fatal.
// - A twin that is loaded already is not loaded again: two steps (ConnectMode::Auto without the per-twin gate, then
//   ConnectMode::Republish under the gate), see the README.
// - After a load the interface is published through the hub: the typed initial value of every variable on
//   `<TwinName>/<element>` and the empty registration request on `<TwinName>/registerFunction`. Two forwarder threads per
//   twin (registrations: plain subscription; variable updates: Hub::subscribeClients) live until the twin is loaded again
//   or the service stops.
// - After a client update the derived values and then the function payloads are published (Origin::Server, which the
//   variable forwarder never hands back to the backend); the "Order on a topic" correction is implemented as specified.
//
// THREAD MODEL
//   run thread      blocks in HubSubscription::recv on `connectToTwin`; parses requests and queues downloads.
//   login thread    the login at startup (one-off).
//   download pool   PoolSize worker threads running the blocking backend calls of a request (login, connectTwin, ...).
//   forwarders      2 threads per loaded twin, each blocking in HubSubscription::recv; they make their backend calls
//                   (registerFunction, updateVariable) directly on their own thread while holding the per-twin gate.
//   stats logger    only with TwinOptions::Store (see StoreMonitor).
//   Stopping: TwinService::stop() sets the stop flag and interrupts the subscriptions (HubSubscription::interrupt).
//   The forwarders work off what is queued and end; running backend calls end; the twins are released; then the store.
//
// SHUTDOWN LIMITS (identical to Rust): the forwarders get the whole ForwarderDrainTimeout (5 s) (the download and login
// tasks are not waited for first, they get what is left of it afterwards, then they are abandoned), the release of the
// twins ReleaseTimeout (5 s) more; stop() waits at most both plus ShutdownMargin (15 s) for the service and
// then up to StoreShutdownTimeout (10 s) + 5 s for the store. A backend call cannot be interrupted: a thread whose call
// has not returned at its deadline is ABANDONED (detached) with a warning, exactly like the blocking thread that Rust
// leaves behind at runtime shutdown. Its result is discarded (a forwarder that was told to stop publishes nothing
// more); everything it uses is shared-owned, so it stays valid until it returns. This is the only place where a thread
// is ever detached. TwinService::abandonedThreads() tells `main` whether that happened, and then the process has to end
// with `std::quick_exit` / `_exit` (see there).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Hub/Hub.h"
#include "Twin/StoreMonitor.h"
#include "Twin/TwinBackend.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Number of parallel downloads (the C++ `DownloadPool` has 4 threads). */
    inline constexpr std::size_t DefaultTwinPoolSize = 4;

    /** Settings of the twin logic (mirrors Rust `TwinOptions` plus the SysMLv2 session and the store). */
    struct TwinOptions
    {
        // --- the session at the SysMLv2 server (passed to TwinBackend::login) ---
        std::string SysmlUrl;
        std::uint16_t SysmlPort = 0;
        /** See makeCredentials(). */
        Credentials Login;

        // --- twin logic ---
        /** Maximum number of downloads running in parallel. */
        std::size_t PoolSize = DefaultTwinPoolSize;
        /**
         * Maximum number of distinct twins queued or running; further requests are skipped (bounds memory against a client
         * that sends requests for endless random twin ids).
         */
        std::size_t MaxPending = 64;
        /** Capacity of the hub subscriptions of the twin logic. */
        std::size_t SubscriptionCapacity = 256;
        /**
         * How long a reload waits for a backend call of the old forwarders of the twin before it goes on (default 10 s).
         * The new forwarders then use a new gate, so a call that never returns cannot stall them. Also the time a
         * republication waits for the gate.
         */
        std::chrono::milliseconds ReloadGateTimeout{10000};
        /** `run.twin.publish_derived_values`: publish the values of the variables a client update changed in the model. */
        bool PublishDerivedValues = true;
        /**
         * `run.twin.reload_on_connect` (default false): load the twin again on every `connectToTwin`. Off: a twin that is
         * loaded already is not loaded again, its current state is published.
         */
        bool ReloadOnConnect = false;

        // --- shutdown limits (see the top of this file) ---
        /** How long shutdown waits for the forwarders and the running downloads (and their backend calls). */
        std::chrono::milliseconds ForwarderDrainTimeout{5000};
        /** How long shutdown waits for the release of the loaded twins in the backend. */
        std::chrono::milliseconds ReleaseTimeout{5000};
        /** Margin for the calls to return. */
        std::chrono::milliseconds ShutdownMargin{5000};
        /**
         * How long the twin logic waits for the delivery of its own publications (Hub::flush) before it records the time
         * of the publication (see "Order on a topic"). Only reached if the broker's io thread is stuck; the time is then
         * recorded anyway and a warning is logged once.
         */
        std::chrono::milliseconds PublishFlushTimeout{5000};

        // --- the history store (`run.history.*`) ---
        /**
         * If set (and the URL is not empty), TwinService::start() configures the store of the backend before anything is
         * loaded, logs its statistics, and TwinService::stop() shuts it down last (after the release of the twins). Empty
         * URL or nullopt: no history (logged once).
         */
        std::optional<StoreSettings> Store;
        /** Limit for the write of the queue and the last checkpoint at shutdown. */
        std::chrono::milliseconds StoreShutdownTimeout{10000};
        /** Interval of the connection check of the store (2 s; the counters are logged every fifth tick). */
        std::chrono::milliseconds StoreStatsInterval{2000};

        /** The outer limit of the service's own shutdown (without the store): 15 s with the defaults. */
        std::chrono::milliseconds shutdownTimeout() const
        {
            return ForwarderDrainTimeout + ReleaseTimeout + ShutdownMargin;
        }
    };

    /**
     * With an application key the key replaces user name and password (no login request is made, see Credentials);
     * otherwise user name and password.
     */
    Credentials makeCredentials(const std::string &Username, const std::string &Password, const std::string &ApplicationKey);

    /** Counters of the twin logic. Read them from any thread. */
    struct TwinStats
    {
        /** Valid `connectToTwin` requests received. */
        std::atomic<std::uint64_t> Requests{0};
        /** Payloads on `connectToTwin` that are not valid requests. */
        std::atomic<std::uint64_t> Malformed{0};
        /** Requests skipped because the twin was already being downloaded, or too many were pending. */
        std::atomic<std::uint64_t> Skipped{0};
        /** Requests that ended in an error (login or load). */
        std::atomic<std::uint64_t> Failed{0};
        /** Twins loaded and published. */
        std::atomic<std::uint64_t> Loaded{0};
        /** Logins repeated because a download was refused as unauthorized (never with an application key). */
        std::atomic<std::uint64_t> Relogins{0};
        /** Downloads refused as unauthorized with an application key configured: the key is not accepted. */
        std::atomic<std::uint64_t> KeyRejected{0};
        /** Messages seen on the `<TwinName>/registerFunction` topics (including the server's own request). */
        std::atomic<std::uint64_t> RegistrationMessages{0};
        /** Registrations handed to the backend. */
        std::atomic<std::uint64_t> RegistrationsForwarded{0};
        /** Registrations ignored (server's own request, malformed, nameless). */
        std::atomic<std::uint64_t> RegistrationsIgnored{0};
        /**
         * Elements not published: the path is no valid topic (wildcards, empty levels, NUL) or the initial value is no
         * valid value payload (including values the C++ side could not serialize).
         */
        std::atomic<std::uint64_t> ElementsSkipped{0};
        /** Derived values (variables the model changed as a consequence of a client update) published. */
        std::atomic<std::uint64_t> DerivedPublished{0};
        /** Derived values not published: not part of the published interface, or no valid value payload. */
        std::atomic<std::uint64_t> DerivedSkipped{0};
        /** Republications skipped because a backend call of a forwarder held the gate longer than the reload timeout. */
        std::atomic<std::uint64_t> RepublishSkipped{0};
        /** Requests for a twin that was loaded already (and still references its commit): its state was republished. */
        std::atomic<std::uint64_t> Republished{0};
        /** Like Republished, but the check of the commit failed (server not reachable, session refused); model kept. */
        std::atomic<std::uint64_t> RepublishedUnchecked{0};
        /** Client values published again because a derived value may have overtaken them on the same topic. */
        std::atomic<std::uint64_t> DerivedEchoes{0};
    };

    /** Result of TwinService::start(): the service, or why it could not be started. */
    class TwinService;
    struct TwinStartResult
    {
        std::unique_ptr<TwinService> Service;
        /** The `connectToTwin` subscription failed (set exactly when Service is null). */
        std::optional<HubError> Error;

        explicit operator bool() const { return Service != nullptr; }
    };

    /** Handle to the running twin logic. Destroying it stops it (see stop()). */
    class TwinService
    {
    public:
        /**
         * Subscribes to `connectToTwin` (so no request after this call is missed), configures the store if
         * TwinOptions::Store asks for it (this call BLOCKS for TwinBackend::configureStore, which does not touch the
         * database; call it from `main`, not from the io_context thread) and starts the service. The login to the backend
         * is started in the background; a failed login is logged and retried before every download.
         */
        static TwinStartResult start(Hub HubHandle, std::shared_ptr<TwinBackend> Backend, TwinOptions Options);

        /** Calls stop(). */
        ~TwinService();
        TwinService(const TwinService &) = delete;
        TwinService &operator=(const TwinService &) = delete;

        const TwinStats &stats() const;

        /** Number of twins whose request is queued or running (the "in progress" set; a request for one of them is skipped). */
        std::size_t pendingDownloads() const;

        /** Number of threads waiting for the per-twin gate of `Twin` (diagnostics, used by the tests to order events). */
        std::size_t gateWaiters(const std::string &Twin) const;

        /**
         * Stops the service: queued downloads are abandoned, the forwarders work off their queue (at most
         * ForwarderDrainTimeout together with the calls they have running), the loaded twins are released (at most
         * ReleaseTimeout more), then the store gets StoreShutdownTimeout to write its queue. Idempotent and thread-safe;
         * blocks. Call it AFTER the broker was closed, so that the service sees the end of the hub (it also works before).
         */
        void stop();

        /**
         * True if stop() (or the destructor) had to ABANDON (detach) a thread: a backend call that did not return by its
         * deadline (forwarder, download, login, release, the store's shutdown). Such a thread may still be running when
         * `main` returns; it is harmless as long as the process then ends at once: it drops everything it does after stop()
         * (publishes and logs nothing, the hub handle is dropped, the logger is a leaked singleton), but it still holds
         * the backend. `main` MUST therefore end the process with `std::quick_exit` / `_exit` (no static destruction,
         * like the process exit of the Rust server) when this returns true, instead of returning normally. Valid after
         * stop().
         */
        bool abandonedThreads() const;

        /**
         * Waits until the service has ended on its own (the hub was closed and the shutdown steps up to the release of
         * the twins are done), at most `Timeout`. Returns whether it has ended. Does not stop the store; call stop().
         */
        bool waitUntilEnded(std::chrono::milliseconds Timeout = std::chrono::hours(24 * 365)) const;

    private:
        struct Impl;
        explicit TwinService(std::shared_ptr<Impl> State);
        std::shared_ptr<Impl> State;
    };

    // ------------------------------------------------------------------------------------------------------------------
    // Helpers of the twin logic, public so that they can be unit tested (the Rust `mod tests`).

    /**
     * A twin name is the first topic level of everything the twin publishes and the filter `<name>/registerFunction` is
     * subscribed to, so it must not contain wildcards or separators. Returns the reason if the name is not usable.
     * Re-implemented locally (the Twin library does not link the Broker library).
     */
    std::optional<std::string_view> checkTwinName(std::string_view Name);

    /** An element path below the twin name: non-empty levels, no wildcards, no NUL. */
    bool validElementPath(std::string_view Path);

    /** True if the payload has the shape of a function payload (a JSON object with `parameters`), valid or not. */
    bool isFunctionPayload(std::string_view Json);

    /** The paths of the elements that a client may write to: all but the function payloads. */
    std::unordered_set<std::string> forwardablePaths(const std::vector<TwinElement> &Elements);

    struct DerivedTopics
    {
        std::vector<TwinElement> Topics;
        std::size_t Dropped = 0;
    };

    /**
     * Maps the derived values of an update to the topics of the interface: a variable that has a function attached is
     * listed as `<variable>/return`, any other as `<variable>`; `Paths` is the set of listed variable topics. A variable
     * that is not listed, and a value that is no valid value payload, is dropped.
     */
    DerivedTopics derivedTopics(std::vector<TwinElement> Derived, const std::unordered_set<std::string> &Paths);

    /**
     * The error for a download that the SysMLv2 server refused with HTTP 401 although an application key is configured.
     * `Reason` is the text of the backend; the key itself is never part of it.
     */
    BackendError applicationKeyRejected(std::string_view Reason);
}
