// The order path of the channel engine makes no allocation (driver
// interface contract 2.5 and conformance test 3, for the write path;
// decision D-180): 10,000 orders over every end of a step, error paths
// included, with the polls between them. Every allocation of this program
// is counted while the engine steps; the transport, clock, tags and host
// here allocate nothing themselves. Not registered in the sanitizer
// builds, whose runtime allocates on its own.

#include "scada/driver/channel_engine.h"

#include "channel_builder.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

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

namespace {

// Allocations made while `armed`, by any thread: the counter of this test
// program, which the replaced allocator below must reach.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables,cppcoreguidelines-owning-memory)
std::atomic<bool> armed{false};
std::atomic<std::uint64_t> allocations{0};

void* counted(std::size_t size) {
    if (armed.load(std::memory_order_relaxed)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
    }
    // NOLINTNEXTLINE(scada-banned,cppcoreguidelines-no-malloc,hicpp-no-malloc): the replaced global allocator itself
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables,cppcoreguidelines-owning-memory)

}  // namespace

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
enum class Mode : std::uint8_t { OK, REFUSED, BUSY, SILENT, PARTIAL, FAIL };

// One unit of the test protocol behind a fixed buffer: every read is
// answered with zeros, every write as `mode` says. Nothing allocates.
class FixedTransport final : public Transport {
public:
    explicit FixedTransport(StepClock& clock) : clock_(&clock) {}
    void answer_writes(Mode mode) noexcept { mode_ = mode; }

    IoStatus connect(std::int64_t /*deadline_ns*/) noexcept override {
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
        if (!write) {
            answer_[5] = static_cast<std::byte>(count);
            length_ += 2 * count;
            return IoStatus::OK;
        }
        switch (mode_) {
            case Mode::OK:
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
};

class NullTags final : public TagSink {
public:
    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const ProcessedSample& /*sample*/) noexcept override {}
    SCADA_RT void device_state(std::uint32_t /*device*/,
                               DeviceStatus /*state*/) noexcept override {}
};

class CountingHost final : public OrderHost {
public:
    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t /*device*/) const noexcept override {
        return 0;
    }
    SCADA_RT bool claim(std::uint64_t /*ticket*/) noexcept override {
        return true;
    }
    SCADA_RT void ended(const OrderEnd& /*end*/) noexcept override { ++ends; }
    std::uint64_t ends = 0;
};

TEST(EngineAllocation, TheCounterSeesAnAllocation) {
    const std::uint64_t before = allocations.load();
    armed.store(true);
    auto held = std::make_unique<std::array<std::byte, 64>>();
    armed.store(false);
    ASSERT_NE(held, nullptr);
    EXPECT_EQ(allocations.load(), before + 1);
}

TEST(EngineAllocation, TheWritePathAllocatesNothingOnAnyOfItsEnds) {
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 1, 0)}},
        ReadRules{.max_units = 4});
    channel.connection.reconnect_min_ns = 1'000'000;
    channel.connection.reconnect_max_ns = 1'000'000;
    CompiledDevice& device = channel.devices[0];
    device.failure.timeout_ns = 10'000'000;
    device.failure.write_timeout_ns = 10'000'000;
    WriteList list;
    list.size = 2;
    list.steps[0].unit_id = 1;
    list.steps[0].first = 50;
    list.steps[1].unit_id = 1;
    list.steps[1].first = 51;
    list.steps[1].carries = WriteStep::Carries::FIXED;
    list.steps[1].pattern = 1;
    list.steps[1].width = 16;
    device.outputs.push_back(
        CompiledOutput{.name = "d1.out", .point = 0, .value = list});
    StepClock clock;
    FixedTransport transport(clock);
    NullTags tags;
    CountingHost host;
    const TestProtocol protocol;
    ChannelEngine engine(channel, protocol, transport, clock, tags);
    engine.set_order_host(host);
    ASSERT_TRUE(engine.status().ok());
    // Started and RUNNING before the count begins.
    for (int step = 0; step < 1'000; ++step) {
        clock.now_ns = std::max(clock.now_ns, engine.step());
    }
    ASSERT_EQ(engine.failures().state(0), DeviceStatus::RUNNING);
    constexpr std::array<Mode, 6> MODES{Mode::OK,      Mode::REFUSED,
                                        Mode::BUSY,    Mode::SILENT,
                                        Mode::PARTIAL, Mode::FAIL};
    constexpr std::uint64_t ORDERS = 10'000;
    const std::uint64_t before = allocations.load();
    armed.store(true);
    for (std::uint64_t ticket = 1; ticket <= ORDERS; ++ticket) {
        transport.answer_writes(*std::next(
            MODES.begin(), static_cast<std::ptrdiff_t>(ticket % MODES.size())));
        // Every 7th order has expired already: check 11's path.
        const std::int64_t expiry =
            ticket % 7 == 0 ? clock.now_ns - 1 : clock.now_ns + 1'000'000'000;
        engine.add_order(EngineOrder{.ticket = ticket,
                                     .expiry_ns = expiry,
                                     .pattern = ticket,
                                     .width = 16});
        for (int step = 0; step < 100 && host.ends < ticket; ++step) {
            clock.now_ns = std::max(clock.now_ns, engine.step());
        }
        // Demotion may follow a run of silent writes: give the device its
        // next poll, so that orders keep reaching the device.
        for (int step = 0; step < 20; ++step) {
            clock.now_ns = std::max(clock.now_ns, engine.step());
        }
    }
    armed.store(false);
    EXPECT_EQ(host.ends, ORDERS);
    EXPECT_EQ(allocations.load() - before, 0U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver::test
