//! Parsing and classification of MQTT payloads (time_point, value types, function calls).
//!
//! Pure functions, no I/O. The rules are a port of the server (`payload/values.rs`, `payload/time.rs`,
//! `payload/twin.rs` and `check_twin_name` of `DTServerRust`): [`classify`] accepts and rejects exactly the same
//! payloads as the server's `classify`.
//!
//! | Type | JSON |
//! |---|---|
//! | Real, Integer, Boolean, Text | `{"time_point": "...", "value": <number, bool or text>}` |
//! | Rational | `{"time_point": "...", "value": "n/d"}` |
//! | Complex | `{"imaginary_value": x, "real_value": y, "time_point": "..."}` |
//! | Function call | `{"time_point": "...", "parameters": [{"name": "p", <value fields>}, ...]}` |

use chrono::{DateTime, Datelike, NaiveDate, Timelike};
use uuid::Uuid;

use crate::model::{ValueDto, ValueType};

/// Why a payload (or a part of it) was rejected. The text is meant for a log line or a tooltip.
#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum PayloadError {
    /// The payload is not valid JSON.
    #[error("not valid JSON: {0}")]
    Json(String),
    /// The payload is valid JSON but not an object.
    #[error("payload is not a JSON object")]
    NotAnObject,
    /// A required field is missing.
    #[error("missing field {0:?}")]
    MissingField(&'static str),
    /// A field has a JSON type that is not accepted.
    #[error("field {0:?} has an unsupported type")]
    WrongType(&'static str),
    /// Two parameters of a function call have the same name.
    #[error("duplicate function parameter {0:?}")]
    DuplicateParameter(String),
    /// The `time_point` is malformed.
    #[error("invalid timestamp: {0}")]
    Time(String),
    /// A string of the form `n/d` that is not a valid fraction (denominator 0 or out of range).
    #[error(
        "invalid rational {0:?}, expected \"numerator/denominator\" with a non-zero denominator"
    )]
    Rational(String),
}

// ---------------------------------------------------------------------------------------------------------------
// time_point
// ---------------------------------------------------------------------------------------------------------------

/// Parses `YYYY-MM-DDTHH:MM:SS[.fff...]Z` into Unix milliseconds (UTC).
///
/// Like the server (and the C++ parser): fractional seconds are optional, further digits than milliseconds are
/// ignored (cut, not rounded), a dot without digits is accepted, the suffix `Z` is required and other offsets are
/// rejected.
pub fn parse_time_point(s: &str) -> Result<i64, PayloadError> {
    let err = || PayloadError::Time(s.to_owned());
    let b = s.as_bytes();
    if b.len() < 20
        || b[4] != b'-'
        || b[7] != b'-'
        || b[10] != b'T'
        || b[13] != b':'
        || b[16] != b':'
    {
        return Err(err());
    }
    let num = |from: usize, to: usize| -> Result<u32, PayloadError> {
        let digits = &b[from..to];
        if !digits.iter().all(u8::is_ascii_digit) {
            return Err(err());
        }
        Ok(digits
            .iter()
            .fold(0u32, |acc, d| acc * 10 + u32::from(d - b'0')))
    };
    let (year, month, day) = (num(0, 4)?, num(5, 7)?, num(8, 10)?);
    let (hour, minute, second) = (num(11, 13)?, num(14, 16)?, num(17, 19)?);

    let mut pos = 19;
    let mut millis = 0u32;
    if b[pos] == b'.' {
        pos += 1;
        let mut digits = 0;
        while pos < b.len() && b[pos].is_ascii_digit() {
            if digits < 3 {
                millis = millis * 10 + u32::from(b[pos] - b'0');
                digits += 1;
            }
            pos += 1;
        }
        while digits < 3 {
            millis *= 10;
            digits += 1;
        }
    }
    if &b[pos..] != b"Z" {
        return Err(err());
    }
    let date = i32::try_from(year)
        .ok()
        .and_then(|y| NaiveDate::from_ymd_opt(y, month, day))
        .ok_or_else(err)?;
    let naive = date
        .and_hms_milli_opt(hour, minute, second, millis)
        .ok_or_else(err)?;
    Ok(naive.and_utc().timestamp_millis())
}

/// Formats Unix milliseconds as `YYYY-MM-DDTHH:MM:SS.mmmZ` (UTC, exactly three fractional digits).
///
/// A value outside the representable calendar range is returned as its decimal number, so that the function
/// never fails.
pub fn format_time_point(ms: i64) -> String {
    match DateTime::from_timestamp_millis(ms) {
        Some(t) => format!(
            "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z",
            t.year(),
            t.month(),
            t.day(),
            t.hour(),
            t.minute(),
            t.second(),
            t.timestamp_subsec_millis()
        ),
        None => ms.to_string(),
    }
}

// ---------------------------------------------------------------------------------------------------------------
// values
// ---------------------------------------------------------------------------------------------------------------

/// A value of a variable or function parameter, as classified from the shape of the JSON.
#[derive(Debug, Clone, PartialEq)]
pub enum Value {
    /// A JSON number with a fraction or an exponent.
    Real(f64),
    /// A JSON integer that fits into an `i64`.
    Integer(i64),
    /// A JSON integer that does not fit into an `i64`: the exact digits and the nearest double.
    BigInteger {
        /// The digits as sent, with a leading `-` if negative.
        digits: String,
        /// The nearest `f64`.
        approx: f64,
    },
    /// Any JSON string that is not a fraction.
    Text(String),
    /// A JSON boolean.
    Boolean(bool),
    /// A fraction `n/d` in lowest terms with a positive denominator.
    Rational {
        /// Numerator (carries the sign).
        numerator: i64,
        /// Denominator, always positive.
        denominator: i64,
    },
    /// A complex number.
    Complex {
        /// Real part.
        real: f64,
        /// Imaginary part.
        imaginary: f64,
    },
}

impl Value {
    /// The type shown to the user. A big integer is an Integer, a text is a String.
    pub fn value_type(&self) -> ValueType {
        match self {
            Value::Real(_) => ValueType::Real,
            Value::Integer(_) | Value::BigInteger { .. } => ValueType::Integer,
            Value::Text(_) => ValueType::String,
            Value::Boolean(_) => ValueType::Boolean,
            Value::Rational { .. } => ValueType::Rational,
            Value::Complex { .. } => ValueType::Complex,
        }
    }

    /// Text for tables and tooltips. A real always shows a decimal point or exponent (`1.0`, `2.5`), a complex
    /// number looks like `1.5 + 2.0i` or `1.5 - 2.0i`, a rational like `3/4`, a text is returned unchanged.
    pub fn display_text(&self) -> String {
        match self {
            Value::Real(x) => format!("{x:?}"),
            Value::Integer(i) => i.to_string(),
            Value::BigInteger { digits, .. } => digits.clone(),
            Value::Text(s) => s.clone(),
            Value::Boolean(b) => b.to_string(),
            Value::Rational {
                numerator,
                denominator,
            } => format!("{numerator}/{denominator}"),
            Value::Complex { real, imaginary } => {
                let sign = if imaginary.is_sign_negative() {
                    '-'
                } else {
                    '+'
                };
                format!("{real:?} {sign} {:?}i", imaginary.abs())
            }
        }
    }

    /// The value as a number for charts: Real (finite only), Integer, BigInteger (approximation), Boolean as 0 or
    /// 1, Rational as `n/d`. `None` for Text, Complex and non-finite numbers.
    pub fn numeric(&self) -> Option<f64> {
        let finite = |x: f64| x.is_finite().then_some(x);
        match self {
            Value::Real(x) => finite(*x),
            Value::Integer(i) => Some(*i as f64),
            Value::BigInteger { approx, .. } => finite(*approx),
            Value::Boolean(b) => Some(if *b { 1.0 } else { 0.0 }),
            Value::Rational {
                numerator,
                denominator,
            } => finite(*numerator as f64 / *denominator as f64),
            Value::Text(_) | Value::Complex { .. } => None,
        }
    }

    /// The form that goes to the UI.
    pub fn to_dto(&self) -> ValueDto {
        ValueDto {
            value_type: self.value_type(),
            text: self.display_text(),
            number: self.numeric(),
        }
    }
}

/// A named parameter of a function call. Parameters are never nested calls.
#[derive(Debug, Clone, PartialEq)]
pub struct Parameter {
    /// Non-empty, unique within the call.
    pub name: String,
    /// The value of the parameter.
    pub value: Value,
}

/// A classified payload.
#[derive(Debug, Clone, PartialEq)]
pub enum Payload {
    /// A value of a variable.
    Value {
        /// `time_point` as Unix milliseconds (UTC).
        time_ms: i64,
        /// The classified value.
        value: Value,
    },
    /// A function call (the payload has `parameters`).
    Function {
        /// `time_point` as Unix milliseconds (UTC).
        time_ms: i64,
        /// The parameters in the order they were sent.
        parameters: Vec<Parameter>,
    },
}

/// Classifies a payload by its JSON shape. Invalid JSON, a missing or malformed `time_point` and shapes that match
/// no value type are errors.
///
/// - `parameters` present: function call, a list of named parameters, each with the fields of a value payload
///   without `time_point`; names must be non-empty, free of NUL and unique, parameters cannot nest.
/// - `real_value` or `imaginary_value` present: Complex (both must be numbers).
/// - `value` is a boolean: Boolean.
/// - `value` is a string `n/d` (two integers): Rational; a denominator of 0 or a value out of range is rejected
///   (not treated as text).
/// - `value` is any other string: Text.
/// - `value` is a JSON integer: Integer; beyond `i64`: BigInteger. Any other number: Real.
pub fn classify(payload: &[u8]) -> Result<Payload, PayloadError> {
    let json: serde_json::Value =
        serde_json::from_slice(payload).map_err(|e| PayloadError::Json(e.to_string()))?;
    let object = json.as_object().ok_or(PayloadError::NotAnObject)?;
    let time_ms = match object.get("time_point") {
        None => return Err(PayloadError::MissingField("time_point")),
        Some(serde_json::Value::String(s)) => parse_time_point(s)?,
        Some(_) => return Err(PayloadError::WrongType("time_point")),
    };
    if object.contains_key("parameters") {
        Ok(Payload::Function {
            time_ms,
            parameters: classify_parameters(payload)?,
        })
    } else {
        Ok(Payload::Value {
            time_ms,
            value: classify_value(object, payload)?,
        })
    }
}

type JsonObject = serde_json::Map<String, serde_json::Value>;

/// The single-value shapes. `raw` is the JSON text of `object`, used to keep the digits of big integers.
fn classify_value(object: &JsonObject, raw: &[u8]) -> Result<Value, PayloadError> {
    if object.contains_key("parameters") {
        // parameters cannot nest
        return Err(PayloadError::WrongType("parameters"));
    }
    if object.contains_key("real_value") || object.contains_key("imaginary_value") {
        let number = |key: &'static str| -> Result<f64, PayloadError> {
            object
                .get(key)
                .ok_or(PayloadError::MissingField(key))?
                .as_f64()
                .ok_or(PayloadError::WrongType(key))
        };
        return Ok(Value::Complex {
            real: number("real_value")?,
            imaginary: number("imaginary_value")?,
        });
    }
    let value = match object
        .get("value")
        .ok_or(PayloadError::MissingField("value"))?
    {
        serde_json::Value::Bool(b) => Value::Boolean(*b),
        serde_json::Value::String(s) => match parse_rational(s) {
            Some((numerator, denominator)) => Value::Rational {
                numerator,
                denominator,
            },
            // looks like a fraction but is not a valid one (denominator 0, out of range): an error, not text
            None if looks_like_fraction(s) => return Err(PayloadError::Rational(s.clone())),
            None => Value::Text(s.clone()),
        },
        serde_json::Value::Number(n) => match n.as_i64() {
            Some(i) => Value::Integer(i),
            None => {
                let approx = n.as_f64().ok_or(PayloadError::WrongType("value"))?;
                match raw_integer_token(raw) {
                    Some(digits) => Value::BigInteger { digits, approx },
                    None => Value::Real(approx),
                }
            }
        },
        _ => return Err(PayloadError::WrongType("value")),
    };
    Ok(value)
}

/// The `parameters` of a function payload.
fn classify_parameters(payload: &[u8]) -> Result<Vec<Parameter>, PayloadError> {
    #[derive(serde::Deserialize)]
    struct Raw<'a> {
        #[serde(borrow)]
        parameters: &'a serde_json::value::RawValue,
    }
    let json_err = |e: serde_json::Error| PayloadError::Json(e.to_string());
    let raw: Raw = serde_json::from_slice(payload).map_err(json_err)?;
    // not an array: WrongType; element texts stay raw so that big integers keep their digits
    let items: Vec<&serde_json::value::RawValue> = serde_json::from_str(raw.parameters.get())
        .map_err(|_| PayloadError::WrongType("parameters"))?;
    let mut parameters = Vec::with_capacity(items.len());
    let mut seen = std::collections::HashSet::new();
    for item in items {
        let json: serde_json::Value = serde_json::from_str(item.get()).map_err(json_err)?;
        let object = json
            .as_object()
            .ok_or(PayloadError::WrongType("parameters"))?;
        let name = match object.get("name") {
            None => return Err(PayloadError::MissingField("name")),
            // the server stores parameters in PostgreSQL jsonb, which cannot hold \u0000
            Some(serde_json::Value::String(s)) if !s.is_empty() && !s.contains('\0') => s.clone(),
            Some(_) => return Err(PayloadError::WrongType("name")),
        };
        if !seen.insert(name.clone()) {
            return Err(PayloadError::DuplicateParameter(name));
        }
        let value = classify_value(object, item.get().as_bytes())?;
        if matches!(&value, Value::Text(text) if text.contains('\0')) {
            return Err(PayloadError::WrongType("value"));
        }
        parameters.push(Parameter { name, value });
    }
    Ok(parameters)
}

fn gcd(a: u64, b: u64) -> u64 {
    if b == 0 {
        a
    } else {
        gcd(b, a % b)
    }
}

/// Reduces `n/d` to lowest terms with a positive denominator; `None` for a zero denominator or an overflow.
fn reduce_rational(numerator: i64, denominator: i64) -> Option<(i64, i64)> {
    if denominator == 0 {
        return None;
    }
    let g = gcd(numerator.unsigned_abs(), denominator.unsigned_abs()).max(1);
    let sign: i128 = if denominator < 0 { -1 } else { 1 };
    let n = i64::try_from(i128::from(numerator) / i128::from(g) * sign).ok()?;
    let d = i64::try_from(i128::from(denominator).abs() / i128::from(g)).ok()?;
    Some((n, d))
}

/// Parses `"n/d"` (whitespace around the numbers is allowed, like in the server).
fn parse_rational(s: &str) -> Option<(i64, i64)> {
    let (n, d) = s.split_once('/')?;
    let n: i64 = n.trim().parse().ok()?;
    let d: i64 = d.trim().parse().ok()?;
    reduce_rational(n, d)
}

/// `-?digits/-?digits`
fn looks_like_fraction(s: &str) -> bool {
    let digits = |part: &str| {
        let part = part.trim().strip_prefix('-').unwrap_or(part.trim());
        !part.is_empty() && part.bytes().all(|b| b.is_ascii_digit())
    };
    s.split_once('/')
        .is_some_and(|(n, d)| digits(n) && digits(d))
}

/// The text of the `value` member if it is an integer literal (digits only). serde_json turns integers beyond
/// u64 into doubles, so the digits are read from the raw JSON.
fn raw_integer_token(payload: &[u8]) -> Option<String> {
    #[derive(serde::Deserialize)]
    struct Raw<'a> {
        #[serde(borrow)]
        value: Option<&'a serde_json::value::RawValue>,
    }
    let raw: Raw = serde_json::from_slice(payload).ok()?;
    let token = raw.value?.get().trim();
    let digits = token.strip_prefix('-').unwrap_or(token);
    (!digits.is_empty() && digits.bytes().all(|b| b.is_ascii_digit())).then(|| token.to_owned())
}

// ---------------------------------------------------------------------------------------------------------------
// control topics and names
// ---------------------------------------------------------------------------------------------------------------

/// The payload for the topic `connectToTwin`: `{"project_id":"<uuid>","twin_id":"<uuid>"}` (lowercase, hyphenated,
/// this key order, no spaces; byte-compatible with the server's `ConnectToTwin::to_json`).
pub fn connect_to_twin_json(project_id: Uuid, twin_id: Uuid) -> String {
    format!(
        r#"{{"project_id":"{}","twin_id":"{}"}}"#,
        project_id.as_hyphenated(),
        twin_id.as_hyphenated()
    )
}

/// True if the payload is a function registration request with only empty fields:
/// `{"linked_variable_return":"","linked_variables":[],"qualified_name":""}`. The server publishes one on
/// `<TwinName>/registerFunction` after the initial values, which marks the interface as complete. A request that
/// is malformed or has any content is not "empty" (and not an error: the caller just ignores it).
pub fn is_empty_registration_request(payload: &[u8]) -> bool {
    #[derive(serde::Deserialize)]
    struct Request {
        linked_variable_return: String,
        linked_variables: Vec<(String, String)>,
        qualified_name: String,
    }
    serde_json::from_slice::<Request>(payload).is_ok_and(|r| {
        r.linked_variable_return.is_empty()
            && r.linked_variables.is_empty()
            && r.qualified_name.is_empty()
    })
}

/// A twin name is the first MQTT topic level of everything the twin publishes, so it must not be empty and must
/// not contain wildcards (`+`, `#`), the separator `/`, NUL or start with `$` (reserved topics). The error text is
/// a short English reason.
pub fn check_twin_name(name: &str) -> Result<(), String> {
    let reason = if name.is_empty() {
        "the name is empty"
    } else if name.contains(['+', '#']) {
        "the name contains an MQTT wildcard (+ or #)"
    } else if name.contains('/') {
        "the name contains a topic separator (/)"
    } else if name.contains('\0') {
        "the name contains a NUL character"
    } else if name.starts_with('$') {
        "the name starts with $ (reserved topics)"
    } else {
        return Ok(());
    };
    Err(reason.to_owned())
}

#[cfg(test)]
mod tests {
    use super::*;

    const TP: &str = "2026-11-17T09:40:12.345Z";

    fn tp_ms() -> i64 {
        parse_time_point(TP).unwrap()
    }

    fn value_of(json: &str) -> Value {
        match classify(json.as_bytes()).unwrap() {
            Payload::Value { value, .. } => value,
            other => panic!("not a value: {other:?}"),
        }
    }

    fn c(json: String) -> Value {
        value_of(&json)
    }

    // ----- time -----

    #[test]
    fn formats_with_milliseconds_and_z() {
        let ms = |s| parse_time_point(s).unwrap();
        assert_eq!(
            format_time_point(ms("2026-11-17T09:40:12.345Z")),
            "2026-11-17T09:40:12.345Z"
        );
        assert_eq!(
            format_time_point(ms("2026-01-02T03:04:05Z")),
            "2026-01-02T03:04:05.000Z"
        );
        assert_eq!(
            format_time_point(ms("2026-01-02T03:04:05.007Z")),
            "2026-01-02T03:04:05.007Z"
        );
        assert_eq!(format_time_point(0), "1970-01-01T00:00:00.000Z");
        assert_eq!(format_time_point(-1), "1969-12-31T23:59:59.999Z");
        assert_eq!(format_time_point(i64::MAX), i64::MAX.to_string());
    }

    #[test]
    fn parses_known_instants() {
        assert_eq!(parse_time_point("1970-01-01T00:00:00Z").unwrap(), 0);
        assert_eq!(parse_time_point("1970-01-01T00:00:01.5Z").unwrap(), 1500);
        assert_eq!(
            parse_time_point("2026-11-17T09:40:12Z").unwrap(),
            1_794_908_412_000
        );
        assert_eq!(tp_ms(), 1_794_908_412_345);
    }

    #[test]
    fn parses_with_and_without_fraction() {
        let base = parse_time_point("2026-11-17T09:40:12Z").unwrap();
        assert_eq!(
            parse_time_point("2026-11-17T09:40:12.345Z").unwrap(),
            base + 345
        );
        assert_eq!(
            parse_time_point("2026-11-17T09:40:12.5Z").unwrap(),
            base + 500
        );
        assert_eq!(
            parse_time_point("2026-11-17T09:40:12.05Z").unwrap(),
            base + 50
        );
        // more than three digits are cut off, like in the C++ parser
        assert_eq!(
            parse_time_point("2026-11-17T09:40:12.123987Z").unwrap(),
            base + 123
        );
        // a dot without digits is accepted by the C++ parser
        assert_eq!(parse_time_point("2026-11-17T09:40:12.Z").unwrap(), base);
    }

    #[test]
    fn time_round_trip() {
        for s in [
            "2026-11-17T09:40:12.345Z",
            "1970-01-01T00:00:00.000Z",
            "2024-02-29T23:59:59.999Z",
            "0001-01-01T00:00:00.000Z",
        ] {
            assert_eq!(format_time_point(parse_time_point(s).unwrap()), s);
        }
    }

    #[test]
    fn rejects_invalid_time_points() {
        for s in [
            "",
            "2026-11-17",
            "2026-11-17T09:40:12",
            "2026-11-17T09:40:12+01:00",
            "2026-11-17 09:40:12Z",
            "2026-13-17T09:40:12Z",
            "2026-02-30T09:40:12Z",
            "2026-11-17T25:40:12Z",
            "2026-11-17T09:40:12.3ZZ",
            "2026-11-17T09:40:12.3z",
            "abcd-11-17T09:40:12Z",
            "2026-11-17T09:40:12Zjunk",
            "2026-11-17T09:40:12.34x5Z",
        ] {
            assert!(
                matches!(parse_time_point(s), Err(PayloadError::Time(_))),
                "{s:?} should be rejected"
            );
        }
    }

    // ----- values: fixtures of the server's tests -----

    #[test]
    fn classify_all_shapes() {
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":1.5}}"#)),
            Value::Real(1.5)
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":2.0}}"#)),
            Value::Real(2.0)
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":-7}}"#)),
            Value::Integer(-7)
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":0}}"#)),
            Value::Integer(0)
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":true}}"#)),
            Value::Boolean(true)
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":false}}"#)),
            Value::Boolean(false)
        );
        // reduced, like boost::rational
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":"2/6"}}"#)),
            Value::Rational {
                numerator: 1,
                denominator: 3
            }
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":"2/-4"}}"#)),
            Value::Rational {
                numerator: -1,
                denominator: 2
            }
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":"0/5"}}"#)),
            Value::Rational {
                numerator: 0,
                denominator: 1
            }
        );
        assert_eq!(
            c(format!(
                r#"{{"imaginary_value":2.0,"real_value":1.0,"time_point":"{TP}"}}"#
            )),
            Value::Complex {
                real: 1.0,
                imaginary: 2.0
            }
        );
        let p = classify(format!(r#"{{"time_point":"{TP}","value":1.0}}"#).as_bytes()).unwrap();
        assert!(matches!(p, Payload::Value { time_ms, .. } if time_ms == tp_ms()));
        // exponent notation is Real
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":1e3}}"#)),
            Value::Real(1000.0)
        );
        // integers beyond i64 keep their digits
        assert_eq!(
            c(format!(
                r#"{{"time_point":"{TP}","value":18446744073709551615}}"#
            )),
            Value::BigInteger {
                digits: "18446744073709551615".into(),
                approx: 18446744073709551615.0
            }
        );
        assert_eq!(
            c(format!(
                r#"{{"time_point":"{TP}","value":-123456789012345678901234567890}}"#
            )),
            Value::BigInteger {
                digits: "-123456789012345678901234567890".into(),
                approx: -1.2345678901234568e29
            }
        );
        // a float literal with a huge integer part stays Real
        assert!(matches!(
            c(format!(
                r#"{{"time_point":"{TP}","value":123456789012345678901234567890.5}}"#
            )),
            Value::Real(_)
        ));
        // strings that are not fractions are text
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":"hello"}}"#)),
            Value::Text("hello".into())
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":""}}"#)),
            Value::Text(String::new())
        );
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":"a/b"}}"#)),
            Value::Text("a/b".into())
        );
        // a top-level text may contain NUL (only parameters reject it, like the server)
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":"x\u0000y"}}"#)),
            Value::Text("x\0y".into())
        );
    }

    #[test]
    fn rational_edge_cases_like_the_server() {
        for s in ["1/0", "-3/0"] {
            let json = format!(r#"{{"time_point":"{TP}","value":"{s}"}}"#);
            assert!(
                matches!(classify(json.as_bytes()), Err(PayloadError::Rational(_))),
                "{s}"
            );
        }
        // out of range for i64: looks like a fraction, so rejected
        let json = format!(r#"{{"time_point":"{TP}","value":"99999999999999999999/2"}}"#);
        assert!(matches!(
            classify(json.as_bytes()),
            Err(PayloadError::Rational(_))
        ));
        // i64::MIN / -1 overflows after reduction
        let json = format!(r#"{{"time_point":"{TP}","value":"-9223372036854775808/-1"}}"#);
        assert!(matches!(
            classify(json.as_bytes()),
            Err(PayloadError::Rational(_))
        ));
        // whitespace around the numbers is allowed by the server's parser
        assert_eq!(
            c(format!(r#"{{"time_point":"{TP}","value":" 1 / 2 "}}"#)),
            Value::Rational {
                numerator: 1,
                denominator: 2
            }
        );
        // not fractions: text
        for s in ["1", "1/", "/2", "1/2/3", "1.5/2"] {
            let json = format!(r#"{{"time_point":"{TP}","value":"{s}"}}"#);
            assert_eq!(value_of(&json), Value::Text(s.into()), "{s}");
        }
    }

    #[test]
    fn classify_function_payload() {
        let p = classify(
            format!(
                r#"{{"time_point":"{TP}","parameters":[
                {{"name":"pressure","value":2.5}},
                {{"name":"z","real_value":1.0,"imaginary_value":0.5}},
                {{"name":"r","value":"3/4"}},
                {{"name":"on","value":true}},
                {{"name":"s","value":"hi"}},
                {{"name":"big","value":18446744073709551615}}]}}"#
            )
            .as_bytes(),
        )
        .unwrap();
        let Payload::Function {
            time_ms,
            parameters,
        } = p
        else {
            panic!("not a function")
        };
        assert_eq!(time_ms, tp_ms());
        let got: Vec<(&str, &Value)> = parameters
            .iter()
            .map(|p| (p.name.as_str(), &p.value))
            .collect();
        assert_eq!(
            got,
            vec![
                ("pressure", &Value::Real(2.5)),
                (
                    "z",
                    &Value::Complex {
                        real: 1.0,
                        imaginary: 0.5
                    }
                ),
                (
                    "r",
                    &Value::Rational {
                        numerator: 3,
                        denominator: 4
                    }
                ),
                ("on", &Value::Boolean(true)),
                ("s", &Value::Text("hi".into())),
                (
                    "big",
                    &Value::BigInteger {
                        digits: "18446744073709551615".into(),
                        approx: 18446744073709551615.0
                    }
                ),
            ]
        );
        let empty =
            classify(format!(r#"{{"time_point":"{TP}","parameters":[]}}"#).as_bytes()).unwrap();
        assert_eq!(
            empty,
            Payload::Function {
                time_ms: tp_ms(),
                parameters: vec![]
            }
        );
    }

    #[test]
    fn classify_function_errors() {
        let f = |params: &str| {
            classify(format!(r#"{{"time_point":"{TP}","parameters":{params}}}"#).as_bytes())
        };
        assert_eq!(f("{}"), Err(PayloadError::WrongType("parameters")));
        assert_eq!(f("5"), Err(PayloadError::WrongType("parameters")));
        assert_eq!(f("[1]"), Err(PayloadError::WrongType("parameters")));
        assert_eq!(
            f(r#"[{"value":1}]"#),
            Err(PayloadError::MissingField("name"))
        );
        assert_eq!(
            f(r#"[{"name":"","value":1}]"#),
            Err(PayloadError::WrongType("name"))
        );
        assert_eq!(
            f(r#"[{"name":5,"value":1}]"#),
            Err(PayloadError::WrongType("name"))
        );
        assert_eq!(
            f(r#"[{"name":"a","value":1},{"name":"a","value":2}]"#),
            Err(PayloadError::DuplicateParameter("a".into()))
        );
        assert_eq!(
            f(r#"[{"name":"a","parameters":[{"name":"b","value":1}]}]"#),
            Err(PayloadError::WrongType("parameters"))
        );
        assert_eq!(
            f(r#"[{"name":"a","value":1,"parameters":[]}]"#),
            Err(PayloadError::WrongType("parameters"))
        );
        assert!(matches!(
            f(r#"[{"name":"a","value":"1/0"}]"#),
            Err(PayloadError::Rational(_))
        ));
        assert_eq!(
            f(r#"[{"name":"a"}]"#),
            Err(PayloadError::MissingField("value"))
        );
        // jsonb cannot store \u0000: rejected in names and text values of parameters
        assert_eq!(
            f(r#"[{"name":"a\u0000b","value":1}]"#),
            Err(PayloadError::WrongType("name"))
        );
        assert_eq!(
            f(r#"[{"name":"a","value":"x\u0000y"}]"#),
            Err(PayloadError::WrongType("value"))
        );
        assert_eq!(
            classify(br#"{"parameters":[]}"#),
            Err(PayloadError::MissingField("time_point"))
        );
    }

    #[test]
    fn classify_rejects_invalid_payloads() {
        let bad: &[&str] = &[
            "",
            "not json",
            "{",
            "[]",
            "42",
            "null",
            "{}",
            // the old initial value of DigitalTwinManager.cpp:70 (neither valid JSON nor time_point)
            "{value=0, timepoint=\"\"}",
            r#"{"value":0,"timepoint":""}"#,
            r#"{"value":1}"#,
            r#"{"value":1,"time_point":5}"#,
            r#"{"value":1,"time_point":"yesterday"}"#,
            r#"{"time_point":"2026-11-17T09:40:12.345Z"}"#,
            r#"{"time_point":"2026-11-17T09:40:12.345Z","value":null}"#,
            r#"{"time_point":"2026-11-17T09:40:12.345Z","value":[1]}"#,
            r#"{"time_point":"2026-11-17T09:40:12.345Z","value":"1/0"}"#,
            r#"{"time_point":"2026-11-17T09:40:12.345Z","real_value":1}"#,
            r#"{"time_point":"2026-11-17T09:40:12.345Z","real_value":"1","imaginary_value":2}"#,
        ];
        for payload in bad {
            assert!(
                classify(payload.as_bytes()).is_err(),
                "{payload:?} should be rejected"
            );
        }
        assert!(classify(&[0xFF, 0xFE]).is_err());
        assert!(matches!(classify(b"42"), Err(PayloadError::NotAnObject)));
        assert!(matches!(classify(b"nope"), Err(PayloadError::Json(_))));
    }

    /// Short description of a classification result, for the table below.
    fn describe(result: &Result<Payload, PayloadError>) -> String {
        fn value(v: &Value) -> String {
            match v {
                Value::Real(x) => format!("real:{x:?}"),
                Value::Integer(i) => format!("int:{i}"),
                Value::BigInteger { digits, .. } => format!("big:{digits}"),
                Value::Text(s) => format!("text:{s:?}"),
                Value::Boolean(b) => format!("bool:{b}"),
                Value::Rational {
                    numerator,
                    denominator,
                } => format!("rat:{numerator}/{denominator}"),
                Value::Complex { real, imaginary } => format!("cplx:{real:?},{imaginary:?}"),
            }
        }
        match result {
            Ok(Payload::Value { value: v, .. }) => value(v),
            Ok(Payload::Function { parameters, .. }) => format!(
                "fn:[{}]",
                parameters
                    .iter()
                    .map(|p| format!("{}={}", p.name, value(&p.value)))
                    .collect::<Vec<_>>()
                    .join(",")
            ),
            Err(PayloadError::Json(_)) => "err:json".into(),
            Err(PayloadError::NotAnObject) => "err:not-object".into(),
            Err(PayloadError::MissingField(f)) => format!("err:missing {f}"),
            Err(PayloadError::WrongType(f)) => format!("err:wrong-type {f}"),
            Err(PayloadError::DuplicateParameter(n)) => format!("err:duplicate {n}"),
            Err(PayloadError::Time(_)) => "err:time".into(),
            Err(PayloadError::Rational(_)) => "err:rational".into(),
        }
    }

    /// Edge cases with fixed expectations. They were compared with the server's `classify` (no difference);
    /// the table keeps this crate from drifting without depending on the server's source. Where the server
    /// is lenient (a repeated key: the last one wins; whitespace inside a fraction; `-0` is an integer) the
    /// table says so on purpose.
    #[test]
    fn classification_table() {
        let table: &[(&str, &str)] = &[
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":9223372036854775807}", "int:9223372036854775807"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":9223372036854775808}", "big:9223372036854775808"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":-9223372036854775808}", "int:-9223372036854775808"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":-9223372036854775809}", "big:-9223372036854775809"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":18446744073709551615}", "big:18446744073709551615"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":18446744073709551616}", "big:18446744073709551616"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":-0}", "big:-0"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":-0.0}", "real:-0.0"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":0e0}", "real:0.0"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1E2}", "real:100.0"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1e400}", "err:json"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":-1e400}", "err:json"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1.0e-400}", "real:0.0"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":123456789012345678901234567890}", "big:123456789012345678901234567890"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1e19}", "real:1e19"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"-9223372036854775808/-1\"}", "err:rational"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"-9223372036854775808/1\"}", "rat:-9223372036854775808/1"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\" 1 / 2 \"}", "rat:1/2"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"+1/2\"}", "rat:1/2"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"1/+2\"}", "rat:1/2"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"1 /2\"}", "rat:1/2"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"-0/5\"}", "rat:0/1"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"0/0\"}", "err:rational"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"01/02\"}", "rat:1/2"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"1/-0\"}", "err:rational"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"--1/2\"}", "text:\"--1/2\""),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"\\t1/2\"}", "rat:1/2"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"\u{a0}1/2\"}", "rat:1/2"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"1/2\\n\"}", "rat:1/2"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"١/٢\"}", "text:\"١/٢\""),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"9999999999999999999/3\"}", "err:rational"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"1/0x\"}", "text:\"1/0x\""),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":true}", "bool:true"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":null}", "err:wrong-type value"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":[]}", "err:wrong-type value"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":{}}", "err:wrong-type value"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"\"}", "text:\"\""),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"x\\u0000\"}", "text:\"x\\0\""),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"real_value\":1,\"imaginary_value\":\"2\"}", "err:wrong-type imaginary_value"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"real_value\":1}", "err:missing imaginary_value"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"imaginary_value\":1}", "err:missing real_value"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"real_value\":null,\"imaginary_value\":1}", "err:wrong-type real_value"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"real_value\":1e400,\"imaginary_value\":1}", "err:json"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"real_value\":18446744073709551616,\"imaginary_value\":1}", "cplx:1.8446744073709552e19,1.0"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"real_value\":1,\"imaginary_value\":2,\"value\":\"x\"}", "cplx:1.0,2.0"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1,\"value\":\"a\"}", "text:\"a\""),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":\"a\",\"value\":99999999999999999999}", "real:1e20"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":99999999999999999999,\"value\":1.5}", "real:1.5"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1,\"extra\":{\"deep\":[1,2]}}", "int:1"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":[],\"value\":1}", "fn:[]"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":null}", "err:wrong-type parameters"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":[{\"name\":\"a\",\"value\":1}],\"parameters\":[]}", "err:json"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":[{\"name\":\"a\",\"value\":1,\"name\":\"b\"}]}", "fn:[b=int:1]"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":[{\"name\":\"a\",\"value\":99999999999999999999,\"value\":1}]}", "fn:[a=int:1]"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":[{\"name\":\" \",\"value\":1}]}", "fn:[ =int:1]"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":[{\"name\":\"a\",\"value\":{\"x\":1}}]}", "err:wrong-type value"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":[null]}", "err:wrong-type parameters"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"parameters\":[{\"name\":\"a\",\"real_value\":1,\"imaginary_value\":2}]}", "fn:[a=cplx:1.0,2.0]"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1}", "int:1"),
            ("{\"time_point\":\"0000-01-01T00:00:00Z\",\"value\":1}", "int:1"),
            ("{\"time_point\":\"9999-12-31T23:59:59.9999999Z\",\"value\":1}", "int:1"),
            ("{\"time_point\":\"2026-11-17T23:59:60Z\",\"value\":1}", "err:time"),
            ("{\"time_point\":\"2026-11-17T09:40:12,345Z\",\"value\":1}", "err:time"),
            ("{\"time_point\":\"2026-11-17T09:40:12.Z\",\"value\":1}", "int:1"),
            ("{\"time_point\":\"2026-11-17t09:40:12Z\",\"value\":1}", "err:time"),
            ("{\"time_point\":\"+026-11-17T09:40:12Z\",\"value\":1}", "err:time"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345\0Z\",\"value\":1}", "err:json"),
            ("{\"time_point\":\"２026-11-17T09:40:12Z\",\"value\":1}", "err:time"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"time_point\":\"bad\",\"value\":1}", "err:time"),
            ("{\"time_point\":\"bad\",\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1}", "int:1"),
            ("\u{feff}{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1}", "err:json"),
            (" {\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1} \n", "int:1"),
            ("{\"time_point\":\"2026-11-17T09:40:12.345Z\",\"value\":1} x", "err:json"),
        ];
        for (payload, expected) in table {
            assert_eq!(
                describe(&classify(payload.as_bytes())),
                *expected,
                "payload {payload:?}"
            );
        }
        // invalid UTF-8 inside a string
        let mut bad = br#"{"time_point":"2026-11-17T09:40:12.345Z","value":""#.to_vec();
        bad.extend([0xff, b'"', b'}']);
        assert_eq!(describe(&classify(&bad)), "err:json");
    }

    #[test]
    fn complex_accepts_integer_parts() {
        assert_eq!(
            c(format!(
                r#"{{"time_point":"{TP}","real_value":1,"imaginary_value":-2}}"#
            )),
            Value::Complex {
                real: 1.0,
                imaginary: -2.0
            }
        );
    }

    // ----- Value helpers -----

    #[test]
    fn numeric_follows_the_old_client() {
        assert_eq!(Value::Real(1.5).numeric(), Some(1.5));
        assert_eq!(Value::Real(f64::NAN).numeric(), None);
        assert_eq!(Value::Real(f64::INFINITY).numeric(), None);
        assert_eq!(Value::Integer(-3).numeric(), Some(-3.0));
        assert_eq!(
            Value::BigInteger {
                digits: "18446744073709551615".into(),
                approx: 1.8446744073709552e19
            }
            .numeric(),
            Some(1.8446744073709552e19)
        );
        assert_eq!(Value::Boolean(true).numeric(), Some(1.0));
        assert_eq!(Value::Boolean(false).numeric(), Some(0.0));
        assert_eq!(
            Value::Rational {
                numerator: 3,
                denominator: 4
            }
            .numeric(),
            Some(0.75)
        );
        assert_eq!(Value::Text("1".into()).numeric(), None);
        assert_eq!(
            Value::Complex {
                real: 1.0,
                imaginary: 0.0
            }
            .numeric(),
            None
        );
    }

    #[test]
    fn display_text_per_type() {
        assert_eq!(Value::Real(1.0).display_text(), "1.0");
        assert_eq!(Value::Real(2.5).display_text(), "2.5");
        assert_eq!(Value::Real(-0.125).display_text(), "-0.125");
        assert_eq!(Value::Integer(-7).display_text(), "-7");
        assert_eq!(
            Value::BigInteger {
                digits: "-123456789012345678901234567890".into(),
                approx: 0.0
            }
            .display_text(),
            "-123456789012345678901234567890"
        );
        assert_eq!(Value::Boolean(true).display_text(), "true");
        assert_eq!(Value::Boolean(false).display_text(), "false");
        assert_eq!(
            Value::Rational {
                numerator: -1,
                denominator: 2
            }
            .display_text(),
            "-1/2"
        );
        assert_eq!(
            Value::Complex {
                real: 1.5,
                imaginary: 2.0
            }
            .display_text(),
            "1.5 + 2.0i"
        );
        assert_eq!(
            Value::Complex {
                real: 1.5,
                imaginary: -2.0
            }
            .display_text(),
            "1.5 - 2.0i"
        );
        assert_eq!(Value::Text("a b".into()).display_text(), "a b");
    }

    #[test]
    fn dto_types() {
        let dto = Value::BigInteger {
            digits: "99999999999999999999".into(),
            approx: 1e20,
        }
        .to_dto();
        assert_eq!(dto.value_type, ValueType::Integer);
        assert_eq!(dto.text, "99999999999999999999");
        assert_eq!(dto.number, Some(1e20));
        let dto = Value::Text("x".into()).to_dto();
        assert_eq!((dto.value_type, dto.number), (ValueType::String, None));
        assert_eq!(
            Value::Complex {
                real: 0.0,
                imaginary: 0.0
            }
            .value_type(),
            ValueType::Complex
        );
        assert_eq!(
            Value::Rational {
                numerator: 1,
                denominator: 2
            }
            .value_type(),
            ValueType::Rational
        );
    }

    // ----- control payloads and names -----

    #[test]
    fn connect_to_twin_is_byte_compatible() {
        let twin: Uuid = "123e4567-e89b-12d3-a456-426614174000".parse().unwrap();
        let project: Uuid = "9b2c1d9e-7a1f-4c63-8f64-0d6a5b1e2f33".parse().unwrap();
        assert_eq!(
            connect_to_twin_json(project, twin),
            r#"{"project_id":"9b2c1d9e-7a1f-4c63-8f64-0d6a5b1e2f33","twin_id":"123e4567-e89b-12d3-a456-426614174000"}"#
        );
    }

    #[test]
    fn registration_request_emptiness() {
        assert!(is_empty_registration_request(
            br#"{"linked_variable_return":"","linked_variables":[],"qualified_name":""}"#
        ));
        assert!(is_empty_registration_request(
            br#"{ "qualified_name": "", "linked_variables": [], "linked_variable_return": "" }"#
        ));
        // a real request
        assert!(!is_empty_registration_request(
            br#"{"linked_variable_return":"Twin::result","linked_variables":[["a","Twin::a"]],"qualified_name":"Twin::add"}"#
        ));
        assert!(!is_empty_registration_request(
            br#"{"linked_variable_return":"r","linked_variables":[],"qualified_name":""}"#
        ));
        // malformed or incomplete
        assert!(!is_empty_registration_request(br#"{"qualified_name":""}"#));
        assert!(!is_empty_registration_request(b""));
        assert!(!is_empty_registration_request(b"[]"));
    }

    #[test]
    fn twin_names() {
        assert!(check_twin_name("Pump 1").is_ok());
        assert!(check_twin_name("Twin::x").is_ok());
        assert!(check_twin_name("").unwrap_err().contains("empty"));
        assert!(check_twin_name("a+b").unwrap_err().contains("wildcard"));
        assert!(check_twin_name("a#").unwrap_err().contains("wildcard"));
        assert!(check_twin_name("a/b").unwrap_err().contains("separator"));
        assert!(check_twin_name("a\0b").unwrap_err().contains("NUL"));
        assert!(check_twin_name("$SYS").unwrap_err().contains('$'));
        assert!(check_twin_name("a$").is_ok());
    }
}
