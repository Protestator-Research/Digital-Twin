#pragma once

// The HTTP/1.x request head as the relay of the REST API sees it (see Relay.h): the strict validation of the raw bytes, the
// rewrite that is forwarded to the HTTP server (Drogon), and the few things the relay needs to know about the answer of
// the HTTP server. Pure functions on strings, so that every rule can be tested without a socket.
//
// The API is read-only: a request is "request line + header block up to CRLFCRLF", nothing else. Every request that has a
// body, asks for an upgrade or is not strictly well-formed is refused HERE (a status and a JSON message), before any byte
// reaches the HTTP server. The status codes (hyper/axum, the stack of the Rust server, answers 400 for a head that does not
// parse, 431 for one that is too large and 405 for a method that a route does not take):
//
//   400  malformed: request line (spaces, method token, version other than HTTP/1.0 and HTTP/1.1 - also the HTTP/2 preface),
//        a target that is not in origin form (starts with `/`; absolute form, `*` and authority form are refused), a control
//        character or a NUL, a bare LF or CR, a header line without a colon, an empty or non-token header name (white space
//        before the colon is one), obsolete line folding, a duplicate Host or Authorization header
//   400  framing: a Content-Length other than exactly `0` (digits only, never twice), a Transfer-Encoding, an Upgrade (also
//        the `upgrade` token of Connection)
//   417  an Expect header
//   431  the head (request line and header block with the final CRLFCRLF) is larger than 16 KiB, or has more than
//        MAX_HEADER_LINES header lines (hyper: 100 headers, also a 431)
//   405  TRACE and CONNECT (standard methods that the relay itself does not pass on); 501 any other method that is not one of
//        GET, HEAD, POST, PUT, DELETE, PATCH, OPTIONS (also a lower case `get`: methods are case sensitive). The seven are
//        passed to the router, which answers 405 itself for every method but GET and HEAD on a known route and 404 on an
//        unknown one. The list is the relay's own: nothing depends on the method table of the HTTP server. Unlike the Rust
//        server (which answers 401, 404 or 405 for any method) an unlisted method is refused BEFORE the login check.
//
// Duplicate header lines are visible here (the HTTP server keeps only the first): `X-Forwarded-For` lines are folded into one
// line in order (`a, b`), `Cookie` lines with `; `, every other duplicate with `, ` (RFC 9110, 5.3). Host, Authorization and
// Content-Length may not be repeated (400). The hop-by-hop headers `Connection`, `Keep-Alive` and `Proxy-Connection` are
// consumed here (the relay decides about the connection) and so are the private peer header and the private answer header
// `X-DT-Static`, whatever the client sent.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace DIGITAL_TWIN_SERVER
{
    /** Largest request head: request line and header block including the final CRLFCRLF. */
    inline constexpr std::size_t REQUEST_HEAD_LIMIT = 16 * 1024;

    /** Most header lines (every line after the request line, also those the relay consumes): hyper's default of 100. */
    inline constexpr std::size_t MAX_HEADER_LINES = 100;

    /** The private header that carries the secret and the client address to the HTTP server (never sent by a client). */
    inline constexpr std::string_view PEER_HEADER = "X-DT-Peer";

    /**
     * The private header of an ANSWER of the HTTP server that tells the relay to serve an embedded docs file itself
     * (HttpTypes.h, `ApiResponse::StaticAsset`): `X-DT-Static: <key of the file>`. Only the router sets it. The relay honours it
     * on answers of its own backend connections only and never forwards it; a client cannot send it (a request header of this
     * name is dropped by parseRequestHead() like the peer header, and the router never copies a request header into an answer).
     */
    inline constexpr std::string_view STATIC_HEADER = "X-DT-Static";

    enum class HeadFault
    {
        Malformed,
        /** A body, an upgrade or an Expect: what a read-only API never takes. */
        Framing,
        TooLarge,
        /** A method that the relay does not pass on (405 for TRACE and CONNECT, 501 for any other). */
        Method
    };

    struct HeadError
    {
        int Status = 400;
        std::string Message;
        HeadFault Fault = HeadFault::Malformed;
    };

    struct RequestHead
    {
        std::string Method;
        /** Origin form: starts with `/`, visible ASCII. */
        std::string Target;
        bool Http10 = false;
        /** The connection ends after the answer: HTTP/1.0 or `Connection: close`. */
        bool Close = false;
        /** The header lines to forward, in order of their first appearance, duplicates folded. */
        std::vector<std::pair<std::string, std::string>> Headers;
        bool isHead() const { return Method == "HEAD"; }
    };

    struct HeadResult
    {
        std::optional<RequestHead> Head;
        HeadError Error;
    };

    /**
     * Validates `Raw` (a request line and header lines, ending with the first CRLFCRLF and nothing after it) and returns the
     * head, or the refusal. A head above REQUEST_HEAD_LIMIT is TooLarge (431).
     */
    HeadResult parseRequestHead(std::string_view Raw);

    /**
     * The head that goes to the HTTP server: `METHOD target HTTP/1.1`, the peer header (`X-DT-Peer: <secret> <address>`)
     * right after the request line, the forwarded headers. No `Connection` header: the connection to the HTTP server is a persistent one of the relay's pool and
 * stays open whatever the client connection does.
     */
    std::string buildBackendHead(const RequestHead &Head, std::string_view Secret, std::string_view PeerAddress);

    /** The JSON error response of the relay: status line, `Content-Type`, `Content-Length`, (`Retry-After: 1` if asked), `Connection: close`, body. */
    std::string buildErrorResponse(int Status, std::string_view Message, bool RetryAfter = false);

    /** What the relay needs to know of the answer of the HTTP server to relay it. */
    struct ResponseInfo
    {
        bool Valid = false;
        int Status = 0;
        /** The body length from `Content-Length`; none: not given. */
        std::optional<std::size_t> ContentLength;
        /** `Connection: close` in the answer. */
        bool Close = false;
        /** Something the relay does not frame (Transfer-Encoding, two Content-Length lines, a bad one): relay it as it is and close. */
        bool Unexpected = false;
        /** The value of the `X-DT-Static` header (the key of an embedded file): the answer is a static asset. */
        std::optional<std::string> StaticAsset;
        /** The `X-DT-Static` header is there twice or empty: not to be believed. */
        bool StaticInvalid = false;
    };

    /** Parses the status line and the header block of an answer (`Raw` ends with CRLFCRLF). */
    ResponseInfo parseResponseHead(std::string_view Raw);

    /**
     * The head that the CLIENT gets for a static asset: `BackendHead` (the answer of the HTTP server, ending with CRLFCRLF)
     * without the `X-DT-Static` line and with `Content-Length` set to `AssetSize`; every other line stays as it is, in order.
     */
    std::string buildStaticAnswerHead(std::string_view BackendHead, std::size_t AssetSize);

    /** True if an answer to `Method` with `Status` has no body whatever its Content-Length says. */
    bool responseHasNoBody(std::string_view Method, int Status);
}
