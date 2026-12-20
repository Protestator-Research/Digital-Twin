#pragma once

// The routes of the REST API, independent of the HTTP transport: a request goes in, a response comes out. Port of
// DTServerRust/src/api/mod.rs (`router()` and the handlers) and docs.rs.
//
//   GET /projects                           the projects that have history
//   GET /projects/{project_id}/twins        the twins of a project
//   GET /twins/{twin_id}/versions           the loaded commits of a twin, newest first
//   GET /twins/{twin_id}/elements           the model tree of a commit (default: the one loaded last)
//   GET /twins/{twin_id}/state              the values of all variables at a time (`at`, `commit`, `path`)
//   GET /twins/{twin_id}/series             the values of one variable over time (`path`, `from`, `to`, `limit`, `commit`, `after`)
//   GET /docs/, /docs, /openapi.yaml, /docs/openapi.yaml, /docs/swagger-ui/...   the documentation
//
// Errors are JSON, `{"error": "..."}`. With a BasicAuth every request (including unknown routes) needs valid Basic
// credentials. Methods other than GET (and HEAD) are answered 405.
//
// The documentation FILES are answered as a STATIC ASSET (HttpTypes.h, `ApiResponse::StaticAsset`): the router does everything
// it does for any route (authentication, routing, method check) but returns an EMPTY body and the key of the embedded file;
// the relay writes the bytes itself. A caller that needs them resolves the key with `embeddedApiDoc()`.
//
// handle() BLOCKS (authentication, database): the transport calls it on a worker thread.

#include <memory>
#include <optional>

#include <boost/asio/ip/address.hpp>

#include "Api/BasicAuth.h"
#include "Api/Database.h"
#include "Api/HttpTypes.h"

namespace DIGITAL_TWIN_SERVER
{
    class ApiRouter
    {
    public:
        ApiRouter(std::shared_ptr<HistoryDatabase> Database, std::optional<BasicAuth> Auth);

        /** Answers one request. Never throws. `Peer` is the address of the connection. */
        ApiResponse handle(const ApiRequest &Request, const boost::asio::ip::address &Peer) const;

    private:
        std::shared_ptr<HistoryDatabase> Database;
        std::optional<BasicAuth> Auth;
    };

    /** The JSON error response for an ApiError (with the `WWW-Authenticate` challenge for 401). */
    ApiResponse errorResponse(const ApiError &Error);
}
