#pragma once

// Helpers that keep secrets out of log lines and error messages.

#include <string>
#include <string_view>

namespace DIGITAL_TWIN_SERVER
{
    /**
     * The URL for log messages: a `user:password@` part is replaced by `***@` (port of `redact_url` in
     * DTServerRust/src/auth/sysml.rs). Text without `://` is returned unchanged. ONLY for the URL of the SysML
     * backend. NOT for database URLs: those can carry the password in a `?password=` query parameter or as a libpq
     * `key=value` string, which this function does not hide. Database URLs are always printed as `<redacted>`.
     */
    inline std::string redactUrl(std::string_view Url)
    {
        const std::size_t SchemeEnd = Url.find("://");
        if (SchemeEnd == std::string_view::npos)
            return std::string(Url);
        const std::string_view Scheme = Url.substr(0, SchemeEnd);
        const std::string_view Rest = Url.substr(SchemeEnd + 3);
        const std::size_t AuthorityEnd = Rest.find_first_of("/?#");
        const std::string_view Authority = Rest.substr(0, AuthorityEnd == std::string_view::npos ? Rest.size() : AuthorityEnd);
        const std::size_t At = Authority.rfind('@');
        if (At == std::string_view::npos)
            return std::string(Url);
        return std::string(Scheme) + "://***@" + std::string(Rest.substr(At + 1));
    }
}
