// Fuzz target of the strict JSON reader (json_strings.h): any input is read
// to its end or its first refusal within the limits; a document it accepts,
// written again by the writer, is read back to the same tokens.

#include "scada/common/json_strings.h"
#include "scada/common/panic.h"
#include "scada/common/result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::size_t MAX_INPUT = std::size_t{64} << 10U;
// Small limits, so that the fuzzer reaches each of them.
constexpr std::size_t MAX_DEPTH = 16;
constexpr std::size_t MAX_STRING = 256;
constexpr std::size_t MAX_KEY = 32;
// An escape takes at most six bytes for one: \u0001.
constexpr std::size_t ESCAPE_GROWTH = 6;

struct Item {
    scada::json::Token token = scada::json::Token::END;
    std::string text;
};

// The tokens of `input`, or nothing if it is refused.
bool read_all(std::string_view input, std::size_t bytes,
              std::vector<Item>& items) {
    scada::json::ReaderLimits limits;
    limits.bytes = bytes;
    limits.depth = MAX_DEPTH;
    limits.string_bytes = MAX_STRING;
    limits.key_bytes = MAX_KEY;
    limits.allow_null = true;
    scada::json::Reader reader(input, limits);
    for (std::size_t guard = 0; guard <= input.size() + 1; ++guard) {
        const scada::Result<scada::json::Token> token = reader.next();
        if (!token.ok()) {
            return false;
        }
        items.push_back(Item{token.value(), std::string(reader.text())});
        if (token.value() == scada::json::Token::END) {
            return true;
        }
    }
    // Each token takes at least one byte: the reader cannot loop.
    scada::panic("json reader did not end");
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    // libFuzzer hands over bytes; the reader takes the same bytes as text.
    const std::span<const std::uint8_t> bytes(data, size);
    std::string input;
    input.reserve(bytes.size());
    for (const std::uint8_t byte : bytes) {
        input.push_back(static_cast<char>(byte));
    }
    std::vector<Item> items;
    if (!read_all(input, MAX_INPUT, items)) {
        return 0;
    }
    scada::json::Writer writer;
    for (const Item& item : items) {
        switch (item.token) {
            case scada::json::Token::BEGIN_OBJECT:
                writer.begin_object();
                break;
            case scada::json::Token::END_OBJECT:
                writer.end_object();
                break;
            case scada::json::Token::BEGIN_ARRAY:
                writer.begin_array();
                break;
            case scada::json::Token::END_ARRAY:
                writer.end_array();
                break;
            case scada::json::Token::KEY:
                writer.key(item.text);
                break;
            case scada::json::Token::STRING:
                writer.string(item.text);
                break;
            case scada::json::Token::NULL_VALUE:
                writer.null();
                break;
            case scada::json::Token::END:
                break;
        }
    }
    const scada::Result<std::string> written = writer.finish();
    if (!written.ok()) {
        scada::panic("json writer refused what the reader accepted");
    }
    std::vector<Item> again;
    if (!read_all(written.value(), ESCAPE_GROWTH * MAX_INPUT + 1, again) ||
        again.size() != items.size()) {
        scada::panic("json round trip changed the tokens");
    }
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (again[i].token != items[i].token ||
            again[i].text != items[i].text) {
            scada::panic("json round trip changed a token");
        }
    }
    return 0;
}
