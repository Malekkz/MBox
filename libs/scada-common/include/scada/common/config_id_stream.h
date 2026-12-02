#ifndef SCADA_COMMON_CONFIG_ID_STREAM_H
#define SCADA_COMMON_CONFIG_ID_STREAM_H

// The streaming digest of `config_id`, the identity of a configuration tree
// that does not depend on the unit (configuration schemas contract 12.8;
// ruling O-6). It lives here, beside SHA-256, so that `libscada-conf`, which
// computes the id of a staged tree, and `libscada-confcommit`, which checks
// it again on the tree it commits (decision D-210), share one encoding;
// `libscada-confcommit` must not link the validator (D-190).

#include "scada/common/sha256.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace scada {

// SHA-256 of the text "scada-config-tree", the encoding version 1 (u32),
// then for each file in byte order of its path the path (text), its length
// (u64) and its bytes. Integers are little-endian; a text is its length
// (u32) and its bytes. The caller gives the files in byte order of their
// paths, and for each one `begin_file` then exactly `length` bytes through
// `update`; the stream does not check either. A path longer than 4 GiB
// cannot occur: stage 1 bounds it (1.3).
class ConfigIdStream {
public:
    ConfigIdStream() noexcept;

    // Starts the next file: its path and its length in bytes.
    void begin_file(std::string_view path, std::uint64_t length) noexcept;
    // More bytes of the current file.
    void update(std::string_view content) noexcept;
    // The id; the stream is not used after it.
    [[nodiscard]] Sha256Digest finish() noexcept;

private:
    static constexpr std::size_t BLOCK_BYTES = 4096;

    void text(std::string_view value) noexcept;
    void bytes(std::string_view text) noexcept;
    void little_endian(std::uint64_t value, std::size_t count) noexcept;

    Sha256 sha_;
    std::array<std::uint8_t, BLOCK_BYTES> block_{};
};

}  // namespace scada

#endif  // SCADA_COMMON_CONFIG_ID_STREAM_H
