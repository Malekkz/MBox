// Where LargeAllocator puts a block at its threshold (D-240 amended, #485),
// observed rather than inferred from the size: every mmap and munmap of
// this program's code is counted (the linker wraps them, as D-240's
// alloc tests do), so a block is a mapping of its own exactly when
// allocate mapped one and deallocate unmapped one. Both sides are checked
// at the last size below the threshold and the first at or above it, so
// a `>` for `>=` (or the reverse) on either side fails. Runs in every
// build, the sanitizer builds too: only this program's own calls are
// wrapped, not the sanitizer runtime's or the C library's.

#include "scada/common/large_allocator.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

#include <sys/types.h>

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names for the wrapped functions
extern "C" {
void* __real_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
int __real_munmap(void* address, std::size_t length);
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
int __wrap_munmap(void* address, std::size_t length);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

namespace {

// The calls seen, and the length of the last of each. One thread only:
// the tests below run on gtest's.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): the wrapped functions must reach them
std::size_t mapped = 0;
std::size_t unmapped = 0;
std::size_t mapped_length = 0;
std::size_t unmapped_length = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

}  // namespace

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names for the wrapped functions
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset) {
    ++mapped;
    mapped_length = length;
    return __real_mmap(address, length, protection, flags, descriptor, offset);
}
int __wrap_munmap(void* address, std::size_t length) {
    ++unmapped;
    unmapped_length = length;
    return __real_munmap(address, length);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

namespace scada {
namespace {

constexpr std::size_t PAGE_ALIGN = 4096;  // every target's smallest page

bool page_aligned(const void* block) {
    return std::bit_cast<std::uintptr_t>(block) % PAGE_ALIGN == 0;
}

// What allocate and deallocate of one block did.
struct Placement {
    std::size_t maps = 0;
    std::size_t unmaps = 0;
    bool page_aligned = false;
};

// Allocates `count` objects of T, writes the last, frees them, and says
// what the allocator did on each side.
template <class T>
Placement placement_of(std::size_t count) {
    LargeAllocator<T> allocator;
    mapped = 0;
    unmapped = 0;
    T* const block = allocator.allocate(count);
    const Placement taken{
        .maps = mapped, .unmaps = 0, .page_aligned = page_aligned(block)};
    // Every byte of the block is usable, the last one too.
    std::span<T>(block, count).back() = T{};
    allocator.deallocate(block, count);
    return Placement{.maps = taken.maps,
                     .unmaps = unmapped,
                     .page_aligned = taken.page_aligned};
}

// The first count of T whose block is at least LARGE_BLOCK_BYTES.
template <class T>
constexpr std::size_t first_mapped_count() {
    return (LARGE_BLOCK_BYTES + sizeof(T) - 1) / sizeof(T);
}

// Expects `count` objects of T, under the threshold, from the heap.
template <class T>
void expect_from_the_heap(std::size_t count) {
    const Placement below = placement_of<T>(count);
    EXPECT_EQ(below.maps, 0U) << count * sizeof(T) << " B";
    EXPECT_EQ(below.unmaps, 0U) << count * sizeof(T) << " B";
}

// Expects `count` objects of T mapped and unmapped whole, page-aligned,
// with their exact length.
template <class T>
void expect_mapped(std::size_t count) {
    const Placement first = placement_of<T>(count);
    EXPECT_EQ(first.maps, 1U) << count * sizeof(T) << " B";
    EXPECT_EQ(first.unmaps, 1U) << count * sizeof(T) << " B";
    EXPECT_TRUE(first.page_aligned);
    EXPECT_EQ(mapped_length, count * sizeof(T));
    EXPECT_EQ(unmapped_length, count * sizeof(T));
}

// Expects the last count under the threshold from the heap and the first
// at or above it mapped.
template <class T>
void expect_boundary() {
    constexpr std::size_t FIRST = first_mapped_count<T>();
    expect_from_the_heap<T>(FIRST - 1);
    expect_mapped<T>(FIRST);
}

// A type whose size does not divide 64 KiB.
struct TwentyFour {
    std::uint64_t first = 0;
    std::uint64_t second = 0;
    std::uint64_t third = 0;
};
constexpr std::size_t TWENTY_FOUR_BYTES = 24;
static_assert(sizeof(TwentyFour) == TWENTY_FOUR_BYTES);
static_assert(LARGE_BLOCK_BYTES % sizeof(TwentyFour) != 0);

TEST(LargePlacement, BytesAreMappedFromExactlySixtyFourKiB) {
    static_assert(first_mapped_count<std::byte>() == LARGE_BLOCK_BYTES);
    expect_boundary<std::byte>();
}

TEST(LargePlacement, WordsAreMappedFromExactlySixtyFourKiB) {
    // 64 KiB - 8 B from the heap, 64 KiB mapped.
    static_assert(first_mapped_count<std::uint64_t>() * sizeof(std::uint64_t) ==
                  LARGE_BLOCK_BYTES);
    expect_boundary<std::uint64_t>();
}

TEST(LargePlacement,
     ATypeThatDoesNotDivideSixtyFourKiBIsMappedFromTheFirstCountPast) {
    // 2,730 of 24 B (65,520 B) from the heap, 2,731 (65,544 B) mapped.
    constexpr std::size_t FIRST_MAPPED = 2'731;
    static_assert(first_mapped_count<TwentyFour>() == FIRST_MAPPED);
    expect_boundary<TwentyFour>();
}

TEST(LargePlacement, ABlockOfTheOldBandIsMapped) {
    // 96 KiB: from the heap or a mapping of the C library's before (#485),
    // a mapping of LargeAllocator's own now.
    constexpr std::size_t BAND_BYTES = std::size_t{96} << 10U;
    const Placement band = placement_of<std::byte>(BAND_BYTES);
    EXPECT_EQ(band.maps, 1U);
    EXPECT_EQ(band.unmaps, 1U);
    EXPECT_TRUE(band.page_aligned);
}

// What a LargeString of capacity `capacity` took and gave back: it
// allocates capacity + 1 characters, the terminator's too.
Placement string_placement(std::size_t capacity) {
    mapped = 0;
    unmapped = 0;
    Placement seen;
    {
        LargeString text;
        text.reserve(capacity);
        seen.maps = mapped;
        seen.page_aligned = page_aligned(text.data());
        text.assign(capacity, 'x');
    }
    seen.unmaps = unmapped;
    return seen;
}

TEST(LargePlacement, AStringsBoundaryIsOneCharacterLower) {
    // A capacity of 64 KiB - 2 is 64 KiB - 1 bytes with the terminator:
    // from the heap. 64 KiB - 1 is 64 KiB: mapped.
    const Placement below = string_placement(LARGE_BLOCK_BYTES - 2);
    EXPECT_EQ(below.maps, 0U);
    EXPECT_EQ(below.unmaps, 0U);
    const Placement first = string_placement(LARGE_BLOCK_BYTES - 1);
    EXPECT_EQ(first.maps, 1U);
    EXPECT_EQ(first.unmaps, 1U);
    EXPECT_TRUE(first.page_aligned);
    EXPECT_EQ(mapped_length, LARGE_BLOCK_BYTES);
}

}  // namespace
}  // namespace scada
