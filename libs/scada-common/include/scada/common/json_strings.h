#ifndef SCADA_COMMON_JSON_STRINGS_H
#define SCADA_COMMON_JSON_STRINGS_H

// A strict reader and writer of a strings-only subset of JSON (RFC 8259),
// the form of the files `scada-conf` writes beside a configuration tree
// (configuration schemas contract 13.2, 13.3; decision D-191): the expanded
// files, and later `meta.json`, `apply.json` and the history.
//
// The subset: UTF-8 without a byte order mark; objects, arrays, strings and,
// where the caller allows it, `null`; no numbers, `true` or `false`; no
// duplicate key in an object; the escapes of RFC 8259 and no others; no
// U+0000 in a string, escaped or not; whitespace (space, tab, LF, CR) only
// between tokens. Anything else is refused. The input is untrusted: every
// limit is checked before the work it bounds, and the reader keeps no more
// than one string and the keys of the objects it is in.

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace scada::json {

// What `Reader::next` found.
enum class Token : std::uint8_t {
    BEGIN_OBJECT,
    END_OBJECT,
    BEGIN_ARRAY,
    END_ARRAY,
    KEY,     // a member's name; `Reader::text` holds it
    STRING,  // a string value; `Reader::text` holds it
    NULL_VALUE,
    END,  // the one value and its trailing whitespace are read
};

// The defaults of ReaderLimits: 1 MiB, 32 levels, 64 KiB, 64 bytes, and
// 65,536 keys, the entries of one map (configuration schemas 1.3).
inline constexpr std::size_t DEFAULT_MAX_BYTES = std::size_t{1} << 20U;
inline constexpr std::size_t DEFAULT_MAX_DEPTH = 32;
inline constexpr std::size_t DEFAULT_MAX_STRING_BYTES = std::size_t{64} << 10U;
inline constexpr std::size_t DEFAULT_MAX_KEY_BYTES = 64;
inline constexpr std::size_t DEFAULT_MAX_KEYS = 65'536;

struct ReaderLimits {
    // The whole input, checked before anything is read.
    std::size_t bytes = DEFAULT_MAX_BYTES;
    // Objects and arrays open at once.
    std::size_t depth = DEFAULT_MAX_DEPTH;
    // A string value and a key, unescaped, in bytes.
    std::size_t string_bytes = DEFAULT_MAX_STRING_BYTES;
    std::size_t key_bytes = DEFAULT_MAX_KEY_BYTES;
    // The keys held for the duplicate check: those of every object open at
    // once, so of one object too. With `key_bytes` it bounds the reader's
    // memory, whatever the nesting (the review of #221, S2).
    std::size_t keys = DEFAULT_MAX_KEYS;
    // `null` is a value; otherwise it is refused.
    bool allow_null = false;
};

// Reads one JSON value from `input`, a token at a time. `input` is borrowed
// and must outlive the reader. The first refusal is returned by that call
// and by every later one; nothing after it is read.
//
// A reader is used from one thread; it is neither copied nor moved.
class Reader {
public:
    Reader(std::string_view input, const ReaderLimits& limits);
    Reader(const Reader&) = delete;
    Reader(Reader&&) = delete;
    Reader& operator=(const Reader&) = delete;
    Reader& operator=(Reader&&) = delete;
    ~Reader() = default;

    // The next token. DATA_CORRUPT for input outside the subset (with
    // `offset` at the byte that broke it), OUT_OF_RANGE for a limit passed.
    // END once the value is complete; END again after that.
    [[nodiscard]] Result<Token> next();

    // The unescaped text of the KEY or STRING `next` returned last; empty
    // for any other token. Valid until the next call of `next`.
    [[nodiscard]] std::string_view text() const noexcept { return text_; }

    // The byte offset of the token `next` returned last, or of the byte
    // where it refused the input.
    [[nodiscard]] std::size_t offset() const noexcept { return offset_; }

    // The objects and arrays open after the last token.
    [[nodiscard]] std::size_t depth() const noexcept { return stack_.size(); }

private:
    struct Frame {
        bool object = false;
        // In an object: a key was read and its value is next.
        bool after_key = false;
        // A member or item was read: `,` or the end comes next.
        bool after_value = false;
        std::set<std::string, std::less<>> keys;
    };

    Status fail(Status status, std::size_t position) noexcept;
    void skip_whitespace() noexcept;
    Result<Token> value();
    Result<Token> in_container();
    Result<Token> end_container();
    Status after_comma(char close);
    Result<Token> read_key();
    Status read_string(std::size_t limit);
    Status read_raw(bool escaped);
    Status read_escape(std::string& out);
    Status read_hex4(std::uint32_t& unit);
    void value_done() noexcept;

    std::string_view input_;
    ReaderLimits limits_;
    std::size_t at_ = 0;
    std::size_t offset_ = 0;
    std::vector<Frame> stack_;
    // A string with an escape is unescaped here; one without is a view of
    // the input.
    std::string buffer_;
    std::string_view text_;
    // The keys the open objects hold, together.
    std::size_t keys_held_ = 0;
    Status failed_;
    bool started_ = false;
    bool done_ = false;
};

// Writes a value in the same subset. Commas and the colon are its own. A
// misuse (a key outside an object or after a key, a key the object has, a
// value where a key is due, an end that does not match or right after a
// key) or text that is not UTF-8 or holds U+0000 makes every
// later call do nothing and `finish` fail with it.
//
// `lines`: a line break is written before each member or item of that
// object or array and before its end, so that a file reads a line per entry
// where it matters; otherwise none.
class Writer {
public:
    void begin_object(bool lines = false);
    void end_object();
    void begin_array(bool lines = false);
    void end_array();
    void key(std::string_view text);
    void string(std::string_view text);
    void null();

    // The bytes written so far.
    [[nodiscard]] std::size_t size() const noexcept { return out_.size(); }

    // Room for `bytes` of output, so that a writer whose caller stops before
    // that size never grows its buffer past it: growing doubles, and a text
    // just over a limit would hold twice the limit while it is copied.
    void reserve(std::size_t bytes) { out_.reserve(bytes); }

    // The document, ending in a line break, once exactly one value is
    // complete. INVALID_ARGUMENT for a misuse or bad text. The writer is
    // empty afterwards.
    [[nodiscard]] Result<std::string> finish();

private:
    struct Frame {
        bool object = false;
        bool after_key = false;
        bool first = true;
        bool lines = false;
        // The keys written, so that a duplicate is refused as the reader
        // refuses it.
        std::set<std::string, std::less<>> keys;
    };

    bool before_value();
    void fail(Status status) noexcept;
    void write_text(std::string_view text);
    void write_escape(char character);
    void end(bool object);

    std::string out_;
    std::vector<Frame> stack_;
    Status failed_;
    bool complete_ = false;
};

// True if `text` is valid UTF-8 (no overlong form, surrogate or code point
// above U+10FFFF) and holds no U+0000.
[[nodiscard]] bool valid_text(std::string_view text) noexcept;

}  // namespace scada::json

#endif  // SCADA_COMMON_JSON_STRINGS_H
