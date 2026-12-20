#pragma once

// Configuration, supervision and shutdown of the history store of the backend (the C++ core writes the history, this
// server only configures it and watches it). Port of `start_store`, `log_store_stats`, `ConnectionWatch` and
// `stop_store` of DTServerRust/src/main.rs; TwinService owns one when TwinOptions::Store is set, but the class can be
// used on its own.
//
// Starting the store does NOT touch the database: configureStore() creates the store and returns, the store connects in
// the background. Whether there is a connection is the `Connected` field of the statistics: the monitor logs
// `history database connected` / `... connection LOST` / `... NOT connected` as soon as it changes (checked every 2 s) and
// the other counters (`pending_rows`, `written_rows`, `dropped_rows`, `retries`, `checkpoints`) every 10 s, only when they
// changed. The database URL is never logged.

#include <chrono>
#include <memory>
#include <optional>

#include "Twin/TwinBackend.h"

namespace DIGITAL_TWIN_SERVER
{
    /** How long the store has to connect before a missing connection is worth a warning. */
    inline constexpr std::chrono::milliseconds StoreConnectGrace{30000};

    /** Time the store gets to write its queue and the last checkpoint at shutdown. */
    inline constexpr std::chrono::milliseconds StoreShutdownLimit{10000};

    /** What the connection state of the history store means for the log. */
    enum class ConnectionEvent
    {
        /** Connected (the first time, or again after a loss). */
        Connected,
        /** The connection was there and is gone. */
        Lost,
        /** There was never a connection and the grace period is over. */
        StillNotConnected
    };

    /**
     * Turns the observed `Connected` flag into log events. At startup the store is not connected for a moment, which is
     * not worth a warning: that comes only if it stays that way for StoreConnectGrace, or when a connection is lost.
     */
    class ConnectionWatch
    {
    public:
        /** `SinceStart`: time since the store was configured. */
        std::optional<ConnectionEvent> observe(bool Connected, std::chrono::milliseconds SinceStart);

    private:
        bool Up = false;
        bool EverConnected = false;
        bool Warned = false;
    };

    class StoreMonitor
    {
    public:
        /**
         * Configures the store of `Backend` (BLOCKS for the duration of TwinBackend::configureStore, which does not
         * touch the database) and starts the thread that logs the statistics every `Interval` (2 s; the counters every
         * fifth tick). Returns nullptr, after logging the reason, if the history is not recorded: no database URL, or the
         * backend cannot start the store (the server goes on without history).
         */
        static std::unique_ptr<StoreMonitor> start(std::shared_ptr<TwinBackend> Backend, const StoreSettings &Settings,
                                                   std::chrono::milliseconds Interval = std::chrono::seconds(2));

        /** Calls stop(). */
        ~StoreMonitor();
        StoreMonitor(const StoreMonitor &) = delete;
        StoreMonitor &operator=(const StoreMonitor &) = delete;

        /**
         * Stops the logger, then lets the store write what is queued, waiting at most `Timeout` (+ 5 s for the call to
         * return; the backend keeps the limit itself). If the call does not return, its thread is abandoned and a warning
         * is logged. Idempotent; blocks.
         */
        void stop(std::chrono::milliseconds Timeout = StoreShutdownLimit);

        /** True if stop() had to abandon a thread (the logger, or the call of shutdownStore that did not return). */
        bool abandonedThreads() const;

    private:
        struct State;
        explicit StoreMonitor(std::shared_ptr<State> Shared);
        std::shared_ptr<State> Shared;
    };
}
