// SipHash-2-4 with a 128-bit result against the reference implementation's
// vectors (`vectors_sip128` of github.com/veorq/SipHash, vectors.h): key
// 00 01 .. 0f, message i the bytes 00 01 .. i-1; fed whole and byte by
// byte, so that the tail of an incomplete word is tested.

#include "../src/siphash.h"

#include <gtest/gtest.h>

#include <sys/types.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace scada::driver::detail {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the reference vectors

SipKey reference_key() {
    SipKey key{};
    for (std::size_t index = 0; index < key.size(); ++index) {
        key.at(index) = static_cast<std::uint8_t>(index);
    }
    return key;
}

SipDigest of(std::size_t length, bool bytewise) {
    std::vector<std::uint8_t> message(length);
    for (std::size_t index = 0; index < length; ++index) {
        message[index] = static_cast<std::uint8_t>(index);
    }
    Sip128 sip(reference_key());
    if (bytewise) {
        for (const std::uint8_t byte : message) {
            sip.update(std::span(&byte, 1));
        }
    } else {
        sip.update(message);
    }
    return sip.finish();
}

TEST(Sip128, MatchesTheReferenceVectors) {
    struct Case {
        std::size_t length;
        SipDigest expected;
    };
    const std::array<Case, 6> cases{{
        {0,
         {0xa3, 0x81, 0x7f, 0x04, 0xba, 0x25, 0xa8, 0xe6, 0x6d, 0xf6, 0x72,
          0x14, 0xc7, 0x55, 0x02, 0x93}},
        {1,
         {0xda, 0x87, 0xc1, 0xd8, 0x6b, 0x99, 0xaf, 0x44, 0x34, 0x76, 0x59,
          0x11, 0x9b, 0x22, 0xfc, 0x45}},
        {2,
         {0x81, 0x77, 0x22, 0x8d, 0xa4, 0xa4, 0x5d, 0xc7, 0xfc, 0xa3, 0x8b,
          0xde, 0xf6, 0x0a, 0xff, 0xe4}},
        {3,
         {0x9c, 0x70, 0xb6, 0x0c, 0x52, 0x67, 0xa9, 0x4e, 0x5f, 0x33, 0xb6,
          0xb0, 0x29, 0x85, 0xed, 0x51}},
        {15,
         {0x54, 0x93, 0xe9, 0x99, 0x33, 0xb0, 0xa8, 0x11, 0x7e, 0x08, 0xec,
          0x0f, 0x97, 0xcf, 0xc3, 0xd9}},
        {63,
         {0x51, 0x50, 0xd1, 0x77, 0x2f, 0x50, 0x83, 0x4a, 0x50, 0x3e, 0x06,
          0x9a, 0x97, 0x3f, 0xbd, 0x7c}},
    }};
    for (const Case& each : cases) {
        EXPECT_EQ(of(each.length, false), each.expected) << each.length;
        EXPECT_EQ(of(each.length, true), each.expected) << each.length;
    }
}

// The committee's delta on PR 266: a source that gives no bytes, or too
// few, makes a weak key mixed from clocks and the process id, never zero
// and never the same twice in a row.
ssize_t no_bytes(void* /*buffer*/, std::size_t /*length*/,
                 unsigned /*flags*/) noexcept {
    errno = EAGAIN;
    return -1;
}

ssize_t four_bytes(void* buffer, std::size_t length,
                   unsigned /*flags*/) noexcept {
    static bool given = false;
    if (given || length < 4) {
        errno = EAGAIN;
        return -1;
    }
    given = true;
    std::span(static_cast<std::uint8_t*>(buffer), 4)[0] = 0x5A;
    return 4;
}

ssize_t all_bytes(void* buffer, std::size_t length,
                  unsigned /*flags*/) noexcept {
    for (std::uint8_t& byte :
         std::span(static_cast<std::uint8_t*>(buffer), length)) {
        byte = 0xA5;
    }
    return static_cast<ssize_t>(length);
}

TEST(Sip128, AKeyWithoutRandomBytesIsWeakButNeverZero) {
    bool weak = false;
    const SipKey first = draw_reload_key(&no_bytes, weak);
    EXPECT_TRUE(weak);
    EXPECT_NE(first, SipKey{});
    const SipKey second = draw_reload_key(&no_bytes, weak);
    EXPECT_NE(first, second);  // the clocks moved
    const SipKey partly = draw_reload_key(&four_bytes, weak);
    EXPECT_TRUE(weak);
    EXPECT_NE(partly, SipKey{});
    const SipKey full = draw_reload_key(&all_bytes, weak);
    EXPECT_FALSE(weak);
    SipKey expected{};
    expected.fill(0xA5);
    EXPECT_EQ(full, expected);
}

TEST(Sip128, TheProcessKeyIsDrawnOnceAndKept) {
    const SipKey& first = reload_digest_key();
    EXPECT_EQ(&first, &reload_digest_key());
    EXPECT_NE(first, SipKey{});
    EXPECT_FALSE(reload_digest_key_weak());  // the kernel's source was there
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
