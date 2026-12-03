#include "siphash.h"

#include <sys/random.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>

namespace scada::driver::detail {
namespace {

// The constants of the specification ("somepseudorandomlygeneratedbytes").
constexpr std::uint64_t INIT0 = 0x736F'6D65'7073'6575ULL;
constexpr std::uint64_t INIT1 = 0x646F'7261'6E64'6F6DULL;
constexpr std::uint64_t INIT2 = 0x6C79'6765'6E65'7261ULL;
constexpr std::uint64_t INIT3 = 0x7465'6462'7974'6573ULL;
// The 128-bit variant's tweaks.
constexpr std::uint64_t WIDE = 0xEE;
constexpr std::uint64_t SECOND_HALF = 0xDD;
constexpr std::size_t WORD = 8;
constexpr unsigned BYTE_BITS = 8;
constexpr unsigned LENGTH_SHIFT = 56;
constexpr std::uint64_t LOW_BYTE = 0xFF;
constexpr int C_ROUNDS = 2;
constexpr int D_ROUNDS = 4;

std::uint64_t load_le(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t word = 0;
    for (std::size_t index = bytes.size(); index > 0; --index) {
        word = (word << BYTE_BITS) | bytes[index - 1];
    }
    return word;
}

void store_le(std::uint64_t word, std::span<std::uint8_t> out) noexcept {
    for (std::uint8_t& byte : out) {
        byte = static_cast<std::uint8_t>(word & LOW_BYTE);
        word >>= BYTE_BITS;
    }
}

}  // namespace

Sip128::Sip128(const SipKey& key) noexcept
    : v0_(INIT0 ^ load_le(std::span(key).first<WORD>())),
      v1_(INIT1 ^ load_le(std::span(key).last<WORD>()) ^ WIDE),
      v2_(INIT2 ^ load_le(std::span(key).first<WORD>())),
      v3_(INIT3 ^ load_le(std::span(key).last<WORD>())) {}

void Sip128::round() noexcept {
    constexpr int R13 = 13;
    constexpr int R16 = 16;
    constexpr int R17 = 17;
    constexpr int R21 = 21;
    constexpr int R32 = 32;
    v0_ += v1_;
    v1_ = std::rotl(v1_, R13);
    v1_ ^= v0_;
    v0_ = std::rotl(v0_, R32);
    v2_ += v3_;
    v3_ = std::rotl(v3_, R16);
    v3_ ^= v2_;
    v0_ += v3_;
    v3_ = std::rotl(v3_, R21);
    v3_ ^= v0_;
    v2_ += v1_;
    v1_ = std::rotl(v1_, R17);
    v1_ ^= v2_;
    v2_ = std::rotl(v2_, R32);
}

void Sip128::compress(std::uint64_t word) noexcept {
    v3_ ^= word;
    for (int index = 0; index < C_ROUNDS; ++index) {
        round();
    }
    v0_ ^= word;
}

void Sip128::update(std::span<const std::uint8_t> data) noexcept {
    append(data);
}

void Sip128::update(std::span<const std::byte> data) noexcept {
    append(data);
}

template <class Byte>
void Sip128::append(std::span<const Byte> data) noexcept {
    const auto value = [](Byte byte) {
        return std::uint64_t{static_cast<std::uint8_t>(byte)};
    };
    // The tail of an incomplete word first, then whole words, then the new
    // tail: the reload digests feed many short pieces (PR 266, item 4).
    while (!data.empty() && length_ % WORD != 0) {
        const auto shift = static_cast<unsigned>((length_ % WORD) * BYTE_BITS);
        tail_ |= value(data.front()) << shift;
        ++length_;
        data = data.subspan(1);
        if (length_ % WORD == 0) {
            compress(tail_);
            tail_ = 0;
        }
    }
    while (data.size() >= WORD) {
        std::uint64_t word = 0;
        for (std::size_t index = WORD; index > 0; --index) {
            word = (word << BYTE_BITS) | value(data[index - 1]);
        }
        compress(word);
        length_ += WORD;
        data = data.subspan(WORD);
    }
    for (std::size_t index = 0; index < data.size(); ++index) {
        tail_ |= value(data[index]) << (index * BYTE_BITS);
    }
    length_ += data.size();
}

SipDigest Sip128::finish() noexcept {
    compress(tail_ | (length_ << LENGTH_SHIFT));
    v2_ ^= WIDE;
    for (int index = 0; index < D_ROUNDS; ++index) {
        round();
    }
    SipDigest out{};
    store_le(v0_ ^ v1_ ^ v2_ ^ v3_, std::span(out).first<WORD>());
    v1_ ^= SECOND_HALF;
    for (int index = 0; index < D_ROUNDS; ++index) {
        round();
    }
    store_le(v0_ ^ v1_ ^ v2_ ^ v3_, std::span(out).last<WORD>());
    return out;
}

namespace {

#ifdef GRND_INSECURE
// Never blocks, also before the pool is ready (Linux 5.6).
constexpr unsigned KEY_FLAGS = GRND_INSECURE;
#else
constexpr unsigned KEY_FLAGS = GRND_NONBLOCK;
#endif

ssize_t kernel_random(void* buffer, std::size_t length,
                      unsigned flags) noexcept {
    return ::getrandom(buffer, length, flags);
}

struct DrawnKey {
    SipKey key{};
    bool weak = false;
};

const DrawnKey& drawn_key() noexcept {
    // Drawn once, at the first compile, never changed (thread-safe static
    // initialisation): a process-wide resource.
    static const DrawnKey KEY = [] {
        DrawnKey drawn;
        drawn.key = draw_reload_key(&kernel_random, drawn.weak);
        return drawn;
    }();
    return KEY;
}

}  // namespace

SipKey draw_reload_key(RandomSource source, bool& weak) noexcept {
    SipKey key{};
    std::size_t done = 0;
    while (done < key.size()) {
        const ssize_t got = source(std::span(key).subspan(done).data(),
                                   key.size() - done, KEY_FLAGS);
        if (got > 0) {
            done += static_cast<std::size_t>(got);
        } else if (got == 0 || errno != EINTR) {
            break;
        }
    }
    weak = done < key.size();
    if (!weak) {
        return key;
    }
    // No random bytes now (early boot, or no getrandom): a key from the
    // clocks, the process id and a stack address, never a fixed one. The
    // digests still tell every change apart; only their resistance to a
    // file crafted against this one process is weaker (D-214).
    const std::array<std::uint64_t, 4> parts{
        static_cast<std::uint64_t>(
            std::chrono::system_clock::now().time_since_epoch().count()),
        static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count()),
        static_cast<std::uint64_t>(::getpid()),
        static_cast<std::uint64_t>(std::bit_cast<std::uintptr_t>(&key))};
    Sip128 mix(key);  // whatever bytes arrived, as the key
    for (const std::uint64_t part : parts) {
        std::array<std::uint8_t, WORD> bytes{};
        store_le(part, bytes);
        mix.update(bytes);
    }
    return mix.finish();
}

const SipKey& reload_digest_key() noexcept {
    return drawn_key().key;
}

bool reload_digest_key_weak() noexcept {
    return drawn_key().weak;
}

}  // namespace scada::driver::detail
