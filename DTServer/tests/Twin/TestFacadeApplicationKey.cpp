// Tests of the application key login of the real backend (FacadeBackend), against a fake SysMLv2 server that records
// every request. Port of DTServerRust/tests/ffi_application_key.rs.
//
// The facade keeps one session per process, and a successful login replaces it. These tests install sessions, so they
// live in their own test executable (own process): the tests of TestFacadeBackend.cpp rely on "no session yet". The
// tests run one after the other and each logs in again, so they do not depend on each other.

#include "Twin/FakeHttpServer.h"

#include "Twin/FacadeBackend.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>

using namespace DIGITAL_TWIN_SERVER;
using DIGITAL_TWIN_SERVER::TestSupport::FakeHttpServer;

namespace
{
    const Uuid Project = "5d9a3c1e-0b7f-4c52-9a41-7e2d6f8b3a10";
    const Uuid Twin = "a1b2c3d4-e5f6-4789-8abc-def012345678";

    bool contains(const std::string &Text, const std::string &Needle)
    {
        return Text.find(Needle) != std::string::npos;
    }
}

// The application key is the bearer token: logging in makes no request at all, and the first request of the twin load
// carries `Authorization: Bearer <key>`. A 401 of the server is the unauthorized error.
TEST(FacadeApplicationKeyTest, LoginSendsNothingAndTheLoadSendsTheKeyAsBearerToken)
{
    FakeHttpServer Server(401);
    FacadeBackend Backend;
    const std::string Key = "sysml_ak_0123456789abcdef";
    auto Login = Backend.login("127.0.0.1", Server.port(), Credentials::applicationKey(Key));
    ASSERT_TRUE(Login.ok()) << "setting the key makes no request, so it cannot fail";
    // nothing was sent at login time (give a late request a moment to show up)
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_TRUE(Server.requests().empty()) << "requests at login time: " << Server.requests().size();

    auto Load = Backend.loadTwin(Project, Twin);
    ASSERT_FALSE(Load.ok()) << "the fake server answers 401";
    EXPECT_EQ(Load.error().ErrorKind, BackendError::Kind::Unauthorized);
    EXPECT_FALSE(contains(Load.error().Message, Key)) << "the message leaks the key: " << Load.error().Message;

    const auto Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 1u) << "exactly the one request of the load";
    EXPECT_EQ(Seen[0].Method, "GET");
    EXPECT_EQ(Seen[0].Target.rfind("/projects/" + Project + "/twins", 0), 0u) << Seen[0].Target;
    EXPECT_EQ(Seen[0].header("authorization"), "Bearer " + Key);
    for (const auto &Request : Seen)
        EXPECT_FALSE(contains(Request.Target, "/login")) << Request.Target;
}

// The password login, for comparison, does make a login request first (and its 401 is the "wrong credentials" error,
// not the session error of a load).
TEST(FacadeApplicationKeyTest, PasswordLoginMakesALoginRequest)
{
    FakeHttpServer Server(401);
    FacadeBackend Backend;
    auto Login = Backend.login("127.0.0.1", Server.port(), Credentials::password("user", "secret-password"));
    ASSERT_FALSE(Login.ok()) << "401";
    EXPECT_FALSE(contains(Login.error().Message, "secret-password"));
    const auto Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 1u);
    EXPECT_EQ(Seen[0].Method, "POST");
    EXPECT_EQ(Seen[0].Target.rfind("/login", 0), 0u) << Seen[0].Target;
}

// A 401 with an application key is the rejected key: the message is only the server's own detail, without the advice
// for an expired session ("log in again") that the message for a password session carries.
TEST(FacadeApplicationKeyTest, TheMessageOfARejectedKeyHasNoSessionExpiredAdvice)
{
    FakeHttpServer Server(401);
    FacadeBackend Backend;
    ASSERT_TRUE(Backend.login("127.0.0.1", Server.port(), Credentials::applicationKey("sysml_ak_detail")).ok());
    auto Load = Backend.loadTwin(Project, Twin);
    ASSERT_FALSE(Load.ok());
    ASSERT_EQ(Load.error().ErrorKind, BackendError::Kind::Unauthorized);
    const std::string &Text = Load.error().Message;
    EXPECT_TRUE(contains(Text, "nope")) << "the server's detail is kept: " << Text;
    EXPECT_FALSE(contains(Text, "log in again") || contains(Text, "expired")) << Text;
}

// Defence in depth: whatever text the library puts into an error, the application key is replaced before it leaves the
// backend. The fake server echoes the `Authorization` header into the body of a 500.
TEST(FacadeApplicationKeyTest, TheApplicationKeyIsRemovedFromErrorMessages)
{
    FakeHttpServer Server(500, true);
    FacadeBackend Backend;
    const std::string Key = "sysml_ak_echoed_9f8e7d";
    ASSERT_TRUE(Backend.login("127.0.0.1", Server.port(), Credentials::applicationKey(Key)).ok());
    auto Load = Backend.loadTwin(Project, Twin);
    ASSERT_FALSE(Load.ok()) << "the server answers 500";
    const std::string Text = Load.error().Message;
    EXPECT_FALSE(contains(Text, Key)) << "the key is in the message: " << Text;
    // the echo really reached the library's message, so this is the redaction at work and not a body that is never
    // shown
    EXPECT_EQ(Server.requests().size(), 1u);
    EXPECT_TRUE(contains(Text, "<application key>"))
        << "the body of the answer is not part of the message, the test proves nothing: " << Text;
}
