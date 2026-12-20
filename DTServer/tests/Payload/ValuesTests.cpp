// Port of the unit tests of DTServerRust/src/payload/values.rs.
// Number formatting note: nlohmann writes 1e-07 where serde_json writes 1e-7; no test depends on exponent output.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "Payload/Values.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace std::chrono;

namespace
{
    const TimePoint T = TimePoint{sys_days{year{2026} / 11 / 17} + hours{9} + minutes{40} + seconds{12} + milliseconds{345}};
    const std::string TP = "2026-11-17T09:40:12.345Z";

    std::string simple(const std::string &Value)
    {
        return R"({"time_point":")" + TP + R"(","value":)" + Value + "}";
    }

    Value classified(const std::string &Json)
    {
        const auto R = classify(Json);
        EXPECT_TRUE(R.ok()) << Json;
        return R.ok() ? R.value().Content : Value{};
    }

    Rational rational(std::int64_t N, std::int64_t D)
    {
        const auto R = Rational::create(N, D);
        EXPECT_TRUE(R.has_value());
        return R.value_or(Rational{});
    }

    template <typename V> V parsedValue(const std::string &Json)
    {
        auto R = V::fromJson(Json);
        EXPECT_TRUE(R.ok()) << Json;
        return R.ok() ? R.value() : V{};
    }
} // namespace

TEST(ValuesTests, SimpleValuesAreByteCompatible)
{
    EXPECT_EQ(RealValue(1.5, T).toJson(), simple("1.5"));
    EXPECT_EQ(RealValue(2.0, T).toJson(), simple("2.0"));
    EXPECT_EQ(IntegerValue(-7, T).toJson(), simple("-7"));
    EXPECT_EQ(NaturalValue(0, T).toJson(), simple("0"));
    EXPECT_EQ(PositiveValue(42, T).toJson(), simple("42"));
    EXPECT_EQ(BooleanValue(true, T).toJson(), simple("true"));
}

TEST(ValuesTests, SimpleValuesRoundTrip)
{
    const RealValue R(-0.125, T);
    EXPECT_EQ(parsedValue<RealValue>(R.toJson()), R);
    const IntegerValue I(std::numeric_limits<std::int32_t>::min(), T);
    EXPECT_EQ(parsedValue<IntegerValue>(I.toJson()), I);
    const NaturalValue N(std::numeric_limits<std::uint32_t>::max(), T);
    EXPECT_EQ(parsedValue<NaturalValue>(N.toJson()), N);
    const BooleanValue B(false, T);
    EXPECT_EQ(parsedValue<BooleanValue>(B.toJson()), B);
    // exponent output differs between serde_json (1e-7) and nlohmann (1e-07) but parses back equal
    const RealValue Small(1e-7, T);
    EXPECT_EQ(parsedValue<RealValue>(Small.toJson()), Small);
}

TEST(ValuesTests, RealAcceptsIntegerJsonAndTimeWithoutFraction)
{
    const auto V = parsedValue<RealValue>(R"({"value": 5, "time_point": "2026-11-17T09:40:12Z"})");
    EXPECT_EQ(V.Content, 5.0);
    EXPECT_EQ(V.Time, TimePoint{sys_days{year{2026} / 11 / 17} + hours{9} + minutes{40} + seconds{12}});
}

TEST(ValuesTests, TypedParsingRejectsOutOfRangeAndMissingFields)
{
    EXPECT_FALSE(NaturalValue::fromJson(simple("-1")).ok());
    EXPECT_FALSE(IntegerValue::fromJson(simple("3000000000")).ok());
    EXPECT_FALSE(RealValue::fromJson(R"({"value":1.0})").ok());
    EXPECT_FALSE(RealValue::fromJson(R"({"timepoint":"x","value":0})").ok());
    // an integer target does not accept a float, a boolean target does not accept a number
    EXPECT_FALSE(IntegerValue::fromJson(simple("1.5")).ok());
    EXPECT_FALSE(BooleanValue::fromJson(simple("1")).ok());
}

TEST(ValuesTests, RationalIsByteCompatibleAndReduced)
{
    const RationalValue V(rational(1, 3), T);
    EXPECT_EQ(V.toJson(), simple(R"("1/3")"));
    EXPECT_EQ(parsedValue<RationalValue>(V.toJson()), V);
    // boost::rational normalizes like Rational::create
    const auto R = Rational::parse("2/-4");
    ASSERT_TRUE(R.ok());
    EXPECT_EQ(R.value().numerator(), -1);
    EXPECT_EQ(R.value().denominator(), 2);
    EXPECT_EQ(Rational::parse("0/5").value().toString(), "0/1");
    EXPECT_EQ(Rational::parse("10/5").value().toString(), "2/1");
}

TEST(ValuesTests, RationalRejectsInvalidValues)
{
    for (const char *S : {"", "1", "1/0", "a/b", "1/", "/2", "1/2/3", "1.5/2"})
        EXPECT_FALSE(Rational::parse(S).ok()) << "\"" << S << "\"";
    EXPECT_FALSE(Rational::create(std::numeric_limits<std::int64_t>::min(), -1).has_value());
    EXPECT_FALSE(Rational::create(1, 0).has_value());
    const auto R = RationalValue::fromJson(simple(R"("1/0")"));
    ASSERT_FALSE(R.ok());
    EXPECT_EQ(R.error().Kind, PayloadErrorKind::InvalidRational);
    // white space around the parts is trimmed like in Rust, signs are accepted
    EXPECT_EQ(Rational::parse(" +3 / -6 ").value().toString(), "-1/2");
    EXPECT_FALSE(Rational::parse("9223372036854775808/1").ok());
    EXPECT_EQ(Rational::parse("-9223372036854775808/1").value().numerator(), std::numeric_limits<std::int64_t>::min());
}

TEST(ValuesTests, ComplexIsByteCompatible)
{
    const ComplexValue V(1.5, -2.0, T);
    EXPECT_EQ(V.toJson(), R"({"imaginary_value":-2.0,"real_value":1.5,"time_point":")" + TP + R"("})");
    EXPECT_EQ(parsedValue<ComplexValue>(V.toJson()), V);
}

TEST(ValuesTests, ClassifyAllShapes)
{
    EXPECT_EQ(classified(RealValue(1.5, T).toJson()), Value::real(1.5));
    EXPECT_EQ(classified(RealValue(2.0, T).toJson()), Value::real(2.0));
    EXPECT_EQ(classified(IntegerValue(-7, T).toJson()), Value::integer(-7));
    EXPECT_EQ(classified(NaturalValue(3, T).toJson()), Value::integer(3));
    EXPECT_EQ(classified(PositiveValue(3, T).toJson()), Value::integer(3));
    EXPECT_EQ(classified(BooleanValue(true, T).toJson()), Value::boolean(true));
    EXPECT_EQ(classified(RationalValue(rational(2, 6), T).toJson()), Value::rational(rational(1, 3)));
    EXPECT_EQ(classified(ComplexValue(1.0, 2.0, T).toJson()), Value::complex(1.0, 2.0));
    const auto P = classify(RealValue(1.0, T).toJson());
    ASSERT_TRUE(P.ok());
    EXPECT_EQ(P.value().Time, T);
    EXPECT_STREQ(P.value().Content.typeName(), "Real");
    // exponent notation is Real
    EXPECT_EQ(classified(simple("1e3")), Value::real(1000.0));
    // integers beyond i64 keep their digits
    EXPECT_EQ(classified(simple("18446744073709551615")), Value::bigInteger("18446744073709551615", 18446744073709551615.0));
    EXPECT_EQ(classified(simple("-123456789012345678901234567890")),
              Value::bigInteger("-123456789012345678901234567890", -1.2345678901234568e29));
    // the i64 limits themselves are Integers
    EXPECT_EQ(classified(simple("9223372036854775807")), Value::integer(std::numeric_limits<std::int64_t>::max()));
    EXPECT_EQ(classified(simple("-9223372036854775808")), Value::integer(std::numeric_limits<std::int64_t>::min()));
    EXPECT_EQ(classified(simple("9223372036854775808")).Type, Value::Kind::BigInteger);
    // a float literal with a huge integer part stays Real
    EXPECT_EQ(classified(simple("123456789012345678901234567890.5")).Type, Value::Kind::Real);
    // strings that are not fractions are String values
    EXPECT_EQ(classified(simple(R"("hello")")), Value::text("hello"));
    EXPECT_EQ(classified(simple(R"("")")), Value::text(""));
    EXPECT_EQ(classified(simple(R"("a/b")")), Value::text("a/b"));
    EXPECT_STREQ(Value::text("").typeName(), "String");
}

TEST(ValuesTests, ClassifyFunctionPayload)
{
    const auto P = classify(R"({"time_point":")" + TP + R"(","parameters":[
                {"name":"pressure","value":2.5},
                {"name":"z","real_value":1.0,"imaginary_value":0.5},
                {"name":"r","value":"3/4"},
                {"name":"on","value":true},
                {"name":"s","value":"hi"},
                {"name":"big","value":18446744073709551615}]})");
    ASSERT_TRUE(P.ok());
    EXPECT_EQ(P.value().Time, T);
    EXPECT_STREQ(P.value().Content.typeName(), "Function");
    const std::vector<FunctionParameter> Expected = {
        {"pressure", Value::real(2.5)},
        {"z", Value::complex(1.0, 0.5)},
        {"r", Value::rational(rational(3, 4))},
        {"on", Value::boolean(true)},
        {"s", Value::text("hi")},
        {"big", Value::bigInteger("18446744073709551615", 18446744073709551615.0)},
    };
    EXPECT_EQ(P.value().Content.Parameters, Expected);

    const auto Empty = classify(R"({"time_point":")" + TP + R"(","parameters":[]})");
    ASSERT_TRUE(Empty.ok());
    EXPECT_EQ(Empty.value().Content, Value::function({}));
}

TEST(ValuesTests, ClassifyFunctionErrors)
{
    const auto F = [](const std::string &Params) { return classify(R"({"time_point":")" + TP + R"(","parameters":)" + Params + "}"); };
    const auto Expect = [](const PayloadResult<ValuePayload> &R, PayloadErrorKind Kind, const std::string &Detail = {})
    {
        ASSERT_FALSE(R.ok());
        EXPECT_EQ(R.error().Kind, Kind);
        if (!Detail.empty())
            EXPECT_EQ(R.error().Detail, Detail);
    };
    Expect(F("{}"), PayloadErrorKind::WrongType, "parameters");
    Expect(F("5"), PayloadErrorKind::WrongType, "parameters");
    Expect(F("[1]"), PayloadErrorKind::WrongType, "parameters");
    Expect(F(R"([{"value":1}])"), PayloadErrorKind::MissingField, "name");
    Expect(F(R"([{"name":"","value":1}])"), PayloadErrorKind::WrongType, "name");
    Expect(F(R"([{"name":5,"value":1}])"), PayloadErrorKind::WrongType, "name");
    Expect(F(R"([{"name":"a","value":1},{"name":"a","value":2}])"), PayloadErrorKind::DuplicateParameter, "a");
    Expect(F(R"([{"name":"a","parameters":[{"name":"b","value":1}]}])"), PayloadErrorKind::WrongType, "parameters");
    Expect(F(R"([{"name":"a","value":1,"parameters":[]}])"), PayloadErrorKind::WrongType, "parameters");
    Expect(F(R"([{"name":"a","value":"1/0"}])"), PayloadErrorKind::InvalidRational);
    Expect(F(R"([{"name":"a"}])"), PayloadErrorKind::MissingField, "value");
    // jsonb cannot store \u0000: rejected in names and text values of parameters
    Expect(F(R"([{"name":"a\u0000b","value":1}])"), PayloadErrorKind::WrongType, "name");
    Expect(F(R"([{"name":"a","value":"x\u0000y"}])"), PayloadErrorKind::WrongType, "value");
    Expect(classify(R"({"parameters":[]})"), PayloadErrorKind::MissingField, "time_point");
}

TEST(ValuesTests, ClassifyRejectsInvalidPayloads)
{
    const std::vector<std::string> Bad = {
        "",
        "not json",
        "{",
        "[]",
        "42",
        "null",
        "{}",
        // the old initial value of DigitalTwinManager.cpp:70 (neither valid JSON nor time_point)
        "{value=0, timepoint=\"\"}",
        R"({"value":0,"timepoint":""})",
        R"({"value":1})",
        R"({"value":1,"time_point":5})",
        R"({"value":1,"time_point":"yesterday"})",
        R"({"time_point":"2026-11-17T09:40:12.345Z"})",
        R"({"time_point":"2026-11-17T09:40:12.345Z","value":null})",
        R"({"time_point":"2026-11-17T09:40:12.345Z","value":[1]})",
        R"({"time_point":"2026-11-17T09:40:12.345Z","value":"1/0"})",
        R"({"time_point":"2026-11-17T09:40:12.345Z","real_value":1})",
        R"({"time_point":"2026-11-17T09:40:12.345Z","real_value":"1","imaginary_value":2})",
    };
    for (const auto &Payload : Bad)
        EXPECT_FALSE(classify(Payload).ok()) << "\"" << Payload << "\" should be rejected";
    EXPECT_FALSE(classify(std::string_view("\xFF\xFE", 2)).ok());
}

TEST(ValuesTests, ClassifyKeepsBigIntegerDigitsInsideEscapedKeysAndNesting)
{
    // the raw token is found even when other members contain braces, quotes and commas
    const auto V = classified(R"({"extra":{"value":1,"x":"}\",{"},"time_point":")" + TP + R"(","value" : 18446744073709551616 })");
    EXPECT_EQ(V.Type, Value::Kind::BigInteger);
    EXPECT_EQ(V.Text, "18446744073709551616");
}
