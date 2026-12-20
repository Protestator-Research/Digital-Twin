#include "Twin/StoreMonitor.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <string>

#include "Logging/Log.h"
#include "Twin/TwinThreads.h"

namespace DIGITAL_TWIN_SERVER
{
    std::optional<ConnectionEvent> ConnectionWatch::observe(bool Connected, std::chrono::milliseconds SinceStart)
    {
        if (Connected)
        {
            std::optional<ConnectionEvent> Event;
            if (!Up)
                Event = ConnectionEvent::Connected;
            Up = true;
            EverConnected = true;
            Warned = false;
            return Event;
        }
        if (Up)
        {
            Up = false;
            Warned = true;
            return ConnectionEvent::Lost;
        }
        if (!EverConnected && !Warned && SinceStart >= StoreConnectGrace)
        {
            Warned = true;
            return ConnectionEvent::StillNotConnected;
        }
        return std::nullopt;
    }

    struct StoreMonitor::State
    {
        std::shared_ptr<TwinBackend> Backend;
        std::chrono::milliseconds Interval{2000};
        std::mutex Mutex;
        std::condition_variable Condition;
        bool StopRequested = false;
        bool Stopped = false;
        std::atomic<bool> Abandoned{false};
        TwinDetail::ManagedThread Logger;
    };

    namespace
    {
        StoreStats readStats(TwinBackend &Backend)
        {
            try
            {
                return Backend.storeStats();
            }
            catch (const std::exception &Error)
            {
                DT_LOG_WARN() << "reading the history store statistics failed: " << Error.what();
            }
            catch (...)
            {
                DT_LOG_WARN() << "reading the history store statistics failed";
            }
            return {};
        }

    }

    namespace
    {
        void logStoreStatsImpl(TwinBackend &Backend, std::chrono::milliseconds Interval, std::mutex &Mutex,
                               std::condition_variable &Condition, const bool &StopRequested)
        {
            const auto Started = TwinDetail::SteadyClock::now();
            StoreStats Last;
            ConnectionWatch Watch;
            std::uint64_t Ticks = 0;
            auto NextTick = Started; // the first tick is immediate, like a tokio interval
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> Lock(Mutex);
                    if (Condition.wait_until(Lock, NextTick, [&] { return StopRequested; }))
                        return;
                }
                // like tokio's MissedTickBehavior::Skip: a tick that was missed (a slow read) is not made up for
                NextTick = std::max(NextTick + Interval, TwinDetail::SteadyClock::now());
                ++Ticks;
                const StoreStats Stats = readStats(Backend); // only reads counters
                const auto SinceStart =
                    std::chrono::duration_cast<std::chrono::milliseconds>(TwinDetail::SteadyClock::now() - Started);
                const std::optional<ConnectionEvent> Event = Watch.observe(Stats.Connected, SinceStart);
                if (Event)
                switch (*Event)
                {
                case ConnectionEvent::Connected:
                    DT_LOG_INFO() << "history database connected";
                    break;
                case ConnectionEvent::Lost:
                    DT_LOG_WARN() << "history database connection LOST: changes are queued (and dropped when the queue "
                                     "is full) until the C++ core connects again; see its [DigitalTwinStore] messages "
                                     "on stderr";
                    break;
                case ConnectionEvent::StillNotConnected:
                    DT_LOG_WARN() << "history database NOT connected " << (StoreConnectGrace.count() / 1000)
                                  << " s after the start: changes are queued (and dropped when the queue is full); see "
                                     "the [DigitalTwinStore] messages of the C++ core on stderr";
                    break;
                }
                if (Ticks % 5 == 0 && Stats != Last)
                {
                    // `pending`, `written` and `dropped` count rows, not change sets
                    DT_LOG_INFO() << "history connected=" << (Stats.Connected ? "true" : "false")
                                  << " pending_rows=" << Stats.Pending << " written_rows=" << Stats.Written
                                  << " dropped_rows=" << Stats.Dropped << " retries=" << Stats.Retries
                                  << " checkpoints=" << Stats.Checkpoints;
                    Last = Stats;
                }
            }
        }
    }

    std::unique_ptr<StoreMonitor> StoreMonitor::start(std::shared_ptr<TwinBackend> Backend, const StoreSettings &Settings,
                                                      std::chrono::milliseconds Interval)
    {
        if (Settings.DatabaseUrl.empty())
        {
            DT_LOG_INFO() << "history is disabled: no run.history.database_url or DT_HISTORY_DATABASE_URL";
            return nullptr;
        }
        BackendStatus Configured = BackendStatus::fail({BackendError::Kind::Failed, "history store setup ended abnormally"});
        try
        {
            Configured = Backend->configureStore(Settings);
        }
        catch (const std::exception &Error)
        {
            Configured = BackendStatus::fail(
                {BackendError::Kind::Failed, std::string("history store setup ended abnormally: ") + Error.what()});
        }
        catch (...)
        {
        }
        if (!Configured.ok())
        {
            DT_LOG_ERROR() << "history is NOT recorded: cannot start the history store: " << Configured.error().what();
            return nullptr;
        }
        // describe() redacts the URL
        DT_LOG_INFO() << "history store configured: the C++ core connects to PostgreSQL in the background (watch "
                         "`connected` in the history log lines) "
                      << Settings.describe();

        auto Shared = std::make_shared<State>();
        Shared->Backend = std::move(Backend);
        Shared->Interval = Interval.count() > 0 ? Interval : std::chrono::milliseconds(1);
        std::shared_ptr<State> Own = Shared;
        Shared->Logger = TwinDetail::ManagedThread([Own] {
            logStoreStatsImpl(*Own->Backend, Own->Interval, Own->Mutex, Own->Condition, Own->StopRequested);
        });
        return std::unique_ptr<StoreMonitor>(new StoreMonitor(std::move(Shared)));
    }

    StoreMonitor::StoreMonitor(std::shared_ptr<State> Shared) : Shared(std::move(Shared)) {}

    StoreMonitor::~StoreMonitor()
    {
        stop();
    }

    bool StoreMonitor::abandonedThreads() const
    {
        return Shared->Abandoned.load();
    }

    void StoreMonitor::stop(std::chrono::milliseconds Timeout)
    {
        {
            std::lock_guard<std::mutex> Lock(Shared->Mutex);
            if (Shared->Stopped)
                return;
            Shared->Stopped = true;
            Shared->StopRequested = true;
        }
        Shared->Condition.notify_all();
        // The logger only reads counters and wakes at once on the signal; if a read hangs it is aborted like the Rust
        // task is: given a short bound, then abandoned (it must not delay the shutdown of the store).
        if (!Shared->Logger.joinFor(TwinDetail::SteadyClock::now() + std::chrono::milliseconds(250)))
        {
            DT_LOG_DEBUG() << "the history statistics logger did not stop at once and is abandoned";
            if (Shared->Logger.abandon())
                Shared->Abandoned = true;
        }

        std::shared_ptr<TwinBackend> Backend = Shared->Backend;
        auto Result = std::make_shared<BackendStatus>(BackendStatus::fail({BackendError::Kind::Failed, "no result"}));
        // the backend keeps the limit itself; the extra seconds are for the call to return
        const bool Returned = TwinDetail::runWithTimeout(Timeout + std::chrono::seconds(5), [Backend, Result, Timeout] {
            try
            {
                *Result = Backend->shutdownStore(Timeout);
            }
            catch (const std::exception &Error)
            {
                *Result = BackendStatus::fail(
                    {BackendError::Kind::Failed, std::string("history store shutdown ended abnormally: ") + Error.what()});
            }
            catch (...)
            {
                *Result = BackendStatus::fail({BackendError::Kind::Failed, "history store shutdown ended abnormally"});
            }
        });
        if (!Returned)
        {
            Shared->Abandoned = true;
            DT_LOG_WARN() << "history store did not stop within the time limit; queued changes may be lost";
            return;
        }
        if (Result->ok())
        {
            const StoreStats Stats = readStats(*Backend);
            DT_LOG_INFO() << "history store stopped written_rows=" << Stats.Written << " dropped_rows=" << Stats.Dropped
                          << " checkpoints=" << Stats.Checkpoints;
        }
        else
        {
            DT_LOG_WARN() << "history store did not stop cleanly: " << Result->error().what();
        }
    }
}
