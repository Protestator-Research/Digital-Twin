// The validation and the rewrite of the request head of the relay (RequestHead.h), and what it reads of the answer of the
// HTTP server. Pure functions: no socket, no service.

#include <chrono>
#include <string>

#include <gtest/gtest.h>

#include "Api/RequestHead.h"

using namespace DIGITAL_TWIN_SERVER;

namespace
{
    std::string head(const std::string &Lines)
    {
        return Lines + "\r\n\r\n";
    }

    HeadResult parse(const std::string &Lines)
    {
        return parseRequestHead(head(Lines));
    }
}

TEST(RequestHead, AValidHeadIsParsed)
{
    const HeadResult R = parse("GET /twins/x/state?at=1 HTTP/1.1\r\nHost: a\r\nAccept: */*");
    ASSERT_TRUE(R.Head.has_value());
    EXPECT_EQ(R.Head->Method, "GET");
    EXPECT_EQ(R.Head->Target, "/twins/x/state?at=1");
    EXPECT_FALSE(R.Head->Http10);
    EXPECT_FALSE(R.Head->Close);
    ASSERT_EQ(R.Head->Headers.size(), 2u);
    EXPECT_EQ(R.Head->Headers[1].second, "*/*");
    EXPECT_TRUE(parse("HEAD / HTTP/1.1").Head->isHead());
    EXPECT_TRUE(parse("GET / HTTP/1.0").Head->Close) << "HTTP/1.0 ends the connection";
    EXPECT_TRUE(parse("GET / HTTP/1.1\r\nConnection: Keep-Alive, Close").Head->Close);
    EXPECT_FALSE(parse("GET / HTTP/1.1\r\nConnection: keep-alive").Head->Close);
}

TEST(RequestHead, TheStatusOfEveryRefusal)
{
    struct Case
    {
        const char *Name;
        std::string Lines;
        int Status;
        HeadFault Fault;
    };
    const Case Cases[] = {
        {"no version", "GET /", 400, HeadFault::Malformed},
        {"HTTP/2.0", "GET / HTTP/2.0", 400, HeadFault::Malformed},
        {"absolute form", "GET http://a/ HTTP/1.1", 400, HeadFault::Malformed},
        {"asterisk", "OPTIONS * HTTP/1.1", 400, HeadFault::Malformed},
        {"no colon", "GET / HTTP/1.1\r\nNoColon", 400, HeadFault::Malformed},
        {"space before the colon", "GET / HTTP/1.1\r\nA : b", 400, HeadFault::Malformed},
        {"obs-fold", "GET / HTTP/1.1\r\nA: b\r\n c", 400, HeadFault::Malformed},
        {"duplicate Host", "GET / HTTP/1.1\r\nHost: a\r\nhost: b", 400, HeadFault::Malformed},
        {"duplicate Authorization", "GET / HTTP/1.1\r\nAuthorization: a\r\nAUTHORIZATION: b", 400, HeadFault::Malformed},
        {"Content-Length 5", "GET / HTTP/1.1\r\nContent-Length: 5", 400, HeadFault::Framing},
        {"Content-Length empty", "GET / HTTP/1.1\r\nContent-Length:", 400, HeadFault::Framing},
        {"duplicate Content-Length", "GET / HTTP/1.1\r\nContent-Length: 0\r\nContent-Length: 0", 400, HeadFault::Framing},
        {"Transfer-Encoding", "GET / HTTP/1.1\r\nTransfer-Encoding: chunked", 400, HeadFault::Framing},
        {"Upgrade", "GET / HTTP/1.1\r\nUpgrade: websocket", 400, HeadFault::Framing},
        {"Connection upgrade", "GET / HTTP/1.1\r\nConnection: Upgrade", 400, HeadFault::Framing},
        {"Expect", "GET / HTTP/1.1\r\nExpect: 100-continue", 417, HeadFault::Framing},
        {"TRACE", "TRACE / HTTP/1.1", 405, HeadFault::Method},
        {"CONNECT", "CONNECT / HTTP/1.1", 405, HeadFault::Method},
        {"lower case method", "get / HTTP/1.1", 501, HeadFault::Method},
        {"PROPFIND", "PROPFIND / HTTP/1.1", 501, HeadFault::Method},
        {"COPY", "COPY / HTTP/1.1", 501, HeadFault::Method},
        {"MKCOL", "MKCOL / HTTP/1.1", 501, HeadFault::Method},
        {"made up", "FROBNICATE / HTTP/1.1", 501, HeadFault::Method},
        {"a leading empty line", "\r\nGET / HTTP/1.1", 400, HeadFault::Malformed},
    };
    for (const Case &C : Cases)
    {
        const HeadResult R = parse(C.Lines);
        EXPECT_FALSE(R.Head.has_value()) << C.Name;
        EXPECT_EQ(R.Error.Status, C.Status) << C.Name;
        EXPECT_EQ(R.Error.Fault, C.Fault) << C.Name;
        EXPECT_FALSE(R.Error.Message.empty()) << C.Name;
    }
    // the size limit
    const std::string Pad(REQUEST_HEAD_LIMIT, 'a');
    const HeadResult Big = parseRequestHead("GET / HTTP/1.1\r\nX: " + Pad + "\r\n\r\n");
    EXPECT_EQ(Big.Error.Status, 431);
    EXPECT_EQ(Big.Error.Fault, HeadFault::TooLarge);
}

TEST(RequestHead, TheMethodsThatReachTheRouterAreTheRelaysOwnList)
{
    // these are passed on whatever the HTTP server would do with them (the router answers 404 / 405 itself, after the login check)
    for (const char *Method : {"GET", "HEAD", "POST", "PUT", "DELETE", "PATCH", "OPTIONS"})
        EXPECT_TRUE(parse(std::string(Method) + " / HTTP/1.1").Head.has_value()) << Method;
    // everything else is refused by the relay itself, before the login check: 405 for the two standard methods that it does not
    // pass on, 501 for the rest (the relay's own list decides, independent of Drogon's method table, which knows COPY, MOVE, MKCOL, PROPFIND)
    for (const char *Method : {"TRACE", "CONNECT"})
        EXPECT_EQ(parse(std::string(Method) + " / HTTP/1.1").Error.Status, 405) << Method;
    for (const char *Method : {"PROPFIND", "PROPPATCH", "MKCOL", "COPY", "MOVE", "LOCK", "UNLOCK", "SEARCH", "PURGE", "get", "Get", "X-CUSTOM"})
        EXPECT_EQ(parse(std::string(Method) + " / HTTP/1.1").Error.Status, 501) << Method;
    EXPECT_NE(buildErrorResponse(405, "x").find("Allow: GET,HEAD"), std::string::npos);
    EXPECT_EQ(buildErrorResponse(501, "x").rfind("HTTP/1.1 501 Not Implemented\r\n", 0), 0u);
    EXPECT_EQ(buildErrorResponse(504, "x").rfind("HTTP/1.1 504 Gateway Timeout\r\n", 0), 0u);
    EXPECT_EQ(buildErrorResponse(502, "x").rfind("HTTP/1.1 502 Bad Gateway\r\n", 0), 0u);
}

TEST(RequestHead, TheNumberOfHeaderLinesIsLimited)
{
    const auto Lines = [](std::size_t Count) {
        std::string Text = "GET / HTTP/1.1";
        for (std::size_t I = 0; I < Count; ++I)
            Text += "\r\nX-H" + std::to_string(I) + ": v";
        return Text;
    };
    EXPECT_TRUE(parse(Lines(MAX_HEADER_LINES)).Head.has_value()) << "hyper's limit: 100 headers pass";
    const HeadResult Over = parse(Lines(MAX_HEADER_LINES + 1));
    EXPECT_FALSE(Over.Head.has_value());
    EXPECT_EQ(Over.Error.Status, 431);
    EXPECT_EQ(Over.Error.Fault, HeadFault::TooLarge);
    // the lines that the relay consumes count as well (hyper counts every line of the block)
    std::string Consumed = "GET / HTTP/1.1";
    for (std::size_t I = 0; I < MAX_HEADER_LINES + 1; ++I)
        Consumed += "\r\nKeep-Alive: timeout=5";
    EXPECT_EQ(parse(Consumed).Error.Status, 431);
}

TEST(RequestHead, TheMostHeadersThatFitAreParsedFastNotInQuadraticTime)
{
    using Clock = std::chrono::steady_clock;
    // 100 distinct long-ish names (the most the line limit allows) with values that fill the head to the byte limit
    std::string Text = "GET / HTTP/1.1";
    for (std::size_t I = 0; I < MAX_HEADER_LINES; ++I)
        Text += "\r\nX-Header-Number-" + std::to_string(I) + ": " + std::string(100, 'v');
    ASSERT_LT(Text.size(), REQUEST_HEAD_LIMIT);
    auto Start = Clock::now();
    for (int Round = 0; Round < 200; ++Round)
        ASSERT_TRUE(parse(Text).Head.has_value());
    EXPECT_LT(Clock::now() - Start, std::chrono::seconds(5)) << "200 parses of the largest legal head";

    // 16 KiB of the shortest possible lines (about 2700 of them) are refused by the line limit, and quickly: no work per line pair
    std::string Flood = "GET / HTTP/1.1";
    while (Flood.size() < REQUEST_HEAD_LIMIT - 8)
        Flood += "\r\na" + std::to_string(Flood.size()) + ":b";
    Start = Clock::now();
    for (int Round = 0; Round < 200; ++Round)
        ASSERT_EQ(parse(Flood).Error.Status, 431);
    EXPECT_LT(Clock::now() - Start, std::chrono::seconds(5));
    // the same lines with the limit out of the way would have been quadratic: one header with many duplicates folds in linear time
    std::string Folded = "GET / HTTP/1.1";
    for (std::size_t I = 0; I < MAX_HEADER_LINES; ++I)
        Folded += "\r\nX-Forwarded-For: 1.2.3." + std::to_string(I);
    Start = Clock::now();
    for (int Round = 0; Round < 200; ++Round)
        ASSERT_EQ(parse(Folded).Head->Headers.size(), 1u);
    EXPECT_LT(Clock::now() - Start, std::chrono::seconds(5));
}

TEST(RequestHead, TheLimitIsTheWholeHeadIncludingTheFinalEmptyLine)
{
    const std::string Prefix = "GET / HTTP/1.1\r\nX: ";
    const std::string Suffix = "\r\n\r\n";
    const auto Make = [&](std::size_t Total) { return Prefix + std::string(Total - Prefix.size() - Suffix.size(), 'a') + Suffix; };
    EXPECT_TRUE(parseRequestHead(Make(REQUEST_HEAD_LIMIT)).Head.has_value());
    EXPECT_EQ(parseRequestHead(Make(REQUEST_HEAD_LIMIT + 1)).Error.Status, 431);
}

TEST(RequestHead, TheCharactersOfTheHead)
{
    EXPECT_FALSE(parseRequestHead(std::string("GET /a\0b HTTP/1.1\r\n\r\n", 21)).Head.has_value());
    EXPECT_FALSE(parseRequestHead("GET /a\x01 HTTP/1.1\r\n\r\n").Head.has_value());
    EXPECT_FALSE(parseRequestHead("GET /a\x7F HTTP/1.1\r\n\r\n").Head.has_value());
    EXPECT_FALSE(parseRequestHead("GET /a HTTP/1.1\nHost: a\r\n\r\n").Head.has_value()) << "bare LF";
    EXPECT_FALSE(parseRequestHead("GET /a HTTP/1.1\rHost: a\r\n\r\n").Head.has_value()) << "bare CR";
    EXPECT_FALSE(parseRequestHead("GET /\xC3\xA4 HTTP/1.1\r\n\r\n").Head.has_value()) << "non-ASCII target";
    EXPECT_TRUE(parseRequestHead("GET / HTTP/1.1\r\nX: \xC3\xA4\r\n\r\n").Head.has_value()) << "obs-text in a value is passed on";
    EXPECT_TRUE(parseRequestHead("GET / HTTP/1.1\r\nX: a\tb\r\n\r\n").Head.has_value()) << "a tab in a value";
}

TEST(RequestHead, DuplicateHeadersAreFolded)
{
    const HeadResult R = parse("GET / HTTP/1.1\r\n"
                               "X-Forwarded-For: 1.1.1.1\r\n"
                               "Accept: a\r\n"
                               "x-forwarded-for: 2.2.2.2\r\n"
                               "Cookie: a=1\r\n"
                               "Accept: b\r\n"
                               "COOKIE: b=2\r\n"
                               "X-Forwarded-For:  3.3.3.3 \r\n"
                               "X-Empty:\r\n"
                               "X-Empty: x");
    ASSERT_TRUE(R.Head.has_value());
    ASSERT_EQ(R.Head->Headers.size(), 4u);
    EXPECT_EQ(R.Head->Headers[0], (std::pair<std::string, std::string>{"X-Forwarded-For", "1.1.1.1, 2.2.2.2, 3.3.3.3"}));
    EXPECT_EQ(R.Head->Headers[1], (std::pair<std::string, std::string>{"Accept", "a, b"}));
    EXPECT_EQ(R.Head->Headers[2], (std::pair<std::string, std::string>{"Cookie", "a=1; b=2"}));
    EXPECT_EQ(R.Head->Headers[3], (std::pair<std::string, std::string>{"X-Empty", "x"}));
}

TEST(RequestHead, ThePrivateHeaderAndTheHopByHopHeadersNeverPassThrough)
{
    const HeadResult R = parse("GET / HTTP/1.1\r\n"
                               "x-dt-peer: a b\r\n"
                               "X-DT-PEER: c d\r\n"
                               "Connection: keep-alive, X-DT-Peer\r\n"
                               "Keep-Alive: timeout=5\r\n"
                               "Proxy-Connection: close\r\n"
                               "Content-Length: 0\r\n"
                               "Host: h");
    ASSERT_TRUE(R.Head.has_value());
    ASSERT_EQ(R.Head->Headers.size(), 1u);
    EXPECT_EQ(R.Head->Headers[0].first, "Host");
    EXPECT_FALSE(R.Head->Close);
    // what goes to the HTTP server: the peer header right after the request line, once
    const std::string Out = buildBackendHead(*R.Head, "SECRET", "10.0.0.7");
    EXPECT_EQ(Out, "GET / HTTP/1.1\r\nX-DT-Peer: SECRET 10.0.0.7\r\nHost: h\r\n\r\n");
    RequestHead Closing = *R.Head;
    Closing.Close = true;
    EXPECT_EQ(buildBackendHead(Closing, "S", "::1"), "GET / HTTP/1.1\r\nX-DT-Peer: S ::1\r\nHost: h\r\n\r\n")
        << "the backend connection stays open whatever the client does";
}

TEST(RequestHead, AClientCannotSendThePrivateStaticAssetHeader)
{
    // a request header of the name the router uses to mark a static asset answer is dropped, whatever its case or value
    const HeadResult R = parse("GET /projects HTTP/1.1\r\n"
                               "X-DT-Static: index.html\r\n"
                               "x-dt-static: swagger-ui/swagger-ui-bundle.js\r\n"
                               "Host: h");
    ASSERT_TRUE(R.Head.has_value());
    ASSERT_EQ(R.Head->Headers.size(), 1u);
    EXPECT_EQ(R.Head->Headers[0].first, "Host");
    EXPECT_EQ(buildBackendHead(*R.Head, "SECRET", "10.0.0.7").find("tatic"), std::string::npos) << "nothing of it reaches the HTTP server";
}

TEST(ResponseHead, TheStaticAssetMarkerIsReadAndStrippedAndTheLengthIsTheFilesLength)
{
    ResponseInfo I = parseResponseHead("HTTP/1.1 200 OK\r\ncontent-length: 0\r\nx-dt-static: swagger-ui/swagger-ui.css\r\n\r\n");
    ASSERT_TRUE(I.Valid);
    ASSERT_TRUE(I.StaticAsset.has_value());
    EXPECT_EQ(*I.StaticAsset, "swagger-ui/swagger-ui.css");
    EXPECT_FALSE(I.StaticInvalid);
    EXPECT_FALSE(parseResponseHead("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n").StaticAsset.has_value());
    EXPECT_TRUE(parseResponseHead("HTTP/1.1 200 OK\r\nX-DT-Static: a\r\nx-dt-static: b\r\n\r\n").StaticInvalid) << "twice: not believable";
    EXPECT_TRUE(parseResponseHead("HTTP/1.1 200 OK\r\nX-DT-Static:\r\n\r\n").StaticInvalid) << "empty: not believable";

    const std::string Backend = "HTTP/1.1 200 OK\r\ncontent-length: 0\r\nx-dt-static: swagger-ui/swagger-ui.css\r\ncontent-type: text/css\r\n\r\n";
    EXPECT_EQ(buildStaticAnswerHead(Backend, 152071), "HTTP/1.1 200 OK\r\ncontent-length: 152071\r\ncontent-type: text/css\r\n\r\n");
    EXPECT_EQ(buildStaticAnswerHead("HTTP/1.1 200 OK\r\nContent-Type: a\r\nX-DT-STATIC: k\r\nContent-Length: 0\r\n\r\n", 7),
              "HTTP/1.1 200 OK\r\nContent-Type: a\r\nContent-Length: 7\r\n\r\n")
        << "the case of the names is kept, the order too";
}

TEST(RequestHead, TheErrorResponseIsJson)
{
    const std::string Out = buildErrorResponse(431, "request header too large");
    EXPECT_EQ(Out, "HTTP/1.1 431 Request Header Fields Too Large\r\nContent-Type: application/json\r\nContent-Length: 36\r\n"
                   "Connection: close\r\n\r\n{\"error\":\"request header too large\"}");
    EXPECT_NE(buildErrorResponse(405, "x").find("Allow: GET,HEAD\r\n"), std::string::npos);
}

TEST(ResponseHead, WhatTheRelayNeedsToKnow)
{
    ResponseInfo I = parseResponseHead("HTTP/1.1 200 OK\r\nContent-Length: 12\r\ncontent-type: a\r\n\r\n");
    EXPECT_TRUE(I.Valid);
    EXPECT_EQ(I.Status, 200);
    EXPECT_EQ(I.ContentLength, 12u);
    EXPECT_FALSE(I.Close);
    EXPECT_FALSE(I.Unexpected);
    I = parseResponseHead("HTTP/1.1 400 Bad Request\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
    EXPECT_TRUE(I.Close);
    EXPECT_TRUE(parseResponseHead("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n").Unexpected);
    EXPECT_TRUE(parseResponseHead("HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n").Unexpected);
    EXPECT_TRUE(parseResponseHead("HTTP/1.1 200 OK\r\nContent-Length: 1x\r\n\r\n").Unexpected);
    EXPECT_FALSE(parseResponseHead("garbage\r\n\r\n").Valid);
    EXPECT_FALSE(parseResponseHead("HTTP/1.1 2x0 OK\r\n\r\n").Valid);
    // the status line is `HTTP/1.x SP 3DIGIT SP`, exactly
    EXPECT_TRUE(parseResponseHead("HTTP/1.0 200 OK\r\n\r\n").Valid);
    EXPECT_TRUE(parseResponseHead("HTTP/1.1 200 \r\n\r\n").Valid) << "an empty reason phrase is fine";
    for (const char *Bad : {"HTTP/1.1 20 OK\r\n\r\n", "HTTP/1.1 200OK\r\n\r\n", "HTTP/1.1  200 OK\r\n\r\n", "HTTP/1.1 2000 OK\r\n\r\n",
                            "HTTP/1.x 200 OK\r\n\r\n", "HTTP/1. 200 OK\r\n\r\n", "HTTP/2.0 200 OK\r\n\r\n", "HTTP/1.1\t200 OK\r\n\r\n",
                            "HTTP/1.1 200\r\n\r\n", "http/1.1 200 OK\r\n\r\n", "HTTP/1.1 099 X\r\n\r\n"})
        EXPECT_FALSE(parseResponseHead(Bad).Valid) << Bad;
    EXPECT_FALSE(parseResponseHead("HTTP/1.1 200 OK\r\nNoColon\r\n\r\n").Valid);
    EXPECT_TRUE(responseHasNoBody("HEAD", 200));
    EXPECT_TRUE(responseHasNoBody("GET", 204));
    EXPECT_TRUE(responseHasNoBody("GET", 304));
    EXPECT_FALSE(responseHasNoBody("GET", 200));
}
