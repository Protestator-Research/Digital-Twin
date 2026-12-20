#pragma once

// The request and response the router works with, independent of the HTTP library: the transport (ApiService, Drogon)
// translates, and the tests can call the router directly with any peer address.

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace DIGITAL_TWIN_SERVER
{
    struct ApiRequest
    {
        /** `GET`, `POST`, ... as sent. */
        std::string Method = "GET";
        /** The request target as sent: path and optional query, `/twins/x/state?at=...`. */
        std::string Target;
        /** The header fields as sent (names in any case). */
        std::vector<std::pair<std::string, std::string>> Headers;

        /** The value of the first header of that name (compared without regard to case). */
        std::optional<std::string_view> header(std::string_view Name) const;
        /** The values of all headers of that name, in order. */
        std::vector<std::string_view> headerValues(std::string_view Name) const;
    };

    struct ApiResponse
    {
        int Status = 200;
        std::string ContentType;
        /** Further headers (`WWW-Authenticate`, `Location`, ...). */
        std::vector<std::pair<std::string, std::string>> Headers;
        std::string Body;
        /**
         * STATIC ASSET: not empty when the answer is a file embedded in the server (Api/Docs.h). The value is the key of the file
         * (its path below docs/api, as `embeddedApiDoc()` takes it). `Status` and `ContentType` are those of the answer, `Body`
         * is EMPTY: the bytes are not copied into the response. The transport answers `200` with an empty body and the private
         * header `X-DT-Static: <key>` (ApiService.cpp), and the relay, which alone recognises the header, writes the real answer
         * (headers of the asset, body straight from the read-only embedded bytes; Relay.cpp). Code that needs the bytes of such
         * an answer (tests that call the router directly) resolves the key with `embeddedApiDoc()`.
         */
        std::string StaticAsset;

        bool isStatic() const { return !StaticAsset.empty(); }
    };

    /** ASCII case-insensitive comparison. */
    bool equalsIgnoreCase(std::string_view A, std::string_view B);
}
