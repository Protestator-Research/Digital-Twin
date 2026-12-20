#pragma once

// Internal helpers shared by the payload sources (not part of the public API).

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "Payload/PayloadError.h"

namespace DIGITAL_TWIN_SERVER::PayloadJson
{
    using Json = nlohmann::json;

    /** Parses without exceptions; false if the text is not valid JSON. Like serde_json, a leading UTF-8 BOM is an error
     *  (nlohmann would skip it silently). */
    inline bool parse(std::string_view Text, Json &Out)
    {
        if (Text.starts_with("\xEF\xBB\xBF"))
        {
            Out = Json(Json::value_t::discarded);
            return false;
        }
        Out = Json::parse(Text.begin(), Text.end(), nullptr, false);
        return !Out.is_discarded();
    }

    /** Compact dump; invalid UTF-8 in strings is replaced instead of throwing. */
    inline std::string dump(const Json &J)
    {
        return J.dump(-1, ' ', false, Json::error_handler_t::replace);
    }
} // namespace DIGITAL_TWIN_SERVER::PayloadJson
