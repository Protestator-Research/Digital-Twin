#pragma once

// Internal thread helpers of the twin service (not part of the public API).
//
// The twin logic runs on its own threads and must be able to stop within documented limits even when a backend call
// never returns. A std::thread cannot be cancelled, so a thread that has not ended at its deadline is DETACHED (this is
// the C++ counterpart of the abandoned `spawn_blocking` thread that Rust leaves behind at runtime shutdown). It is the
// only place where a thread is detached; everything such a thread uses is owned by shared_ptr, so it stays valid.

#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <utility>

#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER::TwinDetail
{
    using SteadyClock = std::chrono::steady_clock;

    /** A thread that can be joined with a deadline and, if it does not end, abandoned (detached). */
    class ManagedThread
    {
    public:
        ManagedThread() = default;

        /** `Name` identifies the thread in the log if its body ends with an exception (which twin, which forwarder). */
        explicit ManagedThread(std::function<void()> Body, std::string Name = "twin thread")
            : State(std::make_shared<Flag>())
        {
            std::shared_ptr<Flag> Own = State;
            Handle = std::thread([Own, Body = std::move(Body), Name = std::move(Name)]() mutable {
                try
                {
                    Body();
                }
                catch (const std::exception &Error)
                {
                    // a body must handle its own errors; nothing may escape a thread, but it must not go unnoticed
                    DT_LOG_ERROR() << Name << " ended with an exception: " << Error.what();
                }
                catch (...)
                {
                    DT_LOG_ERROR() << Name << " ended with an unknown exception";
                }
                Body = nullptr; // release what the body holds before the end is announced
                {
                    std::lock_guard<std::mutex> Lock(Own->Mutex);
                    Own->Done = true;
                }
                Own->Condition.notify_all();
            });
        }

        ManagedThread(const ManagedThread &) = delete;
        ManagedThread &operator=(const ManagedThread &) = delete;
        ManagedThread(ManagedThread &&) noexcept = default;
        ManagedThread &operator=(ManagedThread &&Other) noexcept
        {
            if (this != &Other)
            {
                abandon();
                Handle = std::move(Other.Handle);
                State = std::move(Other.State);
            }
            return *this;
        }

        /** A thread that is still running when the object dies is abandoned, never joined (it may be the thread itself). */
        ~ManagedThread() { abandon(); }

        bool started() const { return State != nullptr; }

        /** True if the body has returned (the thread may still be winding down). */
        bool finished() const
        {
            if (!State)
                return true;
            std::lock_guard<std::mutex> Lock(State->Mutex);
            return State->Done;
        }

        /** Waits until `Deadline`; if the body ended, joins and returns true. Otherwise returns false (still running). */
        bool joinFor(SteadyClock::time_point Deadline)
        {
            if (!State)
                return true;
            {
                std::unique_lock<std::mutex> Lock(State->Mutex);
                if (!State->Condition.wait_until(Lock, Deadline, [&] { return State->Done; }))
                    return false;
            }
            if (Handle.joinable())
                Handle.join();
            return true;
        }

        /** Detaches the thread. Returns true if its body was still running (a thread was really left behind). */
        bool abandon()
        {
            if (!Handle.joinable())
                return false;
            const bool Running = !finished();
            Handle.detach();
            return Running;
        }

    private:
        struct Flag
        {
            std::mutex Mutex;
            std::condition_variable Condition;
            bool Done = false;
        };

        std::thread Handle;
        std::shared_ptr<Flag> State;
    };

    /** Runs `Fn` on a new thread and waits at most `Timeout`. Returns false (and abandons the thread) on a timeout. */
    inline bool runWithTimeout(std::chrono::milliseconds Timeout, std::function<void()> Fn,
                               std::string Name = "twin helper thread")
    {
        ManagedThread Worker(std::move(Fn), std::move(Name));
        if (Worker.joinFor(SteadyClock::now() + Timeout))
            return true;
        Worker.abandon();
        return false;
    }

    /** A one-shot latch for stop/ended signals. */
    class Event
    {
    public:
        void set()
        {
            {
                std::lock_guard<std::mutex> Lock(Mutex);
                Flag = true;
            }
            Condition.notify_all();
        }
        bool isSet() const
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            return Flag;
        }
        /** Waits until the event is set or `Timeout` has passed; returns whether it is set. */
        bool waitFor(std::chrono::milliseconds Timeout) const
        {
            std::unique_lock<std::mutex> Lock(Mutex);
            return Condition.wait_for(Lock, Timeout, [&] { return Flag; });
        }

    private:
        mutable std::mutex Mutex;
        mutable std::condition_variable Condition;
        bool Flag = false;
    };
}
