// Port of the unit tests of DTServerRust/src/api/model.rs, plus tests of the time and text helpers behind them.

#include "Api/Model.h"
#include "Api/ApiService.h"

#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

using namespace DIGITAL_TWIN_SERVER;
using nlohmann::json;

namespace
{
    Instant now()
    {
        return Instant::fromCivil(2026, 1, 20, 12, 0, 0);
    }

    /** The decoded value as a sorted nlohmann::json, to compare with a literal. */
    json plain(const ApiJson &Value)
    {
        return json::parse(Value.dump());
    }

    template <typename F> bool throwsBadRequest(F Function)
    {
        try
        {
            Function();
        }
        catch (const ApiError &E)
        {
            return E.kind() == ApiError::Kind::BadRequest;
        }
        return false;
    }

    std::string messageOf(const std::function<void()> &Function)
    {
        try
        {
            Function();
        }
        catch (const ApiError &E)
        {
            return std::string(E.message());
        }
        return {};
    }

    std::optional<std::string_view> sv(const char *Text)
    {
        return std::string_view(Text);
    }

    const char *ID = "6f9619ff-8b86-d011-b42d-00c04fc964ff";
}

TEST(ApiModel, WordsForTheCodes)
{
    const char *Kinds[] = {"package", "component", "port", "measurable", "controllable", "attribute"};
    for (int Kind = 1; Kind <= 6; ++Kind)
        EXPECT_EQ(kindWord(static_cast<std::int16_t>(Kind)), Kinds[Kind - 1]);
    const char *Types[] = {"real", "integer", "boolean", "rational", "complex", "string"};
    for (int Type = 1; Type <= 6; ++Type)
        EXPECT_EQ(valueTypeWord(static_cast<std::int16_t>(Type)), std::string_view(Types[Type - 1]));
    EXPECT_EQ(valueTypeWord(std::nullopt), std::nullopt);
    EXPECT_EQ(sourceWord(1), "client");
    EXPECT_EQ(sourceWord(2), "derived");
    EXPECT_EQ(sourceWord(3), "checkpoint");
    EXPECT_EQ(kindWord(0), "unknown");
    EXPECT_EQ(kindWord(7), "unknown");
    EXPECT_EQ(valueTypeWord(std::int16_t{9}), std::string_view("unknown"));
    EXPECT_EQ(sourceWord(0), "unknown");
}

TEST(ApiModel, DecodesEveryValueType)
{
    const std::optional<json> NoJson;
    // real
    EXPECT_EQ(decodeValue(1, 2.5, std::nullopt, NoJson), ApiJson(2.5));
    EXPECT_TRUE(decodeValue(1, std::numeric_limits<double>::quiet_NaN(), std::nullopt, NoJson).is_null());
    EXPECT_TRUE(decodeValue(1, std::numeric_limits<double>::infinity(), std::nullopt, NoJson).is_null());
    EXPECT_TRUE(decodeValue(1, -std::numeric_limits<double>::infinity(), std::nullopt, NoJson).is_null());
    // integer, as number and as text
    EXPECT_EQ(decodeValue(2, 42.0, std::nullopt, NoJson), ApiJson(42));
    EXPECT_EQ(decodeValue(2, -7.0, std::nullopt, NoJson), ApiJson(-7));
    EXPECT_EQ(decodeValue(2, 9'007'199'254'740'991.0, std::nullopt, NoJson), ApiJson(std::int64_t{9'007'199'254'740'991}));
    EXPECT_EQ(decodeValue(2, std::nullopt, sv("9223372036854775807"), NoJson), ApiJson("9223372036854775807"));
    // boolean
    EXPECT_EQ(decodeValue(3, 1.0, std::nullopt, NoJson), ApiJson(true));
    EXPECT_EQ(decodeValue(3, 0.0, std::nullopt, NoJson), ApiJson(false));
    // rational
    EXPECT_EQ(decodeValue(4, std::nullopt, sv("3/4"), NoJson), ApiJson("3/4"));
    // complex
    const json Complex = {{"imaginaryValue", 2.0}, {"realValue", 1.0}};
    EXPECT_EQ(plain(decodeValue(5, std::nullopt, std::nullopt, Complex)), Complex);
    // string, including the empty one
    EXPECT_EQ(decodeValue(6, std::nullopt, sv("on"), NoJson), ApiJson("on"));
    EXPECT_EQ(decodeValue(6, std::nullopt, sv(""), NoJson), ApiJson(""));
}

TEST(ApiModel, MismatchingColumnsFallBackOrGiveNull)
{
    const std::optional<json> NoJson;
    EXPECT_TRUE(decodeValue(1, std::nullopt, std::nullopt, NoJson).is_null());
    EXPECT_EQ(decodeValue(4, 1.0, std::nullopt, NoJson), ApiJson(1.0));
    EXPECT_EQ(decodeValue(std::nullopt, 1.5, std::nullopt, NoJson), ApiJson(1.5));
    EXPECT_EQ(decodeValue(9, std::nullopt, sv("x"), NoJson), ApiJson("x"));
    EXPECT_TRUE(decodeValue(std::nullopt, std::nullopt, std::nullopt, NoJson).is_null());
    // a whole number above 2^53 stored as a double is shown as the number it is
    EXPECT_EQ(decodeValue(2, 1e300, std::nullopt, NoJson), ApiJson(1e300));
    // the order of the fallback: object, text, number
    const json Object = {{"a", 1}};
    EXPECT_EQ(plain(decodeValue(std::nullopt, 1.0, sv("t"), Object)), Object);
    EXPECT_EQ(decodeValue(std::nullopt, 1.0, sv("t"), NoJson), ApiJson("t"));
}

TEST(ApiModel, DecodedNumbersAreWrittenAsJsonNumbers)
{
    // integers without a fraction, reals with one
    EXPECT_EQ(decodeValue(2, 42.0, std::nullopt, std::nullopt).dump(), "42");
    EXPECT_EQ(decodeValue(1, 1.0, std::nullopt, std::nullopt).dump(), "1.0");
    EXPECT_EQ(decodeValue(1, 2.5, std::nullopt, std::nullopt).dump(), "2.5");
    EXPECT_EQ(decodeValue(1, std::numeric_limits<double>::quiet_NaN(), std::nullopt, std::nullopt).dump(), "null");
}

TEST(ApiModel, TimesParseAndFormat)
{
    const Instant T = parseTime("2026-01-10T11:00:00+01:00", "at");
    EXPECT_EQ(formatTime(T), "2026-01-10T10:00:00Z");
    // `+` decoded as a space by the query string parser
    EXPECT_EQ(parseTime("2026-01-10T11:00:00 01:00", "at"), T);
    EXPECT_EQ(formatTime(parseTime("2026-01-10T10:00:00.250Z", "at")), "2026-01-10T10:00:00.250Z");
    for (const char *Bad : {"", "yesterday", "2026-01-10", "2026-13-01T00:00:00Z", "1"})
        EXPECT_TRUE(throwsBadRequest([&] { parseTime(Bad, "at"); })) << Bad;
    EXPECT_EQ(messageOf([] { parseTime("x", "from"); }).rfind("from ", 0), 0u);
}

TEST(ApiTime, Rfc3339LikeChrono)
{
    // the forms chrono accepts
    EXPECT_EQ(formatTime(*parseRfc3339("2026-01-10t10:00:00z")), "2026-01-10T10:00:00Z");
    EXPECT_EQ(formatTime(*parseRfc3339("2026-01-10 10:00:00Z")), "2026-01-10T10:00:00Z");
    EXPECT_EQ(formatTime(*parseRfc3339("2026-01-10T10:00:00-05:30")), "2026-01-10T15:30:00Z");
    EXPECT_EQ(formatTime(*parseRfc3339("2026-01-10T10:00:00.1234567891Z")), "2026-01-10T10:00:00.123456789Z");
    EXPECT_EQ(formatTime(*parseRfc3339("2026-01-10T10:00:00.5Z")), "2026-01-10T10:00:00.500Z");
    EXPECT_EQ(formatTime(*parseRfc3339("2026-01-10T10:00:00.123456Z")), "2026-01-10T10:00:00.123456Z");
    EXPECT_EQ(formatTime(*parseRfc3339("2026-02-28T23:59:60Z")), "2026-03-01T00:00:00Z");
    EXPECT_EQ(formatTime(*parseRfc3339("2024-02-29T00:00:00Z")), "2024-02-29T00:00:00Z");
    // the forms it rejects
    for (const char *Bad : {"2026-01-10T10:00:00", "2026-01-10T10:00:00+0100", "2026-01-10T10:00:00+01", "2026-01-10T10:00:00.Z",
                            "2026-01-10T10:00:00Zx", "2026-02-29T00:00:00Z", "2026-01-10T24:00:00Z", "2026-01-10T10:60:00Z",
                            "2026-01-10T10:00:61Z", "2026-01-10T10:00:00+24:00", "2026-01-10T10:00:00+01:60", "2026-01-10X10:00:00Z",
                            "26-01-10T10:00:00Z", "2026-1-10T10:00:00Z", " 2026-01-10T10:00:00Z"})
        EXPECT_FALSE(parseRfc3339(Bad).has_value()) << Bad;
}

TEST(ApiTime, FormatsLikeRfc3339AutoSi)
{
    EXPECT_EQ(formatTime(Instant::fromCivil(2026, 1, 10, 10, 5, 0)), "2026-01-10T10:05:00Z");
    EXPECT_EQ(formatTime(Instant::fromCivil(2026, 1, 10, 10, 5, 0, 250'000'000)), "2026-01-10T10:05:00.250Z");
    EXPECT_EQ(formatTime(Instant::fromCivil(2026, 1, 10, 10, 5, 0, 123'456'000)), "2026-01-10T10:05:00.123456Z");
    EXPECT_EQ(formatTime(Instant::fromCivil(2026, 1, 10, 10, 5, 0, 123'456'789)), "2026-01-10T10:05:00.123456789Z");
    EXPECT_EQ(formatTime(Instant::fromCivil(1969, 12, 31, 23, 59, 59)), "1969-12-31T23:59:59Z");
    EXPECT_EQ(formatTime(Instant{}), "1970-01-01T00:00:00Z");
    EXPECT_EQ(formatTimeForSql(Instant::fromCivil(2026, 1, 10, 10, 5, 0, 123'456'789)), "2026-01-10 10:05:00.123456+00");
}

TEST(ApiTime, ParsesPostgresTimestamps)
{
    EXPECT_EQ(formatTime(*parsePostgresTimestamp("2026-01-10 10:00:00+00")), "2026-01-10T10:00:00Z");
    EXPECT_EQ(formatTime(*parsePostgresTimestamp("2026-01-10 10:00:00.123456+00")), "2026-01-10T10:00:00.123456Z");
    EXPECT_EQ(formatTime(*parsePostgresTimestamp("2026-01-10 11:00:00.5+01")), "2026-01-10T10:00:00.500Z");
    EXPECT_EQ(formatTime(*parsePostgresTimestamp("2026-01-10 05:00:00-05:00")), "2026-01-10T10:00:00Z");
    for (const char *Bad : {"", "infinity", "-infinity", "2026-01-10", "2026-01-10 10:00:00", "2026-01-10 10:00:00+00 bc", "0000-01-01 00:00:00+00 BC", "0044-02-30 00:00:00+00 BC", " BC", "x"})
        EXPECT_FALSE(parsePostgresTimestamp(Bad).has_value()) << Bad;
}

TEST(ApiTime, BeforeTheCommonEraAndTruncationOfMicroseconds)
{
    // year 1 BC is the astronomical year 0; 44 BC is -43
    EXPECT_EQ(*parsePostgresTimestamp("0001-12-31 00:00:00+00 BC"), Instant::fromCivil(0, 12, 31));
    EXPECT_EQ(*parsePostgresTimestamp("0044-03-15 12:00:00.5+00 BC"), Instant::fromCivil(-43, 3, 15, 12, 0, 0, 500'000'000));
    EXPECT_EQ(*parsePostgresTimestamp("0045-02-29 00:00:00+00 BC"), Instant::fromCivil(-44, 2, 29)); // 45 BC is a leap year (-44)
    EXPECT_EQ(formatTimeForSql(Instant::fromCivil(-43, 3, 15, 12)), "0044-03-15 12:00:00.000000+00 BC");
    // after 2000-01-01 the microseconds are cut off, before it they are rounded up (toward zero from the epoch, like sqlx)
    EXPECT_EQ(formatTimeForSql(Instant::fromCivil(2026, 1, 10, 0, 0, 0, 999'999'999)), "2026-01-10 00:00:00.999999+00");
    EXPECT_EQ(formatTimeForSql(Instant::fromCivil(1999, 12, 31, 23, 59, 59, 123'456'001)), "1999-12-31 23:59:59.123457+00");
    EXPECT_EQ(formatTimeForSql(Instant::fromCivil(1999, 12, 31, 23, 59, 59, 999'999'500)), "2000-01-01 00:00:00.000000+00");
    EXPECT_EQ(formatTimeForSql(Instant::fromCivil(1999, 12, 31, 23, 59, 59, 123'456'000)), "1999-12-31 23:59:59.123456+00");
}

TEST(ApiModel, DebugStringLikeRust)
{
    EXPECT_EQ(debugString("a\xC2\xA0" "b"), "\"a\\u{a0}b\"");                       // no-break space
    EXPECT_EQ(debugString("\xE2\x80\x8B"), "\"\\u{200b}\"");                    // zero width space
    EXPECT_EQ(debugString("e\xCC\x81"), "\"e\\u{301}\"");                        // combining acute accent
    EXPECT_EQ(debugString("\xEF\xBB\xBF"), "\"\\u{feff}\"");                    // byte order mark
    EXPECT_EQ(debugString("\xC2\x85"), "\"\\u{85}\"");                           // C1 control
    EXPECT_EQ(debugString("\xF3\xA0\x80\x81"), "\"\\u{e0001}\"");              // tag
    EXPECT_EQ(debugString("\xF0\x9F\x98\x80 \xC3\xBC"), "\"\xF0\x9F\x98\x80 \xC3\xBC\""); // printable stays
    EXPECT_EQ(debugString("'"), "\"'\"");
}

TEST(ApiModel, UuidIsTrimmedLikeRust)
{
    const char *Id = "6f9619ff-8b86-d011-b42d-00c04fc964ff";
    EXPECT_EQ(parseUuid(std::string("\xC2\xA0") + Id, "id"), parseUuid(Id, "id"));
    EXPECT_EQ(parseUuid(std::string(Id) + "\xE3\x80\x80 ", "id"), parseUuid(Id, "id"));
}

TEST(ApiModel, ListenAddressIsTrimmedLikeRust)
{
    EXPECT_TRUE(ApiService::parseListen(std::string("\xC2\xA0 127.0.0.1:8080\xE3\x80\x80")).has_value());
}

TEST(ApiModel, StateParameters)
{
    StateParams P = StateParams::parse(std::nullopt, now());
    EXPECT_EQ(P.At, now());
    EXPECT_FALSE(P.Commit);
    EXPECT_FALSE(P.Path);

    const std::string Query = std::string("at=2026-01-10T10:00:00Z&commit=") + ID + "&path=Motor%2Fspeed%2F";
    P = StateParams::parse(std::string_view(Query), now());
    EXPECT_EQ(P.At, Instant::fromCivil(2026, 1, 10, 10, 0, 0));
    EXPECT_EQ(P.Commit, std::string(ID));
    EXPECT_EQ(P.Path, std::string("Motor/speed")) << "trailing / removed";
    // an empty path is no filter
    EXPECT_FALSE(StateParams::parse(sv("path="), now()).Path);
    for (const char *Bad : {"at=now", "commit=1234", "commit=", "path=a%00b", "x=1", "at=2026-01-10T10:00:00Z&at=2026-01-10T11:00:00Z"})
        EXPECT_TRUE(throwsBadRequest([&] { StateParams::parse(sv(Bad), now()); })) << Bad;
}

TEST(ApiModel, ElementsParameters)
{
    EXPECT_EQ(ElementsParams::parse(std::nullopt), ElementsParams{});
    EXPECT_TRUE(throwsBadRequest([] { ElementsParams::parse(sv("commit=x")); }));
    EXPECT_TRUE(throwsBadRequest([] { ElementsParams::parse(sv("at=2026-01-10T10:00:00Z")); }));
}

TEST(ApiModel, CursorsRoundTripAndRejectGarbage)
{
    Cursor C;
    C.ReceivedAt = Instant::fromCivil(2026, 1, 10, 10, 30, 0, 123'456'000);
    C.ChangeNo = 2099;
    C.ElementNo = 17;
    C.Source = 1;
    const std::string Text = C.format();
    EXPECT_EQ(Text, "2026-01-10T10:30:00.123456Z,2099,17,1");
    EXPECT_EQ(Cursor::parse(Text), C);
    const std::string Query = "path=a&after=" + Text;
    const SeriesParams P = SeriesParams::parse(std::string_view(Query));
    EXPECT_EQ(P.After, C);
    for (const char *Bad : {"", "x", "2026-01-10T10:30:00Z,1,2", "2026-01-10T10:30:00Z,1,2,x", "x,1,2,3", "2026-01-10T10:30:00Z,1,2,3,4",
                            "2026-01-10T10:30:00Z,1,2,99999", "2026-01-10T10:30:00Z,1,3000000000,3", "2026-01-10T10:30:00Z, 1,2,3"})
        EXPECT_TRUE(throwsBadRequest([&] { Cursor::parse(Bad); })) << Bad;
    // the parts are plain numbers as Rust parses them: a sign is fine
    EXPECT_EQ(Cursor::parse("2026-01-10T10:30:00Z,+5,-2,3").ElementNo, -2);
}

TEST(ApiModel, SeriesParametersAndLimit)
{
    SeriesParams P = SeriesParams::parse(sv("path=Motor/speed"));
    EXPECT_EQ(P.Path, "Motor/speed");
    EXPECT_FALSE(P.From);
    EXPECT_FALSE(P.To);
    EXPECT_FALSE(P.Commit);
    EXPECT_EQ(P.Limit, API_DEFAULT_LIMIT);
    EXPECT_EQ(API_DEFAULT_LIMIT, 1000);
    EXPECT_EQ(API_MAX_LIMIT, 10'000);

    const auto Limit = [](const std::string &L) { return SeriesParams::parse(std::string_view("path=a&limit=" + L)); };
    EXPECT_EQ(Limit("1").Limit, 1);
    EXPECT_EQ(Limit("10000").Limit, 10'000);
    for (const char *Bad : {"0", "-1", "10001", "x", "", "1.5", "99999999999999999999"})
        EXPECT_TRUE(throwsBadRequest([&] { Limit(Bad); })) << "limit=" << Bad;
    EXPECT_NE(messageOf([&] { Limit("10001"); }).find("10000"), std::string::npos);

    P = SeriesParams::parse(sv("path=a&from=2026-01-10T10:00:00Z&to=2026-01-10T10:00:00Z"));
    EXPECT_EQ(P.From, P.To) << "from and to may be equal";
    for (const char *Bad : {"", "path=", "path=%2F", "from=2026-01-10T10:00:00Z", "path=a&from=2026-01-10T11:00:00Z&to=2026-01-10T10:00:00Z",
                            "path=a&to=soon", "path=a&since=2026-01-10T10:00:00Z", "path=a&path=b"})
        EXPECT_TRUE(throwsBadRequest([&] { SeriesParams::parse(sv(Bad)); })) << Bad;
}

// ---- helpers of the parsing that axum and serde_urlencoded do in the Rust API --------------------------------------

TEST(ApiModel, QueryStringsAreDecodedLikeFormUrlencoded)
{
    // `+` is a space, `%2B` a plus, a broken escape stays as it is, empty pairs are skipped, a key without `=` has no value
    const auto Map = queryMap(sv("at=a+b%2Bc&&commit=%zz&path"), {"at", "commit", "path"});
    EXPECT_EQ(Map.at("at"), "a b+c");
    EXPECT_EQ(Map.at("commit"), "%zz");
    EXPECT_EQ(Map.at("path"), "");
    // invalid UTF-8 becomes U+FFFD instead of an error
    EXPECT_EQ(queryMap(sv("path=%ff%fe"), {"path"}).at("path"), "\xEF\xBF\xBD\xEF\xBF\xBD");
    EXPECT_EQ(queryMap(sv("path=%c3%a4"), {"path"}).at("path"), "\xC3\xA4");
    // the error texts
    EXPECT_EQ(messageOf([] { queryMap(sv("form=1"), {"from", "to"}); }), "unknown parameter \"form\" (expected: from, to)");
    EXPECT_EQ(messageOf([] { queryMap(sv("to=1&to=2"), {"from", "to"}); }), "parameter \"to\" is given more than once");
}

TEST(ApiModel, UuidsAreParsedLikeRust)
{
    const std::string Canonical = "6f9619ff-8b86-d011-b42d-00c04fc964ff";
    EXPECT_EQ(parseUuid(Canonical, "id"), Canonical);
    EXPECT_EQ(parseUuid("6F9619FF-8B86-D011-B42D-00C04FC964FF", "id"), Canonical);
    EXPECT_EQ(parseUuid("  6f9619ff8b86d011b42d00c04fc964ff  ", "id"), Canonical);
    EXPECT_EQ(parseUuid("{6f9619ff-8b86-d011-b42d-00c04fc964ff}", "id"), Canonical);
    EXPECT_EQ(parseUuid("urn:uuid:6f9619ff-8b86-d011-b42d-00c04fc964ff", "id"), Canonical);
    for (const char *Bad : {"", "1", "not-a-uuid", "6f9619ff-8b86-d011-b42d-00c04fc964f", "6f9619ff-8b86-d011-b42d-00c04fc964fg",
                            "6f9619ff8b86-d011-b42d-00c04fc964ff", "{6f9619ff-8b86-d011-b42d-00c04fc964ff"})
        EXPECT_EQ(messageOf([&] { parseUuid(Bad, "twin_id"); }), "twin_id is not a valid UUID") << Bad;
}

TEST(ApiModel, PathSegmentsAreDecodedAsUtf8)
{
    EXPECT_EQ(decodePathSegment("a%2Fb"), std::string("a/b"));
    EXPECT_EQ(decodePathSegment("a+b"), std::string("a+b")) << "no form decoding in a path";
    EXPECT_EQ(decodePathSegment("%c3%a4"), std::string("\xC3\xA4"));
    EXPECT_FALSE(decodePathSegment("%ff%fe").has_value());
}

TEST(ApiModel, DebugStringsLikeRust)
{
    EXPECT_EQ(debugString("admin"), "\"admin\"");
    EXPECT_EQ(debugString("a\"b\\c\nd\te\rf"), "\"a\\\"b\\\\c\\nd\\te\\rf\"");
    EXPECT_EQ(debugString(std::string_view("a\0b", 3)), "\"a\\0b\"");
    EXPECT_EQ(debugString("\x01"), "\"\\u{1}\"");
    EXPECT_EQ(debugString("\xC3\xA4"), "\"\xC3\xA4\"");
}
