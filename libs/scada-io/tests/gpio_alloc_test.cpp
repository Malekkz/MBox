// The `gpio` backend's reads and writes of the cycle make no allocation (driver
// interface contract 2.5, 13.5 and conformance test 3, for a `gpio`
// channel; #107 slice 107-g, D-345): 10,000 reads of a channel of 70 input
// lines in two line requests, with changing levels and failed reads,
// through the I/O HAL on a kernel the test makes up. Every allocation of
// this program is counted while armed: `operator new`, the C library's
// `malloc`, `calloc` and `realloc` (wrapped by the linker, D-236), and
// every `mmap` of the program's own code (D-240). Not registered in the
// sanitizer builds, whose runtime allocates on its own.

#include "gpio_fake_kernel.h"
#include "io_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/io/io_hal.h"
#include "scada/io/sim_state.h"

#include <gtest/gtest.h>
#include <sys/types.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <thread>

// The C library's allocator under the linker's --wrap: every call of this
// program and of the static libraries linked into it reaches the
// `__wrap_` functions below, which count and call the `__real_` ones.
// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
extern "C" {
void* __real_malloc(std::size_t size);
void* __real_calloc(std::size_t count, std::size_t size);
void* __real_realloc(void* memory, std::size_t size);
void* __wrap_malloc(std::size_t size);
void* __wrap_calloc(std::size_t count, std::size_t size);
void* __wrap_realloc(void* memory, std::size_t size);
void* __real_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

namespace {

// Allocations made while `armed`, by any thread: the counter of this test
// program, which the replaced allocator below must reach.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> armed{false};
std::atomic<std::uint64_t> allocations{0};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void count_if_armed() noexcept {
    if (armed.load(std::memory_order_relaxed)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
    }
}

// `operator new`: counted once, from the C library's allocator itself.
void* counted(std::size_t size) {
    count_if_armed();
    void* memory = __real_malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

}  // namespace

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
void* __wrap_malloc(std::size_t size) {
    count_if_armed();
    return __real_malloc(size);
}
void* __wrap_calloc(std::size_t count, std::size_t size) {
    count_if_armed();
    return __real_calloc(count, size);
}
void* __wrap_realloc(void* memory, std::size_t size) {
    count_if_armed();
    return __real_realloc(memory, size);
}
// A mapping counts as an allocation: LargeAllocator's blocks of 64 KiB or
// more (D-240). Only the calls of this program's code are wrapped; the C
// library's own mappings (thread stacks, its allocator) are not.
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset) {
    count_if_armed();
    return __real_mmap(address, length, protection, flags, descriptor, offset);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

// NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,misc-new-delete-overloads,readability-inconsistent-declaration-parameter-name,cppcoreguidelines-owning-memory): the replaced global allocator of this test program
void* operator new(std::size_t size) {
    return counted(size);
}
void* operator new[](std::size_t size) {
    return counted(size);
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

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::uint32_t READS = 10'000;
constexpr std::uint32_t LINES = 70;

// Keeps an allocation the optimiser could otherwise drop.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
void* volatile escaped = nullptr;

// Allocations counted while `work` runs on a thread of its own, armed
// only inside its body: the thread's start and end are not counted.
template <typename Work>
std::uint64_t allocations_on_a_thread(Work work) {
    const std::uint64_t before = allocations.load();
    std::thread thread([&work] {
        armed.store(true);
        work();
        armed.store(false);
    });
    thread.join();
    return allocations.load() - before;
}

TEST(GpioAllocation, TheCounterSeesAnAllocation) {
    const std::uint64_t counted = allocations_on_a_thread([] {
        auto held = std::make_unique<std::array<std::byte, 64>>();
        escaped = held.get();
    });
    escaped = nullptr;
    EXPECT_EQ(counted, 1U);
}

// What READS reads of `channel` gave, with each line's level changing and
// one read in 97 failing (ENODEV: the chip went away).
struct ReadCounts {
    std::uint64_t good = 0;
    std::uint64_t failed = 0;
    std::uint64_t highs = 0;
    // A point's sample not the line's level: a change pending in the
    // decode's debounce.
    std::uint64_t pending = 0;
    // A point's sample back at the line's level after it was pending, with
    // no failed read between: a change the debounce took.
    std::uint64_t taken = 0;
};

// `clock`, if given, moves on 10 ms at each read, so that a debounce in the
// decode sees its changes pending, taken and cancelled.
ReadCounts read_many(const IoHal& hal, const driver::CompiledChannel& channel,
                     driver::HalChannelState& state, test::FakeKernel& kernel,
                     test::TestClock* clock = nullptr) {
    std::array<driver::DeliveredSample, LINES> storage{};
    std::array<bool, LINES> lagging{};
    ReadCounts counts;
    for (std::uint32_t read = 0; read < READS; ++read) {
        if (clock != nullptr) {
            clock->now_ns += 10'000'000;
        }
        // Line `read % LINES` toggles once every LINES reads, so every line,
        // the debounced ones among them, changes and holds its new level.
        kernel.chip_model[0].lines[read % LINES].high =
            ((read / LINES) & 1U) != 0;
        kernel.get_error = read % 97 == 0 ? ENODEV : 0;
        driver::SampleSink sink(storage);
        if (hal.read_inputs(channel, state, sink) != driver::HalStatus::OK) {
            ++counts.failed;
            lagging.fill(false);  // the debounce starts again: not "taken"
            continue;
        }
        ++counts.good;
        for (const driver::DeliveredSample& each : sink.samples()) {
            counts.highs += each.sample.raw.number_u;
            const bool level = kernel.chip_model[0].lines[each.point].high;
            const bool lags = (each.sample.raw.number_u != 0) != level;
            counts.pending += lags ? 1U : 0U;
            counts.taken += lagging.at(each.point) && !lags ? 1U : 0U;
            lagging.at(each.point) = lags;
        }
    }
    return counts;
}

// Every read ran, failed ones included, and the levels were seen.
::testing::AssertionResult every_read_ran(const ReadCounts& counts) {
    if (counts.failed == READS / 97 + 1 &&
        counts.good == READS - counts.failed && counts.highs > 0) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << counts.good << " good, " << counts.failed << " failed, "
           << counts.highs << " high";
}

// LINES inputs `p<n>` on lines 0 to LINES - 1; with `debounced`, every
// other one with a debounce of 20 ms.
std::string inputs(bool debounced = false) {
    std::string points;
    for (std::uint32_t each = 0; each < LINES; ++each) {
        points += "          - { name: p" + std::to_string(each) +
                  ", address: { line: " + std::to_string(each) +
                  ", direction: input" +
                  (debounced && each % 2 == 0 ? ", debounce: 20ms" : "") +
                  " } }\n";
    }
    return points;
}

TEST(GpioAllocation, TenThousandReadsAllocateNothing) {
    const test::IoCompiled compiled =
        test::compile_io(test::io_tree("backend: gpio, chip: board", inputs()));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const driver::CompiledChannel& channel = compiled.config.channels.at(0);
    test::FakeKernel kernel;
    kernel.add_chip("gpiochip0", "board", 80);
    const test::TestClock clock;
    const IoHal hal(clock, nullptr, sim::SimWriter::IO, &kernel);
    std::unique_ptr<driver::HalChannelState> state;
    ASSERT_EQ(hal.open_channel(channel, driver::OpenKind::START, state),
              driver::HalStatus::OK);
    ASSERT_EQ(kernel.requests_made.size(), 2U);

    ReadCounts counts;
    const std::uint64_t counted = allocations_on_a_thread(
        [&] { counts = read_many(hal, channel, *state, kernel); });
    EXPECT_EQ(counted, 0U);
    EXPECT_TRUE(every_read_ran(counts));
    EXPECT_EQ(counts.pending, 0U);  // no debounce: every sample as it is
    hal.close_channel(channel, *state);
}

// A chip none of whose lines the kernel can debounce.
void refuse_every_debounce(test::FakeChip& chip) {
    for (test::FakeLine& line : chip.lines) {
        line.can_debounce = false;
    }
}

// The same with half the lines debounced in the decode, the kernel having
// refused their debounce (D-350): the debounce's state was sized at the
// open, so its changes pending, taken, cancelled and started again after a
// failed read allocate nothing either (the committee's counted test on
// #524).
TEST(GpioAllocation, TenThousandReadsWithTheDecodeDebounceAllocateNothing) {
    const test::IoCompiled compiled = test::compile_io(
        test::io_tree("backend: gpio, chip: board", inputs(true)));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const driver::CompiledChannel& channel = compiled.config.channels.at(0);
    test::FakeKernel kernel;
    refuse_every_debounce(kernel.add_chip("gpiochip0", "board", 80));
    test::TestClock clock;
    const IoHal hal(clock, nullptr, sim::SimWriter::IO, &kernel);
    std::unique_ptr<driver::HalChannelState> state;
    ASSERT_EQ(hal.open_channel(channel, driver::OpenKind::START, state),
              driver::HalStatus::OK);
    // Two requests granted, after their refused attempts: the fallback.
    ASSERT_TRUE(kernel.requests_made.size() == 2 &&
                kernel.attempts_made.size() > 2);

    ReadCounts counts;
    const std::uint64_t counted = allocations_on_a_thread(
        [&] { counts = read_many(hal, channel, *state, kernel, &clock); });
    EXPECT_EQ(counted, 0U);
    EXPECT_TRUE(every_read_ran(counts));
    // The debounce worked inside the counted reads: changes were pending,
    // and some were taken (the C++ review of PR 551).
    EXPECT_TRUE(counts.pending > 0 && counts.taken > 0)
        << counts.pending << " pending, " << counts.taken << " taken";
    hal.close_channel(channel, *state);
}

constexpr std::size_t OUTPUTS = 8;

// OUTPUTS outputs `p<n>` on lines 0 to OUTPUTS - 1, then as many inputs,
// and the outputs that drive them.
test::IoCompiled outputs_and_inputs() {
    std::string points;
    std::string outputs;
    for (std::uint32_t each = 0; each < 2 * OUTPUTS; ++each) {
        const std::string number = std::to_string(each);
        points.append("          - { name: p").append(number);
        if (each >= OUTPUTS) {
            points.append(", address: { line: ")
                .append(number)
                .append(", direction: input } }\n");
            continue;
        }
        points.append(", access: rw, storage: volatile, address: { line: ")
            .append(number)
            .append(", direction: output, at_start: safe } }\n");
        outputs.append("  - { name: o")
            .append(number)
            .append(", area: a, safe_state: off, kind: single, target: d1.p")
            .append(number)
            .append(", no_feedback: true }\n");
    }
    return test::compile_io(
        test::io_tree("backend: gpio, chip: board", points, outputs));
}

// What READS cycles gave: a `set_safe_state`, a `write_outputs` and a read
// each, one cycle in 97 with the chip gone at the last output.
struct WriteCounts {
    std::uint64_t good = 0;  // writes answered OK
    std::uint64_t gone = 0;  // calls answered GONE
    std::uint64_t reads = 0;
};
WriteCounts write_many(const IoHal& hal, const driver::CompiledChannel& channel,
                       driver::HalChannelState& state,
                       test::FakeKernel& kernel) {
    std::array<driver::HalWrite, OUTPUTS> writes{};
    std::array<driver::HalWriteResult, OUTPUTS> results{};
    std::array<driver::DeliveredSample, 2 * OUTPUTS> storage{};
    WriteCounts counts;
    for (std::uint32_t cycle = 0; cycle < READS; ++cycle) {
        for (std::uint32_t each = 0; each < OUTPUTS; ++each) {
            writes.at(each) = driver::HalWrite{
                .point = each, .value = driver::raw_bool((cycle & 1U) != 0)};
        }
        kernel.chip_model[0].lines[OUTPUTS - 1].set_error =
            cycle % 97 == 0 ? ENODEV : 0;
        for (const bool safe : {true, false}) {
            const driver::HalStatus status =
                safe ? hal.set_safe_state(channel, state, writes, results)
                     : hal.write_outputs(channel, state, writes, results);
            counts.gone += status == driver::HalStatus::GONE ? 1U : 0U;
            for (const driver::HalWriteResult result : results) {
                counts.good += result == driver::HalWriteResult::OK ? 1U : 0U;
            }
        }
        driver::SampleSink sink(storage);
        counts.reads +=
            hal.read_inputs(channel, state, sink) == driver::HalStatus::OK ? 1U
                                                                           : 0U;
    }
    return counts;
}

// The writes of the cycle allocate nothing either, a chip that goes among
// them (D-411).
TEST(GpioAllocation, TenThousandCyclesOfWritesAllocateNothing) {
    const test::IoCompiled compiled = outputs_and_inputs();
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const driver::CompiledChannel& channel = compiled.config.channels.at(0);
    test::FakeKernel kernel;
    kernel.add_chip("gpiochip0", "board", 80);
    kernel.record_events = false;
    const test::TestClock clock;
    const IoHal hal(clock, nullptr, sim::SimWriter::IO, &kernel);
    std::unique_ptr<driver::HalChannelState> state;
    ASSERT_EQ(hal.open_channel(channel, driver::OpenKind::START, state),
              driver::HalStatus::OK);

    WriteCounts counts;
    const std::uint64_t counted = allocations_on_a_thread(
        [&] { counts = write_many(hal, channel, *state, kernel); });
    EXPECT_EQ(counted, 0U);
    constexpr std::uint64_t GONE = std::uint64_t{2} * (READS / 97 + 1);
    EXPECT_EQ(counts.gone, GONE);
    EXPECT_EQ(counts.good, std::uint64_t{2} * READS * OUTPUTS - GONE);
    EXPECT_EQ(counts.reads, READS);
    hal.close_channel(channel, *state);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
