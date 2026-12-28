// The debug-only single-thread check of the broker state (ThreadChecker.h). Only meaningful when the library is built
// with DT_BROKER_THREAD_CHECKS (Debug builds, or -DDT_BROKER_THREAD_CHECKS=ON); otherwise the test only checks that the
// calls are harmless.

#include "Broker/BrokerCore.h"

#include <boost/asio/io_context.hpp>

#include <gtest/gtest.h>

#include <thread>
#include <utility>

using namespace DIGITAL_TWIN_SERVER;
namespace asio = boost::asio;

TEST(ThreadCheckerTest, TheFirstThreadBindsAndAnotherThreadIsRefused)
{
    ThreadChecker Checker;
    Checker.check("test");
    Checker.check("test"); // the same thread again is fine
#ifdef DT_BROKER_THREAD_CHECKS
    EXPECT_DEATH(
        {
            std::thread Other([&] { Checker.check("other thread"); });
            Other.join();
        },
        "second thread");
#endif
    Checker.reset();
    std::thread Rebound([&] { Checker.check("rebound"); });
    Rebound.join();
}

TEST(ThreadCheckerTest, BrokerStateUsedFromTwoThreadsIsRefusedInDebugBuilds)
{
    asio::io_context Context;
    BrokerCoreOptions Options;
    auto Core = BrokerCore::create(Context.get_executor(), std::move(Options));
    EXPECT_EQ(Core->clientCount(), 0u);
#ifdef DT_BROKER_THREAD_CHECKS
    EXPECT_DEATH(
        {
            std::thread Other([&] { Core->clientCount(); });
            Other.join();
        },
        "second thread");
#endif
    // the hub is the one part that other threads may use
    std::thread Other([&] { EXPECT_TRUE(Core->hub().subscribe("#", 1)); });
    Other.join();
}
