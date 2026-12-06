// A worker's start builds its room of pending STRING writes on its own
// thread, in a function that may not throw (Worker::run): without memory,
// try_pending_room gives RESOURCE_EXHAUSTED, a clean start failure,
// instead of a std::bad_alloc that would end the process (D-238). The
// global `operator new` of this program refuses every allocation while
// `refusing`. Not registered in the sanitizer builds, whose runtime
// replaces the allocator itself.

#include "pending_texts.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <utility>

namespace {

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): the replaced allocator's switch
std::atomic<bool> refusing{false};

void* allocate(std::size_t size) {
    if (refusing.load(std::memory_order_relaxed)) {
        throw std::bad_alloc();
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

}  // namespace
}  // namespace scada::driver::detail
