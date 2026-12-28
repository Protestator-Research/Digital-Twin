// main() of DigitalTwinServerTests (all tests of all modules): GTest, the log level and libcurl.
//
// Every test normally runs in a process of its own (ctest, see CMakeLists.txt), so nothing here may depend on a test that ran
// before. That is also required: the REST API (Drogon) can be started only once per process, so running the executable
// without ctest, or with a filter that covers several API or Server tests, fails all but the first of them ("run this test in
// its own process"); use --gtest_filter=Suite.Test. The twin facade tests share ONE session per process in the same way.

#include <cstdlib>
#include <cstring>

#include <curl/curl.h>
#include <gtest/gtest.h>

#include "Logging/Log.h"

namespace
{
    // curl_global_init is not thread-safe: it is done once, before any thread (broker, workers, twin) starts, like in main()
    // of the server. Registered once for all tests (the SysML authenticator tests and the server tests use libcurl).
    class CurlEnvironment final : public ::testing::Environment
    {
    public:
        void SetUp() override { ASSERT_EQ(curl_global_init(CURL_GLOBAL_DEFAULT), CURLE_OK); }
        void TearDown() override { curl_global_cleanup(); }
    };
}

int main(int Argc, char **Argv)
{
    testing::InitGoogleTest(&Argc, Argv);
    // only warnings and errors (the broker logs every connection at info level), unless DT_LOG asks for more
    DIGITAL_TWIN_SERVER::Log::setLevel(DIGITAL_TWIN_SERVER::LogLevel::Warn);
    char *Wanted = nullptr;
#ifdef _WIN32
    std::size_t Length = 0;
    _dupenv_s(&Wanted, &Length, "DT_LOG");
#else
    if (const char *Value = std::getenv("DT_LOG"))
        Wanted = strdup(Value);
#endif
    if (Wanted != nullptr && *Wanted != '\0')
        DIGITAL_TWIN_SERVER::Log::initFromValue(Wanted); // the server's own parser
    std::free(Wanted);
    ::testing::AddGlobalTestEnvironment(new CurlEnvironment);
    return RUN_ALL_TESTS();
}
