#pragma once

// Why an API request was not answered with data. Port of `ApiError` of DTServerRust/src/api/mod.rs. Thrown by the
// handlers and turned into the JSON body `{"error": "..."}` by the router. The message never contains SQL, driver
// errors or the database URL: those are only logged.

#include <exception>
#include <string>
#include <string_view>
#include <utility>

namespace DIGITAL_TWIN_SERVER
{
    class ApiError : public std::exception
    {
    public:
        enum class Kind
        {
            /** 400 */
            BadRequest,
            /** 404 */
            NotFound,
            /** 401: credentials are missing or wrong. */
            Unauthorized,
            /** 503: the authentication service cannot decide. */
            AuthUnavailable,
            /** 503: the database cannot be reached (or has no free connection). */
            DatabaseUnavailable,
            /** 503: a query hit the statement timeout. */
            QueryTimeout,
            /** 500: anything else; the details are in the log. */
            Internal
        };

        explicit ApiError(Kind K, std::string Text = {}) : TheKind(K), Text(std::move(Text)) {}

        static ApiError badRequest(std::string Text) { return ApiError(Kind::BadRequest, std::move(Text)); }
        static ApiError notFound(std::string Text) { return ApiError(Kind::NotFound, std::move(Text)); }
        static ApiError unauthorized() { return ApiError(Kind::Unauthorized); }
        static ApiError authUnavailable() { return ApiError(Kind::AuthUnavailable); }
        static ApiError databaseUnavailable() { return ApiError(Kind::DatabaseUnavailable); }
        static ApiError queryTimeout() { return ApiError(Kind::QueryTimeout); }
        static ApiError internal() { return ApiError(Kind::Internal); }

        Kind kind() const { return TheKind; }

        /** The HTTP status code. */
        int status() const
        {
            switch (TheKind)
            {
            case Kind::BadRequest:
                return 400;
            case Kind::NotFound:
                return 404;
            case Kind::Unauthorized:
                return 401;
            case Kind::AuthUnavailable:
            case Kind::DatabaseUnavailable:
            case Kind::QueryTimeout:
                return 503;
            case Kind::Internal:
                break;
            }
            return 500;
        }

        /** The text of the `error` field. */
        std::string_view message() const
        {
            switch (TheKind)
            {
            case Kind::BadRequest:
            case Kind::NotFound:
                return Text;
            case Kind::Unauthorized:
                return "authentication required: user name or password missing or wrong";
            case Kind::AuthUnavailable:
                return "the authentication service is not available";
            case Kind::DatabaseUnavailable:
                return "the history database is not available";
            case Kind::QueryTimeout:
                return "the query took too long; narrow it down (path, from, to, limit)";
            case Kind::Internal:
                break;
            }
            return "internal error";
        }

        const char *what() const noexcept override { return "ApiError"; }

        friend bool operator==(const ApiError &A, const ApiError &B) { return A.TheKind == B.TheKind && A.Text == B.Text; }

    private:
        Kind TheKind;
        std::string Text;
    };

    /** Problems while starting the API (the configuration is wrong or the port is taken). Never contains the database URL. */
    class ApiStartError : public std::exception
    {
    public:
        enum class Kind
        {
            InvalidListen,
            Bind,
            InvalidDatabaseUrl,
            /** The REST API was started before in this process (the HTTP server library, Drogon, cannot be restarted). */
            AlreadyStarted,
            /** The HTTP server library did not start. */
            Transport
        };

        ApiStartError(Kind K, std::string Text) : TheKind(K), Text(std::move(Text)) {}

        Kind kind() const { return TheKind; }
        const char *what() const noexcept override { return Text.c_str(); }

    private:
        Kind TheKind;
        std::string Text;
    };
}
