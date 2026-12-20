#pragma once

// Error type shared by the payload parsers. Mirrors the failure classes of the Rust `ValueError`/`TimeError`/serde errors
// closely enough for callers to react to the kind and to log the message. Nothing in this module throws.

#include <string>
#include <utility>
#include <variant>

namespace DIGITAL_TWIN_SERVER
{
    enum class PayloadErrorKind
    {
        InvalidJson,        ///< not valid JSON (or not valid UTF-8)
        NotAnObject,        ///< the payload is valid JSON but not an object
        MissingField,       ///< Detail = field name
        WrongType,          ///< Detail = field name; the field has a type/range the payload type does not accept
        DuplicateParameter, ///< Detail = parameter name
        InvalidTime,        ///< Detail = the rejected text
        InvalidRational,    ///< Detail = the rejected text
        InvalidUuid         ///< Detail = the rejected text
    };

    struct PayloadError
    {
        PayloadErrorKind Kind = PayloadErrorKind::InvalidJson;
        std::string Detail;

        /** Human readable message (single line). */
        [[nodiscard]] std::string message() const
        {
            switch (Kind)
            {
            case PayloadErrorKind::InvalidJson:
                return "not valid JSON: " + Detail;
            case PayloadErrorKind::NotAnObject:
                return "payload is not a JSON object";
            case PayloadErrorKind::MissingField:
                return "missing field \"" + Detail + "\"";
            case PayloadErrorKind::WrongType:
                return "field \"" + Detail + "\" has an unsupported type or value";
            case PayloadErrorKind::DuplicateParameter:
                return "duplicate function parameter \"" + Detail + "\"";
            case PayloadErrorKind::InvalidTime:
                return "invalid timestamp: " + Detail;
            case PayloadErrorKind::InvalidRational:
                return "invalid rational \"" + Detail + "\", expected \"numerator/denominator\" with a non-zero denominator";
            case PayloadErrorKind::InvalidUuid:
                return "invalid UUID: " + Detail;
            }
            return Detail;
        }

        friend bool operator==(const PayloadError &A, const PayloadError &B) = default;
    };

    /** Either a value or a PayloadError (a small stand-in for std::expected, which needs C++23). */
    template <typename T> class PayloadResult
    {
    public:
        PayloadResult(T Value) : Data(std::move(Value)) {}
        PayloadResult(PayloadError Error) : Data(std::move(Error)) {}
        PayloadResult(PayloadErrorKind Kind, std::string Detail = {}) : Data(PayloadError{Kind, std::move(Detail)}) {}

        [[nodiscard]] bool ok() const { return std::holds_alternative<T>(Data); }
        explicit operator bool() const { return ok(); }

        /** Precondition: ok(). */
        [[nodiscard]] T &value() & { return std::get<T>(Data); }
        [[nodiscard]] const T &value() const & { return std::get<T>(Data); }
        [[nodiscard]] T &&value() && { return std::get<T>(std::move(Data)); }
        T *operator->() { return &std::get<T>(Data); }
        const T *operator->() const { return &std::get<T>(Data); }

        /** Precondition: !ok(). */
        [[nodiscard]] const PayloadError &error() const { return std::get<PayloadError>(Data); }

    private:
        std::variant<T, PayloadError> Data;
    };
} // namespace DIGITAL_TWIN_SERVER
