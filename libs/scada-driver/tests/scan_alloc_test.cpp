// The scan thread of local I/O makes no allocation (driver interface
// contract 2.5 and conformance test 3, for `scada-io`; #287, D-252):
// 10,000 cycles of a ScanWorker's loop, with failed reads, inputs going
// stale, changing values and the stop, counted on the thread that runs
// the loop. Every allocation of this program is counted while armed:
// `operator new`, the C library's `malloc`, `calloc` and `realloc`
// (wrapped by the linker, D-236), and every `mmap` of the program's own
// code (D-240). The orders' path (a full order queue among its errors)
// comes with slice 287-b2. Not registered in the sanitizer builds, whose
// runtime allocates on its own.

#include "scan_worker.h"

#include "channel_opener.h"
#include "command_link.h"
#include "compile_fixture.h"
#include "fail_safe.h"
#include "fail_safe_budget.h"
#include "hal_fixture.h"
#include "helper_mailbox.h"
#include "scada/common/fd.h"
#include "scada/common/large_allocator.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/compaction.h"
#include "scan_engine.h"
#include "scan_hosts.h"
#include "system_tags.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/types.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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

namespace scada::driver::test {
namespace {

using detail::Order;
using detail::OrderLink;
using detail::ScanChannel;
using detail::ScanEngine;
using detail::ScanWorker;
using detail::TakeOver;
using scada::test::unevictable_compaction_note;
using scada::test::unevictable_compaction_refusal;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::uint64_t CYCLES = 10'000;
constexpr std::int64_t MILLISECOND_NS = 1'000'000;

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

// A clock each read moves forward by 1 ms, so that a run of failed reads
// passes `max_age` (10 ms) and the inputs go stale; it makes no system
// call.
class ReadClock final : public Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return now_ns_.load(std::memory_order_relaxed);
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return now_ns_.load(std::memory_order_relaxed);
    }
    void tick() noexcept {
        now_ns_.fetch_add(MILLISECOND_NS, std::memory_order_relaxed);
    }

private:
    std::atomic<std::int64_t> now_ns_{MILLISECOND_NS};
};

// Writes nothing: what the scan costs, not a sink's.
class NullTags final : public TagSink {
public:
    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const ProcessedSample& /*sample*/) noexcept override {}
    SCADA_RT void device_state(std::uint32_t /*device*/,
                               DeviceStatus /*state*/) noexcept override {}
};

// Two devices on one channel, inputs with a `max_age` of 10 ms.
std::string scanned_tree() {
    return one_device(
               "          - { name: button, max_age: 10ms, address: { line: 3, "
               "direction: input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n") +
           "      - name: d2\n"
           "        unit_id: 2\n"
           "        points:\n"
           "          - { name: sensor, max_age: 10ms, address: { line: 7, "
           "direction: input } }\n"
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true }\n";
}

// The analog point of `analog_tree`: its line, and the values its line
// takes, from -50 to 199 against a clamp of [0, 100].
constexpr std::size_t ANALOG_LINE = 9;
constexpr std::uint64_t ANALOG_SPAN = 250;
constexpr double ANALOG_BELOW = 50.0;

// Whether d2's point compiled with its analog rule.
bool has_analog_rule(const HalCompiled& compiled) {
    return compiled.config.channels.at(0)
        .devices.at(1)
        .points.at(0)
        .rules.analog.has_value();
}

// `scanned_tree` with an analog input on d2, filtered and clamped (D-412).
std::string analog_tree() {
    return one_device(
               "          - { name: button, max_age: 10ms, address: { line: 3, "
               "direction: input } }\n") +
           "      - name: d2\n"
           "        unit_id: 2\n"
           "        points:\n"
           "          - { name: level, max_age: 10ms, address: { line: 9, "
           "direction: input, analog: true, filter_ms: 50, clamp_min: 0, "
           "clamp_max: 100 } }\n";
}

// What each read of the 10,000 cycles does: it moves the clock; every
// `fail_every`th read fails (7 by default: the devices are DEMOTED at the
// first and never get the RECOVERY_CYCLES OK reads they need to return),
// and reads 3,000 to 3,099 all fail, past `max_age`; the inputs change
// level. The stop comes from the loop's own HAL call at the 10,000th read,
// so the stop path is inside the count.
class ReadPattern {
public:
    ReadPattern(TestLines& lines, ReadClock& clock, ScanWorker& worker,
                std::uint64_t fail_every = 7)
        : lines_(&lines),
          clock_(&clock),
          worker_(&worker),
          fail_every_(fail_every) {}

    void operator()() noexcept {
        clock_->tick();
        ++reads_;
        lines_->lines[3].level = (reads_ % 2) == 0;
        lines_->lines[7].level = (reads_ % 3) == 0;
        // An analog point's value, below, inside and above its clamp.
        lines_->lines[ANALOG_LINE].value =
            static_cast<double>(reads_ % ANALOG_SPAN) - ANALOG_BELOW;
        if (reads_ % fail_every_ == 0 || (reads_ >= 3'000 && reads_ < 3'100)) {
            lines_->failing_reads = 1;
        }
        if (reads_ >= CYCLES) {
            worker_->request_stop();
        }
    }

private:
    TestLines* lines_;
    ReadClock* clock_;
    ScanWorker* worker_;
    std::uint64_t fail_every_;
    std::uint64_t reads_ = 0;
};

// The system tags' writes of the cycle hook below, counted.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): a plain write function reaches it
std::atomic<std::uint64_t> system_writes{0};

int count_system_write(scada_ctx* /*ctx*/, std::uint32_t /*handle*/,
                       const scada_value* /*value*/) {
    system_writes.fetch_add(1, std::memory_order_relaxed);
    return SCADA_OK;
}

// What the scan thread of `scada-io` does after each scan (#518): the
// channel's system tags, states as they change and counters once a second
// of the read clock. Its slots and the engine's diagnostics are sized
// before the count.
struct SystemPublish {
    detail::SystemTags* tags = nullptr;
    ScanEngine* engine = nullptr;
    const CompiledChannel* channel = nullptr;
    const ReadClock* clock = nullptr;

    static void after_cycle(void* self) noexcept {
        auto* const publish = static_cast<SystemPublish*>(self);
        detail::LocalChannel* const local = publish->engine->local(0);
        if (local != nullptr) {
            (void)publish->tags->publish_local(*local, *publish->channel,
                                               publish->clock->monotonic_ns(),
                                               false, false);
        }
    }
};

// The slots of every system tag of `channel`, each with a handle, written
// by count_system_write.
detail::SystemTagHandles counted_system_handles(
    const CompiledChannel& channel) {
    detail::SystemTagHandles handles;
    handles.groups = channel.poll_groups.size();
    handles.devices = channel.devices.size();
    handles.identity_texts.resize(handles.devices);
    handles.write = &count_system_write;
    const std::size_t slots = detail::CHANNEL_SIGNALS + handles.groups +
                              (handles.devices * detail::DEVICE_SIGNALS);
    for (std::size_t slot = 0; slot < slots; ++slot) {
        handles.slots.push_back(
            detail::SystemSlot{.handle = static_cast<std::uint32_t>(slot + 1),
                               .type = SCADA_TYPE_UINT64});
    }
    return handles;
}

TEST(ScanAllocation, TheCounterSeesAnAllocation) {
    const std::uint64_t counted = allocations_on_a_thread([] {
        auto held = std::make_unique<std::array<std::byte, 64>>();
        escaped = held.get();
    });
    escaped = nullptr;
    EXPECT_EQ(counted, 1U);
}

TEST(ScanAllocation, TheCountSeesTheCLibrarysAllocatorAndAMapping) {
    const std::uint64_t counted = allocations_on_a_thread([] {
        // NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory): what the count must see
        void* memory = std::malloc(8);  // NOLINT(scada-banned)
        escaped = memory;
        std::free(memory);  // NOLINT(scada-banned)
        // NOLINTEND(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory)
        LargeVector<std::byte> block(LARGE_BLOCK_BYTES);
        escaped = block.data();
    });
    escaped = nullptr;
    EXPECT_EQ(counted, 2U);
}

// `count` scans of `engine`, each followed by the helper's turn on
// `channel`: how many requests the helper served.
std::uint64_t exchanges(ScanEngine& engine, const Hal& hal,
                        const CompiledChannel& channel, HalChannelState& state,
                        detail::HelperMailbox& mailbox, const Clock& clock,
                        int count) {
    std::uint64_t served = 0;
    for (int each = 0; each < count; ++each) {
        engine.scan();
        if (detail::serve_request(hal, channel, state, mailbox, clock)) {
            ++served;
        }
    }
    return served;
}

// A helper channel (D-359): the scan's side of 1,000 exchanges, each a
// post, the helper's call and the result's take, allocates nothing. The
// helper's turn runs on the same counted thread, so its side is counted
// too; the clock moves 1 ms a read, so failures and staleness come into it.
TEST(ScanAllocation, AThousandHelperExchangesAllocateNothing) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, scanned_tree());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
              HalStatus::OK);
    ReadClock clock;
    NullTags tags;
    detail::ChannelSlot slot;
    slot.hand_over(state.get(), true);
    detail::HelperMailbox mailbox(4, 4);
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .slot = &slot,
                    .mailbox = &mailbox,
                    .tags = &tags,
                    .host = &test::no_control()}};
    auto made = ScanEngine::create(hal, channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    constexpr int EXCHANGES = 1'000;
    std::uint64_t served = 0;
    const std::uint64_t counted = allocations_on_a_thread([&] {
        served = exchanges(*engine, hal, compiled.config.channels.at(0), *state,
                           mailbox, clock, EXCHANGES);
    });
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(served, static_cast<std::uint64_t>(EXCHANGES));
    EXPECT_GT(engine->counts(0).reads, 900U);
}

// `rounds` rounds on a helper channel: 50 exchanges, then the helper out
// for `out_steps` scans 1 ms apart (a stall), then its late result.
void stall_rounds(ScanEngine& engine, const Hal& hal,
                  const CompiledChannel& channel, HalChannelState& state,
                  detail::HelperMailbox& mailbox, ReadClock& clock, int rounds,
                  std::int64_t out_steps) {
    for (int round = 0; round < rounds; ++round) {
        (void)exchanges(engine, hal, channel, state, mailbox, clock, 50);
        for (std::int64_t step = 0; step < out_steps; ++step) {
            clock.tick();
            engine.scan();
        }
        (void)detail::serve_request(hal, channel, state, mailbox, clock);
    }
    (void)exchanges(engine, hal, channel, state, mailbox, clock, 50);
}

// 107-f1b (D-359): stalls and their returns on a helper channel allocate
// nothing: three rounds of exchanges, each followed by the helper out past
// its call bound plus 1 s (a stall, applied as a failed call) and its late
// result.
TEST(ScanAllocation, HelperStallsAndTheirReturnsAllocateNothing) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, scanned_tree());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
              HalStatus::OK);
    ReadClock clock;
    NullTags tags;
    detail::ChannelSlot slot;
    slot.hand_over(state.get(), true, TEST_CALL_BOUND_NS);
    detail::HelperMailbox mailbox(4, 4);
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .slot = &slot,
                    .mailbox = &mailbox,
                    .tags = &tags,
                    .host = &test::no_control()}};
    auto made = ScanEngine::create(hal, channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    const CompiledChannel& channel = compiled.config.channels.at(0);
    // Past the stall bound in 1 ms steps.
    constexpr std::int64_t OUT_STEPS =
        (TEST_CALL_BOUND_NS + detail::HELPER_STALL_MARGIN_NS) / MILLISECOND_NS +
        10;
    constexpr int ROUNDS = 3;
    const std::uint64_t counted = allocations_on_a_thread([&] {
        stall_rounds(*engine, hal, channel, *state, mailbox, clock, ROUNDS,
                     OUT_STEPS);
    });
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(engine->counts(0).helper_stalls,
              static_cast<std::uint64_t>(ROUNDS));
    EXPECT_FALSE(engine->counts(0).helper_stalled);
}

TEST(ScanAllocation, TenThousandCyclesWithTheirErrorsAllocateNothing) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, scanned_tree());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
              HalStatus::OK);
    ReadClock clock;
    NullTags tags;
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .state = state.get(),
                    .tags = &tags,
                    .host = &test::no_control()}};
    auto made = ScanEngine::create(hal, channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    // A period of 1 ns: the loop never sleeps, so 10,000 cycles take
    // milliseconds; every cycle is an overrun.
    ScanWorker worker(*engine, 1, 0);
    // Set before the count: assigning a std::function may allocate,
    // calling it does not.
    lines.before_read = ReadPattern(lines, clock, worker);
    const std::uint64_t counted =
        allocations_on_a_thread([&worker] { worker.run(); });
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(worker.progress(), CYCLES);
    EXPECT_GT(engine->counts(0).read_failures, 1'000U);
}

// The same with an analog point, filtered and clamped (D-412): its value
// moves each read, below, inside and above the clamp, and every 13th read
// fails, so the filter is seeded, taken, unseeded by the BAD sample and
// seeded again inside the count.
TEST(ScanAllocation, TenThousandCyclesOfAFilteredPointAllocateNothing) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, analog_tree());
    ASSERT_TRUE(compiled.status.ok() && has_analog_rule(compiled))
        << compiled.errors;
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
              HalStatus::OK);
    ReadClock clock;
    NullTags tags;
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .state = state.get(),
                    .tags = &tags,
                    .host = &test::no_control()}};
    auto made = ScanEngine::create(hal, channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    ScanWorker worker(*engine, 1, 0);
    constexpr std::uint64_t FAIL_EVERY = 13;
    lines.before_read = ReadPattern(lines, clock, worker, FAIL_EVERY);
    const std::uint64_t counted =
        allocations_on_a_thread([&worker] { worker.run(); });
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(worker.progress(), CYCLES);
    EXPECT_GT(engine->counts(0).read_failures, 700U);
}

// The allocations of `worker`'s run on a counted thread, with the system
// tags of `channel` published after each scan by count_system_write.
std::uint64_t counted_with_system_tags(ScanWorker& worker, ScanEngine& engine,
                                       const CompiledChannel& channel,
                                       const ReadClock& clock) {
    detail::SystemTags system(nullptr, counted_system_handles(channel));
    SystemPublish publish{.tags = &system,
                          .engine = &engine,
                          .channel = &channel,
                          .clock = &clock};
    worker.set_cycle_hook(&SystemPublish::after_cycle, &publish);
    system_writes.store(0, std::memory_order_relaxed);
    return allocations_on_a_thread([&worker] { worker.run(); });
}

// The same cycles with the system tags written after each scan, as
// `scada-io`'s scan thread writes them (#518, D-344): 10,000 reads of 1 ms
// make the counters due 10 times, and every 13th read fails, so the
// devices go DEMOTED and come back, inside the count.
TEST(ScanAllocation, TenThousandCyclesWithTheSystemTagsAllocateNothing) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, scanned_tree());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const CompiledChannel& channel = compiled.config.channels.at(0);
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(channel, OpenKind::START, state), HalStatus::OK);
    ReadClock clock;
    NullTags tags;
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &channel,
                    .state = state.get(),
                    .tags = &tags,
                    .host = &test::no_control()}};
    auto made = ScanEngine::create(hal, channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    ScanWorker worker(*engine, 1, 0);
    lines.before_read = ReadPattern(lines, clock, worker, 13);
    EXPECT_EQ(counted_with_system_tags(worker, *engine, channel, clock), 0U);
    EXPECT_EQ(worker.progress(), CYCLES);
    // About 770 episodes, and the counters written more than once.
    EXPECT_GT(engine->demotions(0, 0).count, 500U);
    EXPECT_GT(system_writes.load(std::memory_order_relaxed),
              2 * detail::CHANNEL_SIGNALS);
}

// The cycles of the late-open test: ABSENT at 2,000, the state handed
// over at 5,000.
void run_late_open(ReadClock& clock, detail::ChannelSlot& slot,
                   HalChannelState& state, ScanEngine& engine) noexcept {
    for (std::uint64_t cycle = 0; cycle < CYCLES; ++cycle) {
        clock.tick();
        if (cycle == 2'000) {
            slot.failed(detail::OpenStatus::ABSENT);
        }
        if (cycle == 5'000) {
            slot.hand_over(&state);
        }
        engine.scan();
    }
}

// A channel that could not be opened at first (13.5; D-254): its points
// are written BAD while its slot fails, then the state handed over at
// cycle 5,000 is taken over, its devices published and its rows sent, all
// inside the counted thread. The open itself is the main thread's, made
// before the count.
TEST(ScanAllocation, TenThousandCyclesWithALateOpenAllocateNothing) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, scanned_tree());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
              HalStatus::OK);
    ReadClock clock;
    NullTags tags;
    detail::ChannelSlot slot;
    slot.failed(detail::OpenStatus::FAILED);
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .slot = &slot,
                    .tags = &tags,
                    .host = &test::no_control()}};
    auto made = ScanEngine::create(hal, channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    const std::uint64_t counted = allocations_on_a_thread(
        [&] { run_late_open(clock, slot, *state, *engine); });
    EXPECT_EQ(counted, 0U);
    EXPECT_TRUE(slot.adopted());
    EXPECT_EQ(engine->counts(0).reads, CYCLES - 5'000);
}

// Two devices of inputs only, so that a GONE ends the channel (D-346).
std::string inputs_tree() {
    return one_device(
               "          - { name: button, max_age: 10ms, address: { line: 3, "
               "direction: input } }\n") +
           "      - name: d2\n"
           "        unit_id: 2\n"
           "        points:\n"
           "          - { name: sensor, max_age: 10ms, address: { line: 7, "
           "direction: input } }\n";
}

// Cycles `from` to `to` of the GONE test: the inputs change level; at
// `gone_at` the device goes (the read answers GONE), and at `hand_at` the
// reopened state is handed over, as the main thread would.
struct GoneCycles {
    std::uint64_t from = 0;
    std::uint64_t to = 0;
    std::uint64_t gone_at = CYCLES;
    std::uint64_t hand_at = CYCLES;
    HalChannelState* reopened = nullptr;
};

void run_gone(ReadClock& clock, TestLines& lines, detail::ChannelSlot& slot,
              ScanEngine& engine, const GoneCycles& run) noexcept {
    for (std::uint64_t cycle = run.from; cycle < run.to; ++cycle) {
        clock.tick();
        lines.lines[3].level = (cycle % 2) == 0;
        lines.lines[7].level = (cycle % 3) == 0;
        if (cycle == run.gone_at) {
            lines.gone.store(true);
        }
        if (cycle == run.hand_at && run.reopened != nullptr) {
            // A try after a GONE is a REOPEN, as the opener hands it over
            // (D-351).
            slot.hand_over(run.reopened, false, MAX_CALL_BOUND_NS,
                           TakeOver::REOPEN);
        }
        engine.scan();
    }
}

// A channel whose device goes and comes back (#525 a, D-346): the end in
// the cycle of the GONE read (its devices, its points ABSENT, the state
// given back), and the take-over of the reopened state with each point's
// input state started again, each on the counted thread. The take-back
// between, its close and the new open, is the main thread's, and is not
// counted.
class GoneAllocation : public ::testing::Test {
protected:
    // The tree compiled, and the host whose reads decide control lost.
    [[nodiscard]] virtual std::string tree() const { return inputs_tree(); }
    [[nodiscard]] virtual detail::ScanOrderHost& host() {
        return test::no_control();
    }

    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, tree());
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(hal_.open_channel(channel(), OpenKind::START, first_),
                  HalStatus::OK);
        slot_.hand_over(first_.get());
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &channel(),
                        .slot = &slot_,
                        .tags = &tags_,
                        .host = &host()}};
        auto made = ScanEngine::create(hal_, channels, clock_,
                                       detail::FailSafeSettings{.grace_ns = 0});
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    [[nodiscard]] const CompiledChannel& channel() const {
        return config_.channels.at(0);
    }

    // The allocations of `run` on the counted thread.
    [[nodiscard]] std::uint64_t counted(const GoneCycles& run) {
        return allocations_on_a_thread(
            [&] { run_gone(clock_, lines_, slot_, *engine_, run); });
    }

    // The main thread's take-back of the state given back, and its reopen,
    // not counted: the new state, or null.
    [[nodiscard]] HalChannelState* take_back_and_reopen() {
        if (slot_.status() != detail::OpenStatus::GONE ||
            slot_.state() != nullptr) {
            return nullptr;
        }
        hal_.close_channel(channel(), *first_);
        first_.reset();
        slot_.reclaim();
        slot_.failed(detail::OpenStatus::ABSENT);
        return hal_.open_channel(channel(), OpenKind::REOPEN, second_) ==
                       HalStatus::OK
                   ? second_.get()
                   : nullptr;
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): what the test reads after the runs
    TestLines lines_;
    detail::ChannelSlot slot_;
    std::unique_ptr<ScanEngine> engine_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)

private:
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> first_;
    std::unique_ptr<HalChannelState> second_;
    ReadClock clock_;
    NullTags tags_;
};

TEST_F(GoneAllocation, AGoneChannelAndItsReopenAllocateNothing) {
    EXPECT_EQ(counted(GoneCycles{.from = 0, .to = 5'000, .gone_at = 2'000}),
              0U);
    EXPECT_EQ(engine_->counts(0).gone, 1U);
    HalChannelState* const reopened = take_back_and_reopen();
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(counted(GoneCycles{.from = 5'000,
                                 .to = CYCLES,
                                 .hand_at = 7'000,
                                 .reopened = reopened}),
              0U);
    EXPECT_TRUE(slot_.adopted());
    // 2,001 reads up to the GONE one, then those after the take-over.
    EXPECT_EQ(engine_->counts(0).reads, 2'001 + (CYCLES - 7'000));
    EXPECT_EQ(lines_.reads_on_closed.load(), 0U);
}

// Control read UP for the first reads, then DOWN for good: one control
// loss, whose safe write goes once and stays APPLIED.
class LostHost final : public detail::ScanOrderHost {
public:
    SCADA_RT [[nodiscard]] bool auto_allowed(
        std::uint32_t /*device*/, std::uint32_t /*output*/) noexcept override {
        return true;
    }
    SCADA_RT void fail_safe_read(std::uint32_t /*device*/,
                                 std::uint32_t /*output*/, std::int64_t /*now*/,
                                 detail::FailSafeRead& out) noexcept override {
        ++reads_;
        out.mode.code = SCADA_OK;
        out.mode.value.type = SCADA_TYPE_INT64;
        out.mode.value.quality = SCADA_QUALITY_GOOD;
        out.mode.value.value = static_cast<std::uint64_t>(OutputMode::AUTO);
        out.control = reads_ <= UP_READS ? detail::ControlRead::UP
                                         : detail::ControlRead::DOWN;
    }

private:
    static constexpr std::uint64_t UP_READS = 10;
    std::uint64_t reads_ = 0;
};

// The same with an output whose control is lost (#525's second part,
// D-351): at the end its APPLIED row goes back to PENDING and is
// journalled, and at the take-over of the reopened state the reopen's open
// at the safe value makes it APPLIED (D-351), each on the counted thread.
class GoneOutputAllocation : public GoneAllocation {
protected:
    [[nodiscard]] std::string tree() const override {
        return one_device(
                   "          - { name: button, max_age: 10ms, address: { "
                   "line: 3, direction: input } }\n"
                   "          - { name: lamp, access: rw, storage: volatile, "
                   "address: { line: 5, direction: output, at_start: hold } "
                   "}\n") +
               "outputs:\n"
               "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
               "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
               "on_control_loss: { action: safe, after: 0s }, "
               "on_generation_change: hold }\n";
    }
    [[nodiscard]] detail::ScanOrderHost& host() override { return host_; }

private:
    LostHost host_;
};

TEST_F(GoneOutputAllocation, AnOutputsEndAndItsReopenAllocateNothing) {
    EXPECT_EQ(counted(GoneCycles{.from = 0, .to = 5'000, .gone_at = 2'000}),
              0U);
    EXPECT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(engine_->fail_safe_state(0), detail::FailSafeState::PENDING);
    HalChannelState* const reopened = take_back_and_reopen();
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(counted(GoneCycles{.from = 5'000,
                                 .to = CYCLES,
                                 .hand_at = 7'000,
                                 .reopened = reopened}),
              0U);
    EXPECT_TRUE(slot_.adopted());
    // The reopen's open at the safe value is the row's write (D-351): no
    // second set_safe_state.
    EXPECT_EQ(engine_->counts(0).safe_writes, 1U);
    EXPECT_EQ(engine_->fail_safe_state(0), detail::FailSafeState::APPLIED);
}

// The records waiting in the journal of `engine`, taken.
std::vector<detail::FailSafeRecord> take_records(ScanEngine& engine) {
    std::vector<detail::FailSafeRecord> records;
    detail::FailSafeRecord record{};
    while (engine.take_fail_safe_record(record)) {
        records.push_back(record);
    }
    return records;
}

// The same with control up throughout: the reopen's record of a row in
// normal control (#640, D-399), on the counted thread.
class NormalReopenAllocation : public GoneOutputAllocation {
protected:
    [[nodiscard]] detail::ScanOrderHost& host() override {
        return test::no_control();
    }
};

TEST_F(NormalReopenAllocation, AReopenInNormalControlAllocatesNothing) {
    EXPECT_EQ(counted(GoneCycles{.from = 0, .to = 5'000, .gone_at = 2'000}),
              0U);
    HalChannelState* const reopened = take_back_and_reopen();
    ASSERT_NE(reopened, nullptr);
    (void)take_records(*engine_);
    EXPECT_EQ(counted(GoneCycles{.from = 5'000,
                                 .to = CYCLES,
                                 .hand_at = 7'000,
                                 .reopened = reopened}),
              0U);
    const std::vector<detail::FailSafeRecord> records = take_records(*engine_);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records.front().event, detail::FailSafeEvent::REOPEN);
    EXPECT_EQ(records.front().to, detail::FailSafeState::NONE);
}

// The calling thread's minor faults so far, or -1.
long minor_faults() noexcept {
    rusage usage{};
    if (::getrusage(RUSAGE_THREAD, &usage) != 0) {
        return -1;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the C library declares these fields of rusage inside unions
    return usage.ru_minflt;
}

// The journal of the largest simulator's outputs filled whole by a thread
// that never touched it: no page of the ring is touched for the first time
// there, since the constructor wrote every slot (#640, D-399). A page that
// was not would fault, and under MCL_ONFAULT be locked, in the scan's cycle
// (D-312, #557). Its pages are not locked here, so this holds without
// privileges.
TEST(FailSafeJournalFaults, FillingTheRingFaultsNothingIn) {
    ASSERT_EQ(unevictable_compaction_refusal(), "");
    constexpr std::size_t ROWS = 4096;
    constexpr std::size_t CAPACITY = detail::fail_safe_journal_capacity(ROWS);
    CompiledOutput output;
    output.fail_safe.safe = OrderChoice{};
    const std::vector<const CompiledOutput*> outputs(ROWS, &output);
    detail::FailSafeTable table(outputs, 0, 0, CAPACITY);
    long before = -1;
    long after = -1;
    std::thread producer([&] {
        // The first call and the first reading touch what they need.
        table.reopened(0, 1, true);
        before = minor_faults();
        before = minor_faults();
        for (std::size_t made = 1; made < CAPACITY; ++made) {
            table.reopened(static_cast<std::uint32_t>(made % ROWS), 1, true);
        }
        after = minor_faults();
    });
    producer.join();
    ASSERT_GE(before, 0);
    EXPECT_EQ(after - before, 0) << unevictable_compaction_note();
    EXPECT_EQ(table.unjournalled(), 0U);
    table.reopened(0, 2, true);  // the ring was full
    EXPECT_EQ(table.unjournalled(), 1U);
}

// The command thread's part, inside the counted thread: before each read
// it reads the outcomes posted and fills the link again to its capacity
// with orders of the lamp, so that every cycle runs with a full queue
// (conformance test 3; D-265). Admitting and reading allocate nothing.
class OrderFeeder {
public:
    // With `stop`, the stop is requested at the cycle `stop_at`, so that
    // every later order is ended ABORTED NOT_STARTED (D-254).
    OrderFeeder(OrderLink& link, const Order& order, ReadPattern pattern,
                ScanEngine* stop = nullptr, std::uint64_t stop_at = 0)
        : link_(&link),
          order_(order),
          pattern_(pattern),
          stop_(stop),
          stop_at_(stop_at) {}

    void operator()() noexcept {
        pattern_();
        if (stop_ != nullptr && ++cycles_ == stop_at_) {
            (void)stop_->request_fail_safe_shutdown();
        }
        detail::Outcome outcome{};
        while (link_->take_outcome(outcome)) {
            ++answered_;
        }
        while (link_->in_flight() < link_->capacity()) {
            Order next = order_;
            next.ticket = ++tickets_;
            next.list = (tickets_ % 2) == 0 ? OrderList::OFF : OrderList::ON;
            // The epoch check 8 would read now.
            next.epoch = link_->device(next.device).epoch();
            if (!link_->admit(next)) {
                break;
            }
        }
    }

private:
    OrderLink* link_;
    Order order_;
    ReadPattern pattern_;
    ScanEngine* stop_;
    std::uint64_t stop_at_;
    std::uint64_t cycles_ = 0;
    std::uint64_t tickets_ = 0;
    std::uint64_t answered_ = 0;
};

// An operator order of the lamp, output 0 of d1, that never expires.
Order lamp_order() {
    Order order{};
    order.device = 0;
    order.output = 0;
    order.request.source = SCADA_SOURCE_OPERATOR;
    order.request.expiry_mono_ns = std::numeric_limits<std::int64_t>::max();
    return order;
}

// The channel open on the test HAL, with an order link of 4 to the
// command thread's eventfd.
class FullOrderQueue : public ::testing::Test {
protected:
    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, scanned_tree());
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
        link_ = std::make_unique<OrderLink>(
            4, config_.channels.at(0).devices.size());
        ASSERT_TRUE(link_->open(wake_.get()).ok());
    }

    [[nodiscard]] TestLines& lines() { return lines_; }
    [[nodiscard]] const TestHal& hal() const { return hal_; }
    [[nodiscard]] OrderLink& link() { return *link_; }
    [[nodiscard]] ScanChannel channel(TagSink& tags) {
        return ScanChannel{.compiled = &config_.channels.at(0),
                           .state = state_.get(),
                           .tags = &tags,
                           .link = link_.get(),
                           .host = &test::no_control()};
    }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    std::unique_ptr<OrderLink> link_;
};

TEST_F(FullOrderQueue, TenThousandCyclesAllocateNothing) {
    ReadClock clock;
    NullTags tags;
    const std::array<ScanChannel, 1> channels{channel(tags)};
    auto made = ScanEngine::create(hal(), channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    ScanWorker worker(*engine, 1, 0);
    // Set before the count: assigning a std::function may allocate. Every
    // 23rd read fails, so the devices go DEMOTED and come back after
    // RECOVERY_CYCLES OK reads, over and over, inside the count (D-344).
    lines().before_read = OrderFeeder(link(), lamp_order(),
                                      ReadPattern(lines(), clock, worker, 23));
    const std::uint64_t counted =
        allocations_on_a_thread([&worker] { worker.run(); });
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(worker.progress(), CYCLES);
    // About 430 episodes, and the last read was OK.
    EXPECT_GT(engine->demotions(0, 0).count, 400U);
    // One line: one order written per cycle while the device runs, about
    // 10 cycles in 23; refused while it is DEMOTED and in the cycle after
    // its return, whose orders carry the old epoch.
    EXPECT_GT(engine->counts(0).orders_written, CYCLES / 4);
}

// The stop at cycle 9,000 with the queue kept full (D-254): its on_shutdown
// write and every later order ended ABORTED NOT_STARTED, inside the
// counted thread.
TEST_F(FullOrderQueue, TheStopWithAFullQueueAllocatesNothing) {
    ReadClock clock;
    NullTags tags;
    const std::array<ScanChannel, 1> channels{channel(tags)};
    auto made = ScanEngine::create(hal(), channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    ScanWorker worker(*engine, 1, 0);
    lines().before_read =
        OrderFeeder(link(), lamp_order(), ReadPattern(lines(), clock, worker),
                    engine.get(), 9'000);
    const std::uint64_t counted =
        allocations_on_a_thread([&worker] { worker.run(); });
    EXPECT_EQ(counted, 0U);
    // The stop was taken, and about 1,000 cycles ran after it.
    EXPECT_EQ(engine->stop_progress().taken, 1U);
    EXPECT_EQ(worker.progress(), CYCLES);
    // No order written after the stop's cycle.
    EXPECT_LE(engine->counts(0).orders_written, 9'001U);
}

// One cycle of the fail-safe allocation test below: every row is
// evaluated, offered its write and answered by turns with each HAL result;
// a request, a spent limit, a drain of the journal, a generation limit and
// a reattach come now and then.
void fail_safe_cycle(detail::FailSafeTable& table,
                     const detail::RefusalHandover& handover,
                     const TagReading& mode, std::uint64_t cycle) {
    constexpr std::array<HalWriteResult, 4> RESULTS{
        HalWriteResult::REFUSED, HalWriteResult::UNKNOWN,
        HalWriteResult::NOT_WRITTEN, HalWriteResult::OK};
    const auto now = static_cast<std::int64_t>(cycle) * MILLISECOND_NS;
    scada_proc_status_t status{};
    status.down = (cycle / 50) % 3 == 0 ? 0 : 1;
    const detail::FailSafeInput input{
        .mode = mode,
        .control = detail::judge_control(SCADA_OK, status,
                                         handover.refused_fresh(now, 1)),
        .device_usable = cycle % 97 != 0};
    for (std::uint32_t row = 0; row < table.rows(); ++row) {
        if (cycle % 211 == row) {
            table.order_accepted(
                row, now,
                cycle % 2 == 0 ? SCADA_SOURCE_AUTO : SCADA_SOURCE_OPERATOR);
        }
        table.evaluate(row, now, input);
        detail::FailSafeWrite write{};
        if (table.due(row, now, write)) {
            table.result(row, now, RESULTS.at((cycle + row) % RESULTS.size()));
        }
        if (cycle % 389 == row) {
            table.limit_spent(row, now);
        }
    }
    if (cycle % 3 == 0) {
        detail::FailSafeRecord record{};
        while (table.take_record(record)) {
        }
    }
    if (cycle % 2'503 == 2'000) {
        table.generation_limit(now);
    }
    if (cycle % 2'503 == 2'100) {
        table.attach(now);
    }
}

// The fail-safe table on the scan thread (8.13; #287 slice 287-c, D-253):
// 10,000 cycles of control coming and going, writes refused, timed out,
// not written and applied, a spent limit, a superseding request, the
// journal full and drained, a generation limit, a reattach and the stop.
TEST(ScanAllocation, TenThousandFailSafeStepsAllocateNothing) {
    CompiledOutput output;
    output.fail_safe.on_shutdown = FailSafeAction::SAFE;
    output.fail_safe.on_control_loss = FailSafeAction::SAFE;
    output.fail_safe.on_generation_change = FailSafeAction::HOLD;
    output.fail_safe.retry_ns = MILLISECOND_NS;
    output.fail_safe.max_refusals = 3;
    output.fail_safe.safe = OrderChoice{.list = OrderList::VALUE};
    std::array<const CompiledOutput*, 4> outputs{&output, &output, &output,
                                                 &output};
    detail::FailSafeTable table(outputs, 5 * MILLISECOND_NS, 0, 8);
    detail::RefusalHandover handover;
    handover.publish(1, true);
    TagReading mode{};
    mode.code = SCADA_OK;
    mode.value.type = SCADA_TYPE_INT64;
    mode.value.quality = SCADA_QUALITY_GOOD;
    mode.value.value = static_cast<std::uint64_t>(OutputMode::AUTO);
    const std::uint64_t counted = allocations_on_a_thread([&] {
        for (std::uint64_t cycle = 0; cycle < CYCLES; ++cycle) {
            fail_safe_cycle(table, handover, mode, cycle);
        }
        table.shutdown(static_cast<std::int64_t>(CYCLES) * MILLISECOND_NS);
    });
    EXPECT_EQ(counted, 0U);
    EXPECT_GT(table.unjournalled(), 0U);
}

// A host whose controller comes and goes every 50 reads, in AUTO.
class FlappingHost final : public detail::ScanOrderHost {
public:
    SCADA_RT [[nodiscard]] bool auto_allowed(
        std::uint32_t /*device*/, std::uint32_t /*output*/) noexcept override {
        return true;
    }
    SCADA_RT void fail_safe_read(std::uint32_t /*device*/,
                                 std::uint32_t /*output*/, std::int64_t /*now*/,
                                 detail::FailSafeRead& out) noexcept override {
        ++reads_;
        out.mode.code = SCADA_OK;
        out.mode.value.type = SCADA_TYPE_INT64;
        out.mode.value.quality = SCADA_QUALITY_GOOD;
        out.mode.value.value = static_cast<std::uint64_t>(OutputMode::AUTO);
        out.control = (reads_ / 50) % 2 == 0 ? detail::ControlRead::UP
                                             : detail::ControlRead::DOWN;
    }

private:
    std::uint64_t reads_ = 0;
};

// The faults of the fail-safe allocation test, by turns.
void vary_lines(TestLines& lines, std::uint64_t cycle) noexcept {
    switch (cycle % 11) {
        case 3:
            lines.refusing_writes = 1;
            break;
        case 5:
            lines.unknown_writes = 1;
            break;
        case 7:
            lines.failing_safe = 1;
            break;
        default:
            break;
    }
    lines.unusable = cycle % 13 == 0;
}

// The command thread's side, as serve_fail_safe would do it, and the
// journal's reader.
void serve_and_drain(detail::FailSafeBudgets& budgets, ScanEngine& engine,
                     std::int64_t& expiry) noexcept {
    detail::BudgetUse use{};
    while (budgets.take_use(use)) {
    }
    if (budgets.state(0) == detail::BudgetSlot::WANTED) {
        (void)budgets.grant(0, expiry++);
    }
    detail::FailSafeRecord record{};
    while (engine.take_fail_safe_record(record)) {
    }
}

// The cycles of the fail-safe allocation test: a generation limit at
// 6,000 and the stop at 9,000.
void run_fail_safe_cycles(ReadClock& clock, TestLines& lines,
                          ScanEngine& engine,
                          detail::FailSafeBudgets& budgets) noexcept {
    std::int64_t expiry = 1;
    for (std::uint64_t cycle = 0; cycle < CYCLES; ++cycle) {
        clock.tick();
        vary_lines(lines, cycle);
        if (cycle == 6'000) {
            engine.request_generation_limit();
        }
        if (cycle == 9'000) {
            engine.request_fail_safe_shutdown();
        }
        engine.scan();
        serve_and_drain(budgets, engine, expiry);
    }
}

// The fail-safe part of the scan cycle (D-272): 10,000 cycles of a limited
// output whose controller comes and goes, its writes granted, refused,
// timed out, not written and failed by turns, a generation limit and the
// stop, with the command thread's side of the budget in the counted thread
// too.
TEST(ScanAllocation, TenThousandFailSafeCyclesAllocateNothing) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(
        hal, one_device("          - { name: lamp, access: rw, storage: "
                        "volatile, write_limits: { max_per_day: 100000 }, "
                        "address: { line: 5, direction: output, at_start: "
                        "hold } }\n") +
                 "outputs:\n"
                 "  - { name: lamp_cmd, area: a, safe_state: off, kind: "
                 "single, target: d1.lamp, no_feedback: true, on_shutdown: "
                 "safe, on_control_loss: { action: safe, after: 0s }, "
                 "on_generation_change: hold, failsafe_retry: 1s }\n");
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
              HalStatus::OK);
    ReadClock clock;
    NullTags tags;
    FlappingHost host;
    detail::FailSafeBudgets budgets(compiled.config.channels);
    ASSERT_EQ(budgets.size(), 1U);
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .state = state.get(),
                    .tags = &tags,
                    .host = &host}};
    auto made = ScanEngine::create(
        hal, channels, clock,
        detail::FailSafeSettings{.grace_ns = 0, .budgets = &budgets});
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    const std::uint64_t counted = allocations_on_a_thread(
        [&] { run_fail_safe_cycles(clock, lines, *engine, budgets); });
    EXPECT_EQ(counted, 0U);
    EXPECT_GT(engine->counts(0).safe_writes, 100U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
