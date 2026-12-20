#include "Broker/Protocol.h"

#include <cstdint>
#include <optional>

#include <gtest/gtest.h>

using namespace DIGITAL_TWIN_SERVER;

TEST(ProtocolTest, QosBitsRoundTrip)
{
    for (std::uint8_t Bits = 0; Bits <= 2; ++Bits)
    {
        const auto Level = qosFromBits(Bits);
        ASSERT_TRUE(Level.has_value());
        EXPECT_EQ(qosBits(*Level), Bits);
    }
    EXPECT_FALSE(qosFromBits(3).has_value());
    EXPECT_FALSE(qosFromBits(255).has_value());
    EXPECT_LT(qosBits(QoS::AtMostOnce), qosBits(QoS::AtLeastOnce));
    EXPECT_EQ(minQos(QoS::ExactlyOnce, QoS::AtLeastOnce), QoS::AtLeastOnce);
    EXPECT_EQ(minQos(QoS::AtMostOnce, QoS::ExactlyOnce), QoS::AtMostOnce);
}

TEST(ProtocolTest, ParsesTheThreeModes)
{
    EXPECT_EQ(parseProtocolMode("3.1.1"), ProtocolMode::V311);
    EXPECT_EQ(parseProtocolMode("5"), ProtocolMode::V5);
    EXPECT_EQ(parseProtocolMode("both"), ProtocolMode::Both);
    EXPECT_EQ(parseProtocolMode(" BOTH "), ProtocolMode::Both);
    for (const char *Bad : {"", "3.1", "4", "5.0", "3.1.1,5"})
        EXPECT_FALSE(parseProtocolMode(Bad).has_value()) << Bad;
}

TEST(ProtocolTest, ToStringRoundTrips)
{
    for (ProtocolMode Mode : {ProtocolMode::V311, ProtocolMode::V5, ProtocolMode::Both})
        EXPECT_EQ(parseProtocolMode(protocolModeToString(Mode)), Mode);
}

TEST(ProtocolTest, AllowsMatrix)
{
    using enum ProtocolVersion;
    EXPECT_TRUE(protocolModeAllows(ProtocolMode::V311, V311));
    EXPECT_FALSE(protocolModeAllows(ProtocolMode::V311, V5));
    EXPECT_FALSE(protocolModeAllows(ProtocolMode::V5, V311));
    EXPECT_TRUE(protocolModeAllows(ProtocolMode::V5, V5));
    EXPECT_TRUE(protocolModeAllows(ProtocolMode::Both, V311));
    EXPECT_TRUE(protocolModeAllows(ProtocolMode::Both, V5));
}

TEST(Protocol, ParseModeTrimsUnicodeWhiteSpace)
{
    EXPECT_EQ(parseProtocolMode("\xC2\xA0 BOTH\xE2\x80\x83"), ProtocolMode::Both);
    EXPECT_EQ(parseProtocolMode("\xE3\x80\x80" "5"), ProtocolMode::V5);
    EXPECT_EQ(parseProtocolMode("5\xC2"), std::nullopt);
}
