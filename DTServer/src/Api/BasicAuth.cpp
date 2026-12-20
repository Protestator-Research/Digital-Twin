#include "Api/BasicAuth.h"

#include <algorithm>
#include <array>
#include <charconv>

#include "Api/ApiError.h"
#include "Api/Model.h"
#include "Logging/Log.h"
#include "Logging/Text.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        /** Rust's `HeaderValue::to_str`: only visible ASCII (and tab). */
        bool isVisibleAscii(std::string_view S)
        {
            return std::all_of(S.begin(), S.end(), [](char C) {
                const auto B = static_cast<unsigned char>(C);
                return (B >= 32 && B < 127) || B == '\t';
            });
        }

        /** Base64 like the `STANDARD` engine of Rust's base64 crate: padding required, no spaces, no stray bits. */
        std::optional<std::vector<std::uint8_t>> decodeBase64(std::string_view In)
        {
            if (In.size() % 4 != 0)
                return std::nullopt;
            const auto Value = [](char C) -> int {
                if (C >= 'A' && C <= 'Z')
                    return C - 'A';
                if (C >= 'a' && C <= 'z')
                    return C - 'a' + 26;
                if (C >= '0' && C <= '9')
                    return C - '0' + 52;
                if (C == '+')
                    return 62;
                if (C == '/')
                    return 63;
                return -1;
            };
            std::vector<std::uint8_t> Out;
            Out.reserve(In.size() / 4 * 3);
            for (std::size_t I = 0; I < In.size(); I += 4)
            {
                const bool Last = I + 4 == In.size();
                int V[4];
                int Padding = 0;
                for (int J = 0; J < 4; ++J)
                {
                    const char C = In[I + static_cast<std::size_t>(J)];
                    if (C == '=')
                    {
                        // only at the end of the last group: "xx==" or "xxx="
                        if (!Last || J < 2)
                            return std::nullopt;
                        ++Padding;
                        V[J] = 0;
                    }
                    else
                    {
                        if (Padding > 0)
                            return std::nullopt;
                        V[J] = Value(C);
                        if (V[J] < 0)
                            return std::nullopt;
                    }
                }
                // the bits that do not belong to a byte have to be zero
                if (Padding == 2 && (V[1] & 0x0F) != 0)
                    return std::nullopt;
                if (Padding == 1 && (V[2] & 0x03) != 0)
                    return std::nullopt;
                Out.push_back(static_cast<std::uint8_t>((V[0] << 2) | (V[1] >> 4)));
                if (Padding < 2)
                    Out.push_back(static_cast<std::uint8_t>(((V[1] & 0x0F) << 4) | (V[2] >> 2)));
                if (Padding < 1)
                    Out.push_back(static_cast<std::uint8_t>(((V[2] & 0x03) << 6) | V[3]));
            }
            return Out;
        }

        bool isValidUtf8(const std::uint8_t *Data, std::size_t Size)
        {
            std::size_t I = 0;
            while (I < Size)
            {
                const unsigned char C = Data[I];
                std::size_t Need = 0;
                unsigned char Lo = 0x80, Hi = 0xBF;
                if (C < 0x80)
                {
                    ++I;
                    continue;
                }
                if (C >= 0xC2 && C <= 0xDF)
                    Need = 1;
                else if (C >= 0xE0 && C <= 0xEF)
                {
                    Need = 2;
                    if (C == 0xE0)
                        Lo = 0xA0;
                    if (C == 0xED)
                        Hi = 0x9F;
                }
                else if (C >= 0xF0 && C <= 0xF4)
                {
                    Need = 3;
                    if (C == 0xF0)
                        Lo = 0x90;
                    if (C == 0xF4)
                        Hi = 0x8F;
                }
                else
                    return false;
                for (std::size_t J = 1; J <= Need; ++J)
                {
                    if (I + J >= Size)
                        return false;
                    const unsigned char Next = Data[I + J];
                    if (Next < (J == 1 ? Lo : 0x80) || Next > (J == 1 ? Hi : 0xBF))
                        return false;
                }
                I += Need + 1;
            }
            return true;
        }

        /** A dotted IPv4 address as Rust parses it: four decimal numbers up to 255 without leading zeros. */
        std::optional<boost::asio::ip::address_v4> parseIpv4(std::string_view S)
        {
            std::array<std::uint8_t, 4> Bytes{};
            std::size_t Pos = 0;
            for (std::size_t Part = 0; Part < 4; ++Part)
            {
                const std::size_t Start = Pos;
                unsigned Value = 0;
                while (Pos < S.size() && S[Pos] >= '0' && S[Pos] <= '9' && Pos - Start < 4)
                {
                    Value = Value * 10 + static_cast<unsigned>(S[Pos] - '0');
                    ++Pos;
                }
                const std::size_t Length = Pos - Start;
                if (Length == 0 || Length > 3 || Value > 255 || (Length > 1 && S[Start] == '0'))
                    return std::nullopt;
                Bytes[Part] = static_cast<std::uint8_t>(Value);
                if (Part < 3)
                {
                    if (Pos >= S.size() || S[Pos] != '.')
                        return std::nullopt;
                    ++Pos;
                }
            }
            if (Pos != S.size())
                return std::nullopt;
            return boost::asio::ip::address_v4(Bytes);
        }

        std::optional<boost::asio::ip::address_v6> parseIpv6(std::string_view S)
        {
            if (S.empty() || S.find('%') != std::string_view::npos || S.find(':') == std::string_view::npos)
                return std::nullopt;
            boost::system::error_code Ec;
            const auto Address = boost::asio::ip::make_address_v6(std::string(S), Ec);
            if (Ec)
                return std::nullopt;
            return Address;
        }

        std::optional<boost::asio::ip::address> parseIp(std::string_view S)
        {
            if (const auto V4 = parseIpv4(S))
                return boost::asio::ip::address(*V4);
            if (const auto V6 = parseIpv6(S))
                return boost::asio::ip::address(*V6);
            return std::nullopt;
        }

        bool isPort(std::string_view S)
        {
            if (S.empty() || S.size() > 5)
                return false;
            unsigned Value = 0;
            for (const char C : S)
            {
                if (C < '0' || C > '9')
                    return false;
                Value = Value * 10 + static_cast<unsigned>(C - '0');
            }
            return Value <= 65535;
        }

        boost::asio::ip::address normalize(const boost::asio::ip::address &Address)
        {
            if (Address.is_v6())
            {
                const auto V6 = Address.to_v6();
                if (V6.is_v4_mapped())
                    return boost::asio::ip::address(boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, V6));
            }
            return Address;
        }
    }

    std::optional<std::pair<std::string, std::vector<std::uint8_t>>> parseBasic(std::string_view Header)
    {
        Header = Text::trim(Header);
        const std::size_t Space = Header.find(' ');
        if (Space == std::string_view::npos)
            return std::nullopt;
        if (!equalsIgnoreCase(Header.substr(0, Space), "basic"))
            return std::nullopt;
        const auto Decoded = decodeBase64(Text::trim(Header.substr(Space + 1)));
        if (!Decoded)
            return std::nullopt;
        const auto Colon = std::find(Decoded->begin(), Decoded->end(), static_cast<std::uint8_t>(':'));
        if (Colon == Decoded->end())
            return std::nullopt;
        const auto NameLength = static_cast<std::size_t>(Colon - Decoded->begin());
        if (!isValidUtf8(Decoded->data(), NameLength))
            return std::nullopt;
        return std::make_pair(std::string(Decoded->begin(), Colon), std::vector<std::uint8_t>(Colon + 1, Decoded->end()));
    }

    std::optional<boost::asio::ip::address> parseForwardedAddress(std::string_view Text_)
    {
        const std::string_view S = Text::trim(Text_);
        if (const auto Plain = parseIp(S))
            return Plain;
        // ip:port and [ip]:port
        if (!S.empty() && S.front() == '[')
        {
            const std::size_t Close = S.find(']');
            if (Close == std::string_view::npos)
                return std::nullopt;
            const std::string_view Inner = S.substr(1, Close - 1);
            const std::string_view Rest = S.substr(Close + 1);
            const auto V6 = parseIpv6(Inner);
            if (!V6)
                return std::nullopt;
            if (Rest.empty() || (Rest.front() == ':' && isPort(Rest.substr(1))))
                return boost::asio::ip::address(*V6);
            return std::nullopt;
        }
        const std::size_t Colon = S.rfind(':');
        if (Colon != std::string_view::npos && S.find(':') == Colon && isPort(S.substr(Colon + 1)))
        {
            if (const auto V4 = parseIpv4(S.substr(0, Colon)))
                return boost::asio::ip::address(*V4);
        }
        return std::nullopt;
    }

    boost::asio::ip::address clientIp(const ApiRequest &Request, const boost::asio::ip::address &Peer, bool BehindProxy)
    {
        if (!BehindProxy)
            return Peer;
        // Several lines are one comma separated list, so the last entry is the last entry of the last line. Only THAT entry
        // is looked at: what stands to its left is whatever the client sent, and a byte of it that is not visible ASCII (the
        // relay passes obs-text on) must not make the whole line unusable, or a client could push its own login failures
        // onto the address of the proxy. A line whose last entry is not visible ASCII is left out (Rust: `to_str()` fails
        // for the line); an entry that is visible ASCII but no address means the peer.
        const std::vector<std::string_view> Lines = Request.headerValues("x-forwarded-for");
        for (auto It = Lines.rbegin(); It != Lines.rend(); ++It)
        {
            const std::size_t Comma = It->rfind(',');
            const std::string_view Last = Comma == std::string_view::npos ? *It : It->substr(Comma + 1);
            if (!isVisibleAscii(Last))
                continue;
            return parseForwardedAddress(Last).value_or(Peer);
        }
        return Peer;
    }

    BasicAuth::BasicAuth(std::shared_ptr<Authenticator> Auth, std::shared_ptr<LoginThrottle> Throttle, bool BehindProxy)
        : Authenticator_(std::move(Auth)), Throttle(std::move(Throttle)), BehindProxy(BehindProxy)
    {
    }

    void BasicAuth::require(const ApiRequest &Request, const boost::asio::ip::address &Peer) const
    {
        const auto Header = Request.header("authorization");
        if (!Header || !isVisibleAscii(*Header))
            throw ApiError::unauthorized();
        const auto Credentials = parseBasic(*Header);
        if (!Credentials)
            throw ApiError::unauthorized();
        const std::string &Username = Credentials->first;
        const std::vector<std::uint8_t> &Password = Credentials->second;
        const boost::asio::ip::address Ip = normalize(clientIp(Request, Peer, BehindProxy));

        // Like the CONNECT of an MQTT client: refused without a check after too many failures of the user name or the
        // address, and only a few checks of one address at a time.
        BeginResult Begin = Throttle->begin(Username, Ip);
        if (!Begin.ok())
        {
            if (Begin.Reason == Denied::Blocked)
            {
                DT_LOG_WARN() << "API login refused: too many failed logins (user " << debugString(Username) << ", address "
                              << Ip.to_string() << ")";
                throw ApiError::unauthorized();
            }
            DT_LOG_WARN() << "API login refused: too many pending checks (address " << Ip.to_string() << ")";
            throw ApiError::authUnavailable();
        }

        const AuthOutcome Verdict = Authenticator_->check(Username, Password, std::chrono::steady_clock::now() + API_AUTH_CHECK_TIMEOUT);
        // the guard only covers the verification, not the handler
        Begin.Guard.reset();

        if (Verdict.isAccepted())
        {
            Throttle->recordSuccess(Username);
            const std::string_view Target = Request.Target;
            DT_LOG_DEBUG() << "API request (user " << debugString(Username) << ", path " << Target.substr(0, Target.find('?')) << ")";
            return;
        }
        if (Verdict.isRejected())
        {
            Throttle->recordFailure(Username, Ip);
            DT_LOG_WARN() << "API login rejected (user " << debugString(Username) << ", address " << Ip.to_string() << ")";
            throw ApiError::unauthorized();
        }
        DT_LOG_WARN() << "API login check unavailable (user " << debugString(Username) << "): " << Verdict.Message;
        throw ApiError::authUnavailable();
    }
}
