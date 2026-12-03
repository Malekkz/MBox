#ifndef SCADA_CONFSTORE_SRC_CODEC_H
#define SCADA_CONFSTORE_SRC_CODEC_H

// Helpers shared by the record formats (records.cpp) and the lock file
// (lock.cpp): a decoder over the strict JSON reader that wants each token in
// a fixed order, and the field checks. Internal to the library.

#include "scada/common/json_strings.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace scada::confstore::detail {

inline constexpr Status CORRUPT{StatusCode::DATA_CORRUPT,
                                "a store file is not in its format"};
inline constexpr Status TOO_LARGE{StatusCode::OUT_OF_RANGE,
                                  "a store file is larger than its bound"};
inline constexpr Status OTHER_VERSION{
    StatusCode::UNSUPPORTED, "a store file is of another format version"};
inline constexpr Status BAD_RECORD{
    StatusCode::INVALID_ARGUMENT,
    "a store record is outside its format and is not written"};

// The format version of every file this library writes, unless the record
// uses what version 1 lacks (configuration schemas 0.16, 13.2: a switch back
// at boot), when it is FORMAT_VERSION_2. Each record kind keeps its own.
inline constexpr std::string_view FORMAT_VERSION = "1";
inline constexpr std::string_view FORMAT_VERSION_2 = "2";

// Reads one object whose keys come in the order the writer wrote them. Any
// token other than the one asked for, and every limit of the reader, is
// CORRUPT: a field over its bound is a file outside the format. The first
// failure stays.
class Decoder {
public:
    // `text` is borrowed. `longest_string` bounds every value and key.
    Decoder(std::string_view text, std::size_t longest_string);

    // `{`, `}`, `[`, the end of the input.
    [[nodiscard]] Status begin_object();
    [[nodiscard]] Status end_object();
    [[nodiscard]] Status begin_array();
    [[nodiscard]] Status end();

    // The key `name`, then its string value.
    [[nodiscard]] Result<std::string> field(std::string_view name);
    // The key `name`, then a string or `null` (none).
    [[nodiscard]] Result<std::optional<std::string>> optional_field(
        std::string_view name);
    // The string value of the key just read by `next_key`.
    [[nodiscard]] Result<std::string> string_value();
    // The key `name` and nothing more: an object or array value follows.
    [[nodiscard]] Status key(std::string_view name);

    // In an object of named entries: the next key, or none at its `}`.
    [[nodiscard]] Result<std::optional<std::string>> next_key();
    // In an array of strings: the next string, or none at its `]`.
    [[nodiscard]] Result<std::optional<std::string>> next_string();

    // `format` must be `kind` (CORRUPT otherwise) and `format_version` must
    // be FORMAT_VERSION, or FORMAT_VERSION_2 when `version_2` allows it
    // (OTHER_VERSION otherwise).
    [[nodiscard]] Status header(std::string_view kind, bool version_2 = false);
    // After `header`: whether the file is of FORMAT_VERSION_2.
    [[nodiscard]] bool version_2() const noexcept { return version_2_; }

private:
    Result<json::Token> next();

    json::Reader reader_;
    Status failed_;
    bool version_2_ = false;
};

// The header every file starts with, in FORMAT_VERSION unless `version_2`.
void write_header(json::Writer& writer, std::string_view kind,
                  bool version_2 = false);

// A string field, and one that is `null` when absent.
void write_field(json::Writer& writer, std::string_view name,
                 std::string_view value);
void write_optional(json::Writer& writer, std::string_view name,
                    const std::optional<std::string>& value);

// Decimal text without sign or leading zero ("0" itself is allowed), at
// most `max`. Empty for anything else.
[[nodiscard]] std::optional<std::uint64_t> parse_decimal(
    std::string_view text, std::uint64_t max) noexcept;

// `config_id` and `config_hash`: 64 lower-case hexadecimal digits.
[[nodiscard]] bool is_digest_text(std::string_view text) noexcept;

// Free text (configuration schemas 2.1): UTF-8 without U+0000 and without
// control characters (C0, DEL, C1), at most `max` bytes.
[[nodiscard]] bool is_free_text(std::string_view text,
                                std::size_t max) noexcept;

// A user name: 1 to MAX_USER_NAME_BYTES bytes of `[A-Za-z0-9._-]`, not
// starting with `-`.
[[nodiscard]] bool is_user_name(std::string_view text) noexcept;

// Printable ASCII without space, 1 to `max` bytes.
[[nodiscard]] bool is_token_text(std::string_view text,
                                 std::size_t max) noexcept;

}  // namespace scada::confstore::detail

#endif  // SCADA_CONFSTORE_SRC_CODEC_H
