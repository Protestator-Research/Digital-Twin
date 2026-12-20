#include "Logging/Log.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        std::mutex &outputMutex()
        {
            // leaked on purpose: abandoned threads may still log after `main` returned (see Log.h)
            static std::mutex &Mutex = *new std::mutex;
            return Mutex;
        }

        Log::Sink &sinkStorage()
        {
            static Log::Sink &Sink = *new Log::Sink;
            return Sink;
        }

        std::string trimLower(std::string_view Text)
        {
            while (!Text.empty() && std::isspace(static_cast<unsigned char>(Text.front())))
                Text.remove_prefix(1);
            while (!Text.empty() && std::isspace(static_cast<unsigned char>(Text.back())))
                Text.remove_suffix(1);
            std::string Result(Text);
            std::transform(Result.begin(), Result.end(), Result.begin(),
                           [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
            return Result;
        }
    }

    const char *logLevelLabel(LogLevel Level)
    {
        switch (Level)
        {
        case LogLevel::Trace:
            return "TRACE";
        case LogLevel::Debug:
            return "DEBUG";
        case LogLevel::Info:
            return "INFO ";
        case LogLevel::Warn:
            return "WARN ";
        case LogLevel::Error:
            return "ERROR";
        }
        return "?????";
    }

    std::optional<LogLevel> parseLogLevel(std::string_view Text)
    {
        const std::string Value = trimLower(Text);
        if (Value == "trace")
            return LogLevel::Trace;
        if (Value == "debug")
            return LogLevel::Debug;
        if (Value == "info")
            return LogLevel::Info;
        if (Value == "warn" || Value == "warning")
            return LogLevel::Warn;
        if (Value == "error")
            return LogLevel::Error;
        return std::nullopt;
    }

    std::atomic<int> &Log::levelStorage()
    {
        static std::atomic<int> &Level = *new std::atomic<int>{static_cast<int>(LogLevel::Info)};
        return Level;
    }

    bool Log::enabled(LogLevel Level)
    {
        return static_cast<int>(Level) >= levelStorage().load(std::memory_order_relaxed);
    }

    LogLevel Log::level()
    {
        return static_cast<LogLevel>(levelStorage().load(std::memory_order_relaxed));
    }

    void Log::setLevel(LogLevel Level)
    {
        levelStorage().store(static_cast<int>(Level), std::memory_order_relaxed);
    }

    LogLevel Log::initFromEnvironment()
    {
        // std::getenv is flagged by MSVC (C4996) although the value is only read from the main thread at start.
        const char *Value = std::getenv("DT_LOG"); // NOLINT(concurrency-mt-unsafe)
        return initFromValue(Value);
    }

    LogLevel Log::initFromValue(const char *Value)
    {
        if (Value == nullptr)
        {
            setLevel(LogLevel::Info);
            return LogLevel::Info;
        }
        if (const auto Parsed = parseLogLevel(Value))
        {
            setLevel(*Parsed);
            return *Parsed;
        }
        setLevel(LogLevel::Info);
        // The invalid text itself is not echoed unbounded: cap it, it comes from the environment.
        std::string Shown(Value);
        if (Shown.size() > 32)
            Shown.resize(32);
        DT_LOG_WARN() << "invalid DT_LOG value \"" << Shown
                      << "\" (expected trace, debug, info, warn or error), using info";
        return LogLevel::Info;
    }

    void Log::setSink(Sink NewSink)
    {
        std::lock_guard<std::mutex> Lock(outputMutex());
        sinkStorage() = std::move(NewSink);
    }

    std::string Log::formatTimestamp(std::chrono::system_clock::time_point Time)
    {
        using namespace std::chrono;
        const auto Millis = duration_cast<milliseconds>(Time.time_since_epoch());
        const auto Seconds = duration_cast<std::chrono::seconds>(Millis);
        // floor for times before 1970 is not needed, the clock is far past the epoch
        const long long Fraction = (Millis - Seconds).count();
        const std::time_t Raw = static_cast<std::time_t>(Seconds.count());
        std::tm Parts{};
#ifdef _WIN32
        gmtime_s(&Parts, &Raw);
#else
        gmtime_r(&Raw, &Parts);
#endif
        char Buffer[40];
        std::snprintf(Buffer, sizeof(Buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ", Parts.tm_year + 1900,
                      Parts.tm_mon + 1, Parts.tm_mday, Parts.tm_hour, Parts.tm_min, Parts.tm_sec, Fraction);
        return Buffer;
    }

    void Log::write(LogLevel Level, const std::string &Message)
    {
        if (!enabled(Level))
            return;
        std::string Line = formatTimestamp(std::chrono::system_clock::now());
        Line += ' ';
        Line += logLevelLabel(Level);
        Line += ' ';
        Line += Message;

        std::lock_guard<std::mutex> Lock(outputMutex());
        if (const Sink &S = sinkStorage())
        {
            S(Line);
            return;
        }
        Line += '\n';
        std::fwrite(Line.data(), 1, Line.size(), stderr);
        std::fflush(stderr);
    }

    ScopedLogCapture::ScopedLogCapture() : Captured(std::make_shared<State>()), PreviousLevel(Log::level())
    {
        Log::setLevel(LogLevel::Trace);
        std::shared_ptr<State> Target = Captured;
        Log::setSink([Target](const std::string &Line) {
            std::lock_guard<std::mutex> Lock(Target->Mutex);
            Target->Lines.push_back(Line);
        });
    }

    ScopedLogCapture::~ScopedLogCapture()
    {
        Log::setSink(nullptr);
        Log::setLevel(PreviousLevel);
    }

    std::vector<std::string> ScopedLogCapture::lines() const
    {
        std::lock_guard<std::mutex> Lock(Captured->Mutex);
        return Captured->Lines;
    }

    std::string ScopedLogCapture::text() const
    {
        std::string Result;
        for (const std::string &Line : lines())
        {
            Result += Line;
            Result += '\n';
        }
        return Result;
    }

    bool ScopedLogCapture::contains(std::string_view Needle) const
    {
        return text().find(Needle) != std::string::npos;
    }
}
