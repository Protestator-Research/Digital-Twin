// Port of the unit tests of DTServerRust/src/api/mod.rs (the error mapping, the URL and the listen address).

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <utility>

#include "Api/ApiService.h"
#include "Api/Database.h"
#include "Api/ApiTestSupport.h"
#include "Logging/Log.h"

using namespace DIGITAL_TWIN_SERVER;

TEST(ApiError, ErrorsMapToStatusAndJson)
{
    const std::pair<ApiError, int> Cases[] = {
        {ApiError::badRequest("x"), 400}, {ApiError::notFound("x"), 404},         {ApiError::unauthorized(), 401},
        {ApiError::authUnavailable(), 503}, {ApiError::databaseUnavailable(), 503}, {ApiError::queryTimeout(), 503},
        {ApiError::internal(), 500},
    };
    for (const auto &[Error, Status] : Cases)
    {
        EXPECT_EQ(Error.status(), Status);
        EXPECT_FALSE(Error.message().empty());
        const ApiResponse Response = errorResponse(Error);
        EXPECT_EQ(Response.Status, Status);
        EXPECT_EQ(Response.ContentType, "application/json");
        EXPECT_EQ(nlohmann::json::parse(Response.Body)["error"], std::string(Error.message()));
    }
    // the exact texts
    EXPECT_EQ(ApiError::unauthorized().message(), "authentication required: user name or password missing or wrong");
    EXPECT_EQ(ApiError::authUnavailable().message(), "the authentication service is not available");
    EXPECT_EQ(ApiError::databaseUnavailable().message(), "the history database is not available");
    EXPECT_EQ(ApiError::queryTimeout().message(), "the query took too long; narrow it down (path, from, to, limit)");
    EXPECT_EQ(ApiError::internal().message(), "internal error");
    // only 401 carries the challenge
    EXPECT_EQ(errorResponse(ApiError::unauthorized()).Headers.at(0).second, R"(Basic realm="dt-history", charset="UTF-8")");
    EXPECT_TRUE(errorResponse(ApiError::notFound("x")).Headers.empty());
}

TEST(ApiError, DriverErrorsDoNotReachTheClient)
{
    ScopedLogCapture Log;
    // a driver error that quotes tables and the URL
    const pqxx::sql_error Leaking("relation \"measurement\" ... postgres://u:pw@h/db", "SELECT 1", "42P01");
    const ApiError Error = classifyDatabaseError(Leaking);
    EXPECT_EQ(Error, ApiError::internal());
    EXPECT_EQ(std::string(Error.message()).find("postgres://"), std::string::npos);
    EXPECT_TRUE(Log.contains("measurement")) << "the details are logged";
    // the statement timeout, and the errors that mean "database not available"
    EXPECT_EQ(classifyDatabaseError(pqxx::sql_error("canceled", "SELECT 1", "57014")), ApiError::queryTimeout());
    EXPECT_EQ(classifyDatabaseError(pqxx::broken_connection("gone")), ApiError::databaseUnavailable());
    EXPECT_EQ(classifyDatabaseError(pqxx::sql_error("down", "SELECT 1", "57P01")), ApiError::databaseUnavailable());
    EXPECT_EQ(classifyDatabaseError(pqxx::sql_error("many", "SELECT 1", "53300")), ApiError::databaseUnavailable());
    EXPECT_EQ(classifyDatabaseError(pqxx::sql_error("conn", "SELECT 1", "08006")), ApiError::databaseUnavailable());
    EXPECT_EQ(classifyDatabaseError(std::runtime_error("x")), ApiError::internal());
}

TEST(ApiError, InvalidUrlsAreNotEchoed)
{
    for (const char *Url : {"not a url with secret-password", "", "postgres://u:secret-password@h:notaport/db"})
    {
        try
        {
            HistoryDatabase::create(Url);
            // a URL that libpq accepts is not an error here (it only fails when a connection is made)
        }
        catch (const ApiStartError &E)
        {
            EXPECT_EQ(E.kind(), ApiStartError::Kind::InvalidDatabaseUrl);
            EXPECT_EQ(std::string(E.what()).find("secret-password"), std::string::npos);
        }
    }
    EXPECT_THROW(HistoryDatabase::create("not a url with secret-password"), ApiStartError);
    EXPECT_THROW(HistoryDatabase::create(""), ApiStartError);
}

TEST(ApiError, InvalidListenAddressesAreRejected)
{
    for (const char *Bad : {"", "localhost", "8080", "1.2.3.4", "::1:80:x", "localhost:8080", "1.2.3.4:", "1.2.3.4:99999", "[::1]", "::1:8080",
                            "1.2.3:80", "[1.2.3.4]:80", "1.2.3.4:80x", "1.2.3.4:-1"})
    {
        ApiServiceOptions Options;
        Options.Listen = Bad;
        Options.DatabaseUrl = "postgres://u:p@localhost/db";
        try
        {
            ApiService::start(Options);
            ADD_FAILURE() << "accepted " << Bad;
        }
        catch (const ApiStartError &E)
        {
            EXPECT_EQ(E.kind(), ApiStartError::Kind::InvalidListen) << Bad;
        }
    }
    // the valid forms
    EXPECT_TRUE(ApiService::parseListen("127.0.0.1:8080").has_value());
    EXPECT_TRUE(ApiService::parseListen(" 0.0.0.0:0 ").has_value());
    EXPECT_TRUE(ApiService::parseListen("[::1]:8080").has_value());
    EXPECT_EQ(ApiService::parseListen("127.0.0.1:8080")->port(), 8080);
}

TEST(ApiError, ThePortIsTakenIsAStartError)
{
    auto First = ApiTest::startApi();
    ApiServiceOptions Options;
    Options.Listen = "127.0.0.1:" + std::to_string(First->port());
    Options.DatabaseUrl = ApiTest::UNREACHABLE_DATABASE;
    try
    {
        ApiService::start(Options);
        FAIL() << "the port is taken";
    }
    catch (const ApiStartError &E)
    {
        EXPECT_EQ(E.kind(), ApiStartError::Kind::Bind);
        EXPECT_EQ(std::string(E.what()).find("secret"), std::string::npos);
        EXPECT_EQ(std::string(E.what()).rfind("cannot listen on 127.0.0.1:", 0), 0u);
    }
}
