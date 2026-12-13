// A channel engine running the Modbus protocol allocates nothing (driver
// interface contract 2.5 and conformance test 3 for Modbus; #105, slice
// e-2a-2b-2): 10,000 rounds of polls whose answers go through every path of
// the protocol's `frame_state` and `decode` that a read can take, values of
// registers and bits, exceptions 01, 02 (a merged read split), 03, 04 (a
// refusal of service), 06, 08, 0A and 0B, a broken frame, a short answer,
// another transaction id, silence (time-outs, demotion and probes) and a
// connection the peer closes, with READ_NOW orders between them. Every
// allocation of this program is counted while the engine steps, as in the
// framework's test (engine_alloc_test.cpp of libscada-driver, D-180, D-236,
// D-240): `operator new`, the C library's `malloc`, `calloc` and `realloc`
// (wrapped by the linker, `--wrap`) and every `mmap` of the program's own
// code. The transport, clock, tags and host here allocate nothing
// themselves. The engine steps on a thread of its own, as a protocol
// worker's does. Not registered in the sanitizer builds, whose runtime
// allocates on its own.

#include "modbus_fixture.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"
#include "scada/drv_modbus/protocol.h"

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
#include <string>
#include <string_view>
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

// Allocations made while `armed`, by any thread.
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

namespace scada::drv_modbus::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes): the frame layout and the bench's parts

using driver::Clock;
using driver::IoStatus;
using driver::Transport;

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

// How unit 1 answers in a round. Unit 2 always answers with values.
enum class Answer : std::uint8_t {
    VALUES,
    EXCEPTION_01,
    EXCEPTION_02,
    EXCEPTION_03,
    EXCEPTION_04,
    EXCEPTION_06,
    EXCEPTION_08,
    EXCEPTION_0A,
    EXCEPTION_0B,
    BROKEN,
    SHORT,
    OTHER_TID,
    SILENT,
    CLOSED,
    KINDS
};

constexpr std::array<std::uint8_t, 8> EXCEPTION_CODES{0x01, 0x02, 0x03, 0x04,
                                                      0x06, 0x08, 0x0A, 0x0B};
constexpr std::size_t MBAP_BYTES = 7;
constexpr std::size_t REQUEST_BYTES = MBAP_BYTES + 5;

// A Modbus TCP server behind a fixed buffer: each read of functions 1 to 4
// is answered as `answer` says for unit 1, with values for unit 2. Every
// register reads 1, every bit 1. Nothing allocates.
class FixedModbus final : public Transport {
public:
    explicit FixedModbus(StepClock& clock) : clock_(&clock) {}
    void answer_with(Answer answer) noexcept { answer_ = answer; }
    // The peer closes the connection now: the next call that asks says so.
    // A round starts on a new connection, so that what the last round left
    // for its connection (points ABSENT, a merged read split) does not stop
    // this round's reads.
    void close_now() noexcept { peer_closed_ = open_; }
    [[nodiscard]] std::uint64_t answered(Answer answer) const noexcept {
        return *std::next(answered_.begin(),
                          static_cast<std::ptrdiff_t>(answer));
    }

    IoStatus connect(std::int64_t /*deadline_ns*/) noexcept override {
        open_ = true;
        return IoStatus::OK;
    }
    void close(bool /*abortive*/) noexcept override {
        open_ = false;
        length_ = 0;
    }
    [[nodiscard]] int poll_fd() const noexcept override { return -1; }
    bool closed_by_peer() noexcept override {
        const bool closed = peer_closed_;
        peer_closed_ = false;
        return closed;
    }
    IoStatus send(std::span<const std::byte> frame) noexcept override {
        if (!open_ || frame.size() < REQUEST_BYTES) {
            return IoStatus::CLOSED;
        }
        const auto unit = std::to_integer<std::uint8_t>(frame[6]);
        const auto function = std::to_integer<std::uint8_t>(frame[7]);
        const auto quantity = static_cast<std::size_t>(
            (std::to_integer<unsigned>(frame[10]) << 8U) |
            std::to_integer<unsigned>(frame[11]));
        const Answer answer = unit == 1 ? answer_ : Answer::VALUES;
        ++*std::next(answered_.begin(), static_cast<std::ptrdiff_t>(answer));
        closing_ = answer == Answer::CLOSED;
        length_ = 0;
        if (answer == Answer::SILENT || closing_) {
            return IoStatus::OK;
        }
        std::copy_n(frame.begin(), MBAP_BYTES + 2, answer_bytes_.begin());
        if (answer == Answer::OTHER_TID) {
            answer_bytes_[1] =
                static_cast<std::byte>(std::to_integer<unsigned>(frame[1]) + 1);
        }
        if (answer == Answer::BROKEN) {
            answer_bytes_[3] = std::byte{1};  // a protocol id other than 0
        }
        const auto code = static_cast<std::size_t>(answer);
        if (code >= static_cast<std::size_t>(Answer::EXCEPTION_01) &&
            code <= static_cast<std::size_t>(Answer::EXCEPTION_0B)) {
            answer_bytes_[7] = static_cast<std::byte>(function | 0x80U);
            answer_bytes_[8] = static_cast<std::byte>(
                *std::next(EXCEPTION_CODES.begin(),
                           static_cast<std::ptrdiff_t>(code - 1)));
            set_length(2);
            return IoStatus::OK;
        }
        std::size_t data = function <= 2 ? (quantity + 7) / 8 : 2 * quantity;
        if (answer == Answer::SHORT && data > 0) {
            --data;  // one byte short, its count and length agreeing
        }
        answer_bytes_[8] = static_cast<std::byte>(data);
        std::size_t index = 0;
        std::generate_n(std::next(answer_bytes_.begin(), MBAP_BYTES + 2), data,
                        [&index, function] {
                            const std::byte value =
                                function <= 2
                                    ? std::byte{0xFF}
                                    : static_cast<std::byte>(index % 2);
                            ++index;
                            return value;
                        });
        set_length(2 + data);
        return IoStatus::OK;
    }
    IoStatus receive(std::span<std::byte> into, std::int64_t deadline_ns,
                     std::size_t& received) noexcept override {
        received = 0;
        if (closing_) {
            closing_ = false;
            return IoStatus::CLOSED;
        }
        if (length_ == 0) {
            clock_->now_ns = std::max(clock_->now_ns, deadline_ns);
            return IoStatus::TIMEOUT;
        }
        clock_->now_ns += 1'000'000;  // 1 ms on the wire
        const std::size_t take = std::min(length_, into.size());
        std::copy_n(answer_bytes_.begin(), take, into.begin());
        received = take;
        length_ = 0;
        return IoStatus::OK;
    }
    bool discard_input() noexcept override { return false; }

private:
    // The MBAP length field and the bytes to send for a PDU of `pdu` bytes.
    void set_length(std::size_t pdu) noexcept {
        const std::size_t after_unit = pdu + 1;
        answer_bytes_[4] = static_cast<std::byte>(after_unit >> 8U);
        answer_bytes_[5] = static_cast<std::byte>(after_unit & 0xFFU);
        length_ = MBAP_BYTES - 1 + after_unit;
    }

    StepClock* clock_;
    std::array<std::byte, 300> answer_bytes_{};
    std::array<std::uint64_t, static_cast<std::size_t>(Answer::KINDS)>
        answered_{};
    std::size_t length_ = 0;
    Answer answer_ = Answer::VALUES;
    bool open_ = false;
    bool closing_ = false;
    bool peer_closed_ = false;
};

class NullTags final : public driver::TagSink {
public:
    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const driver::ProcessedSample& /*sample*/) noexcept override {}
    SCADA_RT void device_state(
        std::uint32_t /*device*/,
        driver::DeviceStatus /*state*/) noexcept override {}
};

class CountingHost final : public driver::OrderHost {
public:
    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t /*device*/) const noexcept override {
        return 0;
    }
    SCADA_RT bool auto_allowed(std::uint32_t /*device*/,
                               std::uint32_t /*output*/) noexcept override {
        return true;
    }
    SCADA_RT bool claim(std::uint64_t /*ticket*/) noexcept override {
        return true;
    }
    SCADA_RT void ended(const driver::OrderEnd& /*end*/) noexcept override {
        ++settled;
    }
    std::uint64_t settled = 0;
};

// d1 (unit 1): four adjacent holding registers, one merged read, and a
// coil; d2 (unit 2): one input register. Time-outs of 10 ms, no retries,
// demoted after 2 failures, probed after 1 s.
std::string bench_tree() {
    constexpr std::string_view KEYS =
        "        timeout: 10ms\n"
        "        retries: 0\n"
        "        demote_after: 2\n"
        "        backoff: 1s\n"
        "        backoff_max: 1s\n";
    std::string text = one_device(
        "          - { name: h1, poll_group: fast, address: { table: holding, "
        "register: 1, type: uint16 } }\n"
        "          - { name: h2, poll_group: fast, address: { table: holding, "
        "register: 2, type: uint16 } }\n"
        "          - { name: h3, poll_group: fast, address: { table: holding, "
        "register: 3, type: uint16 } }\n"
        "          - { name: h4, poll_group: fast, address: { table: holding, "
        "register: 4, type: uint16 } }\n"
        "          - { name: c1, poll_group: fast, address: { table: coil, "
        "register: 1 } }\n",
        KEYS,
        "type: tcp, host: 192.0.2.1, reconnect: { min: 100ms, max: 100ms }");
    text +=
        "      - name: d2\n"
        "        unit_id: 2\n";
    text += KEYS;
    text +=
        "        points:\n"
        "          - { name: i1, poll_group: fast, address: { table: input, "
        "register: 1, type: uint16 } }\n";
    return text;
}

class Bench {
public:
    explicit Bench(const driver::CompiledChannel& compiled)
        : channel(compiled) {
        engine.set_order_host(host);
    }

    // The engine built, both devices RUNNING after 1,000 steps: started
    // before the count begins.
    ::testing::AssertionResult start() {
        if (!engine.status().ok()) {
            return ::testing::AssertionFailure() << "no engine";
        }
        run(1'000);
        for (std::uint32_t device = 0; device < 2; ++device) {
            if (engine.failures().state(device) !=
                driver::DeviceStatus::RUNNING) {
                return ::testing::AssertionFailure()
                       << "device " << device << " not RUNNING";
            }
        }
        return ::testing::AssertionSuccess();
    }

    void run(int steps) {
        for (int step = 0; step < steps; ++step) {
            clock.now_ns = std::max(clock.now_ns, engine.step());
        }
    }
    // One round, on a new connection: unit 1 answers as `answer` says for 30
    // steps; every fifth
    // round, a READ_NOW of d1's first point.
    void round(std::uint64_t index) {
        constexpr auto KINDS = static_cast<std::uint64_t>(Answer::KINDS);
        transport.close_now();
        transport.answer_with(static_cast<Answer>(index % KINDS));
        if (index % 5 == 0) {
            ++ticket;
            engine.add_order(
                driver::EngineOrder{.ticket = ticket,
                                    .expiry_ns = clock.now_ns + 1'000'000'000,
                                    .device = 0,
                                    .point = 0,
                                    .read_now = true});
        }
        run(30);
    }

    const driver::CompiledChannel& channel;
    StepClock clock;
    FixedModbus transport{clock};
    NullTags tags;
    CountingHost host;
    ModbusProtocol protocol;
    driver::ChannelEngine engine{channel, protocol, transport, clock, tags};
    std::uint64_t ticket = 0;
};

// Runs `rounds` on a thread of their own, as a protocol worker runs its
// engine, counting the allocations of every thread from its start to its
// end: the thread's own creation and end are outside.
template <class Rounds>
std::uint64_t allocations_on_a_worker(const Rounds& rounds) {
    std::uint64_t counted_here = 0;
    std::thread worker([&rounds, &counted_here] {
        const std::uint64_t before = allocations.load();
        armed.store(true);
        rounds();
        armed.store(false);
        counted_here = allocations.load() - before;
    });
    worker.join();
    return counted_here;
}

// Every answer of `transport` was given more than 100 times.
::testing::AssertionResult every_answer_given(const FixedModbus& transport) {
    for (std::size_t kind = 0; kind < static_cast<std::size_t>(Answer::KINDS);
         ++kind) {
        if (transport.answered(static_cast<Answer>(kind)) <= 100U) {
            return ::testing::AssertionFailure()
                   << "answer " << kind << " given "
                   << transport.answered(static_cast<Answer>(kind)) << " times";
        }
    }
    return ::testing::AssertionSuccess();
}

TEST(ModbusEngineAllocation, TheCounterSeesAnAllocation) {
    const std::uint64_t before = allocations.load();
    armed.store(true);
    auto held = std::make_unique<std::array<std::byte, 64>>();
    armed.store(false);
    EXPECT_GE(allocations.load() - before, 1U);
    EXPECT_NE(held, nullptr);
}

TEST(ModbusEngineAllocation, TenThousandRoundsOfEveryAnswerAllocateNothing) {
    const Compiled compiled = compile_ok(bench_tree());
    ASSERT_EQ(compiled.config.channels.size(), 1U);
    Bench bench(compiled.config.channels.front());
    ASSERT_TRUE(bench.start());
    constexpr std::uint64_t ROUNDS = 10'000;
    const std::uint64_t counted_rounds = allocations_on_a_worker([&bench] {
        for (std::uint64_t round = 0; round < ROUNDS; ++round) {
            bench.round(round);
        }
    });
    EXPECT_EQ(counted_rounds, 0U);
    EXPECT_TRUE(every_answer_given(bench.transport));
    EXPECT_GT(bench.host.settled, 1'000U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::drv_modbus::test
