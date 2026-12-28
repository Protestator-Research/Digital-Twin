#pragma once

// Payloads of the control topics: `connectToTwin` and `<TwinName>/registerFunction`.
// Port of `DTServerRust/src/payload/mod.rs` (topic constants) and `twin.rs`.

// Accepted deviations from serde (the Rust server): the typed fromJson functions reject the positional-array form of a
// struct (`["<project>","<twin>"]`) that serde's derived Deserialize would also accept, and a JSON object with duplicate
// keys is accepted with the LAST value winning (serde rejects duplicate fields of a struct).

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Payload/PayloadError.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Topic of the connect request (`Topics.h` of the physical twin side). */
    inline constexpr std::string_view ConnectToTwinTopic = "connectToTwin";
    /** Last topic level of the function registration, used as `<TwinName>/registerFunction`. */
    inline constexpr std::string_view RegisterFunctionTopic = "registerFunction";

    /**
     * Normalizes a UUID text to the canonical lower-case hyphenated form (`xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`, the
     * `Uuid` of Twin/TwinBackend.h). Accepts what the Rust `uuid` crate accepts: hyphenated, 32 hex digits without
     * hyphens, braced `{...}` and `urn:uuid:...`, in any case.
     */
    [[nodiscard]] std::optional<std::string> normalizeUuid(std::string_view Text);

    /** `{"project_id": "<uuid>", "twin_id": "<uuid>"}` (DigitalTwinEntity). Both ids are canonical (see normalizeUuid). */
    struct ConnectToTwin
    {
        std::string ProjectId;
        std::string TwinId;

        /** Requires both keys as valid UUID strings; unknown keys are ignored. */
        [[nodiscard]] static PayloadResult<ConnectToTwin> fromJson(std::string_view Payload);
        [[nodiscard]] std::string toJson() const;

        friend bool operator==(const ConnectToTwin &A, const ConnectToTwin &B) = default;
    };

    /** FunctionRegistrationRequest. */
    struct FunctionRegistrationRequest
    {
        std::string LinkedVariableReturn;
        /** Pairs of (variable, qualified name of the linked variable). */
        std::vector<std::pair<std::string, std::string>> LinkedVariables;
        std::string QualifiedName;

        /** All three keys are required; every linked variable must be an array of exactly two strings. */
        [[nodiscard]] static PayloadResult<FunctionRegistrationRequest> fromJson(std::string_view Payload);
        [[nodiscard]] std::string toJson() const;

        /** The empty registration request: "interface complete" for clients, not a registration. */
        [[nodiscard]] static FunctionRegistrationRequest empty() { return {}; }

        friend bool operator==(const FunctionRegistrationRequest &A, const FunctionRegistrationRequest &B) = default;
    };
} // namespace DIGITAL_TWIN_SERVER
