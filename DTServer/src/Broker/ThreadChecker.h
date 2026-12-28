#pragma once

// Debug-only guard for objects that live on exactly one thread (the io_context thread of the broker).
//
// check() remembers the thread of its first call and aborts (with a message on stderr) if a later call comes from
// another thread. It is compiled in when the library is built with DT_BROKER_THREAD_CHECKS (set for Debug builds by
// DTServer/CMakeLists.txt, or with -DDT_BROKER_THREAD_CHECKS=ON); otherwise check() does nothing. The check lives in
// ThreadChecker.cpp, so every translation unit sees the same behaviour (no ODR difference).
//
// An object that is constructed on one thread and then handed to the io_context thread is fine: nothing is bound
// before the first check(). reset() unbinds (used by tests that run the io_context on another thread afterwards).

#include <atomic>
#include <thread>

namespace DIGITAL_TWIN_SERVER
{
    class ThreadChecker
    {
    public:
        /** Binds to the calling thread on the first call; aborts if called from another thread later (checks enabled only). */
        void check(const char *Where) const;
        /** Forgets the bound thread. */
        void reset() { Owner.store(std::thread::id()); }

    private:
        mutable std::atomic<std::thread::id> Owner{std::thread::id()};
    };
}
