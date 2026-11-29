#include "short_names.h"

#include "scada/common/sha256.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

namespace {

// The digest bytes whose hexadecimal digits end a shortened name.
constexpr std::size_t SUFFIX_DIGEST_BYTES = 4;

}  // namespace

std::string short_name(std::string_view kind, std::string_view name,
                       std::size_t n) {
    if (name.size() <= n) {
        return std::string(name);
    }
    std::vector<std::uint8_t> hashed;
    hashed.reserve(kind.size() + 1 + name.size());
    const auto put = [&hashed](std::string_view text) {
        for (const char character : text) {
            hashed.push_back(static_cast<std::uint8_t>(character));
        }
    };
    put(kind);
    put(":");
    put(name);
    const Sha256Digest digest = sha256(hashed);
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned NIBBLE_BITS = 4;
    constexpr unsigned NIBBLE_MASK = 0xF;
    const std::size_t kept =
        n > SHORT_SUFFIX_BYTES ? n - SHORT_SUFFIX_BYTES : 0;
    std::string result(name.substr(0, kept));
    result.push_back('-');
    for (std::size_t i = 0; i < SUFFIX_DIGEST_BYTES; ++i) {
        const std::uint8_t byte = digest.at(i);
        result.push_back(DIGITS.at(byte >> NIBBLE_BITS));
        result.push_back(DIGITS.at(byte & NIBBLE_MASK));
    }
    return result;
}

std::string channel_short_name(std::string_view channel) {
    return short_name("channel", channel, CHANNEL_SHORT_BYTES);
}

std::string task_short_name(std::string_view task) {
    return short_name("task", task, TASK_SHORT_BYTES);
}

}  // namespace scada::conf
