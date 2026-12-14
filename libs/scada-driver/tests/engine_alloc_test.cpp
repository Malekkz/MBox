// The order path of the channel engine makes no allocation (driver
// interface contract 2.5 and conformance test 3, for the write path;
// decision D-180): 10,000 orders over every end of a step and every
// refusal, a lost claim, a reconnect in the middle of a list and an expiry
// while unconnected included, with the polls between them. Every allocation of
// this program is counted while the engine steps, `operator new` and the C
// library's `malloc`, `calloc` and `realloc` (wrapped by the linker,
// `--wrap`, D-236), and every `mmap` of the program's own code, which is
// where LargeAllocator takes a block of 128 KiB or more (D-240): a step
// buffer grown past the threshold inside `step()` is counted; the transport,
// clock, tags and host here allocate nothing themselves. The engine steps on a
// thread of its own, as a protocol worker's does (DI conformance test 3). Not
// registered in the sanitizer builds, whose runtime allocates on its own.

#include "scada/driver/channel_engine.h"

#include "channel_builder.h"
#include "scada/common/large_allocator.h"
#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"
#include "scada/tag/types.h"
#include "test_protocol.h"

#include <gtest/gtest.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <new>
#include <span>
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
// A mapping counts as an allocation: LargeAllocator's blocks of 128 KiB or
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

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

class StepClock final : public Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return now_ns;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return now_ns + 1'000'000'000'000'000;
    }
    std::int64_t now_ns = 0;
};

// How the next write is answered.
// SECOND_FAILS: the first step of a list is answered, the send of the
// second fails and the connection is lost.
enum class Mode : std::uint8_t {
    OK,
    REFUSED,
    BUSY,
    SILENT,
    PARTIAL,
    FAIL,
    SECOND_FAILS
};

// Unit 1 of the test protocol behind a fixed buffer: every read is
// answered with zeros, every write as `mode` says; unit 2 never answers.
// While `down`, a connect fails. Nothing allocates.
class FixedTransport final : public Transport {
public:
    explicit FixedTransport(StepClock& clock) : clock_(&clock) {}
    void answer_writes(Mode mode) noexcept { mode_ = mode; }
    void set_down(bool down) noexcept { down_ = down; }

    IoStatus connect(std::int64_t /*deadline_ns*/) noexcept override {
        if (down_) {
            return IoStatus::FAILED;
        }
        open_ = true;
        return IoStatus::OK;
    }
    void close(bool /*abortive*/) noexcept override {
        open_ = false;
        length_ = 0;
    }
    [[nodiscard]] int poll_fd() const noexcept override { return -1; }
    bool closed_by_peer() noexcept override { return false; }
    IoStatus send(std::span<const std::byte> frame) noexcept override {
        if (!open_ || frame.size() < REQUEST_BYTES) {
            return IoStatus::CLOSED;
        }
        const bool write = frame[3] == WRITE_KIND;
        const bool second = write && mode_ == Mode::SECOND_FAILS &&
                            std::to_integer<unsigned>(frame[8]) == 51;
        if (second) {
            return IoStatus::FAILED;
        }
        if (write && mode_ == Mode::PARTIAL) {
            return IoStatus::PARTIAL;
        }
        if (write && mode_ == Mode::FAIL) {
            return IoStatus::FAILED;
        }
        const auto count = static_cast<std::size_t>(
            (std::to_integer<unsigned>(frame[9]) << 8U) |
            std::to_integer<unsigned>(frame[10]));
        std::fill(answer_.begin(), answer_.end(), std::byte{0});
        answer_[0] = frame[0];
        answer_[1] = frame[1];
        answer_[2] = frame[2];
        length_ = ANSWER_HEADER_BYTES;
        if (frame[2] != std::byte{1}) {
            length_ = 0;  // unit 2: silent
            return IoStatus::OK;
        }
        if (!write) {
            answer_[5] = static_cast<std::byte>(count);
            length_ += 2 * count;
            return IoStatus::OK;
        }
        switch (mode_) {
            case Mode::OK:
            case Mode::SECOND_FAILS:
                answer_[5] = static_cast<std::byte>(count);
                break;
            case Mode::REFUSED:
                answer_[3] = static_cast<std::byte>(AnswerStatus::REFUSED);
                answer_[5] = std::byte{22};
                break;
            case Mode::BUSY:
                answer_[3] = static_cast<std::byte>(AnswerStatus::BUSY);
                break;
            case Mode::SILENT:
            case Mode::PARTIAL:
            case Mode::FAIL:
                length_ = 0;
                break;
        }
        return IoStatus::OK;
    }
    IoStatus receive(std::span<std::byte> into, std::int64_t deadline_ns,
                     std::size_t& received) noexcept override {
        received = 0;
        if (length_ == 0) {
            clock_->now_ns = std::max(clock_->now_ns, deadline_ns);
            return IoStatus::TIMEOUT;
        }
        clock_->now_ns += 1'000'000;  // 1 ms on the wire
        const std::size_t take = std::min(length_, into.size());
        std::copy_n(answer_.begin(), take, into.begin());
        received = take;
        length_ = 0;
        return IoStatus::OK;
    }
    bool discard_input() noexcept override { return false; }

private:
    StepClock* clock_;
    std::array<std::byte, 256> answer_{};
    std::size_t length_ = 0;
    Mode mode_ = Mode::OK;
    bool open_ = false;
    bool down_ = false;
};

class NullTags final : public TagSink {
public:
    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const ProcessedSample& /*sample*/) noexcept override {}
    SCADA_RT void device_state(std::uint32_t /*device*/,
                               DeviceStatus /*state*/) noexcept override {}
};

// Ends counted; the claim of `lose` is lost (the stop took it), which
// settles that order with no end.
class CountingHost final : public OrderHost {
public:
    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t /*device*/) const noexcept override {
        return 0;
    }
    SCADA_RT bool auto_allowed(std::uint32_t /*device*/,
                               std::uint32_t /*output*/) noexcept override {
        return true;
    }
    SCADA_RT bool claim(std::uint64_t ticket) noexcept override {
        if (ticket == lose) {
            ++settled;
            ++lost_claims;
            return false;
        }
        return true;
    }
    SCADA_RT void ended(const OrderEnd& end) noexcept override {
        ++settled;
        const auto reason = static_cast<std::size_t>(end.answer.reason);
        if (reason < reasons.size()) {
            ++*std::next(reasons.begin(), static_cast<std::ptrdiff_t>(reason));
        }
    }
    [[nodiscard]] std::uint64_t count(Reason reason) const noexcept {
        return *std::next(reasons.begin(), static_cast<std::ptrdiff_t>(reason));
    }
    std::array<std::uint64_t, 64> reasons{};
    std::uint64_t settled = 0;
    std::uint64_t lost_claims = 0;
    std::uint64_t lose = 0;
};

TEST(EngineAllocation, TheCounterSeesAnAllocation) {
    const std::uint64_t before = allocations.load();
    armed.store(true);
    auto held = std::make_unique<std::array<std::byte, 64>>();
    armed.store(false);
    ASSERT_NE(held, nullptr);
    EXPECT_EQ(allocations.load(), before + 1);
}

// The case of a round: one of its step ends (the first six, as the modes),
// or a path to a refusal or a loss.
enum class Case : std::uint8_t {
    ANSWERED_OK,
    ANSWERED_REFUSED,
    ANSWERED_BUSY,
    SILENT,
    SEND_PARTIAL,
    SEND_FAILED,
    EXPIRED_AT_ADD,
    CLAIM_LOST,
    EPOCH_MOVED,
    NOT_RUNNING,
    DISABLED,
    NO_LIST,
    MIDDLE_OF_LIST,
    EXPIRED_UNCONNECTED,
    CASES
};

// Two devices of one channel: d1 answers, d2 never does. Each output sends
// a list of two steps, the second a fixed pattern. d1's output reads its
// point 0 back after the write (8.10; the review of PR 225, item 3).
CompiledChannel two_devices() {
    WriteList list;
    list.size = 2;
    list.steps[0].first = 50;
    list.steps[1].first = 51;
    list.steps[1].carries = WriteStep::Carries::FIXED;
    list.steps[1].pattern = 1;
    list.steps[1].width = 16;
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 1, 0)},
         {.name = "d2", .unit_id = 2, .points = adjacent(0, 1, 0)}},
        ReadRules{.max_units = 4});
    channel.connection.reconnect_min_ns = 1'000'000;
    channel.connection.reconnect_max_ns = 1'000'000;
    for (std::uint8_t unit = 1; unit <= 2; ++unit) {
        CompiledDevice& device = channel.devices[unit - 1U];
        device.failure.timeout_ns = 10'000'000;
        device.failure.write_timeout_ns = 10'000'000;
        list.steps[0].unit_id = unit;
        list.steps[1].unit_id = unit;
        device.outputs.push_back(
            CompiledOutput{.name = "out", .point = 0, .value = list});
    }
    CompiledOutput& read_back = channel.devices[0].outputs[0];
    read_back.feedback_points = {0, 0};
    read_back.feedback_count = 1;
    return channel;
}

class Bench {
public:
    Bench() { engine.set_order_host(host); }

    void run(int steps) {
        for (int step = 0; step < steps; ++step) {
            clock.now_ns = std::max(clock.now_ns, engine.step());
        }
    }
    // Steps until every order up to `ticket` is settled, at most 100 steps.
    void settle() {
        for (int step = 0; step < 100 && host.settled < ticket; ++step) {
            run(1);
        }
    }
    // One round of case `kind`: one order, two for EXPIRED_UNCONNECTED.
    void round(Case kind) {
        constexpr std::array<Mode, 6> MODES{Mode::OK,      Mode::REFUSED,
                                            Mode::BUSY,    Mode::SILENT,
                                            Mode::PARTIAL, Mode::FAIL};
        const auto mode = static_cast<std::size_t>(kind);
        transport.answer_writes(
            mode < MODES.size()
                ? *std::next(MODES.begin(), static_cast<std::ptrdiff_t>(mode))
                : Mode::OK);
        EngineOrder order = next_order();
        switch (kind) {
            case Case::EXPIRED_AT_ADD:
                order.expiry_ns = clock.now_ns - 1;  // check 11
                break;
            case Case::CLAIM_LOST:
                host.lose = order.ticket;
                break;
            case Case::EPOCH_MOVED:
                order.epoch = 1;
                break;
            case Case::NOT_RUNNING:
                order.device = 1;
                break;
            case Case::NO_LIST:
                order.list = OrderList::ON;
                break;
            case Case::MIDDLE_OF_LIST:
                transport.answer_writes(Mode::SECOND_FAILS);
                break;
            case Case::EXPIRED_UNCONNECTED:
                // A first order loses the connection, which stays down; the
                // second waits for one and expires unconnected (test 41).
                transport.set_down(true);
                transport.answer_writes(Mode::FAIL);
                engine.add_order(order);
                settle();
                order = next_order();
                order.expiry_ns = clock.now_ns + 5'000'000;
                break;
            default:
                break;
        }
        CompiledDevice& first = channel.devices[0];
        first.enabled = kind != Case::DISABLED;
        engine.add_order(order);
        first.enabled = true;
        settle();
        transport.set_down(false);
        // Demotion may follow a run of silent writes: give the device its
        // next poll, so that orders keep reaching the device.
        run(20);
    }

    // One READ_NOW round of `kind` (8.14): a read of d1, a probe of d2 (not
    // RUNNING: a probe, or BUSY within 10 s), a moved epoch, an expiry at
    // the add, and two of one point at once (the second BUSY).
    void read_round(std::uint64_t kind) {
        EngineOrder order = next_order();
        order.read_now = true;
        switch (kind % 5) {
            case 1:
                order.device = 1;
                break;
            case 2:
                order.epoch = 1;
                break;
            case 3:
                order.expiry_ns = clock.now_ns;
                break;
            case 4: {
                engine.add_order(order);
                order = next_order();
                order.read_now = true;
                break;
            }
            default:
                break;
        }
        engine.add_order(order);
        settle();
        run(20);
    }

    CompiledChannel channel = two_devices();
    StepClock clock;
    FixedTransport transport{clock};
    NullTags tags;
    CountingHost host;
    TestProtocol protocol;
    ChannelEngine engine{channel, protocol, transport, clock, tags};
    std::uint64_t ticket = 0;

private:
    EngineOrder next_order() {
        ++ticket;
        return EngineOrder{.ticket = ticket,
                           .expiry_ns = clock.now_ns + 1'000'000'000,
                           .pattern = ticket,
                           .width = 16};
    }
};

// Runs `rounds` on a thread of their own, as a protocol worker runs its
// engine, counting the allocations of every thread from its start to its
// end: the thread's own creation and end are outside.
template <class Rounds>
std::uint64_t allocations_on_a_worker(const Rounds& rounds) {
    std::uint64_t counted = 0;
    std::thread worker([&rounds, &counted] {
        const std::uint64_t before = allocations.load();
        armed.store(true);
        rounds();
        armed.store(false);
        counted = allocations.load() - before;
    });
    worker.join();
    return counted;
}

// Every path ran: each case is about 700 rounds.
void expect_every_path(const CountingHost& host) {
    EXPECT_GT(host.lost_claims, 100U);
    for (const Reason reason :
         {Reason::NONE, Reason::NO_RESPONSE, Reason::BUSY, Reason::COMM_FAIL,
          Reason::EXPIRED_BEFORE_SEND, Reason::DEVICE_UNAVAILABLE,
          Reason::CONFIG_MISMATCH, Reason::NOT_SUPPORTED, Reason::PARTIAL}) {
        EXPECT_GT(host.count(reason), 100U) << static_cast<unsigned>(reason);
    }
}

TEST(EngineAllocation, TheWritePathAllocatesNothingOnAnyOfItsEnds) {
    Bench bench;
    ASSERT_TRUE(bench.engine.status().ok());
    // Started and RUNNING before the count begins.
    bench.run(1'000);
    ASSERT_EQ(bench.engine.failures().state(0), DeviceStatus::RUNNING);
    ASSERT_NE(bench.engine.failures().state(1), DeviceStatus::RUNNING);
    constexpr auto CASES = static_cast<std::uint64_t>(Case::CASES);
    constexpr std::uint64_t ROUNDS = 10'000;
    const std::uint64_t counted = allocations_on_a_worker([&bench] {
        for (std::uint64_t round = 0; round < ROUNDS; ++round) {
            bench.round(static_cast<Case>(round % CASES));
        }
    });
    EXPECT_EQ(bench.host.settled, bench.ticket);
    EXPECT_EQ(counted, 0U);
    expect_every_path(bench.host);
}

// Where the count's own check puts each address it allocates: an
// allocation whose result is never used may be dropped by the optimiser (a
// new-expression may be elided, and a `malloc` freed unused removed), which
// the release build did (3 of 4 counted on ARM64).
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): the volatile sink the optimiser must write to
void* volatile escaped = nullptr;

TEST(EngineAllocation, TheCountSeesTheCLibrarysAllocator) {
    // The count's own check: a `malloc`, a `calloc` and a `realloc` on the
    // worker thread are three allocations, and `operator new`, called as a
    // function (which is never elided), one.
    const std::uint64_t counted = allocations_on_a_worker([] {
        // NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory): what the count must see
        void* memory = std::malloc(8);  // NOLINT(scada-banned)
        escaped = memory;
        void* zeroed = std::calloc(2, 8);  // NOLINT(scada-banned)
        escaped = zeroed;
        void* grown = std::realloc(memory, 64);  // NOLINT(scada-banned)
        escaped = grown;
        std::free(zeroed);                             // NOLINT(scada-banned)
        std::free(grown != nullptr ? grown : memory);  // NOLINT(scada-banned)
        void* boxed = ::operator new(sizeof(int));
        escaped = boxed;
        ::operator delete(boxed);
        // NOLINTEND(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory)
    });
    escaped = nullptr;
    EXPECT_EQ(counted, 4U);
}

TEST(EngineAllocation, TheCountSeesALargeBlockMapping) {
    // A block of LARGE_BLOCK_BYTES from LargeAllocator is one mapping and
    // nothing else (D-240): what a step buffer grown past the threshold
    // inside step() would cost.
    const std::uint64_t counted = allocations_on_a_worker([] {
        LargeVector<std::byte> block(LARGE_BLOCK_BYTES);
        escaped = block.data();
    });
    escaped = nullptr;
    EXPECT_EQ(counted, 1U);
}

TEST(EngineAllocation, TheReadNowPathAllocatesNothing) {
    // PR 219, item 9: READ_NOW on each of its ends, after the start.
    Bench bench;
    ASSERT_TRUE(bench.engine.status().ok());
    bench.run(1'000);
    ASSERT_EQ(bench.engine.failures().state(0), DeviceStatus::RUNNING);
    constexpr std::uint64_t ROUNDS = 5'000;
    const std::uint64_t counted = allocations_on_a_worker([&bench] {
        for (std::uint64_t round = 0; round < ROUNDS; ++round) {
            bench.read_round(round);
        }
    });
    EXPECT_EQ(bench.host.settled, bench.ticket);
    EXPECT_EQ(counted, 0U);
    for (const Reason reason :
         {Reason::NONE, Reason::BUSY, Reason::DEVICE_UNAVAILABLE,
          Reason::EXPIRED_BEFORE_SEND}) {
        EXPECT_GT(bench.host.count(reason), 100U)
            << static_cast<unsigned>(reason);
    }
}

// A channel of one device with `count` STRING points of one unit each.
CompiledChannel strings(std::uint32_t count) {
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, count, 0)}},
        ReadRules{.max_units = 4});
    for (CompiledPoint& point : channel.devices[0].points) {
        point.rules.tag_type = tag::TagType::STRING;
        point.rules.raw_kind = RawKind::STRING;
    }
    return channel;
}

// Allocations made while an engine of `channel` is built; freed after.
std::uint64_t building(const CompiledChannel& channel) {
    StepClock clock;
    FixedTransport transport{clock};
    NullTags tags;
    const TestProtocol protocol;
    const std::uint64_t before = allocations.load();
    armed.store(true);
    auto engine = std::make_unique<ChannelEngine>(channel, protocol, transport,
                                                  clock, tags);
    armed.store(false);
    const std::uint64_t counted = allocations.load() - before;
    EXPECT_TRUE(engine->status().ok());
    engine.reset();
    return counted;
}

TEST(EngineAllocation, BuildingAnEngineTakesOneTextBlockForItsStrings) {
    // #400: an engine's STRING points keep their text in rooms of one
    // block (D-240), so building one takes as many allocations for 400
    // such points as for 4; one malloc a point left the heap holes that
    // moved the one-arena gate.
    const std::uint64_t few = building(strings(4));
    const std::uint64_t many = building(strings(400));
    EXPECT_GT(few, 0U);
    EXPECT_EQ(many, few);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver::test
