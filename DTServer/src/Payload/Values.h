#pragma once

// Value payloads published on `<TwinName>/<element path>`. Port of `DTServerRust/src/payload/values.rs`.
//
// | Type                                      | JSON                                                                     |
// |-------------------------------------------|--------------------------------------------------------------------------|
// | Real, Integer, Natural, Positive, Boolean | {"time_point":"...","value":<number or bool>}                            |
// | Rational                                  | {"time_point":"...","value":"n/d"}                                       |
// | Complex                                   | {"imaginary_value":x,"real_value":y,"time_point":"..."}                  |
// | Function                                  | {"time_point":"...","parameters":[{"name":"p", <value fields>}, ...]}    |
//
// Keys are written alphabetically (nlohmann::json), which is the byte format of the C++ physical twin side.
//
// Number formatting: nlohmann prints doubles with the shortest round-trip digits like serde_json, but differs in the
// exponent form (`1e-07` instead of `1e-7`) and writes non-finite doubles as `null` (serde_json writes `null` as well). The
// values still parse back equal.
//
// Accepted deviation: the JSON integer `-0` classifies as Integer(0); the Rust server makes it a big integer. No consumer
// distinguishes the two.
//
// classify() is the entry point for validating an arbitrary value payload; the typed structs are for payloads whose
// type is known from the model.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Payload/PayloadError.h"
#include "Payload/TimePoint.h"

namespace DIGITAL_TWIN_SERVER
{
    // ---------------------------------------------------------------------------------------------------------------
    // Rational

    /** A reduced fraction with a positive denominator (like boost::rational<long>). */
    class Rational
    {
    public:
        /** 0/1 */
        Rational() = default;

        /** Reduces the fraction. Fails (nullopt) if the denominator is 0 or the reduced result does not fit an i64. */
        [[nodiscard]] static std::optional<Rational> create(std::int64_t Numerator, std::int64_t Denominator);

        /** Parses "n/d" (parts may be surrounded by white space, a sign is allowed, i64 range). */
        [[nodiscard]] static PayloadResult<Rational> parse(std::string_view Text);

        [[nodiscard]] std::int64_t numerator() const { return Numerator; }
        [[nodiscard]] std::int64_t denominator() const { return Denominator; }
        [[nodiscard]] double asDouble() const { return static_cast<double>(Numerator) / static_cast<double>(Denominator); }

        /** "n/d" */
        [[nodiscard]] std::string toString() const;

        friend bool operator==(const Rational &A, const Rational &B) = default;

    private:
        std::int64_t Numerator = 0;
        std::int64_t Denominator = 1;
    };

    // ---------------------------------------------------------------------------------------------------------------
    // Typed value payloads

    struct RealTag;
    struct IntegerTag;
    struct NaturalTag;
    struct PositiveTag;
    struct BooleanTag;

    /** `{"time_point":"...","value":<Content>}`; instantiated for the five tags below. */
    template <typename T, typename Tag> struct SimpleValue
    {
        TimePoint Time{};
        T Content{};

        SimpleValue() = default;
        SimpleValue(T Initial, TimePoint At) : Time(At), Content(Initial) {}

        [[nodiscard]] static PayloadResult<SimpleValue> fromJson(std::string_view Payload);
        [[nodiscard]] std::string toJson() const;

        friend bool operator==(const SimpleValue &A, const SimpleValue &B) = default;
    };

    using RealValue = SimpleValue<double, RealTag>;             ///< RealValueEntity (C++ double)
    using IntegerValue = SimpleValue<std::int32_t, IntegerTag>; ///< IntegerValueEntity (C++ int)
    using NaturalValue = SimpleValue<std::uint32_t, NaturalTag>;   ///< NaturalValueEntity (C++ unsigned int)
    using PositiveValue = SimpleValue<std::uint32_t, PositiveTag>; ///< PositiveValueEntity (0 is not rejected either)
    using BooleanValue = SimpleValue<bool, BooleanTag>;         ///< BooleanValueEntity

    extern template struct SimpleValue<double, RealTag>;
    extern template struct SimpleValue<std::int32_t, IntegerTag>;
    extern template struct SimpleValue<std::uint32_t, NaturalTag>;
    extern template struct SimpleValue<std::uint32_t, PositiveTag>;
    extern template struct SimpleValue<bool, BooleanTag>;

    /** RationalValueEntity: `value` is the string "n/d". */
    struct RationalValue
    {
        TimePoint Time{};
        Rational Content;

        RationalValue() = default;
        RationalValue(Rational Initial, TimePoint At) : Time(At), Content(Initial) {}

        [[nodiscard]] static PayloadResult<RationalValue> fromJson(std::string_view Payload);
        [[nodiscard]] std::string toJson() const;

        friend bool operator==(const RationalValue &A, const RationalValue &B) = default;
    };

    /** ComplexValueEntity. */
    struct ComplexValue
    {
        double Imaginary = 0.0;
        double Real = 0.0;
        TimePoint Time{};

        ComplexValue() = default;
        ComplexValue(double RealPart, double ImaginaryPart, TimePoint At) : Imaginary(ImaginaryPart), Real(RealPart), Time(At) {}

        [[nodiscard]] static PayloadResult<ComplexValue> fromJson(std::string_view Payload);
        [[nodiscard]] std::string toJson() const;

        friend bool operator==(const ComplexValue &A, const ComplexValue &B) = default;
    };

    // ---------------------------------------------------------------------------------------------------------------
    // classify

    struct FunctionParameter;

    /** The value of a classified payload. Use the factory functions to create one. */
    struct Value
    {
        enum class Kind
        {
            Real,       ///< RealNumber
            Integer,    ///< Integer
            BigInteger, ///< a JSON integer beyond i64: exact digits in Text, nearest double in RealNumber
            Text,       ///< any JSON string that is not a fraction "n/d"
            Boolean,    ///< Boolean
            Rational,   ///< Fraction
            Complex,    ///< RealNumber + Imaginary
            Function    ///< Parameters (never nested)
        };

        Kind Type = Kind::Real;
        double RealNumber = 0.0;
        double Imaginary = 0.0;
        std::int64_t Integer = 0;
        bool Boolean = false;
        std::string Text;
        DIGITAL_TWIN_SERVER::Rational Fraction;
        std::vector<FunctionParameter> Parameters;

        [[nodiscard]] static Value real(double Number);
        [[nodiscard]] static Value integer(std::int64_t Number);
        [[nodiscard]] static Value bigInteger(std::string Digits, double Approx);
        [[nodiscard]] static Value text(std::string Str);
        [[nodiscard]] static Value boolean(bool Flag);
        [[nodiscard]] static Value rational(DIGITAL_TWIN_SERVER::Rational Fract);
        [[nodiscard]] static Value complex(double RealPart, double ImaginaryPart);
        [[nodiscard]] static Value function(std::vector<FunctionParameter> Params);

        /** Name of the type, for logs and the history table: Real, Integer, String, Boolean, Rational, Complex, Function. */
        [[nodiscard]] const char *typeName() const;

        bool operator==(const Value &Other) const;
    };

    /** A named parameter of a function payload. */
    struct FunctionParameter
    {
        std::string Name;
        Value Content;

        bool operator==(const FunctionParameter &Other) const { return Name == Other.Name && Content == Other.Content; }
    };

    /** A classified value payload. */
    struct ValuePayload
    {
        TimePoint Time{};
        Value Content;

        bool operator==(const ValuePayload &Other) const { return Time == Other.Time && Content == Other.Content; }
    };

    /**
     * Classifies a value payload by its JSON shape. Invalid JSON, a missing or malformed `time_point`, and shapes that
     * match no value type are errors.
     *
     *  - `real_value` or `imaginary_value` present: Complex (both must be numbers)
     *  - `value` is a boolean: Boolean
     *  - `value` is a string "n/d": Rational; a string of the form integer/integer that is not a valid fraction
     *    (denominator 0, out of range) is rejected (InvalidRational)
     *  - `value` is any other string: Text (the String type)
     *  - `value` is a JSON integer: Integer; beyond i64: BigInteger (exact digits kept, never silently a Real)
     *  - `value` is any other number (fraction or exponent): Real
     *  - `parameters` present: Function, a list of named parameters, each with the fields of a value payload (without
     *    `time_point`). Names must be non-empty, free of NUL and unique; parameters cannot nest; text values must not
     *    contain NUL (PostgreSQL jsonb cannot store it).
     *
     * Natural and Positive are integers on the wire and are classified as Integer.
     */
    [[nodiscard]] PayloadResult<ValuePayload> classify(std::string_view Payload);
} // namespace DIGITAL_TWIN_SERVER
