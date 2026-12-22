// The Modbus protocol's `configure` and `plan` take no block of
// LARGE_BLOCK_BYTES or more from operator new (D-240, D-242): its per-point
// tables, and the framework planner's that `plan` calls, are LargeVector,
// which maps them. One device of the simplest shape and one of every
// shape. A program of its own that
// replaces the global allocator to count. A wrapper protocol turns the
// count on for exactly the Modbus protocol's `configure` and `plan`, so the
// framework's own steps around them are not counted here (they have their
// guard, scada-drv-test-counted). Not in the sanitizer builds, whose
// runtime replaces operator new itself.

#include "compile_fixture.h"
#include "modbus_fixture.h"
#include "scada/common/large_allocator.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/drv_modbus/protocol.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <optional>
#include <span>
#include <string>

namespace {

// The counter of this test program, which the replaced allocator below
// must reach.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> counting{false};
std::atomic<std::size_t> large_count{0};
std::atomic<std::size_t> largest{0};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

// The floor is LARGE_BLOCK_BYTES on purpose, and follows it (64 KiB since
// #485): a block this large through operator new is one LargeAllocator
// would have mapped, so any one counted is a container left on the heap.
void note(std::size_t bytes) noexcept {
    if (bytes < scada::LARGE_BLOCK_BYTES ||
        !counting.load(std::memory_order_relaxed)) {
        return;
    }
    large_count.fetch_add(1, std::memory_order_relaxed);
    std::size_t seen = largest.load(std::memory_order_relaxed);
    while (seen < bytes && !largest.compare_exchange_weak(
                               seen, bytes, std::memory_order_relaxed)) {
    }
}

void* take(std::size_t bytes) noexcept {
    note(bytes);
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory,scada-banned): the replaced operator new is the allocator
    return std::malloc(bytes == 0 ? 1 : bytes);
}

void* take_aligned(std::size_t bytes, std::align_val_t align) noexcept {
    note(bytes);
    const auto alignment = static_cast<std::size_t>(align);
    const std::size_t rounded =
        ((bytes == 0 ? 1 : bytes) + alignment - 1) / alignment * alignment;
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory,scada-banned): the replaced operator new is the allocator
    return std::aligned_alloc(alignment, rounded);
}

// Counts while it lives.
class Counting {
public:
    Counting() { counting.store(true, std::memory_order_relaxed); }
    ~Counting() { counting.store(false, std::memory_order_relaxed); }
    Counting(const Counting&) = delete;
    Counting& operator=(const Counting&) = delete;
    Counting(Counting&&) = delete;
    Counting& operator=(Counting&&) = delete;
};

}  // namespace

// The replaceable allocation functions ([new.delete]); the deallocation
// functions free what these took.
void* operator new(std::size_t bytes) {
    void* const block = take(bytes);
    if (block == nullptr) {
        throw std::bad_alloc();
    }
    return block;
}
void* operator new[](std::size_t bytes) {
    return operator new(bytes);
}
void* operator new(std::size_t bytes, const std::nothrow_t& /*tag*/) noexcept {
    return take(bytes);
}
void* operator new[](std::size_t bytes,
                     const std::nothrow_t& /*tag*/) noexcept {
    return take(bytes);
}
void* operator new(std::size_t bytes, std::align_val_t align) {
    void* const block = take_aligned(bytes, align);
    if (block == nullptr) {
        throw std::bad_alloc();
    }
    return block;
}
void* operator new[](std::size_t bytes, std::align_val_t align) {
    return operator new(bytes, align);
}
void* operator new(std::size_t bytes, std::align_val_t align,
                   const std::nothrow_t& /*tag*/) noexcept {
    return take_aligned(bytes, align);
}
void* operator new[](std::size_t bytes, std::align_val_t align,
                     const std::nothrow_t& /*tag*/) noexcept {
    return take_aligned(bytes, align);
}
// NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory): the replaced operator delete frees what operator new took
void operator delete(void* block) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* block) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* block, std::size_t /*bytes*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* block, std::size_t /*bytes*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* block, std::align_val_t /*align*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* block, std::align_val_t /*align*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* block, std::size_t /*bytes*/,
                     std::align_val_t /*align*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* block, std::size_t /*bytes*/,
                       std::align_val_t /*align*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
// NOLINTEND(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory)

namespace scada::drv_modbus::test {
namespace {

// The Modbus protocol, counted in `configure` and `plan` only.
class CountedModbus final : public driver::FrameProtocol {
public:
    [[nodiscard]] Status configure(
        const driver::DriverConfig& config, driver::CompiledConfig& out,
        driver::ConfigErrors& errors) const noexcept override {
        const Counting counted;
        return modbus_.configure(config, out, errors);
    }
    [[nodiscard]] driver::DeviceCaps device_caps(
        const driver::CompiledDevice& device) const noexcept override {
        return modbus_.device_caps(device);
    }
    [[nodiscard]] driver::PointCaps point_caps(
        const driver::CompiledPoint& point) const noexcept override {
        return modbus_.point_caps(point);
    }
    [[nodiscard]] Status plan(const driver::CompiledDevice& device,
                              const driver::ReadRules& rules,
                              driver::ReadPlan& out) const noexcept override {
        const Counting counted;
        return modbus_.plan(device, rules, out);
    }
    SCADA_RT [[nodiscard]] driver::EncodeResult encode(
        const driver::CompiledDevice& device, driver::ChannelState& channel,
        const driver::Request& request, driver::Attempt& attempt,
        driver::TxBuffer& out) const noexcept override {
        return modbus_.encode(device, channel, request, attempt, out);
    }
    SCADA_RT [[nodiscard]] driver::FrameState frame_state(
        const driver::Request& request, const driver::Attempt& attempt,
        std::span<const std::byte> received) const noexcept override {
        return modbus_.frame_state(request, attempt, received);
    }
    SCADA_RT [[nodiscard]] driver::DecodeResult decode(
        const driver::CompiledDevice& device, driver::DeviceState& state,
        const driver::Request& request, const driver::Attempt& attempt,
        std::span<const std::byte> frame,
        driver::SampleSink& out) const noexcept override {
        return modbus_.decode(device, state, request, attempt, frame, out);
    }

private:
    ModbusProtocol modbus_;
};

constexpr std::uint32_t POINTS = 65'536;     // CS CF-414's limit per device
constexpr std::size_t BYTES_PER_POINT = 64;  // a line of `largest_device`

// One device of 65,536 holding registers, each its own point.
std::string largest_device() {
    std::string points;
    points.reserve(std::size_t{POINTS} * BYTES_PER_POINT);
    for (std::uint32_t index = 0; index < POINTS; ++index) {
        const std::string number = std::to_string(index);
        points += "          - { name: p";
        points += number;
        points += ", address: { table: holding, register: ";
        points += number;
        points += " } }\n";
    }
    return one_device(points);
}

TEST(ModbusAlloc, ConfigureAndPlanOfTheLargestDeviceTakeNoLargeHeapBlock) {
    const std::optional<conf::ExpandedConfig> file =
        driver::test::expanded_of(largest_device());
    if (!file) {
        FAIL() << "the device's YAML does not load";
    }
    const CountedModbus protocol;
    driver::CompiledConfig config;
    conf::Diagnostics errors;
    large_count.store(0);
    largest.store(0);
    const Status compiled = driver::compile_config(
        driver::CompileSource{.file = &*file}, protocol, config, errors);
    ASSERT_TRUE(compiled.ok())
        << compiled.message() << "\n"
        << driver::test::joined(driver::test::lines_of(errors));
    ASSERT_EQ(config.channels.at(0).devices.at(0).points.size(), POINTS);
    EXPECT_FALSE(config.channels.at(0).devices.at(0).plan.requests.empty());
    EXPECT_EQ(large_count.load(), 0U)
        << "the largest block was " << largest.load() << " bytes";
}

// The registers of one group of `mixed_device`: parts (2), mod10k (3),
// epoch (2), datetime (6) and a double point of two bits (1), each
// followed by one register no point reads. A gap is not bridged (the
// default `gap_policy: illegal`), so each point is a block of its own and
// the planner's tables of one entry per block are as large as they get.
constexpr std::uint32_t GROUP_REGISTERS = 19;
// The first register of each shape in its group.
constexpr std::uint32_t PARTS_AT = 0;
constexpr std::uint32_t MOD10K_AT = 3;
constexpr std::uint32_t EPOCH_AT = 7;
constexpr std::uint32_t DATETIME_AT = 10;
constexpr std::uint32_t PLACES_AT = 17;
constexpr std::uint32_t GROUPS = 65'536 / GROUP_REGISTERS;
constexpr std::size_t BYTES_PER_GROUP = 640;  // the lines of one group

// A device of every shape of slice b-2, group after group over the whole
// holding table: points of several places reach the planner's chains
// (the systems review of PR 315).
std::string mixed_device() {
    std::string points;
    points.reserve(std::size_t{GROUPS} * BYTES_PER_GROUP);
    for (std::uint32_t group = 0; group < GROUPS; ++group) {
        const std::uint32_t base = group * GROUP_REGISTERS;
        const std::string number = std::to_string(group);
        const auto reg = [base](std::uint32_t offset) {
            return std::to_string(base + offset);
        };
        points += "          - { name: p" + number;
        points += ", address: { table: holding, parts: [ { register: ";
        points += reg(PARTS_AT + 1);
        points += " }, { register: ";
        points += reg(PARTS_AT);
        points += " } ], type: uint32 } }\n          - { name: m" + number;
        points += ", address: { table: holding, register: ";
        points += reg(MOD10K_AT);
        points +=
            ", type: mod10k, count: 3 } }\n          - { name: e" + number;
        points += ", address: { table: holding, register: ";
        points += reg(EPOCH_AT);
        points += ", type: epoch, width: 32, resolution: 1ms } }\n";
        points += "          - { name: t" + number;
        points += ", address: { table: holding, register: ";
        points += reg(DATETIME_AT);
        points +=
            ", type: datetime, fields: [year, month, day, hour, minute, "
            "second] } }\n          - { name: d" +
            number;
        points +=
            ", kind: double_point, address: { on: { table: holding, "
            "register: ";
        points += reg(PLACES_AT);
        points += ", bit: 0 }, off: { table: holding, register: ";
        points += reg(PLACES_AT);
        points += ", bit: 1 } } }\n";
    }
    return one_device(points, "        bit_order: lsb0\n");
}

TEST(ModbusAlloc, ConfigureAndPlanOfEveryShapeTakeNoLargeHeapBlock) {
    const std::optional<conf::ExpandedConfig> file =
        driver::test::expanded_of(mixed_device());
    if (!file) {
        FAIL() << "the device's YAML does not load";
    }
    const CountedModbus protocol;
    driver::CompiledConfig config;
    conf::Diagnostics errors;
    large_count.store(0);
    largest.store(0);
    const Status compiled = driver::compile_config(
        driver::CompileSource{.file = &*file}, protocol, config, errors);
    ASSERT_TRUE(compiled.ok())
        << compiled.message() << "\n"
        << driver::test::joined(driver::test::lines_of(errors));
    ASSERT_EQ(config.channels.at(0).devices.at(0).points.size(),
              std::size_t{GROUPS} * 5);
    EXPECT_EQ(large_count.load(), 0U)
        << "the largest block was " << largest.load() << " bytes";
}

}  // namespace
}  // namespace scada::drv_modbus::test
