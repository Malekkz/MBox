#include "codec.h"

#include "scada/common/json_strings.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/records.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace scada::confstore::detail {

namespace {

// Objects nest at most this deep in any store file: a record, a map of
// reports, a report.
constexpr std::size_t MAX_DEPTH = 3;
// The longest key: a field name or a process name.
constexpr std::size_t MAX_KEY_BYTES = 64;
constexpr std::size_t MAX_DECIMAL_DIGITS = 19;

constexpr unsigned char FIRST_PRINTABLE = 0x20;
constexpr unsigned char ASCII_DEL = 0x7F;
constexpr unsigned char LAST_TOKEN = 0x7E;
constexpr unsigned char C1_LEAD = 0xC2;
constexpr unsigned char C1_SECOND_LOW = 0x80;
constexpr unsigned char C1_SECOND_HIGH = 0x9F;

json::ReaderLimits limits_for(std::size_t bytes, std::size_t longest) {
    json::ReaderLimits limits;
    limits.bytes = bytes;
    limits.depth = MAX_DEPTH;
    limits.string_bytes = longest;
    limits.key_bytes = MAX_KEY_BYTES;
    limits.allow_null = true;
    return limits;
}

}  // namespace

Decoder::Decoder(std::string_view text, std::size_t longest_string)
    : reader_(text, limits_for(text.size(), longest_string)) {}

Result<json::Token> Decoder::next() {
    if (!failed_.ok()) {
        return failed_;
    }
    const Result<json::Token> token = reader_.next();
    if (!token.ok()) {
        // A bound of the reader passed inside the file is a field over its
        // bound: the file is outside its format.
        failed_ = CORRUPT;
        return failed_;
    }
    return token;
}

Status Decoder::begin_object() {
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() != json::Token::BEGIN_OBJECT) {
        failed_ = CORRUPT;
    }
    return failed_;
}

Status Decoder::end_object() {
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() != json::Token::END_OBJECT) {
        failed_ = CORRUPT;
    }
    return failed_;
}

Status Decoder::begin_array() {
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() != json::Token::BEGIN_ARRAY) {
        failed_ = CORRUPT;
    }
    return failed_;
}

Status Decoder::end() {
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() != json::Token::END) {
        failed_ = CORRUPT;
    }
    return failed_;
}

Status Decoder::key(std::string_view name) {
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() != json::Token::KEY || reader_.text() != name) {
        failed_ = CORRUPT;
    }
    return failed_;
}

Result<std::string> Decoder::field(std::string_view name) {
    const Result<std::optional<std::string>> value = optional_field(name);
    if (!value.ok()) {
        return value.status();
    }
    const std::optional<std::string>& found = value.value();
    if (!found.has_value()) {
        failed_ = CORRUPT;
        return failed_;
    }
    return found.value();
}

Result<std::optional<std::string>> Decoder::optional_field(
    std::string_view name) {
    if (const Status status = key(name); !status.ok()) {
        return status;
    }
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() == json::Token::NULL_VALUE) {
        return std::optional<std::string>();
    }
    if (token.value() != json::Token::STRING) {
        failed_ = CORRUPT;
        return failed_;
    }
    return std::optional<std::string>(std::string(reader_.text()));
}

Result<std::string> Decoder::string_value() {
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() != json::Token::STRING) {
        failed_ = CORRUPT;
        return failed_;
    }
    return std::string(reader_.text());
}

Result<std::optional<std::string>> Decoder::next_key() {
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() == json::Token::END_OBJECT) {
        return std::optional<std::string>();
    }
    if (token.value() != json::Token::KEY) {
        failed_ = CORRUPT;
        return failed_;
    }
    return std::optional<std::string>(std::string(reader_.text()));
}

Result<std::optional<std::string>> Decoder::next_string() {
    const Result<json::Token> token = next();
    if (!token.ok()) {
        return token.status();
    }
    if (token.value() == json::Token::END_ARRAY) {
        return std::optional<std::string>();
    }
    if (token.value() != json::Token::STRING) {
        failed_ = CORRUPT;
        return failed_;
    }
    return std::optional<std::string>(std::string(reader_.text()));
}

Status Decoder::header(std::string_view kind, bool version_2) {
    const Result<std::string> format = field("format");
    if (!format.ok()) {
        return format.status();
    }
    if (format.value() != kind) {
        failed_ = CORRUPT;
        return failed_;
    }
    const Result<std::string> version = field("format_version");
    if (!version.ok()) {
        return version.status();
    }
    version_2_ = version_2 && version.value() == FORMAT_VERSION_2;
    if (version.value() != FORMAT_VERSION && !version_2_) {
        failed_ = OTHER_VERSION;
    }
    return failed_;
}

void write_header(json::Writer& writer, std::string_view kind, bool version_2) {
    write_field(writer, "format", kind);
    write_field(writer, "format_version",
                version_2 ? FORMAT_VERSION_2 : FORMAT_VERSION);
}

void write_field(json::Writer& writer, std::string_view name,
                 std::string_view value) {
    writer.key(name);
    writer.string(value);
}

void write_optional(json::Writer& writer, std::string_view name,
                    const std::optional<std::string>& value) {
    writer.key(name);
    if (value.has_value()) {
        writer.string(value.value());
    } else {
        writer.null();
    }
}

std::optional<std::uint64_t> parse_decimal(std::string_view text,
                                           std::uint64_t max) noexcept {
    if (text.empty() || text.size() > MAX_DECIMAL_DIGITS ||
        (text.size() > 1 && text.front() == '0')) {
        return std::nullopt;
    }
    if (!std::ranges::all_of(text, [](char character) {
            return character >= '0' && character <= '9';
        })) {
        return std::nullopt;
    }
    std::uint64_t number = 0;
    const std::from_chars_result parsed =
        std::from_chars(text.data(), text.data() + text.size(), number);
    if (parsed.ec != std::errc{} || number > max) {
        return std::nullopt;
    }
    return number;
}

bool is_digest_text(std::string_view text) noexcept {
    if (text.size() != DIGEST_TEXT_BYTES) {
        return false;
    }
    return std::ranges::all_of(text, [](char character) {
        const bool digit = character >= '0' && character <= '9';
        const bool letter = character >= 'a' && character <= 'f';
        return digit || letter;
    });
}

bool is_free_text(std::string_view text, std::size_t max) noexcept {
    if (text.size() > max || !json::valid_text(text)) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        if (byte < FIRST_PRINTABLE || byte == ASCII_DEL) {
            return false;
        }
        if (byte == C1_LEAD && i + 1 < text.size()) {
            const auto second = static_cast<unsigned char>(text[i + 1]);
            if (second >= C1_SECOND_LOW && second <= C1_SECOND_HIGH) {
                return false;
            }
        }
    }
    return true;
}

bool is_user_name(std::string_view text) noexcept {
    if (text.empty() || text.size() > MAX_USER_NAME_BYTES ||
        text.front() == '-') {
        return false;
    }
    return std::ranges::all_of(text, [](char character) {
        const bool digit = character >= '0' && character <= '9';
        const bool lower = character >= 'a' && character <= 'z';
        const bool upper = character >= 'A' && character <= 'Z';
        const bool mark =
            character == '.' || character == '_' || character == '-';
        return digit || lower || upper || mark;
    });
}

bool is_token_text(std::string_view text, std::size_t max) noexcept {
    if (text.empty() || text.size() > max) {
        return false;
    }
    return std::ranges::all_of(text, [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte > FIRST_PRINTABLE && byte <= LAST_TOKEN;
    });
}

}  // namespace scada::confstore::detail
