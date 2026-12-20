#include "Logging/Log.h"

#include <gtest/gtest.h>

#include <chrono>
#include <regex>
#include <string>
#include <thread>
#include <vector>

using namespace DIGITAL_TWIN_SERVER;

TEST(LogLevelTest, ParsesNamesCaseInsensitively)
{
    EXPECT_EQ(parseLogLevel("trace"), LogLevel::Trace);
    EXPECT_EQ(parseLogLevel(" DEBUG "), LogLevel::Debug);
    EXPECT_EQ(parseLogLevel("Info"), LogLevel::Info);
    EXPECT_EQ(parseLogLevel("warn"), LogLevel::Warn);
    EXPECT_EQ(parseLogLevel("WARNING"), LogLevel::Warn);
    EXPECT_EQ(parseLogLevel("error"), LogLevel::Error);
    for (const char *Bad : {"", "verbose", "3", "off", "info,debug"})
        EXPECT_FALSE(parseLogLevel(Bad).has_value()) << Bad;
}

TEST(LogTest, TimestampIsRfc3339WithMilliseconds)
{
    // 2021-01-01T00:00:00.007Z
    const auto Time = std::chrono::system_clock::time_point(std::chrono::milliseconds(1609459200007LL));
    EXPECT_EQ(Log::formatTimestamp(Time), "2021-01-01T00:00:00.007Z");
}

TEST(LogTest, LineHasTimestampLevelAndMessage)
{
    ScopedLogCapture Capture;
    DT_LOG_INFO() << "hello " << 42;
    DT_LOG_ERROR() << "bad";
    const auto Lines = Capture.lines();
    ASSERT_EQ(Lines.size(), 2u);
    const std::regex Pattern(R"(^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z INFO  hello 42$)");
    EXPECT_TRUE(std::regex_match(Lines[0], Pattern)) << Lines[0];
    EXPECT_NE(Lines[1].find(" ERROR bad"), std::string::npos) << Lines[1];
}

TEST(LogTest, DisabledLevelDoesNotEvaluateOperands)
{
    ScopedLogCapture Capture;
    Log::setLevel(LogLevel::Warn);
    int Evaluated = 0;
    auto Count = [&Evaluated] { return ++Evaluated; };
    DT_LOG_INFO() << Count();
    DT_LOG_DEBUG() << Count();
    DT_LOG_WARN() << Count();
    EXPECT_EQ(Evaluated, 1);
    EXPECT_EQ(Capture.lines().size(), 1u);
    EXPECT_FALSE(Log::enabled(LogLevel::Info));
    EXPECT_TRUE(Log::enabled(LogLevel::Error));
}

TEST(LogTest, MacroIsSafeInUnbracedIfElse)
{
    ScopedLogCapture Capture;
    const bool Flag = false;
    if (Flag)
        DT_LOG_INFO() << "then";
    else
        DT_LOG_INFO() << "else";
    ASSERT_EQ(Capture.lines().size(), 1u);
    EXPECT_NE(Capture.lines()[0].find("else"), std::string::npos);
}

TEST(LogTest, EnvironmentValueSelectsLevel)
{
    const LogLevel Before = Log::level();
    {
        ScopedLogCapture Capture;
        EXPECT_EQ(Log::initFromValue("debug"), LogLevel::Debug);
        EXPECT_EQ(Log::level(), LogLevel::Debug);
        EXPECT_EQ(Log::initFromValue(nullptr), LogLevel::Info);
        EXPECT_TRUE(Capture.lines().empty());
    }
    Log::setLevel(Before);
}

TEST(LogTest, InvalidEnvironmentValueFallsBackToInfoWithOneWarning)
{
    const LogLevel Before = Log::level();
    {
        ScopedLogCapture Capture;
        EXPECT_EQ(Log::initFromValue("loud"), LogLevel::Info);
        EXPECT_EQ(Log::level(), LogLevel::Info);
        const auto Lines = Capture.lines();
        ASSERT_EQ(Lines.size(), 1u);
        EXPECT_NE(Lines[0].find("WARN"), std::string::npos);
        EXPECT_NE(Lines[0].find("loud"), std::string::npos);
    }
    Log::setLevel(Before);
}

TEST(LogTest, CaptureCanProveThatASecretIsNotLogged)
{
    ScopedLogCapture Capture;
    const std::string Secret = "hunter2";
    DT_LOG_INFO() << "login for user bob";
    EXPECT_TRUE(Capture.contains("bob"));
    EXPECT_FALSE(Capture.contains(Secret));
}

TEST(LogTest, CaptureRestoresLevelAndSink)
{
    const LogLevel Before = Log::level();
    {
        ScopedLogCapture Capture;
        EXPECT_EQ(Log::level(), LogLevel::Trace);
    }
    EXPECT_EQ(Log::level(), Before);
}

TEST(LogTest, ConcurrentWritersProduceWholeLines)
{
    ScopedLogCapture Capture;
    std::vector<std::thread> Threads;
    for (int T = 0; T < 4; ++T)
        Threads.emplace_back([T] {
            for (int I = 0; I < 200; ++I)
                DT_LOG_INFO() << "thread " << T << " line " << I << " end";
        });
    for (auto &Thread : Threads)
        Thread.join();
    const auto Lines = Capture.lines();
    ASSERT_EQ(Lines.size(), 800u);
    for (const auto &Line : Lines)
        EXPECT_EQ(Line.compare(Line.size() - 4, 4, " end"), 0) << Line;
}
