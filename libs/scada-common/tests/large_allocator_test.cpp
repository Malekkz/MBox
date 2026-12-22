// LargeAllocator (decision D-240, #294, #485): blocks of LARGE_BLOCK_BYTES or
// more are mappings of their own, smaller ones come from operator new, and a
// refusal is std::bad_alloc, never null.

#include "scada/common/large_allocator.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <new>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace scada {
namespace {

constexpr std::size_t PAGE_ALIGN = 4096;  // every target's smallest page
constexpr std::uint32_t MARK = 7;         // any value but the zero fill

bool page_aligned(const void* block) {
    return std::bit_cast<std::uintptr_t>(block) % PAGE_ALIGN == 0;
}

// True if allocate(count) throws std::bad_alloc.
bool refused(std::size_t count) {
    LargeAllocator<std::uint64_t> allocator;
    try {
        std::uint64_t* const block = allocator.allocate(count);
        allocator.deallocate(block, count);
        return false;
    } catch (const std::bad_alloc&) {
        return true;
    }
}

TEST(LargeAllocator, ALargeBlockIsAMappingAndASmallOneIsNot) {
    LargeAllocator<std::uint32_t> allocator;
    const std::size_t large = LARGE_BLOCK_BYTES / sizeof(std::uint32_t);
    const std::span<std::uint32_t> block(allocator.allocate(large), large);
    EXPECT_TRUE(page_aligned(block.data()));
    // A fresh mapping is zero-filled and every byte of it is usable.
    EXPECT_EQ(block.front(), 0U);
    EXPECT_EQ(block.back(), 0U);
    block.back() = MARK;
    allocator.deallocate(block.data(), block.size());

    const std::span<std::uint32_t> small(allocator.allocate(large - 1),
                                         large - 1);
    small.back() = MARK;
    EXPECT_EQ(small.back(), MARK);
    allocator.deallocate(small.data(), small.size());
}

// The threshold equals the drivers' deployed MALLOC_MMAP_THRESHOLD_ (D-263,
// D-240 amended): below it the C library keeps a block on its heap, at or
// above it LargeAllocator maps it, so no size is left between the two. Where
// each block goes at the threshold is observed in large_placement_test.cpp.
TEST(LargeAllocator, TheThresholdIsTheDriversMmapThreshold) {
    std::ifstream dropin(SCADA_DRIVER_ENVIRONMENT_DROPIN);
    ASSERT_TRUE(dropin.is_open());
    constexpr std::string_view KEY = "Environment=MALLOC_MMAP_THRESHOLD_=";
    std::string line;
    std::string value;
    while (std::getline(dropin, line)) {
        if (line.starts_with(KEY)) {
            value = line.substr(KEY.size());
        }
    }
    EXPECT_EQ(value, std::to_string(LARGE_BLOCK_BYTES));
}

TEST(LargeAllocator, AVectorKeepsItsValuesAcrossTheThresholdBothWays) {
    LargeVector<std::uint64_t> values;
    const std::size_t past = (2 * LARGE_BLOCK_BYTES) / sizeof(std::uint64_t);
    for (std::uint64_t i = 0; i < past; ++i) {
        values.push_back(i);
    }
    EXPECT_TRUE(page_aligned(values.data()));
    EXPECT_EQ(std::accumulate(values.begin(), values.end(), std::uint64_t{0}),
              past * (past - 1) / 2);
    values.resize(4);
    values.shrink_to_fit();  // back under the threshold: operator new
    EXPECT_EQ(values.size(), 4U);
    EXPECT_EQ(values[3], 3U);
}

TEST(LargeAllocator, AStringPastTheThresholdIsAMapping) {
    const LargeString text(LARGE_BLOCK_BYTES, 'x');
    EXPECT_TRUE(page_aligned(text.data()));
    EXPECT_EQ(text.back(), 'x');
    EXPECT_EQ(std::string_view(text).size(), LARGE_BLOCK_BYTES);
}

TEST(LargeAllocator, ARefusalIsBadAllocNeverNull) {
    // The count overflows the size in bytes.
    EXPECT_TRUE(refused(std::numeric_limits<std::size_t>::max() / 4));
    // A mapping no system grants: half the address space.
    EXPECT_TRUE(refused(std::numeric_limits<std::size_t>::max() / 16));
}

TEST(LargeAllocator, InstancesAreStatelessAndEqual) {
    static_assert(std::is_empty_v<LargeAllocator<int>>);
    static_assert(LargeAllocator<int>::is_always_equal::value);
    const LargeAllocator<int> one;
    const LargeAllocator<double> other(one);
    EXPECT_TRUE(one == other);
    // A block from one instance is freed by another.
    LargeAllocator<int> first;
    int* const block = first.allocate(LARGE_BLOCK_BYTES / sizeof(int));
    LargeAllocator<int> second;
    second.deallocate(block, LARGE_BLOCK_BYTES / sizeof(int));
}

// Whether a block of `count` from MappedAllocator is a page-aligned,
// zero-filled mapping whose last element is usable.
bool mapped_block_ok(std::size_t count) {
    MappedAllocator<int> allocator;
    const std::span<int> block(allocator.allocate(count), count);
    const bool aligned = page_aligned(block.data());
    const bool zeroed = block.front() == 0;
    block.back() = static_cast<int>(MARK);
    const bool usable = block.back() == static_cast<int>(MARK);
    allocator.deallocate(block.data(), block.size());
    return aligned && zeroed && usable;
}

// True if MappedAllocator's allocate(count) throws std::bad_alloc.
bool mapped_refused(std::size_t count) {
    MappedAllocator<std::uint64_t> allocator;
    try {
        std::uint64_t* const block = allocator.allocate(count);
        allocator.deallocate(block, count);
        return false;
    } catch (const std::bad_alloc&) {
        return true;
    }
}

TEST(MappedAllocator, EveryBlockIsAMappingWhateverItsSize) {
    // D-283: a container made at every generation change stays off the
    // malloc heap at any size, a single element too.
    EXPECT_TRUE(mapped_block_ok(1));
    EXPECT_TRUE(mapped_block_ok(100));
    EXPECT_TRUE(mapped_block_ok(LARGE_BLOCK_BYTES / sizeof(int)));
    MappedVector<std::uint32_t> values(3, MARK);
    EXPECT_TRUE(page_aligned(values.data()));
    EXPECT_EQ(values[2], MARK);
}

TEST(MappedAllocator, ARefusalIsBadAllocAndInstancesAreEqual) {
    // The count overflows the size in bytes.
    EXPECT_TRUE(mapped_refused(std::numeric_limits<std::size_t>::max() / 4));
    static_assert(std::is_empty_v<MappedAllocator<int>>);
    const MappedAllocator<int> one;
    const MappedAllocator<double> other(one);
    EXPECT_TRUE(one == other);
}

}  // namespace
}  // namespace scada
