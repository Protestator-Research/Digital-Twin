#include "Payload/Values.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>

#include "Logging/Text.h"
#include "Payload/Json.h"

namespace DIGITAL_TWIN_SERVER
{
    using PayloadJson::Json;

    namespace
    {
        // -----------------------------------------------------------------------------------------------------------
        // Rational helpers

        using Text::trim;

        /** Rust's i64::from_str: optional sign, at least one digit, no other characters, no overflow. */
        std::optional<std::int64_t> parseI64(std::string_view S)
        {
            bool Negative = false;
            if (!S.empty() && (S[0] == '+' || S[0] == '-'))
            {
                Negative = S[0] == '-';
                S.remove_prefix(1);
            }
            if (S.empty())
                return std::nullopt;
            std::uint64_t Magnitude = 0;
            const std::uint64_t Limit = Negative ? (std::uint64_t{1} << 63) : std::uint64_t{std::numeric_limits<std::int64_t>::max()};
            for (const char C : S)
            {
                if (C < '0' || C > '9')
                    return std::nullopt;
                const std::uint64_t Digit = static_cast<std::uint64_t>(C - '0');
                if (Magnitude > (Limit - Digit) / 10)
                    return std::nullopt;
                Magnitude = Magnitude * 10 + Digit;
            }
            if (Negative)
                return static_cast<std::int64_t>(0 - Magnitude);
            return static_cast<std::int64_t>(Magnitude);
        }

        std::uint64_t gcd(std::uint64_t A, std::uint64_t B)
        {
            while (B != 0)
            {
                const std::uint64_t T = A % B;
                A = B;
                B = T;
            }
            return A;
        }

        /** `-?digits/-?digits` (parts trimmed): a string that is meant as a fraction. */
        bool looksLikeFraction(std::string_view S)
        {
            const auto Digits = [](std::string_view Part)
            {
                Part = trim(Part);
                if (!Part.empty() && Part.front() == '-')
                    Part.remove_prefix(1);
                return !Part.empty() && std::all_of(Part.begin(), Part.end(), [](char C) { return C >= '0' && C <= '9'; });
            };
            const std::size_t Slash = S.find('/');
            return Slash != std::string_view::npos && Digits(S.substr(0, Slash)) && Digits(S.substr(Slash + 1));
        }

        // -----------------------------------------------------------------------------------------------------------
        // JSON helpers

        PayloadError missing(std::string Field)
        {
            return {PayloadErrorKind::MissingField, std::move(Field)};
        }

        PayloadError wrongType(std::string Field)
        {
            return {PayloadErrorKind::WrongType, std::move(Field)};
        }

        /** Parses an object payload. */
        PayloadResult<Json> parseObject(std::string_view Payload)
        {
            Json J;
            if (!PayloadJson::parse(Payload, J))
                return PayloadError{PayloadErrorKind::InvalidJson, "invalid syntax"};
            if (!J.is_object())
                return PayloadError{PayloadErrorKind::NotAnObject, {}};
            return J;
        }

        /** The mandatory `time_point` member. */
        PayloadResult<TimePoint> readTime(const Json &Object)
        {
            const auto It = Object.find("time_point");
            if (It == Object.end())
                return missing("time_point");
            if (!It->is_string())
                return wrongType("time_point");
            return parseTimePoint(It->get_ref<const std::string &>());
        }

        /** A JSON number with a double target (serde: f64 accepts integers). */
        std::optional<double> readDouble(const Json &Object, const char *Key, std::optional<PayloadError> &Error)
        {
            const auto It = Object.find(Key);
            if (It == Object.end())
            {
                Error = missing(Key);
                return std::nullopt;
            }
            if (!It->is_number())
            {
                Error = wrongType(Key);
                return std::nullopt;
            }
            return It->get<double>();
        }

        // ---- typed content extraction (strict like serde: an integer target rejects floats and out-of-range) ----

        bool extract(const Json &J, double &Out)
        {
            if (!J.is_number())
                return false;
            Out = J.get<double>();
            return true;
        }

        bool extract(const Json &J, bool &Out)
        {
            if (!J.is_boolean())
                return false;
            Out = J.get<bool>();
            return true;
        }

        bool extract(const Json &J, std::int32_t &Out)
        {
            if (J.is_number_unsigned())
            {
                const auto V = J.get<std::uint64_t>();
                if (V > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()))
                    return false;
                Out = static_cast<std::int32_t>(V);
                return true;
            }
            if (J.is_number_integer())
            {
                const auto V = J.get<std::int64_t>();
                if (V < std::numeric_limits<std::int32_t>::min() || V > std::numeric_limits<std::int32_t>::max())
                    return false;
                Out = static_cast<std::int32_t>(V);
                return true;
            }
            return false;
        }

        bool extract(const Json &J, std::uint32_t &Out)
        {
            if (J.is_number_unsigned())
            {
                const auto V = J.get<std::uint64_t>();
                if (V > std::numeric_limits<std::uint32_t>::max())
                    return false;
                Out = static_cast<std::uint32_t>(V);
                return true;
            }
            if (J.is_number_integer())
            {
                const auto V = J.get<std::int64_t>();
                if (V < 0 || V > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()))
                    return false;
                Out = static_cast<std::uint32_t>(V);
                return true;
            }
            return false;
        }

        // ---- raw JSON text splitting (for the digits of big integers); the text is already known to be valid JSON ----

        std::size_t skipSpace(std::string_view T, std::size_t Pos)
        {
            while (Pos < T.size() && (T[Pos] == ' ' || T[Pos] == '\t' || T[Pos] == '\n' || T[Pos] == '\r'))
                ++Pos;
            return Pos;
        }

        /** End (exclusive) of the string literal that starts at Pos (an opening quote). */
        std::size_t skipString(std::string_view T, std::size_t Pos)
        {
            ++Pos;
            while (Pos < T.size() && T[Pos] != '"')
                Pos += (T[Pos] == '\\') ? 2 : 1;
            return std::min(Pos + 1, T.size());
        }

        /** End (exclusive) of the JSON value that starts at Pos. */
        std::size_t skipValue(std::string_view T, std::size_t Pos)
        {
            if (Pos >= T.size())
                return Pos;
            if (T[Pos] == '"')
                return skipString(T, Pos);
            if (T[Pos] == '{' || T[Pos] == '[')
            {
                int Depth = 0;
                while (Pos < T.size())
                {
                    const char C = T[Pos];
                    if (C == '"')
                    {
                        Pos = skipString(T, Pos);
                        continue;
                    }
                    if (C == '{' || C == '[')
                        ++Depth;
                    else if (C == '}' || C == ']')
                        --Depth;
                    ++Pos;
                    if (Depth == 0)
                        break;
                }
                return Pos;
            }
            while (Pos < T.size() && T[Pos] != ',' && T[Pos] != '}' && T[Pos] != ']' && T[Pos] != ' ' && T[Pos] != '\t' &&
                   T[Pos] != '\n' && T[Pos] != '\r')
                ++Pos;
            return Pos;
        }

        /** The raw text of the last member `Key` of the object text, if any. */
        std::optional<std::string_view> rawMember(std::string_view Object, std::string_view Key)
        {
            std::optional<std::string_view> Found;
            std::size_t Pos = skipSpace(Object, 0);
            if (Pos >= Object.size() || Object[Pos] != '{')
                return std::nullopt;
            ++Pos;
            for (;;)
            {
                Pos = skipSpace(Object, Pos);
                if (Pos >= Object.size() || Object[Pos] != '"')
                    break;
                const std::size_t KeyEnd = skipString(Object, Pos);
                Json KeyJson;
                const bool KeyOk = PayloadJson::parse(Object.substr(Pos, KeyEnd - Pos), KeyJson) && KeyJson.is_string();
                Pos = skipSpace(Object, KeyEnd);
                if (Pos >= Object.size() || Object[Pos] != ':')
                    break;
                Pos = skipSpace(Object, Pos + 1);
                const std::size_t ValueEnd = skipValue(Object, Pos);
                if (KeyOk && KeyJson.get_ref<const std::string &>() == Key)
                    Found = Object.substr(Pos, ValueEnd - Pos);
                Pos = skipSpace(Object, ValueEnd);
                if (Pos < Object.size() && Object[Pos] == ',')
                    ++Pos;
                else
                    break;
            }
            return Found;
        }

        /** The raw texts of the elements of the array text. */
        std::vector<std::string_view> rawElements(std::string_view Array)
        {
            std::vector<std::string_view> Elements;
            std::size_t Pos = skipSpace(Array, 0);
            if (Pos >= Array.size() || Array[Pos] != '[')
                return Elements;
            ++Pos;
            for (;;)
            {
                Pos = skipSpace(Array, Pos);
                if (Pos >= Array.size() || Array[Pos] == ']')
                    break;
                const std::size_t End = skipValue(Array, Pos);
                Elements.push_back(Array.substr(Pos, End - Pos));
                Pos = skipSpace(Array, End);
                if (Pos < Array.size() && Array[Pos] == ',')
                    ++Pos;
                else
                    break;
            }
            return Elements;
        }

        /** The text of the `value` member if it is an integer literal (digits only, optional minus). */
        std::optional<std::string> rawIntegerToken(std::string_view ObjectText)
        {
            const auto Token = rawMember(ObjectText, "value");
            if (!Token)
                return std::nullopt;
            std::string_view Digits = *Token;
            if (!Digits.empty() && Digits.front() == '-')
                Digits.remove_prefix(1);
            if (Digits.empty() || !std::all_of(Digits.begin(), Digits.end(), [](char C) { return C >= '0' && C <= '9'; }))
                return std::nullopt;
            return std::string(*Token);
        }

        // ---- classify ----

        /** The single-value shapes. `Raw` is the JSON text of `Object`. */
        PayloadResult<Value> classifyValue(const Json &Object, std::string_view Raw)
        {
            if (Object.contains("parameters"))
                return wrongType("parameters"); // parameters cannot nest
            if (Object.contains("real_value") || Object.contains("imaginary_value"))
            {
                std::optional<PayloadError> Error;
                const auto Real = readDouble(Object, "real_value", Error);
                if (!Real)
                    return *Error;
                const auto Imaginary = readDouble(Object, "imaginary_value", Error);
                if (!Imaginary)
                    return *Error;
                return Value::complex(*Real, *Imaginary);
            }

            const auto It = Object.find("value");
            if (It == Object.end())
                return missing("value");
            switch (It->type())
            {
            case Json::value_t::boolean:
                return Value::boolean(It->get<bool>());
            case Json::value_t::string:
            {
                const std::string &Str = It->get_ref<const std::string &>();
                auto Parsed = Rational::parse(Str);
                if (Parsed.ok())
                    return Value::rational(Parsed.value());
                // looks like a fraction but is not a valid one (denominator 0, out of range): an error, not text
                if (looksLikeFraction(Str))
                    return Parsed.error();
                return Value::text(Str);
            }
            case Json::value_t::number_integer:
            case Json::value_t::number_unsigned:
            case Json::value_t::number_float:
            {
                if (It->is_number_integer() && !(It->is_number_unsigned() && It->get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
                    return Value::integer(It->get<std::int64_t>());
                const double Approx = It->get<double>();
                if (auto Digits = rawIntegerToken(Raw))
                {
                    // nlohmann reads "-0" as the float -0.0: that is the integer 0, not a big integer.
                    if (*Digits == "-0")
                        return Value::integer(0);
                    return Value::bigInteger(std::move(*Digits), Approx);
                }
                return Value::real(Approx);
            }
            default:
                return wrongType("value");
            }
        }

        /** The `parameters` of a function payload. */
        PayloadResult<std::vector<FunctionParameter>> classifyParameters(const Json &Object, std::string_view Raw)
        {
            const Json &List = Object["parameters"];
            if (!List.is_array())
                return wrongType("parameters");
            const auto RawItems = rawElements(rawMember(Raw, "parameters").value_or(std::string_view{}));

            std::vector<FunctionParameter> Parameters;
            Parameters.reserve(List.size());
            std::set<std::string> Seen;
            std::size_t Index = 0;
            for (const Json &Item : List)
            {
                if (!Item.is_object())
                    return wrongType("parameters");
                std::string Name;
                const auto NameIt = Item.find("name");
                if (NameIt == Item.end())
                    return missing("name");
                // PostgreSQL jsonb cannot hold \u0000, so a NUL is rejected here and not first by the database
                if (!NameIt->is_string() || NameIt->get_ref<const std::string &>().empty() ||
                    NameIt->get_ref<const std::string &>().find('\0') != std::string::npos)
                    return wrongType("name");
                Name = NameIt->get<std::string>();
                if (!Seen.insert(Name).second)
                    return PayloadError{PayloadErrorKind::DuplicateParameter, Name};

                auto Content = classifyValue(Item, Index < RawItems.size() ? RawItems[Index] : std::string_view{});
                ++Index;
                if (!Content.ok())
                    return Content.error();
                if (Content.value().Type == Value::Kind::Text && Content.value().Text.find('\0') != std::string::npos)
                    return wrongType("value");
                Parameters.push_back({std::move(Name), std::move(Content).value()});
            }
            return Parameters;
        }
    } // namespace

    // ---------------------------------------------------------------------------------------------------------------
    // Rational

    std::optional<Rational> Rational::create(std::int64_t Numerator, std::int64_t Denominator)
    {
        if (Denominator == 0)
            return std::nullopt;
        const auto Magnitude = [](std::int64_t V) { return V < 0 ? std::uint64_t{0} - static_cast<std::uint64_t>(V) : static_cast<std::uint64_t>(V); };
        std::uint64_t N = Magnitude(Numerator);
        std::uint64_t D = Magnitude(Denominator);
        const std::uint64_t G = std::max<std::uint64_t>(gcd(N, D), 1);
        N /= G;
        D /= G;
        const bool Negative = (Numerator < 0) != (Denominator < 0);
        const auto Max = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        Rational Result;
        if (Negative)
        {
            if (N > Max + 1)
                return std::nullopt;
            Result.Numerator = static_cast<std::int64_t>(std::uint64_t{0} - N);
        }
        else
        {
            if (N > Max)
                return std::nullopt;
            Result.Numerator = static_cast<std::int64_t>(N);
        }
        if (D > Max)
            return std::nullopt;
        Result.Denominator = static_cast<std::int64_t>(D);
        return Result;
    }

    PayloadResult<Rational> Rational::parse(std::string_view Text)
    {
        const PayloadError Error{PayloadErrorKind::InvalidRational, std::string(Text)};
        const std::size_t Slash = Text.find('/');
        if (Slash == std::string_view::npos)
            return Error;
        const auto N = parseI64(trim(Text.substr(0, Slash)));
        const auto D = parseI64(trim(Text.substr(Slash + 1)));
        if (!N || !D)
            return Error;
        const auto R = create(*N, *D);
        if (!R)
            return Error;
        return *R;
    }

    std::string Rational::toString() const
    {
        return std::to_string(Numerator) + "/" + std::to_string(Denominator);
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Typed payloads

    template <typename T, typename Tag> PayloadResult<SimpleValue<T, Tag>> SimpleValue<T, Tag>::fromJson(std::string_view Payload)
    {
        auto Object = parseObject(Payload);
        if (!Object.ok())
            return Object.error();
        auto Time = readTime(Object.value());
        if (!Time.ok())
            return Time.error();
        const auto It = Object.value().find("value");
        if (It == Object.value().end())
            return missing("value");
        SimpleValue Result;
        Result.Time = Time.value();
        if (!extract(*It, Result.Content))
            return wrongType("value");
        return Result;
    }

    template <typename T, typename Tag> std::string SimpleValue<T, Tag>::toJson() const
    {
        Json J = Json::object();
        J["time_point"] = formatTimePoint(Time);
        J["value"] = Content; // non-finite doubles become null (serde_json also writes null for NaN/inf)
        return PayloadJson::dump(J);
    }

    template struct SimpleValue<double, RealTag>;
    template struct SimpleValue<std::int32_t, IntegerTag>;
    template struct SimpleValue<std::uint32_t, NaturalTag>;
    template struct SimpleValue<std::uint32_t, PositiveTag>;
    template struct SimpleValue<bool, BooleanTag>;

    PayloadResult<RationalValue> RationalValue::fromJson(std::string_view Payload)
    {
        auto Object = parseObject(Payload);
        if (!Object.ok())
            return Object.error();
        auto Time = readTime(Object.value());
        if (!Time.ok())
            return Time.error();
        const auto It = Object.value().find("value");
        if (It == Object.value().end())
            return missing("value");
        if (!It->is_string())
            return wrongType("value");
        auto Parsed = Rational::parse(It->get_ref<const std::string &>());
        if (!Parsed.ok())
            return Parsed.error();
        return RationalValue{Parsed.value(), Time.value()};
    }

    std::string RationalValue::toJson() const
    {
        Json J = Json::object();
        J["time_point"] = formatTimePoint(Time);
        J["value"] = Content.toString();
        return PayloadJson::dump(J);
    }

    PayloadResult<ComplexValue> ComplexValue::fromJson(std::string_view Payload)
    {
        auto Object = parseObject(Payload);
        if (!Object.ok())
            return Object.error();
        std::optional<PayloadError> Error;
        const auto Imaginary = readDouble(Object.value(), "imaginary_value", Error);
        if (!Imaginary)
            return *Error;
        const auto Real = readDouble(Object.value(), "real_value", Error);
        if (!Real)
            return *Error;
        auto Time = readTime(Object.value());
        if (!Time.ok())
            return Time.error();
        return ComplexValue{*Real, *Imaginary, Time.value()};
    }

    std::string ComplexValue::toJson() const
    {
        Json J = Json::object();
        J["imaginary_value"] = Imaginary;
        J["real_value"] = Real;
        J["time_point"] = formatTimePoint(Time);
        return PayloadJson::dump(J);
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Value

    Value Value::real(double Number)
    {
        Value V;
        V.Type = Kind::Real;
        V.RealNumber = Number;
        return V;
    }

    Value Value::integer(std::int64_t Number)
    {
        Value V;
        V.Type = Kind::Integer;
        V.Integer = Number;
        return V;
    }

    Value Value::bigInteger(std::string Digits, double Approx)
    {
        Value V;
        V.Type = Kind::BigInteger;
        V.Text = std::move(Digits);
        V.RealNumber = Approx;
        return V;
    }

    Value Value::text(std::string Str)
    {
        Value V;
        V.Type = Kind::Text;
        V.Text = std::move(Str);
        return V;
    }

    Value Value::boolean(bool Flag)
    {
        Value V;
        V.Type = Kind::Boolean;
        V.Boolean = Flag;
        return V;
    }

    Value Value::rational(DIGITAL_TWIN_SERVER::Rational Fract)
    {
        Value V;
        V.Type = Kind::Rational;
        V.Fraction = Fract;
        return V;
    }

    Value Value::complex(double RealPart, double ImaginaryPart)
    {
        Value V;
        V.Type = Kind::Complex;
        V.RealNumber = RealPart;
        V.Imaginary = ImaginaryPart;
        return V;
    }

    Value Value::function(std::vector<FunctionParameter> Params)
    {
        Value V;
        V.Type = Kind::Function;
        V.Parameters = std::move(Params);
        return V;
    }

    const char *Value::typeName() const
    {
        switch (Type)
        {
        case Kind::Real:
            return "Real";
        case Kind::Integer:
        case Kind::BigInteger:
            return "Integer";
        case Kind::Text:
            return "String";
        case Kind::Boolean:
            return "Boolean";
        case Kind::Rational:
            return "Rational";
        case Kind::Complex:
            return "Complex";
        case Kind::Function:
            return "Function";
        }
        return "Unknown";
    }

    bool Value::operator==(const Value &Other) const
    {
        if (Type != Other.Type)
            return false;
        switch (Type)
        {
        case Kind::Real:
            return RealNumber == Other.RealNumber;
        case Kind::Integer:
            return Integer == Other.Integer;
        case Kind::BigInteger:
            return Text == Other.Text && RealNumber == Other.RealNumber;
        case Kind::Text:
            return Text == Other.Text;
        case Kind::Boolean:
            return Boolean == Other.Boolean;
        case Kind::Rational:
            return Fraction == Other.Fraction;
        case Kind::Complex:
            return RealNumber == Other.RealNumber && Imaginary == Other.Imaginary;
        case Kind::Function:
            return Parameters == Other.Parameters;
        }
        return false;
    }

    PayloadResult<ValuePayload> classify(std::string_view Payload)
    {
        auto Object = parseObject(Payload);
        if (!Object.ok())
            return Object.error();
        auto Time = readTime(Object.value());
        if (!Time.ok())
            return Time.error();

        ValuePayload Result;
        Result.Time = Time.value();
        if (Object.value().contains("parameters"))
        {
            auto Parameters = classifyParameters(Object.value(), Payload);
            if (!Parameters.ok())
                return Parameters.error();
            Result.Content = Value::function(std::move(Parameters).value());
        }
        else
        {
            auto Content = classifyValue(Object.value(), Payload);
            if (!Content.ok())
                return Content.error();
            Result.Content = std::move(Content).value();
        }
        return Result;
    }
} // namespace DIGITAL_TWIN_SERVER
