#pragma once

// Small thread-safe leveled logger that writes to stderr.
//
// API (streaming macros, the only way to log):
//
//     DT_LOG_INFO() << "listening on " << Address << ":" << Port;
//     DT_LOG_WARN() << "...";           // DT_LOG_TRACE / DEBUG / INFO / WARN / ERROR
//
// The level check happens BEFORE anything after the macro is evaluated, so disabled levels cost one atomic load and
// the stream operands are not evaluated at all (do not put side effects in them).
//
// Output line:  <UTC time, RFC 3339 with milliseconds> <LEVEL> <message>
//               2026-12-18T09:30:12.345Z INFO  listening on 0.0.0.0:1883
// The message is written as is; callers should log single lines.
//
// Level: Log::initFromEnvironment() reads the environment variable DT_LOG (trace, debug, info, warn, error; case
// insensitive; default info). An invalid value selects info and logs one warning. Without that call the level is info.
//
// Threading: every function is thread-safe. A line is written atomically (lines of different threads never mix).
//
// Sinks: a sink is called while the output mutex is held. It must NOT log (no DT_LOG_* inside a sink: deadlock) and
// must be quick. Log::setSink() must not be called from inside a sink either.
//
// Shutdown: the global state of the logger (level, mutex, sink) is a leaked singleton that is never destroyed, so
// logging is safe at any time, also from an abandoned (detached) thread after `main` returned. A sink that was set must
// stay valid for that, or be removed with setSink(nullptr) before the objects it uses are destroyed.
//
// Secrets: NEVER log passwords, tokens, application keys or database URLs with credentials. Tests use ScopedLogCapture
// to assert that a secret does not appear in anything that was logged.
//
// Testing: Log::setSink() replaces stderr by a function that receives every complete line (without line break).
// ScopedLogCapture does that with RAII and also sets the level to trace for its lifetime.

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace DIGITAL_TWIN_SERVER
{
    enum class LogLevel
    {
        Trace = 0,
        Debug = 1,
        Info = 2,
        Warn = 3,
        Error = 4
    };

    /** Name of a level in the log line: "TRACE", "DEBUG", "INFO ", "WARN ", "ERROR" (all five characters). */
    const char *logLevelLabel(LogLevel Level);

    /** Parses trace, debug, info, warn (or warning), error; case insensitive, surrounding blanks are ignored. */
    std::optional<LogLevel> parseLogLevel(std::string_view Text);

    class Log
    {
    public:
        /** Receives every complete line (no trailing line break). */
        using Sink = std::function<void(const std::string &Line)>;

        /** True if a message of this level is written. Cheap (one atomic load). */
        static bool enabled(LogLevel Level);

        static LogLevel level();
        static void setLevel(LogLevel Level);

        /**
         * Reads DT_LOG and sets the level. Invalid value: level info and one warning. Returns the level that is
         * active afterwards.
         */
        static LogLevel initFromEnvironment();

        /** Same as initFromEnvironment() with the value of DT_LOG given explicitly (nullptr: not set). */
        static LogLevel initFromValue(const char *Value);

        /** Replaces stderr by `NewSink`; an empty function restores stderr. Not nestable: see ScopedLogCapture. */
        static void setSink(Sink NewSink);

        /** Writes one line (timestamp and level are added). Use the macros instead of calling this. */
        static void write(LogLevel Level, const std::string &Message);

        /** Formats a timestamp like the log lines do (UTC, RFC 3339, milliseconds); exposed for tests. */
        static std::string formatTimestamp(std::chrono::system_clock::time_point Time);

    private:
        static std::atomic<int> &levelStorage();
    };

    /** Collects one log line; writes it when destroyed. Created by the DT_LOG_* macros. */
    class LogLine
    {
    public:
        explicit LogLine(LogLevel Level) : Level(Level) {}
        LogLine(const LogLine &) = delete;
        LogLine &operator=(const LogLine &) = delete;
        ~LogLine() { Log::write(Level, Stream.str()); }

        std::ostringstream &stream() { return Stream; }

    private:
        LogLevel Level;
        std::ostringstream Stream;
    };

    /**
     * Redirects the log into memory for the lifetime of the object and sets the level to trace. The previous level is
     * restored, the sink goes back to stderr. Only one at a time, and not while other threads are logging unrelated
     * messages that the test does not expect.
     */
    class ScopedLogCapture
    {
    public:
        ScopedLogCapture();
        ScopedLogCapture(const ScopedLogCapture &) = delete;
        ScopedLogCapture &operator=(const ScopedLogCapture &) = delete;
        ~ScopedLogCapture();

        /** The lines captured so far. */
        std::vector<std::string> lines() const;
        /** All lines joined by line breaks. */
        std::string text() const;
        /** True if any captured line contains `Needle`. */
        bool contains(std::string_view Needle) const;

    private:
        struct State
        {
            mutable std::mutex Mutex;
            std::vector<std::string> Lines;
        };
        std::shared_ptr<State> Captured;
        LogLevel PreviousLevel;
    };
}

// The `if (...) {} else` form keeps the macro safe inside an unbraced if/else and skips the operands when disabled.
#define DT_LOG_AT(LEVEL)                                                                                           \
    if (!::DIGITAL_TWIN_SERVER::Log::enabled(LEVEL))                                                               \
    {                                                                                                              \
    }                                                                                                              \
    else                                                                                                           \
        ::DIGITAL_TWIN_SERVER::LogLine(LEVEL).stream()

#define DT_LOG_TRACE() DT_LOG_AT(::DIGITAL_TWIN_SERVER::LogLevel::Trace)
#define DT_LOG_DEBUG() DT_LOG_AT(::DIGITAL_TWIN_SERVER::LogLevel::Debug)
#define DT_LOG_INFO() DT_LOG_AT(::DIGITAL_TWIN_SERVER::LogLevel::Info)
#define DT_LOG_WARN() DT_LOG_AT(::DIGITAL_TWIN_SERVER::LogLevel::Warn)
#define DT_LOG_ERROR() DT_LOG_AT(::DIGITAL_TWIN_SERVER::LogLevel::Error)
