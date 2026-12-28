#include "Auth/SysmlAuthenticator.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <system_error>

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include "Logging/Log.h"
#include "Logging/Redact.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        using SteadyTime = std::chrono::steady_clock::time_point;
        using Millis = std::chrono::milliseconds;

        constexpr const char *TIMED_OUT = "login check timed out";

        /** Strict UTF-8 check (no overlong forms, no surrogates, nothing above U+10FFFF). */
        bool isValidUtf8(std::string_view Text)
        {
            std::size_t I = 0;
            const std::size_t N = Text.size();
            auto Byte = [&](std::size_t Index) { return static_cast<unsigned char>(Text[Index]); };
            while (I < N)
            {
                const unsigned char C = Byte(I);
                if (C < 0x80)
                {
                    ++I;
                    continue;
                }
                std::size_t Len;
                std::uint32_t Code;
                std::uint32_t Min;
                if (C >= 0xC2 && C <= 0xDF)
                {
                    Len = 2;
                    Code = C & 0x1F;
                    Min = 0x80;
                }
                else if (C >= 0xE0 && C <= 0xEF)
                {
                    Len = 3;
                    Code = C & 0x0F;
                    Min = 0x800;
                }
                else if (C >= 0xF0 && C <= 0xF4)
                {
                    Len = 4;
                    Code = C & 0x07;
                    Min = 0x10000;
                }
                else
                    return false;
                if (I + Len > N)
                    return false;
                for (std::size_t K = 1; K < Len; ++K)
                {
                    const unsigned char Next = Byte(I + K);
                    if ((Next & 0xC0) != 0x80)
                        return false;
                    Code = (Code << 6) | (Next & 0x3F);
                }
                if (Code < Min || Code > 0x10FFFF || (Code >= 0xD800 && Code <= 0xDFFF))
                    return false;
                I += Len;
            }
            return true;
        }

        /** SHA-256 of A followed by B; nullopt if any OpenSSL call fails (never a partial or all-zero hash). */
        std::optional<std::array<std::uint8_t, 32>> sha256(std::span<const std::uint8_t> A,
                                                            std::span<const std::uint8_t> B)
        {
            struct Context
            {
                EVP_MD_CTX *Ctx = EVP_MD_CTX_new();
                ~Context() { EVP_MD_CTX_free(Ctx); } // accepts nullptr
            } Holder;
            if (Holder.Ctx == nullptr)
                return std::nullopt;
            std::array<std::uint8_t, 32> Out{};
            unsigned int Len = 0;
            if (EVP_DigestInit_ex(Holder.Ctx, EVP_sha256(), nullptr) != 1 ||
                EVP_DigestUpdate(Holder.Ctx, A.data(), A.size()) != 1 ||
                EVP_DigestUpdate(Holder.Ctx, B.data(), B.size()) != 1 ||
                EVP_DigestFinal_ex(Holder.Ctx, Out.data(), &Len) != 1 || Len != Out.size())
                return std::nullopt;
            return Out;
        }

        std::string envVar(const char *Name)
        {
#ifdef _WIN32
            char *Value = nullptr;
            std::size_t Size = 0;
            if (_dupenv_s(&Value, &Size, Name) != 0 || Value == nullptr)
                return {};
            std::string Result(Value);
            std::free(Value);
            return Result;
#else
            const char *Value = std::getenv(Name);
            return Value != nullptr ? std::string(Value) : std::string();
#endif
        }

        /** A std::string that is overwritten (OPENSSL_cleanse, not optimized away) when it is destroyed. */
        struct WipedString
        {
            std::string Text;
            WipedString() = default;
            WipedString(const WipedString &) = delete;
            WipedString &operator=(const WipedString &) = delete;
            ~WipedString()
            {
                if (!Text.empty())
                    OPENSSL_cleanse(Text.data(), Text.size());
            }
        };

        std::size_t jsonEscapedSize(std::string_view Text)
        {
            std::size_t N = 0;
            for (const char C : Text)
            {
                const auto U = static_cast<unsigned char>(C);
                N += (C == '"' || C == '\\') ? 2 : (U < 0x20 ? 6 : 1);
            }
            return N;
        }

        /** Appends Text as the inside of a JSON string (Text is valid UTF-8, which JSON allows as it is). */
        void appendJsonEscaped(std::string &Out, std::string_view Text)
        {
            static constexpr char Hex[] = "0123456789abcdef";
            for (const char C : Text)
            {
                const auto U = static_cast<unsigned char>(C);
                if (C == '"' || C == '\\')
                {
                    Out.push_back('\\');
                    Out.push_back(C);
                }
                else if (U < 0x20)
                {
                    Out.append("\\u00");
                    Out.push_back(Hex[U >> 4]);
                    Out.push_back(Hex[U & 0xF]);
                }
                else
                    Out.push_back(C);
            }
        }

        struct CurlHandle
        {
            CURL *Easy = curl_easy_init();
            CurlHandle() = default;
            CurlHandle(const CurlHandle &) = delete;
            CurlHandle &operator=(const CurlHandle &) = delete;
            ~CurlHandle()
            {
                if (Easy != nullptr)
                    curl_easy_cleanup(Easy);
            }
        };

        struct CurlList
        {
            curl_slist *List = nullptr;
            CurlList() = default;
            CurlList(const CurlList &) = delete;
            CurlList &operator=(const CurlList &) = delete;
            ~CurlList() { curl_slist_free_all(List); }
            void append(const char *Line) { List = curl_slist_append(List, Line); }
        };

        struct ResponseBody
        {
            std::string Data;
            bool TooLarge = false;
        };

        std::size_t writeBody(char *Ptr, std::size_t Size, std::size_t Count, void *User)
        {
            auto *Body = static_cast<ResponseBody *>(User);
            const std::size_t Bytes = Size * Count;
            if (Body->Data.size() + Bytes > SYSML_MAX_RESPONSE_BYTES)
            {
                Body->TooLarge = true;
                return 0; // aborts the transfer
            }
            Body->Data.append(Ptr, Bytes);
            return Bytes;
        }

        long toMillis(std::chrono::milliseconds Value)
        {
            constexpr auto Max = static_cast<std::chrono::milliseconds::rep>(std::numeric_limits<long>::max());
            return static_cast<long>(std::clamp<std::chrono::milliseconds::rep>(Value.count(), 1, Max));
        }

        void logTlsBackendOnce()
        {
            static const bool Logged = []
            {
                const curl_version_info_data *Info = curl_version_info(CURLVERSION_NOW);
                DT_LOG_DEBUG() << "login requests use libcurl " << (Info->version ? Info->version : "?") << " with "
                               << (Info->ssl_version ? Info->ssl_version : "no TLS");
                return true;
            }();
            (void)Logged;
        }
    }

    namespace
    {
        /** Where the CA certificates for https come from; decided once, logged once. */
        struct TrustSource
        {
            std::string CaFile; // CURLOPT_CAINFO, empty: not set
            std::string CaPath; // CURLOPT_CAPATH, empty: not set
            bool Native = false; // CURLSSLOPT_NATIVE_CA (Windows certificate store)
        };

        bool isFile(const std::filesystem::path &Path)
        {
            std::error_code Ec;
            return std::filesystem::is_regular_file(Path, Ec);
        }

        bool isDirectory(const std::filesystem::path &Path)
        {
            std::error_code Ec;
            return std::filesystem::is_directory(Path, Ec);
        }

        TrustSource decideTrustSource(std::string &Description)
        {
            TrustSource Source;
#ifdef _WIN32
            // libcurl uses the OpenSSL backend; CURLSSLOPT_NATIVE_CA makes it read the Windows certificate store
            Source.Native = true;
            Description = "Windows certificate store";
#else
            const std::string EnvFile = envVar("SSL_CERT_FILE");
            const std::string EnvDir = envVar("SSL_CERT_DIR");
            if (!EnvFile.empty() || !EnvDir.empty())
            {
                // OpenSSL reads these variables itself
                Description = "environment (" + std::string(!EnvFile.empty() ? "SSL_CERT_FILE" : "SSL_CERT_DIR") + ")";
                return Source;
            }
            std::string CompiledFile, CompiledDir;
#if LIBCURL_VERSION_NUM >= 0x075700
            const curl_version_info_data *Info = curl_version_info(CURLVERSION_NOW);
            if (Info != nullptr && Info->age >= CURLVERSION_ELEVENTH)
            {
                if (Info->cainfo != nullptr)
                    CompiledFile = Info->cainfo;
                if (Info->capath != nullptr)
                    CompiledDir = Info->capath;
            }
#endif
            if ((!CompiledFile.empty() && isFile(CompiledFile)) || (!CompiledDir.empty() && isDirectory(CompiledDir)))
            {
                Description = "libcurl default (" + (!CompiledFile.empty() && isFile(CompiledFile) ? CompiledFile : CompiledDir) + ")";
                return Source;
            }
            for (const char *Candidate : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                                          "/etc/ssl/cert.pem"})
            {
                if (isFile(Candidate))
                {
                    Source.CaFile = Candidate;
                    Description = std::string("CA bundle ") + Candidate;
                    return Source;
                }
            }
            if (isDirectory("/etc/ssl/certs"))
            {
                Source.CaPath = "/etc/ssl/certs";
                Description = "CA directory /etc/ssl/certs";
                return Source;
            }
            Description = "none found (https certificates cannot be verified)";
#endif
            return Source;
        }

        const TrustSource &trustSource()
        {
            static const TrustSource Source = []
            {
                std::string Description;
                TrustSource Decided = decideTrustSource(Description);
                try
                {
                    if (Decided.CaFile.empty() && Decided.CaPath.empty() && !Decided.Native &&
                        Description.rfind("none found", 0) == 0)
                        DT_LOG_WARN() << "TLS trust source for login requests: " << Description;
                    else
                        DT_LOG_INFO() << "TLS trust source for login requests: " << Description;
                }
                catch (...)
                {
                }
                return Decided;
            }();
            return Source;
        }

        void applyTrustSource(CURL *Easy)
        {
            const TrustSource &Source = trustSource();
            long SslOptions = 0;
#ifdef CURLSSLOPT_NATIVE_CA
            if (Source.Native)
                SslOptions |= static_cast<long>(CURLSSLOPT_NATIVE_CA);
#endif
            if (SslOptions != 0)
                curl_easy_setopt(Easy, CURLOPT_SSL_OPTIONS, SslOptions);
            if (!Source.CaFile.empty())
                curl_easy_setopt(Easy, CURLOPT_CAINFO, Source.CaFile.c_str());
            if (!Source.CaPath.empty())
                curl_easy_setopt(Easy, CURLOPT_CAPATH, Source.CaPath.c_str());
        }

        /** True for the failures of the TLS handshake and of the certificate verification. */
        bool isTlsFailure(CURLcode Code)
        {
            switch (Code)
            {
            case CURLE_SSL_CONNECT_ERROR:
            case CURLE_PEER_FAILED_VERIFICATION:
            case CURLE_SSL_ENGINE_NOTFOUND:
            case CURLE_SSL_ENGINE_SETFAILED:
            case CURLE_SSL_CERTPROBLEM:
            case CURLE_SSL_CIPHER:
            case CURLE_SSL_CACERT_BADFILE:
            case CURLE_SSL_CRL_BADFILE:
            case CURLE_SSL_ISSUER_ERROR:
            case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
            case CURLE_SSL_INVALIDCERTSTATUS:
                return true;
            default:
                return false;
            }
        }
    }

    std::string loginUrl(std::string_view Address, std::uint16_t Port)
    {
        std::string Base;
        if (Address.find("://") != std::string_view::npos)
            Base = std::string(Address);
        else if (Port == 443)
            Base = "https://" + std::string(Address);
        else if (Port == 80)
            Base = "http://" + std::string(Address);
        else
            Base = "http://" + std::string(Address) + ":" + std::to_string(Port) + "/";
        while (!Base.empty() && Base.back() == '/')
            Base.pop_back();
        return Base + "/login";
    }

    // ----- LoginCache -----

    LoginCache::LoginCache(std::chrono::milliseconds Ttl, std::size_t Capacity, AuthClock Clock, LoginCacheHooks Hooks)
        : Ttl(std::min(Ttl, MAX_AUTH_DURATION)), Capacity(Capacity), Clock(std::move(Clock)), Hash(std::move(Hooks.Hash))
    {
        if (!Hash)
            Hash = [](std::span<const std::uint8_t> A, std::span<const std::uint8_t> B) { return sha256(A, B); };
        // random per-instance salt from OpenSSL's CSPRNG; without a salt the cache is off (fail closed)
        try
        {
            SaltOk = Hooks.Salt ? Hooks.Salt(Salt)
                                : RAND_bytes(Salt.data(), static_cast<int>(Salt.size())) == 1;
        }
        catch (...)
        {
            SaltOk = false;
        }
        if (!SaltOk)
        {
            try
            {
                DT_LOG_WARN() << "cannot create the salt of the login cache: logins are not cached";
            }
            catch (...)
            {
            }
        }
    }

    SteadyTime LoginCache::now() const { return Clock ? Clock() : std::chrono::steady_clock::now(); }

    std::optional<LoginCache::Key> LoginCache::key(std::string_view Username, std::span<const std::uint8_t> Password) const
    {
        if (!SaltOk)
            return std::nullopt;
        const auto Digest = Hash(Salt, Password);
        if (!Digest)
            return std::nullopt;
        return Key{std::string(Username), *Digest};
    }

    bool LoginCache::contains(std::string_view Username, std::span<const std::uint8_t> Password)
    {
        if (!enabled())
            return false;
        const std::optional<Key> K = key(Username, Password);
        if (!K)
            return false; // no key, no hit
        const SteadyTime Now = now();
        std::lock_guard Lock(Mutex);
        const auto It = Entries.find(*K);
        if (It == Entries.end())
            return false;
        if (It->second > Now)
            return true;
        Entries.erase(It);
        return false;
    }

    void LoginCache::insert(std::string_view Username, std::span<const std::uint8_t> Password)
    {
        if (!enabled())
            return;
        std::optional<Key> Derived = key(Username, Password);
        if (!Derived)
            return;
        Key K = std::move(*Derived);
        const SteadyTime Now = now();
        std::lock_guard Lock(Mutex);
        if (Entries.size() >= Capacity && Entries.find(K) == Entries.end())
        {
            for (auto It = Entries.begin(); It != Entries.end();)
                It = It->second > Now ? std::next(It) : Entries.erase(It);
            if (Entries.size() >= Capacity)
            {
                // all entries have the same lifetime, so the one that expires first is the oldest
                const auto Oldest = std::min_element(Entries.begin(), Entries.end(), [](const auto &A, const auto &B)
                                                     { return A.second < B.second; });
                if (Oldest != Entries.end())
                    Entries.erase(Oldest);
            }
        }
        Entries[std::move(K)] = Now + Ttl;
    }

    std::size_t LoginCache::size() const
    {
        std::lock_guard Lock(Mutex);
        return Entries.size();
    }

    // ----- DeadlineLimiter -----

    bool DeadlineLimiter::acquire(SteadyTime Deadline)
    {
        std::unique_lock Lock(Mutex);
        if (Free > 0 && Queue.empty())
        {
            --Free;
            return true;
        }
        const std::uint64_t Ticket = NextTicket++;
        Queue.push_back(Ticket);
        const auto MyTurn = [&] { return Free > 0 && Queue.front() == Ticket; };
        bool Got = false;
        try
        {
            Got = Cv.wait_until(Lock, Deadline, MyTurn);
        }
        catch (...)
        {
            Queue.erase(std::find(Queue.begin(), Queue.end(), Ticket));
            Cv.notify_all();
            throw;
        }
        // leave the queue in any case; the next waiter may be the front now
        Queue.erase(std::find(Queue.begin(), Queue.end(), Ticket));
        if (Got)
            --Free;
        Lock.unlock();
        Cv.notify_all();
        return Got;
    }

    void DeadlineLimiter::release()
    {
        {
            std::lock_guard Lock(Mutex);
            ++Free;
        }
        Cv.notify_all();
    }

    // ----- SysmlAuthenticator -----

    SysmlAuthenticator::SysmlAuthenticator(std::string LoginUrl, SysmlAuthOptions Options)
        : Url(std::move(LoginUrl)), Options(Options),
          Cache(Options.CacheTtl, SYSML_CACHE_CAPACITY, AuthClock{}, Options.CacheHooks),
          Limiter(std::max<std::size_t>(1, Options.MaxConcurrent))
    {
    }

    std::unique_ptr<SysmlAuthenticator> SysmlAuthenticator::forAddress(std::string_view Address, std::uint16_t Port,
                                                                       SysmlAuthOptions Options)
    {
        return std::make_unique<SysmlAuthenticator>(loginUrl(Address, Port), Options);
    }

    AuthOutcome SysmlAuthenticator::check(std::string_view Username, std::span<const std::uint8_t> Password,
                                          SteadyTime Deadline)
    {
        // nothing may escape (the caller is a worker thread); the message carries no detail that could hold a secret
        try
        {
            if (std::chrono::steady_clock::now() >= Deadline)
                return AuthOutcome::unavailable(TIMED_OUT);
            // the backend takes the password as a JSON string
            const std::string_view Text(reinterpret_cast<const char *>(Password.data()), Password.size());
            if (!isValidUtf8(Text) || !isValidUtf8(Username))
                return AuthOutcome::rejected();
            if (Username.empty())
                return AuthOutcome::rejected();
            if (Cache.contains(Username, Password))
            {
                DT_LOG_DEBUG() << "login served from the cache";
                return AuthOutcome::accepted();
            }
            const AuthOutcome Outcome = request(Username, Text, Deadline);
            if (Outcome.isAccepted())
                Cache.insert(Username, Password);
            return Outcome;
        }
        catch (...)
        {
            try
            {
                return AuthOutcome::unavailable("login check failed");
            }
            catch (...)
            {
                return {AuthOutcome::Kind::Unavailable, {}};
            }
        }
    }

    AuthOutcome SysmlAuthenticator::request(std::string_view Username, std::string_view Password, SteadyTime Deadline)
    {
        if (!Limiter.acquire(Deadline))
            return AuthOutcome::unavailable(TIMED_OUT);
        struct Slot
        {
            DeadlineLimiter &L;
            ~Slot() { L.release(); }
        } SlotGuard{Limiter};

        // the HTTP request is bounded by the time that is left of the login window
        const auto Remaining = std::chrono::duration_cast<Millis>(Deadline - std::chrono::steady_clock::now());
        if (Remaining.count() <= 0)
            return AuthOutcome::unavailable(TIMED_OUT);
        const Millis Total = std::min(Options.Timeout, Remaining);
        // Which limit applies is decided HERE and not from the clock after the failure: curl counts the timeout from its own
        // start, a little after this point, in whole milliseconds and on its own timer, so after a timeout it can be a
        // fraction of a millisecond before `Deadline` on the clock of this thread (the message then depended on the timer
        // resolution of the machine). When the remaining time is the shorter limit, its expiry is the end of the login window.
        const bool DeadlineIsTheLimit = Remaining <= Options.Timeout;
        const Millis Connect = std::min(Options.ConnectTimeout, Total);

        logTlsBackendOnce();

        // The JSON document is built by hand into one buffer of the exact size, so the password exists only there (and
        // in the caller's buffer); the buffer is wiped on every path. Declaration order matters: the curl handle is
        // declared LAST, so it is destroyed first and the body and the header list outlive it.
        WipedString Body;
        {
            const std::string_view Prefix = "{\"username\":\"", Middle = "\",\"password\":\"", Suffix = "\"}";
            Body.Text.reserve(Prefix.size() + jsonEscapedSize(Username) + Middle.size() + jsonEscapedSize(Password) +
                              Suffix.size());
            Body.Text.append(Prefix);
            appendJsonEscaped(Body.Text, Username);
            Body.Text.append(Middle);
            appendJsonEscaped(Body.Text, Password);
            Body.Text.append(Suffix);
        }

        CurlList Headers;
        Headers.append("Content-Type: application/json");
        Headers.append("Accept: application/json");
        // an empty value switches the header off (no "Expect: 100-continue")
        Headers.append("Expect:");

        ResponseBody Response;
        CurlHandle Handle;
        if (Handle.Easy == nullptr)
            return AuthOutcome::unavailable("cannot create the HTTP client");
        CURL *Easy = Handle.Easy;
        curl_easy_setopt(Easy, CURLOPT_URL, Url.c_str());
        curl_easy_setopt(Easy, CURLOPT_POST, 1L);
        curl_easy_setopt(Easy, CURLOPT_POSTFIELDS, Body.Text.c_str());
        curl_easy_setopt(Easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(Body.Text.size()));
        curl_easy_setopt(Easy, CURLOPT_HTTPHEADER, Headers.List);
        curl_easy_setopt(Easy, CURLOPT_USERAGENT, "dt-server");
        // no redirects, like the C++ client
        curl_easy_setopt(Easy, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(Easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(Easy, CURLOPT_CONNECTTIMEOUT_MS, toMillis(Connect));
        curl_easy_setopt(Easy, CURLOPT_TIMEOUT_MS, toMillis(Total));
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(Easy, CURLOPT_PROTOCOLS_STR, "http,https");
#endif
        // TLS: verify the certificate chain and the host name (trust source: see decideTrustSource)
        curl_easy_setopt(Easy, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(Easy, CURLOPT_SSL_VERIFYHOST, 2L);
        applyTrustSource(Easy);
        curl_easy_setopt(Easy, CURLOPT_WRITEFUNCTION, &writeBody);
        curl_easy_setopt(Easy, CURLOPT_WRITEDATA, &Response);

        const CURLcode Code = curl_easy_perform(Easy);
        // best effort: do not leave the password in memory
        if (!Body.Text.empty())
            OPENSSL_cleanse(Body.Text.data(), Body.Text.size());

        long Status = 0;
        const bool HaveStatus = curl_easy_getinfo(Easy, CURLINFO_RESPONSE_CODE, &Status) == CURLE_OK && Status > 0;
        const bool Aborted = Code == CURLE_WRITE_ERROR && Response.TooLarge;
        if (Code != CURLE_OK && !(Aborted && HaveStatus))
        {
            // the text of curl errors can contain the URL, so only the kind of the failure is reported
            DT_LOG_DEBUG() << "login request to " << redactUrl(Url) << " failed: curl code " << static_cast<int>(Code);
            if (Code == CURLE_OPERATION_TIMEDOUT)
                return AuthOutcome::unavailable(DeadlineIsTheLimit || std::chrono::steady_clock::now() >= Deadline
                                                    ? TIMED_OUT
                                                    : "login request timed out");
            // like reqwest's is_connect(): a TLS handshake or certificate failure is a connect error too, with a
            // suffix so that it can be told apart
            if (isTlsFailure(Code))
                return AuthOutcome::unavailable("cannot connect to the login endpoint (TLS handshake or certificate failed)");
            if (Code == CURLE_COULDNT_CONNECT || Code == CURLE_COULDNT_RESOLVE_HOST ||
                Code == CURLE_COULDNT_RESOLVE_PROXY)
                return AuthOutcome::unavailable("cannot connect to the login endpoint");
            return AuthOutcome::unavailable("login request failed");
        }
        if (Status == 401 || Status == 403)
            return AuthOutcome::rejected();
        if (Status < 200 || Status > 299)
            return AuthOutcome::unavailable("login answered with status " + std::to_string(Status));
        if (Response.TooLarge)
            return AuthOutcome::unavailable("login response too large");
        try
        {
            const nlohmann::json Value = nlohmann::json::parse(Response.Data);
            if (Value.is_object())
            {
                const auto It = Value.find("bearer");
                if (It != Value.end() && It->is_string())
                    return AuthOutcome::accepted();
            }
        }
        catch (const nlohmann::json::exception &)
        {
        }
        return AuthOutcome::unavailable("login response without bearer token");
    }
}
