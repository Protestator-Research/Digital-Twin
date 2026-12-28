// Port of the unit tests of DTServerRust/src/payload/twin.rs.

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <string>

#include "Payload/TwinPayloads.h"

using namespace DIGITAL_TWIN_SERVER;

namespace
{
    const std::string Twin = "123e4567-e89b-12d3-a456-426614174000";
    const std::string Project = "9b2c1d9e-7a1f-4c63-8f64-0d6a5b1e2f33";

    std::string upper(std::string S)
    {
        std::transform(S.begin(), S.end(), S.begin(), [](unsigned char C) { return static_cast<char>(std::toupper(C)); });
        return S;
    }
} // namespace

TEST(TwinPayloadsTests, ConnectToTwinIsByteCompatible)
{
    const ConnectToTwin C{Project, Twin};
    const std::string Expected = R"({"project_id":")" + Project + R"(","twin_id":")" + Twin + R"("})";
    EXPECT_EQ(C.toJson(), Expected);
    const auto Parsed = ConnectToTwin::fromJson(Expected);
    ASSERT_TRUE(Parsed.ok());
    EXPECT_EQ(Parsed.value(), C);
}

TEST(TwinPayloadsTests, ConnectToTwinParsing)
{
    // key order and whitespace do not matter, uppercase and unknown keys are accepted
    const std::string Json = R"({ "twin_id": ")" + upper(Twin) + R"(", "extra": 1, "project_id": ")" + Project + R"(" })";
    const auto C = ConnectToTwin::fromJson(Json);
    ASSERT_TRUE(C.ok());
    EXPECT_EQ(C.value().TwinId, Twin);
    EXPECT_FALSE(ConnectToTwin::fromJson(R"({"twin_id":"x","project_id":"y"})").ok());
    EXPECT_FALSE(ConnectToTwin::fromJson(R"({"twin_id":"123e4567-e89b-12d3-a456-426614174000"})").ok());
    EXPECT_FALSE(ConnectToTwin::fromJson("").ok());
}

TEST(TwinPayloadsTests, ConnectToTwinAcceptsOtherUuidSpellings)
{
    EXPECT_EQ(normalizeUuid("123E4567E89B12D3A456426614174000"), Twin);
    EXPECT_EQ(normalizeUuid("{123e4567-e89b-12d3-a456-426614174000}"), Twin);
    EXPECT_EQ(normalizeUuid("urn:uuid:123E4567-E89B-12D3-A456-426614174000"), Twin);
    EXPECT_FALSE(normalizeUuid("123e4567-e89b-12d3-a456-42661417400").has_value());
    EXPECT_FALSE(normalizeUuid("123e4567e-89b-12d3-a456-426614174000").has_value());
    EXPECT_FALSE(normalizeUuid("123e4567-e89b-12d3-a456-42661417400g").has_value());
}

TEST(TwinPayloadsTests, RegistrationRequestIsByteCompatible)
{
    FunctionRegistrationRequest R;
    R.LinkedVariableReturn = "Twin::result";
    R.LinkedVariables = {{"a", "Twin::a"}, {"b", "Twin::b"}};
    R.QualifiedName = "Twin::add";
    const std::string Expected =
        R"({"linked_variable_return":"Twin::result","linked_variables":[["a","Twin::a"],["b","Twin::b"]],"qualified_name":"Twin::add"})";
    EXPECT_EQ(R.toJson(), Expected);
    const auto Parsed = FunctionRegistrationRequest::fromJson(Expected);
    ASSERT_TRUE(Parsed.ok());
    EXPECT_EQ(Parsed.value(), R);
}

TEST(TwinPayloadsTests, RegistrationRequestWithoutVariables)
{
    const auto R = FunctionRegistrationRequest::fromJson(
        R"({"qualified_name":"f","linked_variables":[],"linked_variable_return":"r"})");
    ASSERT_TRUE(R.ok());
    EXPECT_TRUE(R.value().LinkedVariables.empty());
    EXPECT_EQ(R.value().toJson(), R"({"linked_variable_return":"r","linked_variables":[],"qualified_name":"f"})");
    EXPECT_FALSE(FunctionRegistrationRequest::fromJson(R"({"qualified_name":"f"})").ok());
}

TEST(TwinPayloadsTests, RegistrationRequestRejectsMalformedPairs)
{
    EXPECT_FALSE(FunctionRegistrationRequest::fromJson(
                     R"({"qualified_name":"f","linked_variables":[["a"]],"linked_variable_return":"r"})")
                     .ok());
    EXPECT_FALSE(FunctionRegistrationRequest::fromJson(
                     R"({"qualified_name":"f","linked_variables":[["a","b","c"]],"linked_variable_return":"r"})")
                     .ok());
    EXPECT_FALSE(FunctionRegistrationRequest::fromJson(
                     R"({"qualified_name":"f","linked_variables":[["a",1]],"linked_variable_return":"r"})")
                     .ok());
}

TEST(TwinPayloadsTests, EmptyRegistrationRequest)
{
    const auto Empty = FunctionRegistrationRequest::empty();
    EXPECT_EQ(Empty.toJson(), R"({"linked_variable_return":"","linked_variables":[],"qualified_name":""})");
    const auto Parsed = FunctionRegistrationRequest::fromJson(Empty.toJson());
    ASSERT_TRUE(Parsed.ok());
    EXPECT_EQ(Parsed.value(), Empty);
}

TEST(TwinPayloadsTests, TopicNames)
{
    EXPECT_EQ(ConnectToTwinTopic, "connectToTwin");
    EXPECT_EQ(RegisterFunctionTopic, "registerFunction");
}

TEST(TwinPayloadsTests, LeadingByteOrderMarkIsRejectedLikeSerde)
{
    const std::string Json = R"({"project_id":")" + Project + R"(","twin_id":")" + Twin + R"("})";
    EXPECT_TRUE(ConnectToTwin::fromJson(Json).ok());
    const auto R = ConnectToTwin::fromJson("\xEF\xBB\xBF" + Json);
    ASSERT_FALSE(R.ok());
    EXPECT_EQ(R.error().Kind, PayloadErrorKind::InvalidJson);
}

TEST(TwinPayloadsTests, InvalidJsonMessageDoesNotEchoThePayload)
{
    const auto R = ConnectToTwin::fromJson(R"({"project_id":"top-secret\q"})");
    ASSERT_FALSE(R.ok());
    EXPECT_EQ(R.error().message().find("secret"), std::string::npos) << R.error().message();
}
