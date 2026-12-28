#pragma once

// What of Drogon's (Trantor's) own log lines reaches the log of the server, and in which form.
//
// Drogon writes one line per event: `<date> <time>.<micro> UTC <thread> <LEVEL> <message> - <file>:<line>`. The lines of the
// HTTP layer can contain text that a client chose (a request target, the value of an `Expect` header), so every line is
// cut to a fixed length (at a character boundary) and escaped before it is logged: control characters (below 0x20, 0x7f and
// the C1 range U+0080..U+009F) and every byte that is not part of valid UTF-8 become `\xNN`. One kind of line is dropped:
//   * `creating path`: Drogon creates a tree of upload directories at start (`Utilities.cc` createPath); the API takes no
//     uploads, so the path is one that cannot be created and Drogon reports 256 errors (see UNUSABLE_UPLOAD_PATH).
// One warning is replaced by a fixed text and logged at most once in ten seconds: the one about an unsupported `Expect`
// value (`HttpRequestParser.cc`, `417ExpectationFailed for "<value>"`; the value belongs to the client; the relay refuses
// every `Expect` itself, so only a local process that talks to the backend port directly can cause it). Drogon's "too much
// connections" line is not special-cased any more: the backend never gets more connections than the relay's pool holds.
// Everything else is logged: FATAL and ERROR lines as errors (Drogon ends the process after a FATAL line, so the line must
// not be lost), WARN as warnings, the rest as debug.

#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>

namespace DIGITAL_TWIN_SERVER
{
    enum class HostLogLevel
    {
        Drop,
        Debug,
        Warn,
        Error
    };

    struct HostLogDecision
    {
        HostLogLevel Level = HostLogLevel::Drop;
        /** The text to log (without the `HTTP server (Drogon): ` prefix): at most MAX_LENGTH bytes, no control characters. */
        std::string Text;
    };

    class HostLogFilter
    {
    public:
        /** Longest line that is logged (longer ones are cut and end with `...`). */
        static constexpr std::size_t MAX_LENGTH = 512;
        /** Minimum time between two lines about an unsupported `Expect` value. */
        static constexpr std::chrono::seconds EXPECT_INTERVAL{10};

        HostLogDecision classify(std::string_view Raw, std::chrono::steady_clock::time_point Now);

        /** Cuts to MAX_LENGTH (not inside a UTF-8 character) and replaces control characters (below 0x20, 0x7f, C1) and bytes
         *  that are not valid UTF-8 by `\xNN`. */
        static std::string sanitize(std::string_view Text);

    private:
        std::mutex Mutex;
        bool ExpectLogged = false;
        std::chrono::steady_clock::time_point LastExpect;
    };
}
