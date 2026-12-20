#pragma once

// The pure part of the REST API: the words for the numeric codes of the schema, the decoding of the value columns and
// the parsing of the query parameters. Nothing here touches the database. Port of DTServerRust/src/api/model.rs.

#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "Api/ApiError.h"
#include "Api/ApiTime.h"

namespace DIGITAL_TWIN_SERVER
{
    /**
     * The JSON type of the responses. It keeps the order of insertion, so the fields appear in the order in which the
     * Rust structures declare them (nlohmann::json would sort the keys).
     */
    using ApiJson = nlohmann::ordered_json;

    /** `limit` of the series when the request names none. */
    inline constexpr std::int64_t API_DEFAULT_LIMIT = 1000;
    /** Largest accepted `limit` of the series. */
    inline constexpr std::int64_t API_MAX_LIMIT = 10'000;

    /** The word for `element.kind` (see the schema). Unknown codes (a newer schema) are reported as "unknown". */
    std::string_view kindWord(std::int16_t Kind);

    /** The word for `element.value_type`; nullopt for elements without one. */
    std::optional<std::string_view> valueTypeWord(std::optional<std::int16_t> ValueType);

    /** The word for `measurement.source`. */
    std::string_view sourceWord(std::int16_t Source);

    /**
     * Decodes the three value columns into the natural JSON form, by the `value_type` of the element:
     *
     *  - real: number (JSON has no NaN or infinity: those become `null`)
     *  - integer: number, or the string of digits when it was stored as text (magnitude above 2^53)
     *  - boolean: `true` / `false`
     *  - rational: the string `"n/d"`
     *  - complex: the stored object
     *  - string: string
     *
     * A column that does not fit the type (or an unknown type) gives the first value present, in the order object,
     * text, number; nothing at all gives `null`.
     *
     * Accepted deviation from the Rust API: the TEXT of a number. nlohmann::json writes a double with its shortest
     * round-trip digits but in its own notation (`1e+21`, `1e-07`), serde_json writes `1e21` and `1e-7`. Both are
     * valid JSON with the same value, so clients that parse JSON do not see a difference; a byte-for-byte comparison would.
     */
    ApiJson decodeValue(std::optional<std::int16_t> ValueType, std::optional<double> Num,
                        std::optional<std::string_view> Text, const std::optional<nlohmann::json> &Json);

    /**
     * The string as Rust's `{:?}` prints it: in double quotes; `\"`, `\\`, `\n`, `\r`, `\t`, `\0` are escaped, every other
     * control character, every character that is not printable (separators, format characters such as U+200B, private use,
     * noncharacters, tags) and every grapheme-extending mark (combining marks, variation selectors) as `\u{hex}`.
     * The tables are those of the common blocks, not the full Unicode tables of Rust's `char::is_printable`: a rare
     * unassigned code point may be printed where Rust escapes it.
     */
    std::string debugString(std::string_view Text);

    /** Decodes a percent-encoded path segment; nullopt if the bytes are not UTF-8 (axum answers 400 then). */
    std::optional<std::string> decodePathSegment(std::string_view Segment);

    /** The query string as a map. Rejects what is not understood (unknown or repeated parameters). Throws ApiError (400). */
    std::map<std::string, std::string> queryMap(std::optional<std::string_view> Raw,
                                                std::initializer_list<std::string_view> Allowed);

    /** A UUID from a path segment or parameter, as lower case hyphenated text. `What` names it in the error message. Throws 400. */
    std::string parseUuid(std::string_view Text, std::string_view What);

    /**
     * An RFC 3339 timestamp. A `+` in a query string is decoded as a space, so a space in front of the offset digits
     * (`2026-01-10T10:00:00 01:00`) is read as the `+` it was meant to be; clients should send `%2B`. Throws 400.
     */
    Instant parseTime(std::string_view Text, std::string_view What);

    /** `GET /twins/{id}/elements` */
    struct ElementsParams
    {
        std::optional<std::string> Commit;

        static ElementsParams parse(std::optional<std::string_view> Raw);
        friend bool operator==(const ElementsParams &, const ElementsParams &) = default;
    };

    /** `GET /twins/{id}/state` */
    struct StateParams
    {
        Instant At;
        std::optional<std::string> Commit;
        /** Subtree filter: the element with this path and everything below it. nullopt: the whole tree. */
        std::optional<std::string> Path;

        /** `Now` is the default of `at`. */
        static StateParams parse(std::optional<std::string_view> Raw, const Instant &Now);
        friend bool operator==(const StateParams &, const StateParams &) = default;
    };

    /**
     * Position in a series: the sort key `(received_at, change_no, element_no, source)` of the last row of a page. Written
     * `received_at,change_no,element_no,source`; a client treats it as opaque and passes the `next` of a response as `after`.
     */
    struct Cursor
    {
        Instant ReceivedAt;
        std::int64_t ChangeNo = 0;
        std::int32_t ElementNo = 0;
        std::int16_t Source = 0;

        std::string format() const;
        static Cursor parse(std::string_view Text);
        friend bool operator==(const Cursor &, const Cursor &) = default;
    };

    /** `GET /twins/{id}/series` */
    struct SeriesParams
    {
        /** Exact path of the variable. */
        std::string Path;
        std::optional<Instant> From;
        std::optional<Instant> To;
        std::int64_t Limit = API_DEFAULT_LIMIT;
        std::optional<std::string> Commit;
        /** Continue after this row (the `next` of the previous page). */
        std::optional<Cursor> After;

        static SeriesParams parse(std::optional<std::string_view> Raw);
    };
}
