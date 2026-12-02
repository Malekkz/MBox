// The streaming digest of `config_id` (configuration schemas 12.8;
// decision D-210 moved it here from libscada-conf).

#include "scada/common/config_id_stream.h"

#include "scada/common/sha256.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace scada {

namespace {

constexpr std::string_view TREE_TAG = "scada-config-tree";
constexpr std::uint32_t ENCODING_VERSION = 1;
constexpr std::size_t U32_BYTES = 4;
constexpr std::size_t U64_BYTES = 8;
constexpr unsigned BYTE_BITS = 8;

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

}  // namespace scada
