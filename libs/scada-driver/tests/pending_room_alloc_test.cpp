// A worker's start builds its room of pending STRING writes on its own
// thread, in a function that may not throw (Worker::run): without memory,
// try_pending_room gives RESOURCE_EXHAUSTED, a clean start failure,
// instead of a std::bad_alloc that would end the process (D-238); and
// plan_blocks, which a protocol calls from its noexcept `plan`, gives
// RESOURCE_EXHAUSTED the same way (#299, D-250); and plan_blocks reserves its
// requests once (#484, D-240). The global `operator new` of this program
// refuses every allocation while `refusing` and notes the size of each while
// `recording`. Not registered in the sanitizer builds, whose runtime replaces
// the allocator itself.

#include "pending_texts.h"

#include "scada/common/large_allocator.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): the replaced allocator's switches and its record
std::atomic<bool> refusing{false};
std::atomic<bool> recording{false};
// The sizes asked for while `recording`, in a fixed array so that noting one
// allocates nothing; those past its end are counted only.
constexpr std::size_t RECORDED_SIZES = 8192;
std::array<std::size_t, RECORDED_SIZES> recorded_sizes{};
std::atomic<std::size_t> recorded{0};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void* allocate(std::size_t size) {
    if (refusing.load(std::memory_order_relaxed)) {
        throw std::bad_alloc();
    }
    if (recording.load(std::memory_order_relaxed)) {
        const std::size_t slot =
            recorded.fetch_add(1, std::memory_order_relaxed);
        if (slot < RECORDED_SIZES) {
            recorded_sizes.at(slot) = size;
        }
    }
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory,scada-banned): the replaced allocator
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

}  // namespace

// NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,misc-new-delete-overloads,readability-inconsistent-declaration-parameter-name,cppcoreguidelines-owning-memory): the replaced global allocator of this test program
void* operator new(std::size_t size) {
    return allocate(size);
}
void* operator new[](std::size_t size) {
    return allocate(size);
}
void operator delete(void* memory) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* memory, std::size_t /*size*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory, std::size_t /*size*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
// NOLINTEND(cppcoreguidelines-no-malloc,hicpp-no-malloc,misc-new-delete-overloads,readability-inconsistent-declaration-parameter-name,cppcoreguidelines-owning-memory)

namespace scada::driver::detail {
namespace {

// One device of `strings` STRING points, all in one request.
CompiledChannel string_channel(std::size_t strings) {
    CompiledChannel channel;
    CompiledDevice& device = channel.devices.emplace_back();
    Request request;
    for (std::size_t index = 0; index < strings; ++index) {
        CompiledPoint& point = device.points.emplace_back();
        point.rules.tag_type = tag::TagType::STRING;
        request.points.push_back(static_cast<std::uint32_t>(index));
    }
    device.plan.requests.push_back(std::move(request));
    return channel;
}

TEST(PendingRoomAllocation, NoMemoryIsAStatusNotAnException) {
    const CompiledChannel channel = string_channel(4);
    const std::array<DeviceCaps, 1> caps{
        DeviceCaps{.max_decoded_text_bytes = MAX_DECODED_TEXT_BYTES}};
    refusing.store(true, std::memory_order_relaxed);
    const Result<PendingRoom> refused = try_pending_room(channel, caps, 4);
    refusing.store(false, std::memory_order_relaxed);
    ASSERT_FALSE(refused.ok());
    EXPECT_EQ(refused.status().code(), StatusCode::RESOURCE_EXHAUSTED);
}

TEST(PendingRoomAllocation, WithMemoryTheRoomIsMade) {
    const CompiledChannel channel = string_channel(4);
    const std::array<DeviceCaps, 1> caps{
        DeviceCaps{.max_decoded_text_bytes = MAX_DECODED_TEXT_BYTES}};
    const Result<PendingRoom> made = try_pending_room(channel, caps, 4);
    ASSERT_TRUE(made.ok());
    EXPECT_EQ(made.value().bytes.size(),
              MAX_DECODED_TEXT_BYTES + (std::size_t{4} * SCADA_STRING_MAX));
    EXPECT_EQ(made.value().last.size(), 4U);
}

// #299 (D-250): plan_blocks out of memory returns RESOURCE_EXHAUSTED and
// an empty plan, without throwing.
TEST(PlanAllocation, NoMemoryIsAStatusAndAnEmptyPlan) {
    const std::array<PlanPoint, 1> points{
        PlanPoint{.point = 0, .poll_group = 0, .cluster = 0, .unit_id = 1}};
    ReadPlan out;
    out.by_group.assign(1, {});
    refusing.store(true, std::memory_order_relaxed);
    const Status refused = plan_blocks(points, ReadRules{}, 1, out);
    refusing.store(false, std::memory_order_relaxed);
    EXPECT_EQ(refused.code(), StatusCode::RESOURCE_EXHAUSTED);
    EXPECT_TRUE(out.requests.empty());
    EXPECT_TRUE(out.by_group.empty());
    // With memory the same call plans the point.
    out.by_group.assign(1, {});
    EXPECT_TRUE(plan_blocks(points, ReadRules{}, 1, out).ok());
    EXPECT_EQ(out.requests.size(), 1U);
}

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers): the addresses and limits are the test data, each beside the case it builds
// D-240 states the unused room of the reserve as a number of 88 B requests;
// that size holds on both LP64 targets (x86-64 and ARM64), and this pins it
// there, so a change to Request updates D-240 in the same change.
static_assert(sizeof(void*) != 8 || sizeof(Request) == 88,
              "D-240 gives sizeof(Request) as 88 B on LP64");

// #484 (D-240): the allocations of `out.requests` that `plan_blocks` makes
// for `points`, in requests, in order. The plan's requests stay under
// LARGE_BLOCK_BYTES in these tests, so each buffer comes from operator new
// and is seen here; a block of a whole number (2 or more) of requests is
// taken for one of theirs. The point counts are chosen so that the other
// containers of the plan are not.
std::vector<std::size_t> request_buffers(std::span<const PlanPoint> points,
                                         const ReadRules& rules,
                                         ReadPlan& out) {
    out = ReadPlan{};
    out.by_group.assign(1, {});
    recorded.store(0, std::memory_order_relaxed);
    recording.store(true, std::memory_order_relaxed);
    const Status planned = plan_blocks(points, rules, 1, out);
    recording.store(false, std::memory_order_relaxed);
    EXPECT_TRUE(planned.ok()) << planned.message();
    const std::size_t seen = recorded.load(std::memory_order_relaxed);
    EXPECT_LE(seen, RECORDED_SIZES);
    std::vector<std::size_t> buffers;
    for (std::size_t index = 0; index < std::min(seen, RECORDED_SIZES);
         ++index) {
        const std::size_t size = recorded_sizes.at(index);
        if (size >= 2 * sizeof(Request) && size % sizeof(Request) == 0) {
            buffers.push_back(size / sizeof(Request));
        }
    }
    return buffers;
}

// A point of poll group 0 (`identity` false) or of the identity cycle.
PlanPoint plan_point(std::uint32_t index, std::uint32_t cluster,
                     std::uint64_t first, bool identity = false) {
    return PlanPoint{.point = index,
                     .poll_group = identity ? NO_POLL_GROUP : 0,
                     .cluster = cluster,
                     .unit_id = 1,
                     .first = first,
                     .identity = identity};
}

// Requests of up to 10 units, bridging gaps of up to 10.
ReadRules ten_units() {
    return ReadRules{.max_units = 10, .max_gap = 10};
}

// The chain of the keep-alive tests: a value at 0 and its companion at 50,
// too far apart for one request, so two requests chained, and a point of
// its own at 2 bridged into the first. Every planned request is in the
// chain, so the keep-alive is a request of its own: the point at 2 (6.5).
constexpr std::size_t CHAIN_POINTS = 3;
void add_chain(std::vector<PlanPoint>& points) {
    points.push_back(plan_point(0, 0, 0));
    points.push_back(plan_point(1, 0, 50));
    points.push_back(plan_point(2, 2, 2));
}

// Many blocks, no split form, the keep-alive a planned request: one
// allocation, of the segments and one.
TEST(PlanAllocation, ManyBlocksReserveTheirRequestsOnce) {
    // 101 is prime to sizeof(Request).
    constexpr std::uint32_t BLOCKS = 101;
    static_assert((std::size_t{BLOCKS} + 1) * sizeof(Request) <
                  LARGE_BLOCK_BYTES);
    std::vector<PlanPoint> points;
    for (std::uint32_t index = 0; index < BLOCKS; ++index) {
        // Two units apart: never bridged (a gap of 0) nor joined.
        points.push_back(plan_point(index, index, std::uint64_t{2} * index));
    }
    ReadPlan out;
    EXPECT_EQ(request_buffers(points, ReadRules{}, out),
              std::vector<std::size_t>{BLOCKS + 1});
    EXPECT_EQ(out.requests.size(), std::size_t{BLOCKS});
    if (!out.keepalive.has_value()) {
        FAIL() << "no keep-alive";
    }
    EXPECT_LT(*out.keepalive, BLOCKS);
}

// A keep-alive of its own and no split form: still the one allocation.
TEST(PlanAllocation, AKeepAliveOfItsOwnIsInTheOneAllocation) {
    std::vector<PlanPoint> points;
    add_chain(points);
    ReadPlan out;
    // Three segments, and one for the keep-alive.
    EXPECT_EQ(request_buffers(points, ten_units(), out),
              std::vector<std::size_t>{CHAIN_POINTS + 1});
    ASSERT_EQ(out.requests.size(), 3U);
    if (!out.keepalive.has_value()) {
        FAIL() << "no keep-alive";
    }
    EXPECT_EQ(*out.keepalive, 2U);
    EXPECT_EQ(out.requests[2].first, 2U);
}

// Split forms that outnumber the room of the first reservation, then a
// keep-alive of its own: two allocations, each of an exact size, the
// second with room for the keep-alive. The split forms are of the identity
// cycle's requests, which are in no poll group and so never the keep-alive.
// Without the keep-alive's room the second was exact for the split forms
// only and the keep-alive doubled it (on `main` before #484 too).
TEST(PlanAllocation, AKeepAliveOfItsOwnAfterSplitFormsNeverDoubles) {
    constexpr std::size_t IDENTITY_BLOCKS = 3;
    constexpr std::size_t PARTS = 3;
    std::vector<PlanPoint> points;
    add_chain(points);
    // Three blocks of three identity points, each its own cluster, one
    // unit apart and 100 units between the blocks.
    for (std::size_t block = 0; block < IDENTITY_BLOCKS; ++block) {
        for (std::size_t part = 0; part < PARTS; ++part) {
            const auto index = static_cast<std::uint32_t>(points.size());
            points.push_back(plan_point(
                index, index, 200 + (100 * block) + (2 * part), true));
        }
    }
    ReadPlan out;
    const std::size_t segments = points.size();
    const std::size_t planned = 2 + IDENTITY_BLOCKS;
    const std::size_t split_forms = IDENTITY_BLOCKS * PARTS;
    static_assert((2 + IDENTITY_BLOCKS) + (IDENTITY_BLOCKS * PARTS) >
                  CHAIN_POINTS + (IDENTITY_BLOCKS * PARTS) + 1);
    EXPECT_EQ(
        request_buffers(points, ten_units(), out),
        (std::vector<std::size_t>{segments + 1, planned + split_forms + 1}));
    EXPECT_EQ(out.requests.size(), planned + split_forms + 1);
    EXPECT_EQ(out.requests.capacity(), out.requests.size());
    if (!out.keepalive.has_value()) {
        FAIL() << "no keep-alive";
    }
    EXPECT_EQ(*out.keepalive, planned + split_forms);
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
