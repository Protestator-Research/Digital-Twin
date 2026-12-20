#include "Api/RequestHead.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>
#include <vector>

#include "Api/Model.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        bool isTokenChar(unsigned char C)
        {
            if ((C >= '0' && C <= '9') || (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z'))
                return true;
            return std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(C)) != std::string_view::npos;
        }

        bool isToken(std::string_view S)
        {
            return !S.empty() && std::all_of(S.begin(), S.end(), [](char C) { return isTokenChar(static_cast<unsigned char>(C)); });
        }

        std::string lower(std::string_view S)
        {
            std::string Result(S);
            for (char &C : Result)
                C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
            return Result;
        }

        std::string_view trimBlank(std::string_view S)
        {
            while (!S.empty() && (S.front() == ' ' || S.front() == '\t'))
                S.remove_prefix(1);
            while (!S.empty() && (S.back() == ' ' || S.back() == '\t'))
                S.remove_suffix(1);
            return S;
        }

        HeadResult fail(HeadFault Fault, int Status, std::string Message)
        {
            HeadResult Result;
            Result.Error.Fault = Fault;
            Result.Error.Status = Status;
            Result.Error.Message = std::move(Message);
            return Result;
        }

        HeadResult malformed(std::string Message)
        {
            return fail(HeadFault::Malformed, 400, std::move(Message));
        }

        /**
         * The methods the relay lets through to the router, which answers every one of them itself (401 first when
         * authentication is on, then 404 for an unknown route, 405 for a method that is not GET or HEAD on a known one: the
         * order of the Rust server). This list is OURS: it does not depend on the method table of the HTTP server (which knows
         * COPY, MOVE, MKCOL, PROPFIND and others): the relay alone decides which methods reach it.
         */
        bool isRoutedMethod(std::string_view Method)
        {
            for (const std::string_view Known : {"GET", "HEAD", "POST", "PUT", "DELETE", "PATCH", "OPTIONS"})
                if (Method == Known)
                    return true;
            return false;
        }

        /** Standard methods (RFC 9110, 9.3) that the relay refuses with 405 itself; any other token is a 501. */
        bool isRefusedStandardMethod(std::string_view Method)
        {
            return Method == "TRACE" || Method == "CONNECT";
        }

        const char *reasonPhrase(int Status)
        {
            switch (Status)
            {
            case 200:
                return "OK";
            case 400:
                return "Bad Request";
            case 403:
                return "Forbidden";
            case 405:
                return "Method Not Allowed";
            case 417:
                return "Expectation Failed";
            case 431:
                return "Request Header Fields Too Large";
            case 501:
                return "Not Implemented";
            case 502:
                return "Bad Gateway";
            case 503:
                return "Service Unavailable";
            case 504:
                return "Gateway Timeout";
            default:
                return "Error";
            }
        }

        /** The tokens of a comma separated header value, lower case. */
        std::vector<std::string> tokens(std::string_view Value)
        {
            std::vector<std::string> Result;
            while (!Value.empty())
            {
                const std::size_t Comma = Value.find(',');
                const std::string_view Part = trimBlank(Value.substr(0, Comma));
                if (!Part.empty())
                    Result.push_back(lower(Part));
                if (Comma == std::string_view::npos)
                    break;
                Value.remove_prefix(Comma + 1);
            }
            return Result;
        }
    }

    HeadResult parseRequestHead(std::string_view Raw)
    {
        if (Raw.size() > REQUEST_HEAD_LIMIT)
            return fail(HeadFault::TooLarge, 431, "request header too large");
        if (Raw.size() < 4 || Raw.substr(Raw.size() - 4) != "\r\n\r\n")
            return malformed("incomplete request head");
        // characters: no NUL or other control character (a tab is fine), CR only before LF, LF only after CR
        for (std::size_t I = 0; I < Raw.size(); ++I)
        {
            const unsigned char C = static_cast<unsigned char>(Raw[I]);
            if (C == '\r')
            {
                if (I + 1 >= Raw.size() || Raw[I + 1] != '\n')
                    return malformed("a bare CR in the request head");
            }
            else if (C == '\n')
            {
                if (I == 0 || Raw[I - 1] != '\r')
                    return malformed("a bare LF in the request head");
            }
            else if ((C < 0x20 && C != '\t') || C == 0x7F)
                return malformed("a control character in the request head");
        }
        // the lines (the last two of the split are the empty ones before and after the final CRLFCRLF)
        std::vector<std::string_view> Lines;
        {
            std::string_view Rest = Raw.substr(0, Raw.size() - 4);
            for (;;)
            {
                const std::size_t End = Rest.find("\r\n");
                Lines.push_back(Rest.substr(0, End));
                if (End == std::string_view::npos)
                    break;
                Rest.remove_prefix(End + 2);
            }
        }
        // the number of header lines (hyper: 100, `DEFAULT_MAX_HEADERS`; more is a 431 there as well)
        if (Lines.size() - 1 > MAX_HEADER_LINES)
            return fail(HeadFault::TooLarge, 431, "too many header lines");
        // request line: exactly METHOD SP target SP version
        const std::string_view Line = Lines.front();
        const std::size_t Sp1 = Line.find(' ');
        const std::size_t Sp2 = Sp1 == std::string_view::npos ? Sp1 : Line.find(' ', Sp1 + 1);
        if (Sp2 == std::string_view::npos || Line.find(' ', Sp2 + 1) != std::string_view::npos)
            return malformed("malformed request line");
        RequestHead Head;
        Head.Method = std::string(Line.substr(0, Sp1));
        Head.Target = std::string(Line.substr(Sp1 + 1, Sp2 - Sp1 - 1));
        const std::string_view Version = Line.substr(Sp2 + 1);
        if (!isToken(Head.Method))
            return malformed("malformed request method");
        if (Version == "HTTP/1.1")
            Head.Http10 = false;
        else if (Version == "HTTP/1.0")
            Head.Http10 = true;
        else
            return malformed("unsupported HTTP version (only HTTP/1.0 and HTTP/1.1)");
        if (Head.Target.empty() || Head.Target.front() != '/')
            return malformed("the request target must be in origin form (it must start with '/')");
        for (const char Ch : Head.Target)
        {
            const unsigned char C = static_cast<unsigned char>(Ch);
            if (C <= 0x20 || C >= 0x7F || C == '#')
                return malformed("invalid character in the request target");
        }
        Head.Close = Head.Http10;

        // header lines
        bool SawContentLength = false;
        bool SawHost = false;
        bool SawAuthorization = false;
        // the lower case name of every forwarded header, for the folding of duplicates (one look-up per line)
        static const std::string PeerKey = lower(PEER_HEADER);
        static const std::string StaticKey = lower(STATIC_HEADER);
        std::unordered_map<std::string, std::size_t> Index;
        Index.reserve(Lines.size());
        for (std::size_t I = 1; I < Lines.size(); ++I)
        {
            const std::string_view HeaderLine = Lines[I];
            if (HeaderLine.empty())
                return malformed("an empty line in the request head");
            if (HeaderLine.front() == ' ' || HeaderLine.front() == '\t')
                return malformed("obsolete line folding is not supported");
            const std::size_t Colon = HeaderLine.find(':');
            if (Colon == std::string_view::npos)
                return malformed("a header line without a colon");
            const std::string_view Name = HeaderLine.substr(0, Colon);
            if (!isToken(Name))
                return malformed("invalid header name");
            const std::string_view Value = trimBlank(HeaderLine.substr(Colon + 1));
            const std::string Key = lower(Name);

            if (Key == PeerKey || Key == StaticKey || Key == "keep-alive" || Key == "proxy-connection")
                continue; // consumed (the client cannot set our private headers)
            if (Key == "connection")
            {
                for (const std::string &Token : tokens(Value))
                {
                    if (Token == "close")
                        Head.Close = true;
                    else if (Token == "upgrade")
                        return fail(HeadFault::Framing, 400, "upgrades are not supported");
                }
                continue;
            }
            if (Key == "upgrade")
                return fail(HeadFault::Framing, 400, "upgrades are not supported");
            if (Key == "transfer-encoding")
                return fail(HeadFault::Framing, 400, "the API is read-only: a request must not have a body (Transfer-Encoding)");
            if (Key == "expect")
                return fail(HeadFault::Framing, 417, "Expect is not supported");
            if (Key == "content-length")
            {
                if (SawContentLength)
                    return fail(HeadFault::Framing, 400, "duplicate Content-Length header");
                SawContentLength = true;
                if (Value != "0")
                    return fail(HeadFault::Framing, 400, "the API is read-only: a request must not have a body (Content-Length)");
                continue; // `0` says nothing: not forwarded
            }
            if (Key == "host" || Key == "authorization")
            {
                bool &Saw = Key == "host" ? SawHost : SawAuthorization;
                if (Saw)
                    return malformed("duplicate " + std::string(Key == "host" ? "Host" : "Authorization") + " header");
                Saw = true;
            }
            // duplicates are folded into the first line
            const auto [Existing, Inserted] = Index.try_emplace(Key, Head.Headers.size());
            if (Inserted)
            {
                Head.Headers.emplace_back(std::string(Name), std::string(Value));
                continue;
            }
            if (Value.empty())
                continue;
            std::string &Folded = Head.Headers[Existing->second].second;
            if (!Folded.empty())
                Folded += Key == "cookie" ? "; " : ", ";
            Folded += Value;
        }
        if (!isRoutedMethod(Head.Method))
        {
            // refused before the login check (the Rust server would answer 401, then 404 or 405)
            if (isRefusedStandardMethod(Head.Method))
                return fail(HeadFault::Method, 405, "the API is read-only: only GET is allowed");
            return fail(HeadFault::Method, 501, "the method is not implemented (the API is read-only: only GET is allowed)");
        }
        HeadResult Result;
        Result.Head = std::move(Head);
        return Result;
    }

    std::string buildBackendHead(const RequestHead &Head, std::string_view Secret, std::string_view PeerAddress)
    {
        std::string Out;
        Out.reserve(256);
        Out += Head.Method;
        Out += ' ';
        Out += Head.Target;
        Out += " HTTP/1.1\r\n";
        Out += PEER_HEADER;
        Out += ": ";
        Out += Secret;
        Out += ' ';
        Out += PeerAddress;
        Out += "\r\n";
        for (const auto &[Name, Value] : Head.Headers)
        {
            Out += Name;
            Out += ": ";
            Out += Value;
            Out += "\r\n";
        }
        // (no `Connection` header: the connection to the HTTP server is a persistent one of the relay's pool, whatever the client
        // does; whether the CLIENT connection ends is the relay's business)
        Out += "\r\n";
        return Out;
    }

    std::string buildErrorResponse(int Status, std::string_view Message, bool RetryAfter)
    {
        ApiJson Json = ApiJson::object();
        Json["error"] = std::string(Message);
        const std::string Body = Json.dump();
        std::string Out = "HTTP/1.1 " + std::to_string(Status) + " " + reasonPhrase(Status) + "\r\n";
        Out += "Content-Type: application/json\r\n";
        if (Status == 405)
            Out += "Allow: GET,HEAD\r\n";
        if (RetryAfter)
            Out += "Retry-After: 1\r\n";
        Out += "Content-Length: " + std::to_string(Body.size()) + "\r\n";
        Out += "Connection: close\r\n\r\n";
        Out += Body;
        return Out;
    }

    ResponseInfo parseResponseHead(std::string_view Raw)
    {
        ResponseInfo Info;
        // `HTTP/1.x SP 3DIGIT SP`, exactly
        if (Raw.size() < 13 || Raw.compare(0, 7, "HTTP/1.") != 0 || Raw[7] < '0' || Raw[7] > '9' || Raw[8] != ' ' || Raw[12] != ' ')
            return Info;
        int Status = 0;
        for (std::size_t I = 9; I < 12; ++I)
        {
            if (Raw[I] < '0' || Raw[I] > '9')
                return Info;
            Status = Status * 10 + (Raw[I] - '0');
        }
        if (Status < 100)
            return Info;
        Info.Status = Status;
        static const std::string StaticName = lower(STATIC_HEADER);
        const std::size_t FirstEnd = Raw.find("\r\n");
        if (FirstEnd == std::string_view::npos)
            return Info;
        std::string_view Rest = Raw.substr(FirstEnd + 2);
        while (!Rest.empty())
        {
            const std::size_t End = Rest.find("\r\n");
            if (End == std::string_view::npos)
                return Info;
            const std::string_view Line = Rest.substr(0, End);
            Rest.remove_prefix(End + 2);
            if (Line.empty())
                break;
            const std::size_t Colon = Line.find(':');
            if (Colon == std::string_view::npos)
                return Info;
            const std::string Name = lower(Line.substr(0, Colon));
            const std::string_view Value = trimBlank(Line.substr(Colon + 1));
            if (Name == "content-length")
            {
                bool Digits = !Value.empty() && Value.size() <= 15;
                std::size_t Length = 0;
                for (const char C : Value)
                {
                    if (C < '0' || C > '9')
                    {
                        Digits = false;
                        break;
                    }
                    Length = Length * 10 + static_cast<std::size_t>(C - '0');
                }
                if (!Digits || Info.ContentLength)
                    Info.Unexpected = true;
                else
                    Info.ContentLength = Length;
            }
            else if (Name == "transfer-encoding")
                Info.Unexpected = true;
            else if (Name == StaticName)
            {
                if (Info.StaticAsset || Value.empty())
                    Info.StaticInvalid = true;
                else
                    Info.StaticAsset = std::string(Value);
            }
            else if (Name == "connection")
            {
                for (const std::string &Token : tokens(Value))
                    if (Token == "close")
                        Info.Close = true;
            }
        }
        Info.Valid = true;
        return Info;
    }

    std::string buildStaticAnswerHead(std::string_view BackendHead, std::size_t AssetSize)
    {
        static const std::string StaticName = lower(STATIC_HEADER);
        std::string Out;
        Out.reserve(BackendHead.size() + 16);
        bool First = true;
        while (!BackendHead.empty())
        {
            const std::size_t End = BackendHead.find("\r\n");
            const std::size_t Length = End == std::string_view::npos ? BackendHead.size() : End + 2;
            const std::string_view Line = BackendHead.substr(0, Length);
            BackendHead.remove_prefix(Length);
            const std::size_t Colon = First ? std::string_view::npos : Line.find(':');
            First = false;
            if (Colon != std::string_view::npos)
            {
                const std::string Name = lower(Line.substr(0, Colon));
                if (Name == StaticName)
                    continue; // never forwarded
                if (Name == "content-length")
                {
                    Out.append(Line.substr(0, Colon + 1));
                    Out += ' ';
                    Out += std::to_string(AssetSize);
                    Out += "\r\n";
                    continue;
                }
            }
            Out.append(Line);
        }
        return Out;
    }

    bool responseHasNoBody(std::string_view Method, int Status)
    {
        return Method == "HEAD" || (Status >= 100 && Status < 200) || Status == 204 || Status == 304;
    }
}
