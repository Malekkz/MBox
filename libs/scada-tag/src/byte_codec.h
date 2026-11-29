#ifndef SCADA_TAG_BYTE_CODEC_H
#define SCADA_TAG_BYTE_CODEC_H

// Little-endian encoding and checked decoding of the files of the retain
// directory (docs/contracts/tag-database.md, section 12): the retain files
// and the alive file. Private to libscada-tag.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::tag::codec {

inline constexpr std::size_t BITS_PER_BYTE = 8;
inline constexpr std::uint64_t LOW_BYTE = 0xFFU;

// Appends `value` to `out`, little-endian.
template <typename Unsigned>
inline void put(std::vector<std::byte>& out, Unsigned value) {
    for (std::size_t i = 0; i < sizeof(Unsigned); ++i) {
        out.push_back(static_cast<std::byte>(
            (static_cast<std::uint64_t>(value) >> (i * BITS_PER_BYTE)) &
            LOW_BYTE));
    }
}

inline void put_text(std::vector<std::byte>& out, std::string_view text) {
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(character));
    }
}

inline void put_zeros(std::vector<std::byte>& out, std::size_t count) {
    out.insert(out.end(), count, std::byte{0});
}

// Reads integers little-endian; every read is checked against what is left.
class Reader {
public:
    explicit Reader(std::span<const std::byte> bytes) noexcept
        : bytes_(bytes) {}

    template <typename Unsigned>
    [[nodiscard]] bool get(Unsigned& value) noexcept {
        if (bytes_.size() - position_ < sizeof(Unsigned)) {
            return false;
        }
        std::uint64_t result = 0;
        for (std::size_t i = 0; i < sizeof(Unsigned); ++i) {
            result |= std::to_integer<std::uint64_t>(bytes_[position_ + i])
                      << (i * BITS_PER_BYTE);
        }
        position_ += sizeof(Unsigned);
        // In range: built from sizeof(Unsigned) bytes.
        value = static_cast<Unsigned>(result);
        return true;
    }

    [[nodiscard]] bool get_text(std::size_t length, std::string& text) {
        if (bytes_.size() - position_ < length) {
            return false;
        }
        text.clear();
        for (const std::byte byte : bytes_.subspan(position_, length)) {
            text.push_back(
                static_cast<char>(std::to_integer<unsigned char>(byte)));
        }
        position_ += length;
        return true;
    }

    // True if the next `count` bytes are there and all zero.
    [[nodiscard]] bool skip_zeros(std::size_t count) noexcept {
        if (bytes_.size() - position_ < count) {
            return false;
        }
        const auto part = bytes_.subspan(position_, count);
        position_ += count;
        return std::ranges::all_of(
            part, [](std::byte byte) { return byte == std::byte{0}; });
    }

    [[nodiscard]] std::size_t position() const noexcept { return position_; }

private:
    std::span<const std::byte> bytes_;
    std::size_t position_ = 0;
};

}  // namespace scada::tag::codec

#endif  // SCADA_TAG_BYTE_CODEC_H
