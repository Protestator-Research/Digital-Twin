// Port of the HTTP tests of DTServerRust/src/auth/sysml.rs (fake login backend) plus the deadline, limiter, redirect
// and logging tests of the C++ port. The tests that need a running broker (auth_integration.rs) are ported with the
// broker. curl_global_init is done by the environment in tests/TestMain.cpp.

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <curl/curl.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "Auth/SysmlAuthenticator.h"
#include "Auth/FakeLoginServer.h"
#include "Logging/Log.h"

using namespace DIGITAL_TWIN_SERVER;
using namespace DIGITAL_TWIN_SERVER::TestSupport;
using namespace std::chrono_literals;

namespace
{
    std::span<const std::uint8_t> bytes(std::string_view Text)
    {
        return {reinterpret_cast<const std::uint8_t *>(Text.data()), Text.size()};
    }

    std::chrono::steady_clock::time_point in(std::chrono::milliseconds Delta)
    {
        return std::chrono::steady_clock::now() + Delta;
    }

    SysmlAuthOptions options()
    {
        SysmlAuthOptions Options;
        Options.CacheTtl = 60s;
        return Options;
    }

    AuthOutcome outcomeFor(FakeReply Reply)
    {
        FakeLoginServer Server(std::move(Reply));
        SysmlAuthenticator Auth(Server.url(), options());
        return Auth.check("alice", bytes("pw"), in(30s));
    }

    std::string unusedPortUrl()
    {
        // a port nobody listens on
        boost::asio::io_context Io;
        boost::asio::ip::tcp::acceptor Acceptor(Io, {boost::asio::ip::make_address("127.0.0.1"), 0});
        const auto Port = Acceptor.local_endpoint().port();
        Acceptor.close();
        return "http://127.0.0.1:" + std::to_string(Port) + "/login";
    }
}

TEST(SysmlHttpTest, AcceptsTwoXxWithBearerAndSendsTheDocumentedRequest)
{
    FakeLoginServer Server(jsonReply("200 OK", R"({"bearer":"tok-123"})"));
    SysmlAuthenticator Auth(Server.url(), options());
    EXPECT_EQ(Auth.check("al\"ice", bytes("p\\w"), in(30s)), AuthOutcome::accepted());
    const auto Requests = Server.requests();
    ASSERT_EQ(Requests.size(), 1u);
    const std::string &Request = Requests[0];
    EXPECT_EQ(Request.rfind("POST /login HTTP/1.1\r\n", 0), 0u) << Request;
    std::string Lower = Request;
    for (char &C : Lower)
        C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
    EXPECT_NE(Lower.find("content-type: application/json"), std::string::npos);
    EXPECT_NE(Lower.find("accept: application/json"), std::string::npos);
    const std::string Body = Request.substr(Request.find("\r\n\r\n") + 4);
    EXPECT_EQ(nlohmann::json::parse(Body), (nlohmann::json{{"username", "al\"ice"}, {"password", "p\\w"}}));
}

TEST(SysmlHttpTest, StatusAndBodyMapping)
{
    EXPECT_EQ(outcomeFor(jsonReply("201 Created", R"({"bearer":"t","x":1})")), AuthOutcome::accepted());
    for (const char *Status : {"401 Unauthorized", "403 Forbidden"})
        EXPECT_EQ(outcomeFor(jsonReply(Status, R"({"message":"no"})")), AuthOutcome::rejected()) << Status;
    for (const char *Status :
         {"429 Too Many Requests", "500 Internal Server Error", "503 Service Unavailable", "404 Not Found", "302 Found"})
        EXPECT_TRUE(outcomeFor(jsonReply(Status, "{}")).isUnavailable()) << Status;
    // 2xx that does not carry a bearer string
    for (const char *Body : {"{}", R"({"bearer":null})", R"({"bearer":5})", "not json", "", "[]", R"("bearer")"})
        EXPECT_TRUE(outcomeFor(jsonReply("200 OK", Body)).isUnavailable()) << Body;
}

TEST(SysmlHttpTest, UnavailableMessagesNeverContainSecrets)
{
    FakeLoginServer Server(jsonReply("500 Internal Server Error", R"({"bearer":"tok-xyz"})"));
    SysmlAuthenticator Auth(Server.url(), options());
    const AuthOutcome Outcome = Auth.check("alice", bytes("hunter2"), in(30s));
    ASSERT_TRUE(Outcome.isUnavailable());
    EXPECT_EQ(Outcome.Message.find("hunter2"), std::string::npos);
    EXPECT_EQ(Outcome.Message.find("tok-xyz"), std::string::npos);
}

TEST(SysmlHttpTest, UnreachableBackendIsUnavailable)
{
    SysmlAuthenticator Auth(unusedPortUrl(), options());
    const AuthOutcome Outcome = Auth.check("alice", bytes("pw"), in(30s));
    EXPECT_TRUE(Outcome.isUnavailable());
    EXPECT_EQ(Outcome.Message, "cannot connect to the login endpoint");
}

TEST(SysmlHttpTest, HangingBackendTimesOut)
{
    FakeLoginServer Server(hangingReply());
    SysmlAuthOptions Options = options();
    Options.Timeout = 200ms;
    SysmlAuthenticator Auth(Server.url(), Options);
    const auto Start = std::chrono::steady_clock::now();
    const AuthOutcome Outcome = Auth.check("alice", bytes("pw"), in(30s));
    EXPECT_TRUE(Outcome.isUnavailable());
    EXPECT_NE(Outcome.Message.find("timed out"), std::string::npos) << Outcome.Message;
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 5s);
}

TEST(SysmlHttpTest, SuccessIsCachedFailureIsNot)
{
    {
        FakeLoginServer Server(jsonReply("200 OK", R"({"bearer":"t"})"));
        SysmlAuthenticator Auth(Server.url(), options());
        EXPECT_TRUE(Auth.check("alice", bytes("pw"), in(30s)).isAccepted());
        EXPECT_TRUE(Auth.check("alice", bytes("pw"), in(30s)).isAccepted());
        EXPECT_EQ(Server.hits(), 1u);
        // another password is checked again
        Auth.check("alice", bytes("other"), in(30s));
        EXPECT_EQ(Server.hits(), 2u);
    }
    {
        FakeLoginServer Server(jsonReply("401 Unauthorized", "{}"));
        SysmlAuthenticator Auth(Server.url(), options());
        for (int I = 0; I < 2; ++I)
            EXPECT_TRUE(Auth.check("alice", bytes("bad"), in(30s)).isRejected());
        EXPECT_EQ(Server.hits(), 2u);
    }
}

TEST(SysmlHttpTest, CacheCanBeDisabled)
{
    FakeLoginServer Server(jsonReply("200 OK", R"({"bearer":"t"})"));
    SysmlAuthOptions Options = options();
    Options.CacheTtl = 0ms;
    SysmlAuthenticator Auth(Server.url(), Options);
    Auth.check("alice", bytes("pw"), in(30s));
    Auth.check("alice", bytes("pw"), in(30s));
    EXPECT_EQ(Server.hits(), 2u);
}

TEST(SysmlHttpTest, UnusableCredentialsAreRejectedWithoutARequest)
{
    FakeLoginServer Server(jsonReply("200 OK", R"({"bearer":"t"})"));
    SysmlAuthenticator Auth(Server.url(), options());
    const std::uint8_t Bad[] = {0xFF, 0xFE};
    EXPECT_TRUE(Auth.check("alice", Bad, in(30s)).isRejected());
    EXPECT_TRUE(Auth.check("", bytes("pw"), in(30s)).isRejected());
    EXPECT_EQ(Server.hits(), 0u);
}

// ----- tests of the C++ port: deadline contract, limiter, redirects, TLS, logging -----

TEST(SysmlHttpTest, PassedDeadlineIsUnavailableWithoutARequest)
{
    FakeLoginServer Server(jsonReply("200 OK", R"({"bearer":"t"})"));
    SysmlAuthenticator Auth(Server.url(), options());
    EXPECT_EQ(Auth.check("alice", bytes("pw"), std::chrono::steady_clock::now() - 1s),
              AuthOutcome::unavailable("login check timed out"));
    EXPECT_EQ(Server.hits(), 0u);
}

TEST(SysmlHttpTest, RequestIsBoundedByTheRemainingTime)
{
    FakeLoginServer Server(FakeReply{jsonReply("200 OK", R"({"bearer":"t"})").Raw, 3s, false});
    SysmlAuthenticator Auth(Server.url(), options()); // configured timeout 15 s
    const auto Start = std::chrono::steady_clock::now();
    const AuthOutcome Outcome = Auth.check("alice", bytes("pw"), in(300ms));
    const auto Took = std::chrono::steady_clock::now() - Start;
    EXPECT_EQ(Outcome, AuthOutcome::unavailable("login check timed out"));
    EXPECT_LT(Took, 2s);
    EXPECT_GE(Took, 250ms);
}

TEST(SysmlHttpTest, TheRemainingTimeBeingTheLimitIsAlwaysReportedAsTheEndOfTheLoginWindow)
{
    // curl counts its timeout in whole milliseconds from its own start, so it can give up a fraction of a millisecond before the
    // deadline on the clock of the caller: the message must not depend on that (it used to, and then the test above failed now and
    // then on a machine with a fine timer). Many deadlines with different sub-millisecond phases.
    FakeLoginServer Server(hangingReply());
    SysmlAuthenticator Auth(Server.url(), options()); // configured timeout 15 s: the remaining time is always the shorter limit
    for (int Ms = 20; Ms < 60; ++Ms)
    {
        const auto Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(Ms) + std::chrono::microseconds(Ms * 13 % 1000);
        EXPECT_EQ(Auth.check("alice", bytes("pw"), Deadline), AuthOutcome::unavailable("login check timed out")) << Ms;
    }
}

TEST(SysmlHttpTest, ConfiguredTimeoutWinsWhenShorterThanTheRemainingTime)
{
    FakeLoginServer Server(hangingReply());
    SysmlAuthOptions Options = options();
    Options.Timeout = 200ms;
    SysmlAuthenticator Auth(Server.url(), Options);
    EXPECT_EQ(Auth.check("alice", bytes("pw"), in(30s)), AuthOutcome::unavailable("login request timed out"));
}

TEST(SysmlHttpTest, ConcurrencyIsLimitedAndTheWaitIsBoundedByTheDeadline)
{
    FakeLoginServer Server(FakeReply{jsonReply("200 OK", R"({"bearer":"t"})").Raw, 250ms, false});
    SysmlAuthOptions Options = options();
    Options.MaxConcurrent = 2;
    SysmlAuthenticator Auth(Server.url(), Options);
    std::vector<std::thread> Threads;
    std::atomic<int> Accepted{0};
    for (int I = 0; I < 6; ++I)
        Threads.emplace_back(
            [&, I]
            {
                if (Auth.check("user" + std::to_string(I), bytes("pw"), in(30s)).isAccepted())
                    ++Accepted;
            });
    for (auto &T : Threads)
        T.join();
    EXPECT_EQ(Accepted.load(), 6);
    EXPECT_EQ(Server.hits(), 6u);
    EXPECT_LE(Server.maxConcurrent(), 2u);
}

TEST(SysmlHttpTest, WaitingForASlotEndsAtTheDeadline)
{
    FakeLoginServer Server(hangingReply());
    SysmlAuthOptions Options = options();
    Options.MaxConcurrent = 1;
    Options.Timeout = 1s;
    SysmlAuthenticator Auth(Server.url(), Options);
    std::thread Holder([&] { Auth.check("holder", bytes("pw"), in(30s)); });
    while (Server.hits() == 0)
        std::this_thread::sleep_for(5ms);
    const auto Start = std::chrono::steady_clock::now();
    EXPECT_EQ(Auth.check("waiter", bytes("pw"), in(200ms)), AuthOutcome::unavailable("login check timed out"));
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 2s);
    EXPECT_EQ(Server.hits(), 1u); // the waiter never sent a request
    Holder.join();
}

TEST(SysmlHttpTest, RedirectsAreNotFollowed)
{
    FakeLoginServer Target(jsonReply("200 OK", R"({"bearer":"t"})"));
    FakeReply Redirect;
    Redirect.Raw = "HTTP/1.1 302 Found\r\nLocation: " + Target.url() + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    FakeLoginServer Server(Redirect);
    SysmlAuthenticator Auth(Server.url(), options());
    const AuthOutcome Outcome = Auth.check("alice", bytes("pw"), in(30s));
    EXPECT_TRUE(Outcome.isUnavailable());
    EXPECT_EQ(Server.hits(), 1u);
    EXPECT_EQ(Target.hits(), 0u);
}

TEST(SysmlHttpTest, OversizedResponseIsUnavailable)
{
    const std::string Padding(SYSML_MAX_RESPONSE_BYTES + 100, 'x');
    const AuthOutcome Outcome = outcomeFor(jsonReply("200 OK", R"({"bearer":"t","pad":")" + Padding + "\"}"));
    EXPECT_EQ(Outcome, AuthOutcome::unavailable("login response too large"));
}

TEST(SysmlHttpTest, HttpsAgainstAPlainServerFailsTheHandshake)
{
    // Exercises the TLS path (verification is on): the handshake with a server that does not speak TLS fails.
    // A successful https login is NOT covered by the tests (no certificate authority in the test setup).
    FakeLoginServer Server(jsonReply("200 OK", R"({"bearer":"t"})"));
    const std::string Url = "https" + Server.url().substr(4);
    SysmlAuthOptions Options = options();
    Options.ConnectTimeout = 500ms; // covers the handshake
    SysmlAuthenticator Auth(Url, Options);
    const AuthOutcome Outcome = Auth.check("alice", bytes("pw"), in(10s));
    EXPECT_TRUE(Outcome.isUnavailable());
    EXPECT_EQ(Server.requests().size(), 0u);
}

TEST(SysmlHttpTest, ReportsTheTlsBackend)
{
    const curl_version_info_data *Info = curl_version_info(CURLVERSION_NOW);
    ASSERT_NE(Info, nullptr);
    ASSERT_NE(Info->ssl_version, nullptr) << "libcurl without TLS";
    std::cout << "[ INFO ] libcurl " << Info->version << ", TLS: " << Info->ssl_version << std::endl;
}

TEST(SysmlHttpTest, NeitherPasswordNorTokenAreLogged)
{
    ScopedLogCapture Capture;
    const std::string Password = "pw-SECRET-42";
    const std::string Token = "tok-SECRET-99";
    {
        FakeLoginServer Server(jsonReply("200 OK", "{\"bearer\":\"" + Token + "\"}"));
        SysmlAuthenticator Auth(Server.url(), options());
        EXPECT_TRUE(Auth.check("alice", bytes(Password), in(30s)).isAccepted());
        EXPECT_TRUE(Auth.check("alice", bytes(Password), in(30s)).isAccepted()); // cache
    }
    {
        FakeLoginServer Server(jsonReply("401 Unauthorized", "{\"bearer\":\"" + Token + "\"}"));
        SysmlAuthenticator Auth(Server.url(), options());
        EXPECT_TRUE(Auth.check("alice", bytes(Password), in(30s)).isRejected());
    }
    {
        FakeLoginServer Server(jsonReply("500 Oops", "{\"bearer\":\"" + Token + "\"}"));
        SysmlAuthenticator Auth(Server.url(), options());
        EXPECT_TRUE(Auth.check("alice", bytes(Password), in(30s)).isUnavailable());
    }
    {
        // credentials inside the URL must not show up either
        SysmlAuthenticator Auth("http://urluser:urlpass-SECRET@" + unusedPortUrl().substr(7), options());
        EXPECT_TRUE(Auth.check("alice", bytes(Password), in(30s)).isUnavailable());
    }
    EXPECT_FALSE(Capture.contains(Password)) << Capture.text();
    EXPECT_FALSE(Capture.contains(Token)) << Capture.text();
    EXPECT_FALSE(Capture.contains("urlpass-SECRET")) << Capture.text();
}

TEST(SysmlHttpTest, ManyThreadsShareOneAuthenticator)
{
    FakeLoginServer Server(jsonReply("200 OK", R"({"bearer":"t"})"));
    SysmlAuthenticator Auth(Server.url(), options());
    std::vector<std::thread> Threads;
    std::atomic<int> Accepted{0};
    for (int T = 0; T < 4; ++T)
        Threads.emplace_back(
            [&]
            {
                for (int I = 0; I < 10; ++I)
                    if (Auth.check("user" + std::to_string(I % 3), bytes("pw"), in(30s)).isAccepted())
                        ++Accepted;
            });
    for (auto &T : Threads)
        T.join();
    EXPECT_EQ(Accepted.load(), 40);
}

TEST(SysmlHttpTest, PasswordWithControlCharactersAndUnicodeIsEscapedCorrectly)
{
    FakeLoginServer Server(jsonReply("200 OK", R"({"bearer":"t"})"));
    SysmlAuthenticator Auth(Server.url(), options());
    const std::string Password = std::string("a\"b\\c\n\t\x01\x1f/") + "\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80";
    EXPECT_EQ(Auth.check("us\"er", bytes(Password), in(30s)), AuthOutcome::accepted());
    const auto Requests = Server.requests();
    ASSERT_EQ(Requests.size(), 1u);
    const std::string Body = Requests[0].substr(Requests[0].find("\r\n\r\n") + 4);
    const auto Parsed = nlohmann::json::parse(Body);
    EXPECT_EQ(Parsed.at("username").get<std::string>(), "us\"er");
    EXPECT_EQ(Parsed.at("password").get<std::string>(), Password);
}

// Opt-in: DT_TEST_HTTPS_LOGIN_URL is a full https login URL of a server with a certificate of a public or system-trusted
// authority. The verdict must prove that the TLS handshake succeeded (any answer of the server counts).
TEST(SysmlHttpTest, LiveHttpsLoginReachesTheServer)
{
#ifdef _WIN32
    char *Raw = nullptr;
    std::size_t Size = 0;
    _dupenv_s(&Raw, &Size, "DT_TEST_HTTPS_LOGIN_URL");
    const std::string Url = Raw != nullptr ? Raw : "";
    std::free(Raw);
#else
    const char *Raw = std::getenv("DT_TEST_HTTPS_LOGIN_URL");
    const std::string Url = Raw != nullptr ? Raw : "";
#endif
    if (Url.empty())
        GTEST_SKIP() << "DT_TEST_HTTPS_LOGIN_URL is not set";
    ASSERT_EQ(Url.rfind("https://", 0), 0u) << "DT_TEST_HTTPS_LOGIN_URL has to be an https URL";
    SysmlAuthOptions Options = options();
    Options.CacheTtl = 0ms;
    SysmlAuthenticator Auth(Url, Options);
    const AuthOutcome Outcome = Auth.check("dt-test-user", bytes("dt-test-password"), in(30s));
    std::cout << "[ INFO ] live https login verdict: kind " << static_cast<int>(Outcome.Result) << ", \"" << Outcome.Message
              << "\"" << std::endl;
    const bool Handshake = Outcome.isRejected() ||
                           (Outcome.isUnavailable() && (Outcome.Message.rfind("login answered with status", 0) == 0 ||
                                                        Outcome.Message == "login response without bearer token" ||
                                                        Outcome.Message == "login response too large"));
    // an accepted verdict (real credentials) would prove it as well
    EXPECT_TRUE(Handshake || Outcome.isAccepted()) << "no proof of a TLS handshake: " << Outcome.Message;
}
