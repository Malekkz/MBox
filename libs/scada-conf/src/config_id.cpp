#include "scada/conf/config_id.h"

#include "scada/common/sha256.h"
#include "scada/conf/tree.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

namespace {

constexpr std::string_view TREE_TAG = "scada-config-tree";
constexpr std::uint32_t ENCODING_VERSION = 1;
constexpr std::size_t U32_BYTES = 4;
constexpr std::size_t U64_BYTES = 8;
constexpr unsigned BYTE_BITS = 8;
constexpr unsigned NIBBLE_BITS = 4;
constexpr std::uint8_t NIBBLE_MASK = 0x0FU;

}  // namespace

// Copies the text through a block, as a char is not a byte type the hash
// takes.
void ConfigIdStream::bytes(std::string_view text) noexcept {
    std::size_t used = 0;
    for (const char character : text) {
        block_.at(used) = static_cast<std::uint8_t>(character);
        if (++used == block_.size()) {
            sha_.update(block_);
            used = 0;
        }
    }
    sha_.update(std::span<const std::uint8_t>(block_).first(used));
}

void ConfigIdStream::little_endian(std::uint64_t value,
                                   std::size_t count) noexcept {
    std::array<std::uint8_t, U64_BYTES> out{};
    for (std::size_t i = 0; i < count; ++i) {
        out.at(i) = static_cast<std::uint8_t>(value >> (BYTE_BITS * i));
    }
    sha_.update(std::span<const std::uint8_t>(out).first(count));
}

ConfigIdStream::ConfigIdStream() noexcept {
    text(TREE_TAG);
    little_endian(ENCODING_VERSION, U32_BYTES);
}

void ConfigIdStream::begin_file(std::string_view path,
                                std::uint64_t length) noexcept {
    text(path);
    little_endian(length, U64_BYTES);
}

void ConfigIdStream::update(std::string_view content) noexcept {
    bytes(content);
}

Sha256Digest ConfigIdStream::finish() noexcept {
    return sha_.finish();
}

void ConfigIdStream::text(std::string_view value) noexcept {
    // Stage 1 bounds a path far below 4 GiB (1.3).
    little_endian(static_cast<std::uint32_t>(value.size()), U32_BYTES);
    bytes(value);
}

Sha256Digest config_id(const Tree& tree) {
    // The tree is sorted by path as scanned; sort again so that the id never
    // depends on how a caller built it.
    std::vector<const TreeFile*> files;
    files.reserve(tree.files.size());
    for (const TreeFile& file : tree.files) {
        files.push_back(&file);
    }
    std::ranges::sort(files, [](const TreeFile* lhs, const TreeFile* rhs) {
        return lhs->path < rhs->path;
    });
    ConfigIdStream stream;
    for (const TreeFile* file : files) {
        stream.begin_file(file->path, file->content.size());
        stream.update(file->content);
    }
    return stream.finish();
}

std::string hex_text(std::span<const std::uint8_t> bytes) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    std::string out;
    out.reserve(2 * bytes.size());
    for (const std::uint8_t byte : bytes) {
        out.push_back(DIGITS[byte >> NIBBLE_BITS]);
        out.push_back(DIGITS[byte & NIBBLE_MASK]);
    }
    return out;
}

}  // namespace scada::conf
