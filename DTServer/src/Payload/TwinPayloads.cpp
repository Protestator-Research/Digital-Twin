#include "Payload/TwinPayloads.h"

#include "Payload/Json.h"

namespace DIGITAL_TWIN_SERVER
{
    using PayloadJson::Json;

    namespace
    {
        int hexValue(char C)
        {
            if (C >= '0' && C <= '9')
                return C - '0';
            if (C >= 'a' && C <= 'f')
                return C - 'a' + 10;
            if (C >= 'A' && C <= 'F')
                return C - 'A' + 10;
            return -1;
        }

        PayloadResult<Json> parseObject(std::string_view Payload)
        {
            Json J;
            if (!PayloadJson::parse(Payload, J))
                return PayloadError{PayloadErrorKind::InvalidJson, "invalid syntax"};
            if (!J.is_object())
                return PayloadError{PayloadErrorKind::NotAnObject, {}};
            return J;
        }

        /** Reads a required string member. */
        const std::string *readString(const Json &Object, const char *Key, std::optional<PayloadError> &Error)
        {
            const auto It = Object.find(Key);
            if (It == Object.end())
            {
                Error = PayloadError{PayloadErrorKind::MissingField, Key};
                return nullptr;
            }
            if (!It->is_string())
            {
                Error = PayloadError{PayloadErrorKind::WrongType, Key};
                return nullptr;
            }
            return &It->get_ref<const std::string &>();
        }
    } // namespace

    std::optional<std::string> normalizeUuid(std::string_view Text)
    {
        if (Text.size() == 45 && Text.substr(0, 9) == "urn:uuid:")
            Text.remove_prefix(9);
        else if (Text.size() == 38 && Text.front() == '{' && Text.back() == '}')
            Text = Text.substr(1, 36);

        std::string Digits;
        if (Text.size() == 36)
        {
            for (std::size_t I = 0; I < Text.size(); ++I)
            {
                const bool Dash = I == 8 || I == 13 || I == 18 || I == 23;
                if (Dash != (Text[I] == '-'))
                    return std::nullopt;
                if (!Dash)
                    Digits.push_back(Text[I]);
            }
        }
        else if (Text.size() == 32)
            Digits = std::string(Text);
        else
            return std::nullopt;

        std::string Out;
        Out.reserve(36);
        for (std::size_t I = 0; I < Digits.size(); ++I)
        {
            if (hexValue(Digits[I]) < 0)
                return std::nullopt;
            if (I == 8 || I == 12 || I == 16 || I == 20)
                Out.push_back('-');
            const char C = Digits[I];
            Out.push_back((C >= 'A' && C <= 'F') ? static_cast<char>(C - 'A' + 'a') : C);
        }
        return Out;
    }

    PayloadResult<ConnectToTwin> ConnectToTwin::fromJson(std::string_view Payload)
    {
        auto Object = parseObject(Payload);
        if (!Object.ok())
            return Object.error();
        std::optional<PayloadError> Error;
        const std::string *Project = readString(Object.value(), "project_id", Error);
        if (!Project)
            return *Error;
        const std::string *Twin = readString(Object.value(), "twin_id", Error);
        if (!Twin)
            return *Error;
        auto ProjectId = normalizeUuid(*Project);
        if (!ProjectId)
            return PayloadError{PayloadErrorKind::InvalidUuid, *Project};
        auto TwinId = normalizeUuid(*Twin);
        if (!TwinId)
            return PayloadError{PayloadErrorKind::InvalidUuid, *Twin};
        return ConnectToTwin{std::move(*ProjectId), std::move(*TwinId)};
    }

    std::string ConnectToTwin::toJson() const
    {
        Json J = Json::object();
        J["project_id"] = ProjectId;
        J["twin_id"] = TwinId;
        return PayloadJson::dump(J);
    }

    PayloadResult<FunctionRegistrationRequest> FunctionRegistrationRequest::fromJson(std::string_view Payload)
    {
        auto Object = parseObject(Payload);
        if (!Object.ok())
            return Object.error();
        std::optional<PayloadError> Error;
        FunctionRegistrationRequest Result;

        const std::string *Return = readString(Object.value(), "linked_variable_return", Error);
        if (!Return)
            return *Error;
        Result.LinkedVariableReturn = *Return;

        const auto List = Object.value().find("linked_variables");
        if (List == Object.value().end())
            return PayloadError{PayloadErrorKind::MissingField, "linked_variables"};
        if (!List->is_array())
            return PayloadError{PayloadErrorKind::WrongType, "linked_variables"};
        for (const Json &Pair : *List)
        {
            if (!Pair.is_array() || Pair.size() != 2 || !Pair[0].is_string() || !Pair[1].is_string())
                return PayloadError{PayloadErrorKind::WrongType, "linked_variables"};
            Result.LinkedVariables.emplace_back(Pair[0].get<std::string>(), Pair[1].get<std::string>());
        }

        const std::string *Name = readString(Object.value(), "qualified_name", Error);
        if (!Name)
            return *Error;
        Result.QualifiedName = *Name;
        return Result;
    }

    std::string FunctionRegistrationRequest::toJson() const
    {
        Json J = Json::object();
        J["linked_variable_return"] = LinkedVariableReturn;
        Json Pairs = Json::array();
        for (const auto &[Variable, Linked] : LinkedVariables)
            Pairs.push_back(Json::array({Variable, Linked}));
        J["linked_variables"] = std::move(Pairs);
        J["qualified_name"] = QualifiedName;
        return PayloadJson::dump(J);
    }
} // namespace DIGITAL_TWIN_SERVER
