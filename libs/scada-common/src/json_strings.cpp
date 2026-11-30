#include "scada/common/json_strings.h"

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::json {

namespace {

constexpr Status NOT_JSON(StatusCode::DATA_CORRUPT,
                          "input is not in the strict JSON subset");
constexpr Status TOO_LARGE(StatusCode::OUT_OF_RANGE,
                           "input is larger than its limit");
constexpr Status TOO_DEEP(StatusCode::OUT_OF_RANGE,
                          "input is nested deeper than its limit");
constexpr Status STRING_TOO_LONG(StatusCode::OUT_OF_RANGE,
                                 "a string or key is longer than its limit");
constexpr Status DUPLICATE_KEY(StatusCode::DATA_CORRUPT,
                               "an object holds a key twice");
constexpr Status TOO_MANY_KEYS(StatusCode::OUT_OF_RANGE,
                               "the open objects hold more keys than the "
                               "limit");

constexpr std::string_view NULL_TEXT = "null";
constexpr std::size_t HEX4_DIGITS = 4;
constexpr unsigned NIBBLE_BITS = 4;
constexpr std::uint32_t NIBBLE_MASK = 0x0FU;
constexpr std::string_view HEX_DIGITS = "0123456789abcdef";
// The first byte that a string may hold raw (RFC 8259: U+0000 to U+001F
// are escaped).
constexpr std::uint8_t FIRST_RAW_BYTE = 0x20U;
// The first lead byte of a sequence of two or more bytes.
constexpr std::uint8_t UTF8_FIRST_MULTIBYTE = 0x80U;

// UTF-16 surrogates, for `\u` escapes.
constexpr std::uint32_t HIGH_SURROGATE_FIRST = 0xD800U;
constexpr std::uint32_t HIGH_SURROGATE_LAST = 0xDBFFU;
constexpr std::uint32_t LOW_SURROGATE_FIRST = 0xDC00U;
constexpr std::uint32_t LOW_SURROGATE_LAST = 0xDFFFU;
constexpr std::uint32_t SUPPLEMENTARY_FIRST = 0x10000U;
constexpr unsigned SURROGATE_BITS = 10;

// UTF-8 (RFC 3629). A continuation byte is 10xxxxxx and carries 6 bits.
constexpr std::uint8_t CONTINUATION_MASK = 0xC0U;
constexpr std::uint8_t CONTINUATION_TAG = 0x80U;
constexpr std::uint32_t CONTINUATION_BITS_MASK = 0x3FU;
constexpr unsigned CONTINUATION_BITS = 6;

// The well-formed sequences of RFC 3629, table 3-7: a range of lead
// bytes, the length, and the range of the second byte (the others are any
// continuation byte). U+0000 is not among them: the subset refuses it.
struct Utf8Form {
    std::uint8_t lead_first;
    std::uint8_t lead_last;
    std::size_t length;
    std::uint8_t second_first;
    std::uint8_t second_last;
};
constexpr std::array<Utf8Form, 9> UTF8_FORMS{{
    {0x01U, 0x7FU, 1, 0x00U, 0x00U},
    {0xC2U, 0xDFU, 2, 0x80U, 0xBFU},
    {0xE0U, 0xE0U, 3, 0xA0U, 0xBFU},  // no overlong form
    {0xE1U, 0xECU, 3, 0x80U, 0xBFU},
    {0xEDU, 0xEDU, 3, 0x80U, 0x9FU},  // no surrogate
    {0xEEU, 0xEFU, 3, 0x80U, 0xBFU},
    {0xF0U, 0xF0U, 4, 0x90U, 0xBFU},  // no overlong form
    {0xF1U, 0xF3U, 4, 0x80U, 0xBFU},
    {0xF4U, 0xF4U, 4, 0x80U, 0x8FU},  // nothing above U+10FFFF
}};

// The lead byte's marks and the largest code point of each length.
struct Utf8Length {
    std::uint32_t last_code_point;
    std::uint8_t lead_mark;
};
constexpr std::array<Utf8Length, 4> UTF8_LENGTHS{{
    {0x7FU, 0x00U},
    {0x7FFU, 0xC0U},
    {0xFFFFU, 0xE0U},
    {0x10FFFFU, 0xF0U},
}};

[[nodiscard]] std::uint8_t byte_at(std::string_view text,
                                   std::size_t position) noexcept {
    return static_cast<std::uint8_t>(text[position]);
}

[[nodiscard]] bool is_continuation(std::uint8_t byte) noexcept {
    return (byte & CONTINUATION_MASK) == CONTINUATION_TAG;
}

// The length of the UTF-8 sequence at `position` of `text` if it is a
// well-formed one other than U+0000; 0 otherwise.
[[nodiscard]] std::size_t utf8_length(std::string_view text,
                                      std::size_t position) noexcept {
    const std::uint8_t lead = byte_at(text, position);
    const std::size_t left = text.size() - position;
    for (const Utf8Form& form : UTF8_FORMS) {
        if (lead < form.lead_first || lead > form.lead_last) {
            continue;
        }
        if (form.length == 1) {
            return 1;
        }
        if (left < form.length) {
            return 0;
        }
        const std::uint8_t second = byte_at(text, position + 1);
        if (second < form.second_first || second > form.second_last) {
            return 0;
        }
        for (std::size_t i = 2; i < form.length; ++i) {
            if (!is_continuation(byte_at(text, position + i))) {
                return 0;
            }
        }
        return form.length;
    }
    return 0;
}

void append_utf8(std::string& out, std::uint32_t code_point) {
    std::size_t length = 1;
    while (code_point > UTF8_LENGTHS.at(length - 1).last_code_point) {
        ++length;
    }
    const auto byte = [](std::uint32_t value) {
        return static_cast<char>(static_cast<std::uint8_t>(value));
    };
    const unsigned shift_first =
        CONTINUATION_BITS * static_cast<unsigned>(length - 1);
    out.push_back(byte(UTF8_LENGTHS.at(length - 1).lead_mark |
                       (code_point >> shift_first)));
    for (std::size_t i = length - 1; i > 0; --i) {
        const unsigned shift = CONTINUATION_BITS * static_cast<unsigned>(i - 1);
        out.push_back(byte(CONTINUATION_TAG |
                           ((code_point >> shift) & CONTINUATION_BITS_MASK)));
    }
}

[[nodiscard]] bool is_whitespace(char character) noexcept {
    return character == ' ' || character == '\t' || character == '\n' ||
           character == '\r';
}

// The value of a hexadecimal digit, either case; nothing for another
// character.
[[nodiscard]] std::optional<std::uint32_t> hex_value(char character) noexcept {
    const char lower = (character >= 'A' && character <= 'F')
                           ? static_cast<char>(character - 'A' + 'a')
                           : character;
    const std::size_t index = HEX_DIGITS.find(lower);
    if (index == std::string_view::npos) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(index);
}

}  // namespace

bool valid_text(std::string_view text) noexcept {
    std::size_t position = 0;
    while (position < text.size()) {
        // Most text is ASCII: a byte from 0x01 to 0x7F is a whole character.
        const std::uint8_t lead = byte_at(text, position);
        if (lead != 0 && lead < UTF8_FIRST_MULTIBYTE) {
            ++position;
            continue;
        }
        const std::size_t length = utf8_length(text, position);
        if (length == 0) {
            return false;
        }
        position += length;
    }
    return true;
}

// ---------------------------------------------------------------- Reader

Reader::Reader(std::string_view input, const ReaderLimits& limits)
    : input_(input), limits_(limits) {}

Status Reader::fail(Status status, std::size_t position) noexcept {
    failed_ = status;
    offset_ = position;
    text_ = {};
    return status;
}

void Reader::skip_whitespace() noexcept {
    while (at_ < input_.size() && is_whitespace(input_[at_])) {
        ++at_;
    }
}

void Reader::value_done() noexcept {
    if (stack_.empty()) {
        done_ = true;
        return;
    }
    Frame& frame = stack_.back();
    frame.after_key = false;
    frame.after_value = true;
}

Status Reader::read_hex4(std::uint32_t& unit) {
    if (input_.size() - at_ < HEX4_DIGITS) {
        return fail(NOT_JSON, at_);
    }
    unit = 0;
    for (std::size_t i = 0; i < HEX4_DIGITS; ++i) {
        const std::optional<std::uint32_t> digit = hex_value(input_[at_ + i]);
        if (!digit) {
            return fail(NOT_JSON, at_ + i);
        }
        unit = (unit << NIBBLE_BITS) | *digit;
    }
    at_ += HEX4_DIGITS;
    return {};
}

// After the backslash.
Status Reader::read_escape(std::string& out) {
    if (at_ >= input_.size()) {
        return fail(NOT_JSON, at_);
    }
    const char escape = input_[at_];
    ++at_;
    switch (escape) {
        case '"':
            out.push_back('"');
            return {};
        case '\\':
            out.push_back('\\');
            return {};
        case '/':
            out.push_back('/');
            return {};
        case 'b':
            out.push_back('\b');
            return {};
        case 'f':
            out.push_back('\f');
            return {};
        case 'n':
            out.push_back('\n');
            return {};
        case 'r':
            out.push_back('\r');
            return {};
        case 't':
            out.push_back('\t');
            return {};
        case 'u':
            break;
        default:
            return fail(NOT_JSON, at_ - 1);
    }
    const std::size_t start = at_ - 2;
    std::uint32_t unit = 0;
    if (const Status status = read_hex4(unit); !status.ok()) {
        return status;
    }
    std::uint32_t code_point = unit;
    if (unit >= LOW_SURROGATE_FIRST && unit <= LOW_SURROGATE_LAST) {
        return fail(NOT_JSON, start);  // a low surrogate alone
    }
    if (unit >= HIGH_SURROGATE_FIRST && unit <= HIGH_SURROGATE_LAST) {
        if (input_.size() - at_ < 2 || input_[at_] != '\\' ||
            input_[at_ + 1] != 'u') {
            return fail(NOT_JSON, start);  // a high surrogate alone
        }
        at_ += 2;
        std::uint32_t low = 0;
        if (const Status status = read_hex4(low); !status.ok()) {
            return status;
        }
        if (low < LOW_SURROGATE_FIRST || low > LOW_SURROGATE_LAST) {
            return fail(NOT_JSON, start);
        }
        code_point = SUPPLEMENTARY_FIRST +
                     ((unit - HIGH_SURROGATE_FIRST) << SURROGATE_BITS) +
                     (low - LOW_SURROGATE_FIRST);
    }
    if (code_point == 0) {
        return fail(NOT_JSON, start);
    }
    append_utf8(out, code_point);
    return {};
}

// One raw character of a string at `at_`, copied to `buffer_` once the
// string has had an escape.
Status Reader::read_raw(bool escaped) {
    if (static_cast<std::uint8_t>(input_[at_]) < FIRST_RAW_BYTE) {
        return fail(NOT_JSON, at_);  // a raw control character
    }
    const std::size_t length = utf8_length(input_, at_);
    if (length == 0) {
        return fail(NOT_JSON, at_);
    }
    if (escaped) {
        buffer_.append(input_.substr(at_, length));
    }
    at_ += length;
    return {};
}

// At the opening quote. The text goes to `text_`.
Status Reader::read_string(std::size_t limit) {
    ++at_;
    const std::size_t first = at_;
    bool escaped = false;
    buffer_.clear();
    while (true) {
        if (at_ >= input_.size()) {
            return fail(NOT_JSON, at_);
        }
        const char next_char = input_[at_];
        if (next_char == '"') {
            break;
        }
        Status status;
        if (next_char == '\\') {
            if (!escaped) {
                buffer_.assign(input_.substr(first, at_ - first));
                escaped = true;
            }
            ++at_;
            status = read_escape(buffer_);
        } else {
            status = read_raw(escaped);
        }
        if (!status.ok()) {
            return status;
        }
        if ((escaped ? buffer_.size() : at_ - first) > limit) {
            return fail(STRING_TOO_LONG, first - 1);
        }
    }
    text_ =
        escaped ? std::string_view(buffer_) : input_.substr(first, at_ - first);
    ++at_;  // the closing quote
    return {};
}

Result<Token> Reader::value() {
    const char first = input_[at_];
    if (first == '{' || first == '[') {
        if (stack_.size() >= limits_.depth) {
            return fail(TOO_DEEP, at_);
        }
        ++at_;
        stack_.push_back(Frame{.object = first == '{',
                               .after_key = false,
                               .after_value = false,
                               .keys = {}});
        return first == '{' ? Token::BEGIN_OBJECT : Token::BEGIN_ARRAY;
    }
    if (first == '"') {
        if (const Status status = read_string(limits_.string_bytes);
            !status.ok()) {
            return status;
        }
        value_done();
        return Token::STRING;
    }
    if (limits_.allow_null &&
        input_.substr(at_, NULL_TEXT.size()) == NULL_TEXT) {
        at_ += NULL_TEXT.size();
        value_done();
        return Token::NULL_VALUE;
    }
    return fail(NOT_JSON, at_);
}

Result<Token> Reader::end_container() {
    ++at_;
    const bool object = stack_.back().object;
    keys_held_ -= stack_.back().keys.size();
    stack_.pop_back();
    value_done();
    return object ? Token::END_OBJECT : Token::END_ARRAY;
}

// After an entry: its comma, and what follows it, which is not the end.
Status Reader::after_comma(char close) {
    if (input_[at_] != ',') {
        return fail(NOT_JSON, at_);
    }
    ++at_;
    stack_.back().after_value = false;
    skip_whitespace();
    offset_ = at_;
    if (at_ >= input_.size() || input_[at_] == close) {
        return fail(NOT_JSON, at_);  // cut short, or a trailing comma
    }
    return {};
}

Result<Token> Reader::read_key() {
    Frame& frame = stack_.back();
    if (input_[at_] != '"') {
        return fail(NOT_JSON, at_);
    }
    if (const Status status = read_string(limits_.key_bytes); !status.ok()) {
        return status;
    }
    skip_whitespace();
    if (at_ >= input_.size() || input_[at_] != ':') {
        return fail(NOT_JSON, at_);
    }
    ++at_;
    if (frame.keys.contains(text_)) {
        return fail(DUPLICATE_KEY, offset_);
    }
    if (keys_held_ >= limits_.keys) {
        return fail(TOO_MANY_KEYS, offset_);
    }
    frame.keys.emplace(text_);
    ++keys_held_;
    frame.after_key = true;
    return Token::KEY;
}

Result<Token> Reader::in_container() {
    const Frame& frame = stack_.back();
    const char close = frame.object ? '}' : ']';
    if (input_[at_] == close && !frame.after_key) {
        return end_container();
    }
    if (frame.after_value) {
        if (const Status status = after_comma(close); !status.ok()) {
            return status;
        }
    }
    if (frame.object && !frame.after_key) {
        return read_key();
    }
    skip_whitespace();
    offset_ = at_;
    if (at_ >= input_.size()) {
        return fail(NOT_JSON, at_);
    }
    return value();
}

Result<Token> Reader::next() {
    if (!failed_.ok()) {
        return failed_;
    }
    text_ = {};
    if (!started_) {
        started_ = true;
        if (input_.size() > limits_.bytes) {
            return fail(TOO_LARGE, 0);
        }
    }
    skip_whitespace();
    offset_ = at_;
    if (done_) {
        if (at_ != input_.size()) {
            return fail(NOT_JSON, at_);
        }
        return Token::END;
    }
    if (at_ >= input_.size()) {
        return fail(NOT_JSON, at_);  // cut short
    }
    return stack_.empty() ? value() : in_container();
}

// ---------------------------------------------------------------- Writer

namespace {

constexpr Status WRITER_MISUSE(StatusCode::INVALID_ARGUMENT,
                               "the JSON writer was used out of order");
constexpr Status WRITER_TEXT(StatusCode::INVALID_ARGUMENT,
                             "text to write is not UTF-8 or holds U+0000");

}  // namespace

void Writer::fail(Status status) noexcept {
    if (failed_.ok()) {
        failed_ = status;
    }
}

// Writes what comes before a value or key: a comma, a line break. False if
// a value may not stand here.
bool Writer::before_value() {
    if (!failed_.ok()) {
        return false;
    }
    if (stack_.empty()) {
        if (complete_) {
            fail(WRITER_MISUSE);
            return false;
        }
        return true;
    }
    Frame& frame = stack_.back();
    if (frame.object) {
        if (!frame.after_key) {
            fail(WRITER_MISUSE);
            return false;
        }
        frame.after_key = false;
        return true;
    }
    if (!frame.first) {
        out_.push_back(',');
    }
    frame.first = false;
    if (frame.lines) {
        out_.push_back('\n');
    }
    return true;
}

// Writes the escape of `character`, one that write_text cannot copy.
void Writer::write_escape(char character) {
    switch (character) {
        case '"':
            out_.append("\\\"");
            break;
        case '\\':
            out_.append("\\\\");
            break;
        case '\b':
            out_.append("\\b");
            break;
        case '\f':
            out_.append("\\f");
            break;
        case '\n':
            out_.append("\\n");
            break;
        case '\r':
            out_.append("\\r");
            break;
        case '\t':
            out_.append("\\t");
            break;
        default: {
            const auto byte = static_cast<std::uint8_t>(character);
            out_.append("\\u00");
            out_.push_back(HEX_DIGITS.at(byte >> NIBBLE_BITS));
            out_.push_back(HEX_DIGITS.at(byte & NIBBLE_MASK));
        }
    }
}

void Writer::write_text(std::string_view text) {
    // One pass: the bytes that need no escape are copied a run index a time,
    // a multi-byte sequence is checked where it starts, and text outside
    // the subset (U+0000, ill-formed UTF-8) leaves nothing written.
    const std::size_t start = out_.size();
    out_.push_back('"');
    std::size_t run = 0;
    std::size_t index = 0;
    while (index < text.size()) {
        const char character = text[index];
        const auto byte = static_cast<std::uint8_t>(character);
        if (byte >= UTF8_FIRST_MULTIBYTE) {
            const std::size_t length = utf8_length(text, index);
            if (length == 0) {
                out_.resize(start);
                fail(WRITER_TEXT);
                return;
            }
            index += length;
            continue;
        }
        if (byte >= FIRST_RAW_BYTE && character != '"' && character != '\\') {
            ++index;
            continue;
        }
        if (byte == 0) {
            out_.resize(start);
            fail(WRITER_TEXT);
            return;
        }
        out_.append(text.substr(run, index - run));
        write_escape(character);
        ++index;
        run = index;
    }
    out_.append(text.substr(run));
    out_.push_back('"');
}

void Writer::begin_object(bool lines) {
    if (!before_value()) {
        return;
    }
    out_.push_back('{');
    stack_.push_back(Frame{.object = true,
                           .after_key = false,
                           .first = true,
                           .lines = lines,
                           .keys = {}});
}

void Writer::begin_array(bool lines) {
    if (!before_value()) {
        return;
    }
    out_.push_back('[');
    stack_.push_back(Frame{.object = false,
                           .after_key = false,
                           .first = true,
                           .lines = lines,
                           .keys = {}});
}

void Writer::end(bool object) {
    if (!failed_.ok()) {
        return;
    }
    if (stack_.empty() || stack_.back().object != object ||
        stack_.back().after_key) {
        fail(WRITER_MISUSE);
        return;
    }
    const bool lines = stack_.back().lines && !stack_.back().first;
    stack_.pop_back();
    if (lines) {
        out_.push_back('\n');
    }
    out_.push_back(object ? '}' : ']');
    complete_ = stack_.empty();
}

void Writer::end_object() {
    end(true);
}

void Writer::end_array() {
    end(false);
}

void Writer::key(std::string_view text) {
    if (!failed_.ok()) {
        return;
    }
    if (stack_.empty() || !stack_.back().object || stack_.back().after_key ||
        stack_.back().keys.contains(text)) {
        fail(WRITER_MISUSE);
        return;
    }
    // A refused text leaves the output as it was, separator included.
    const std::size_t start = out_.size();
    Frame& frame = stack_.back();
    if (!frame.first) {
        out_.push_back(',');
    }
    if (frame.lines) {
        out_.push_back('\n');
    }
    write_text(text);
    if (!failed_.ok()) {
        out_.resize(start);
        return;
    }
    frame.keys.emplace(text);
    frame.first = false;
    out_.push_back(':');
    frame.after_key = true;
}

void Writer::string(std::string_view text) {
    // A refused text leaves the output as it was, separator included.
    const std::size_t start = out_.size();
    if (!before_value()) {
        return;
    }
    write_text(text);
    if (!failed_.ok()) {
        out_.resize(start);
        return;
    }
    complete_ = stack_.empty();
}

void Writer::null() {
    if (!before_value()) {
        return;
    }
    out_.append("null");
    complete_ = stack_.empty();
}

Result<std::string> Writer::finish() {
    if (!failed_.ok()) {
        return failed_;
    }
    if (!complete_ || !stack_.empty()) {
        return WRITER_MISUSE;
    }
    out_.push_back('\n');
    std::string out = std::move(out_);
    out_.clear();
    complete_ = false;
    return out;
}

}  // namespace scada::json
