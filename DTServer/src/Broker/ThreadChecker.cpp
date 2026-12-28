#include "Broker/ThreadChecker.h"

#ifdef DT_BROKER_THREAD_CHECKS
#include <cstdio>
#include <cstdlib>
#endif

namespace DigitalTwin::Server
{
    void ThreadChecker::check([[maybe_unused]] const char *Where) const
    {
#ifdef DT_BROKER_THREAD_CHECKS
        const std::thread::id Self = std::this_thread::get_id();
        std::thread::id Expected;
        if (Owner.compare_exchange_strong(Expected, Self) || Expected == Self)
            return;
        std::fprintf(stderr, "broker state touched from a second thread in %s\n", Where);
        std::fflush(stderr);
        std::abort();
#endif
    }
}
