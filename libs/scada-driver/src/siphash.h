#ifndef SCADA_DRIVER_SRC_SIPHASH_H
#define SCADA_DRIVER_SRC_SIPHASH_H

// SipHash-2-4 with a 128-bit result (Aumasson and Bernstein, 2012; the
// reference implementation's `siphash` with `outlen` 16), streaming. A
// keyed hash: without the key, two inputs of the same result cannot be
// crafted, which is what the reload's digests need of it (D-214; the
// committee's S2 on PR 266), at several times the speed of SHA-256.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace scada::driver::detail {

inline constexpr std::size_t SIP_KEY_BYTES = 16;
inline constexpr std::size_t SIP_OUT_BYTES = 16;
using SipKey = std::array<std::uint8_t, SIP_KEY_BYTES>;
using SipDigest = std::array<std::uint8_t, SIP_OUT_BYTES>;

class Sip128 {
public:
    explicit Sip128(const SipKey& key) noexcept;

    // Appends `data` to the message.
    void update(std::span<const std::uint8_t> data) noexcept;
    void update(std::span<const std::byte> data) noexcept;

    // The result of everything appended. The object must not be used
    // again afterwards.
    [[nodiscard]] SipDigest finish() noexcept;

private:
    template <class Byte>
    void append(std::span<const Byte> data) noexcept;
    void compress(std::uint64_t word) noexcept;
    void round() noexcept;

    std::uint64_t v0_;
    std::uint64_t v1_;
    std::uint64_t v2_;
    std::uint64_t v3_;
    std::uint64_t tail_ = 0;  // the bytes of an incomplete word, low first
    std::uint64_t length_ = 0;
};

// The key of this process's reload digests, drawn once from the kernel's
// random source: a process-wide resource, never changed after it is drawn.
// Digests are compared only within one process (an old configuration's
// with a new one's), so no two processes need the same key.
[[nodiscard]] const SipKey& reload_digest_key() noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SIPHASH_H
