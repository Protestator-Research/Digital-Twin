// What of Drogon's log lines reaches the log of the server (src/Api/HostLog.h).

#include <chrono>
#include <string>

#include <gtest/gtest.h>

#include "Api/HostLog.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace std::chrono_literals;

namespace
{
    const auto T0 = std::chrono::steady_clock::time_point{} + 1000s;

    std::string line(const std::string &Level, const std::string &Message)
    {
        return "20261218 10:11:12.123456 UTC 4242 " + Level + "  " + Message + " - HttpServer.cc:123\n";
    }
}

TEST(HostLog, TheFatalLineBeforeExitIsLoggedAsAnError)
{
    HostLogFilter Filter;
    const auto Decision = Filter.classify(line("FATAL", "Bind error: Address already in use"), T0);
    EXPECT_EQ(Decision.Level, HostLogLevel::Error);
    EXPECT_NE(Decision.Text.find("Bind error"), std::string::npos);
    EXPECT_EQ(Decision.Text.find('\n'), std::string::npos);
}

TEST(HostLog, LevelsAreKept)
{
    HostLogFilter Filter;
    EXPECT_EQ(Filter.classify(line("ERROR", "x"), T0).Level, HostLogLevel::Error);
    EXPECT_EQ(Filter.classify(line("WARN", "x"), T0).Level, HostLogLevel::Warn);
    EXPECT_EQ(Filter.classify(line("INFO", "x"), T0).Level, HostLogLevel::Debug);
    EXPECT_EQ(Filter.classify("", T0).Level, HostLogLevel::Drop);
}

TEST(HostLog, OnlyTheUploadPathLineIsDropped)
{
    HostLogFilter Filter;
    EXPECT_EQ(Filter.classify(line("ERROR", "Error 123 creating path NUL\\dtserver-api\\tmp\\00\\: bad"), T0).Level, HostLogLevel::Drop);
    EXPECT_EQ(Filter.classify(line("ERROR", "something else entirely"), T0).Level, HostLogLevel::Error);
}

TEST(HostLog, LinesAreCutAndControlCharactersEscaped)
{
    HostLogFilter Filter;
    const std::string Long(5000, 'x');
    const auto Cut = Filter.classify(line("WARN", Long), T0);
    EXPECT_LE(Cut.Text.size(), HostLogFilter::MAX_LENGTH);
    EXPECT_EQ(Cut.Text.substr(Cut.Text.size() - 3), "...");
    const auto Escaped = Filter.classify(line("WARN", std::string("a\x01") + "b\rc\x7f" + "d"), T0);
    EXPECT_EQ(Escaped.Text.find('\x01'), std::string::npos);
    EXPECT_EQ(Escaped.Text.find('\r'), std::string::npos);
    EXPECT_EQ(Escaped.Text.find('\x7f'), std::string::npos);
    EXPECT_NE(Escaped.Text.find("\\x01"), std::string::npos);
    EXPECT_NE(Escaped.Text.find("\\x0d"), std::string::npos);
    // escapes count against the limit
    const auto Dense = Filter.classify(line("WARN", std::string(1000, '\x01')), T0);
    EXPECT_LE(Dense.Text.size(), HostLogFilter::MAX_LENGTH);
}

TEST(HostLog, TheExpectValueOfAClientIsNeverLoggedAndTheLineIsRateLimited)
{
    HostLogFilter Filter;
    const auto Message = line("WARN", "417ExpectationFailed for \"EVIL\x1b[2J-value\"");
    const auto First = Filter.classify(Message, T0);
    EXPECT_EQ(First.Level, HostLogLevel::Warn);
    EXPECT_EQ(First.Text.find("EVIL"), std::string::npos);
    EXPECT_EQ(Filter.classify(Message, T0 + 1s).Level, HostLogLevel::Drop);
    EXPECT_EQ(Filter.classify(Message, T0 + 9s).Level, HostLogLevel::Drop);
    EXPECT_EQ(Filter.classify(Message, T0 + 11s).Level, HostLogLevel::Warn);
}

TEST(HostLog, ValidUtf8IsKeptAndEverythingElseAbove0x7fIsEscaped)
{
    // valid: kept as it is (German umlaut, euro sign, an emoji)
    const std::string Valid = "\xC3\xA4 \xE2\x82\xAC \xF0\x9F\x98\x80";
    EXPECT_EQ(HostLogFilter::sanitize(Valid), Valid);
    // a lone continuation byte, a lead byte without continuation, an overlong form, a surrogate, a byte above U+10FFFF
    EXPECT_EQ(HostLogFilter::sanitize("a\x80z"), "a\\x80z");
    EXPECT_EQ(HostLogFilter::sanitize("a\xC3z"), "a\\xc3z");
    EXPECT_EQ(HostLogFilter::sanitize("\xC0\xAF"), "\\xc0\\xaf");
    EXPECT_EQ(HostLogFilter::sanitize("\xED\xA0\x80"), "\\xed\\xa0\\x80");
    EXPECT_EQ(HostLogFilter::sanitize("\xF5\x80\x80\x80"), "\\xf5\\x80\\x80\\x80");
    EXPECT_EQ(HostLogFilter::sanitize("\xFF"), "\\xff");
    // a sequence cut off at the end of the text
    EXPECT_EQ(HostLogFilter::sanitize("a\xE2\x82"), "a\\xe2\\x82");
    // C1 controls (U+0085 NEL, U+009B CSI) are escaped, U+00A0 is not
    EXPECT_EQ(HostLogFilter::sanitize("\xC2\x85"), "\\xc2\\x85");
    EXPECT_EQ(HostLogFilter::sanitize("x\xC2\x9B[2J"), "x\\xc2\\x9b[2J");
    EXPECT_EQ(HostLogFilter::sanitize("\xC2\xA0"), "\xC2\xA0");
}

TEST(HostLog, TheCutDoesNotSplitACharacter)
{
    const std::string Text(HostLogFilter::MAX_LENGTH - 4, 'x');
    for (const std::string Tail : {"\xC3\xA4", "\xE2\x82\xAC", "\xF0\x9F\x98\x80"})
    {
        const std::string Cut = HostLogFilter::sanitize(Text + Tail + Tail);
        EXPECT_LE(Cut.size(), HostLogFilter::MAX_LENGTH);
        EXPECT_EQ(Cut.find("\\x"), std::string::npos) << "a half character was escaped or kept";
        EXPECT_EQ(Cut.substr(Cut.size() - 3), "...");
        // the text before `...` is valid: removing it leaves only x and whole characters
        const std::string Body = Cut.substr(0, Cut.size() - 3);
        EXPECT_TRUE(Body == Text || Body == Text + Tail) << Body.size();
    }
}
