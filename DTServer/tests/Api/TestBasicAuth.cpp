// Port of the unit tests of DTServerRust/src/api/auth.rs.

#include "Api/BasicAuth.h"

#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Api/ApiTestSupport.h"

using namespace DIGITAL_TWIN_SERVER;
using DIGITAL_TWIN_SERVER::ApiTest::basic;

namespace
{
    /** `Basic base64(user:password)` for raw bytes. */
    std::string basicBytes(const std::string &User, const std::string &Password)
    {
        return basic(User, Password);
    }

    using Credentials = std::pair<std::string, std::vector<std::uint8_t>>;

    Credentials credentials(const std::string &User, const std::string &Password)
    {
        return {User, std::vector<std::uint8_t>(Password.begin(), Password.end())};
    }

    ApiRequest forwarded(std::initializer_list<const char *> Lines)
    {
        ApiRequest Request;
        for (const char *Line : Lines)
            Request.Headers.emplace_back("X-Forwarded-For", Line);
        return Request;
    }

    boost::asio::ip::address ip(const char *Text)
    {
        return boost::asio::ip::make_address(Text);
    }
}

TEST(ApiBasicAuth, ParsesBasicHeaders)
{
    EXPECT_EQ(parseBasic(basicBytes("admin", "s3cret")), credentials("admin", "s3cret"));
    // the password may contain colons and may be empty; the scheme is case-insensitive
    EXPECT_EQ(parseBasic(basicBytes("u", "a:b:c")), credentials("u", "a:b:c"));
    std::string Lower = basicBytes("u", "");
    Lower.replace(0, 5, "basic");
    EXPECT_EQ(parseBasic(Lower), credentials("u", ""));
    // a password that is not UTF-8 is passed on as bytes
    EXPECT_EQ(parseBasic(basicBytes("u", "\xff\xfe")), (Credentials{"u", {0xff, 0xfe}}));
    for (const std::string &Bad : std::vector<std::string>{"", "Basic", "Basic !!!", "Bearer abc",
                                                           "Basic dXNlcg==",      // "user": no colon
                                                           basicBytes("\xff", "p"), // user name is no UTF-8
                                                           "Basic dTpw=",          // padding missing a character
                                                           "Basic dTpw=x", "Basic d", "Basic dTp"})
        EXPECT_FALSE(parseBasic(Bad).has_value()) << Bad;
    // surrounding blanks and extra spaces are tolerated
    EXPECT_EQ(parseBasic("  " + basicBytes("u", "p") + "  "), credentials("u", "p"));
    EXPECT_EQ(parseBasic("Basic   " + basicBytes("u", "p").substr(6)), credentials("u", "p"));
}

TEST(ApiBasicAuth, TheClientAddressIsTheLastForwardedEntryWhenBehindAProxy)
{
    const auto Peer = ip("10.0.0.1");
    const auto From = [&](std::initializer_list<const char *> Lines) { return clientIp(forwarded(Lines), Peer, true); };
    // one entry, several entries (the client can have put anything to the left), spaces
    EXPECT_EQ(From({"203.0.113.7"}), ip("203.0.113.7"));
    EXPECT_EQ(From({"1.1.1.1, 2.2.2.2,   203.0.113.7"}), ip("203.0.113.7"));
    EXPECT_EQ(From({"  203.0.113.7  "}), ip("203.0.113.7"));
    // several header lines are one list: the last line's last entry wins
    EXPECT_EQ(From({"1.1.1.1", "2.2.2.2, 203.0.113.7"}), ip("203.0.113.7"));
    // IPv6, with brackets and with a port
    EXPECT_EQ(From({"2001:db8::7"}), ip("2001:db8::7"));
    EXPECT_EQ(From({"9.9.9.9, [2001:db8::7]"}), ip("2001:db8::7"));
    EXPECT_EQ(From({"[2001:db8::7]:4711"}), ip("2001:db8::7"));
    EXPECT_EQ(From({"203.0.113.7:4711"}), ip("203.0.113.7"));
    // garbage, an empty last entry, an unknown token: the peer address
    for (const char *Bad : {"", "garbage", "1.1.1.1, unknown", "1.1.1.1,", "1.1.1.1, ", "999.1.1.1", "[::1", "01.1.1.1", "1.1.1.1:99999",
                            "fe80::1%eth0", "1.1.1.1:", "[::1]x"})
        EXPECT_EQ(From({Bad}), Peer) << Bad;
    // no header at all
    EXPECT_EQ(From({}), Peer);
    // a header that is not text
    ApiRequest Binary;
    Binary.Headers.emplace_back("X-Forwarded-For", "\xff\xfe");
    EXPECT_EQ(clientIp(Binary, Peer, true), Peer);
    // a line that is not text is left out of the list
    ApiRequest Mixed;
    Mixed.Headers.emplace_back("x-forwarded-for", "1.1.1.1");
    Mixed.Headers.emplace_back("X-FORWARDED-FOR", "\xff\xfe");
    EXPECT_EQ(clientIp(Mixed, Peer, true), ip("1.1.1.1"));
}

TEST(ApiBasicAuth, OnlyTheLastEntryIsLookedAtSoABadByteToItsLeftCannotMoveTheClientOntoTheProxy)
{
    const auto Peer = ip("10.0.0.1"); // the proxy
    const auto From = [&](std::initializer_list<const char *> Lines) { return clientIp(forwarded(Lines), Peer, true); };
    // the client's own entry has a byte that is not visible ASCII (the relay passes obs-text on): the proxy's entry is used
    EXPECT_EQ(From({"\x80, 5.5.5.5"}), ip("5.5.5.5"));
    EXPECT_EQ(From({"6.6.6.6\xff, 7.7.7.7, 5.5.5.5"}), ip("5.5.5.5"));
    EXPECT_EQ(From({"\x01\x80"}), Peer) << "a last entry that is bad is the peer";
    // two lines (the relay folds them into one, a direct call may not): the last line's last entry
    EXPECT_EQ(From({"\x80", "5.5.5.5"}), ip("5.5.5.5"));
    EXPECT_EQ(From({"\x80, 6.6.6.6", "\xfe, 5.5.5.5"}), ip("5.5.5.5"));
    // the last line whose last entry is bad is left out (Rust: the line does not convert to text); the one before counts
    EXPECT_EQ(From({"1.1.1.1", "2.2.2.2, \x80"}), ip("1.1.1.1"));
    // a bad byte inside the last entry itself is no address either way
    EXPECT_EQ(From({"5.5.5.5\x80"}), Peer);
    // (an entry of visible ASCII that is no address is the peer, as before)
    EXPECT_EQ(From({"\x80, unknown"}), Peer);
}

TEST(ApiBasicAuth, WithoutTheSettingTheHeaderIsIgnored)
{
    const auto Peer = ip("10.0.0.1");
    EXPECT_EQ(clientIp(forwarded({"203.0.113.7"}), Peer, false), Peer);
    EXPECT_EQ(clientIp(forwarded({}), Peer, false), Peer);
}
