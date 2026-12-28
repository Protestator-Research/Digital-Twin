#include "Auth/Authenticator.h"

#include <chrono>
#include <cstdint>
#include <span>
#include <string_view>

#include <gtest/gtest.h>

using namespace DIGITAL_TWIN_SERVER;

TEST(AuthModeTest, ParsesTheModes)
{
    EXPECT_EQ(parseAuthMode("none"), AuthMode::None);
    EXPECT_EQ(parseAuthMode(" SysML "), AuthMode::Sysml);
    for (const char *Bad : {"", "ldap", "true", "off"})
        EXPECT_FALSE(parseAuthMode(Bad).has_value()) << Bad;
    for (AuthMode Mode : {AuthMode::None, AuthMode::Sysml})
        EXPECT_EQ(parseAuthMode(authModeToString(Mode)), Mode);
}

TEST(AuthOutcomeTest, FactoriesAndComparison)
{
    EXPECT_TRUE(AuthOutcome::accepted().isAccepted());
    EXPECT_TRUE(AuthOutcome::rejected().isRejected());
    const AuthOutcome Down = AuthOutcome::unavailable("backend down");
    EXPECT_TRUE(Down.isUnavailable());
    EXPECT_EQ(Down.Message, "backend down");
    EXPECT_NE(Down, AuthOutcome::unavailable("other"));
    EXPECT_EQ(AuthOutcome::accepted(), AuthOutcome::accepted());
}

namespace
{
    class FixedAuthenticator final : public Authenticator
    {
    public:
        AuthOutcome check(std::string_view Username, std::span<const std::uint8_t> Password,
                          std::chrono::steady_clock::time_point Deadline) override
        {
            if (std::chrono::steady_clock::now() >= Deadline)
                return AuthOutcome::unavailable("login check timed out");
            return Username == "bob" && Password.size() == 3 ? AuthOutcome::accepted() : AuthOutcome::rejected();
        }
    };
}

TEST(AuthenticatorTest, InterfaceIsImplementable)
{
    FixedAuthenticator Auth;
    Authenticator &Interface = Auth;
    const std::uint8_t Password[] = {'a', 'b', 'c'};
    const auto Later = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    EXPECT_TRUE(Interface.check("bob", Password, Later).isAccepted());
    EXPECT_TRUE(Interface.check("eve", Password, Later).isRejected());
    EXPECT_EQ(Interface.check("bob", Password, std::chrono::steady_clock::now() - std::chrono::seconds(1)),
              AuthOutcome::unavailable("login check timed out"));
}
