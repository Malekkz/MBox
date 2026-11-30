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
constexpr std::size_t BLOCK_BYTES = 4096;
constexpr unsigned NIBBLE_BITS = 4;
constexpr std::uint8_t NIBBLE_MASK = 0x0FU;

class Encoder {
public:
    void u32(std::uint32_t value) noexcept { little_endian(value, U32_BYTES); }
    void u64(std::uint64_t value) noexcept { little_endian(value, U64_BYTES); }
    // Copies the text through a block, as a char is not a byte type the
    // hash takes; a file of the tree is at most 8 MiB.
    void bytes(std::string_view text) noexcept {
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
    void text(std::string_view text) noexcept {
        // Stage 1 bounds a path far below 4 GiB (1.3).
        u32(static_cast<std::uint32_t>(text.size()));
        bytes(text);
    }
    [[nodiscard]] Sha256Digest finish() noexcept { return sha_.finish(); }

private:
    void little_endian(std::uint64_t value, std::size_t count) noexcept {
        std::array<std::uint8_t, U64_BYTES> out{};
        for (std::size_t i = 0; i < count; ++i) {
            out.at(i) = static_cast<std::uint8_t>(value >> (BYTE_BITS * i));
        }
        sha_.update(std::span<const std::uint8_t>(out).first(count));
    }

    Sha256 sha_;
    std::array<std::uint8_t, BLOCK_BYTES> block_{};
};

}  // namespace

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
    Encoder encoder;
    encoder.text(TREE_TAG);
    encoder.u32(ENCODING_VERSION);
    for (const TreeFile* file : files) {
        encoder.text(file->path);
        encoder.u64(file->content.size());
        encoder.bytes(file->content);
    }
    return encoder.finish();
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
