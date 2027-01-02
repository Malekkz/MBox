// A protocol worker's order wake (driver interface contract 6.2; #622,
// D-400): an order posted to an idle channel is sent at the wake its
// eventfd gives, not at the worker's next timed wake. The worker runs on
// its own thread with a frozen clock, so its timed wakes are the counters'
// period and the stall watch's third, each at least 10 s of real time; the
// order's outcome must come well before either. A stop that comes after
// the loop's check and before its wait, with no order in progress, ends the
// wait at once too (D-400).

#include "../src/command_link.h"
#include "../src/event_log.h"
#include "../src/system_tags.h"
#include "../src/tag_writer.h"
#include "../src/worker.h"
#include "channel_builder.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/tag/scada_tag.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

using detail::Order;
using detail::OrderLink;
using detail::Outcome;
using detail::PointHandles;
using detail::SpaceNames;
using detail::SystemTagHandles;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

// How long the test waits for anything: far below the worker's timed wakes
// (WAKE_FLOOR), far above an order's way through an awake worker.
constexpr std::chrono::seconds LIMIT{2};
// The shortest timed wake the worker has here: the counters' period. The
// poll group's period and the stall watch's third are longer.
constexpr std::int64_t WAKE_FLOOR = 10 * SECOND;
// The teardown's bound on the stop: past every timed wake of the worker.
constexpr std::chrono::seconds TEARDOWN{60};
constexpr std::uint32_t TARGET = 50;  // the output's register
constexpr std::size_t CELLS = 4;      // the link's capacity

// One device, unit 1, with one point in a 60 s group and one setpoint
// output of one write to register TARGET, on TCP.
CompiledChannel idle_channel() {
    std::vector<CompiledPollGroup> groups{
        {.name = "idle", .period_ns = 60 * SECOND, .priority = 1}};
    CompiledChannel channel =
        make_channel({{.name = "d1", .unit_id = 1, .points = adjacent(0, 1)}},
                     ReadRules{.max_units = 64}, Pacing{}, std::move(groups));
    channel.transport = TransportKind::TCP;
    CompiledDevice& device = channel.devices[0];
    device.failure = FailureRules{.timeout_ns = 100 * MILLISECOND,
                                  .write_timeout_ns = 100 * MILLISECOND,
                                  .retries = 0,
                                  .demote_after = 3,
                                  .backoff_ns = SECOND,
                                  .backoff_max_ns = 4 * SECOND};
    WriteList list;
    list.size = 1;
    list.steps[0].unit_id = 1;
    list.steps[0].first = TARGET;
    list.steps[0].count = 1;
    device.outputs.push_back(CompiledOutput{.name = "d1.out",
                                            .point = 0,
                                            .kind = OutputKind::SETPOINT,
                                            .value = list});
    return channel;
}

// Writes nothing: the worker has no tag context here.
int no_write(scada_ctx* /*ctx*/, std::uint32_t /*handle*/,
             const scada_value* /*value*/) {
    return SCADA_OK;
}

// True once `ready` holds, within LIMIT.
template <class Ready>
bool within_limit(Ready ready) {
    const auto until = std::chrono::steady_clock::now() + LIMIT;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// True when `descriptor` is readable within LIMIT: a wait on the eventfd
// itself, with a time-out, never a sleep.
bool readable_within_limit(int descriptor) {
    pollfd entry{.fd = descriptor, .events = POLLIN, .revents = 0};
    const auto limit =
        std::chrono::duration_cast<std::chrono::nanoseconds>(LIMIT).count();
    const timespec left{.tv_sec = limit / SECOND, .tv_nsec = limit % SECOND};
    return ::ppoll(&entry, 1, &left, nullptr) == 1;
}

using Gate = std::function<bool(std::int64_t next_ns)>;

// True when `descriptor` is readable now, without reading it.
bool readable_now(int descriptor) {
    pollfd entry{.fd = descriptor, .events = POLLIN, .revents = 0};
    return ::poll(&entry, 1, 0) == 1;
}

class WorkerOrders : public ::testing::Test {
public:
    WorkerOrders()
        : channel_(idle_channel()),
          link_(CELLS, 1),
          worker_(nullptr, std::nullopt, clock_, &no_write) {
        bus_.map(1, 0, 0, 199);
    }
    ~WorkerOrders() override {
        // Long enough for a worker that missed the stop to reach its next
        // timed wake, so that its members outlive it; a test that needs the
        // stop sooner bounds it itself.
        worker_.request_stop();
        const auto until = std::chrono::steady_clock::now() + TEARDOWN;
        while (!worker_.returned() &&
               std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
        }
        EXPECT_TRUE(worker_.join_if_returned());
        if (outcome_wake_ >= 0) {
            (void)::close(outcome_wake_);
        }
    }
    WorkerOrders(const WorkerOrders&) = delete;
    WorkerOrders& operator=(const WorkerOrders&) = delete;
    WorkerOrders(WorkerOrders&&) = delete;
    WorkerOrders& operator=(WorkerOrders&&) = delete;

protected:
    // Starts the worker on the idle channel and waits for its device's
    // first poll to be answered (RUNNING). `gate`, if any, is the worker's
    // offer gate, asked in every turn after its step and before its wait
    // while it is not stopping, with the time the step asks to wake at
    // (Worker::set_offer_gate, a test hook).
    void start(Gate gate = {}) {
        outcome_wake_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        ASSERT_GE(outcome_wake_, 0);
        ASSERT_TRUE(link_.open(outcome_wake_).ok());
        ASSERT_TRUE(worker_.start().ok());
        std::vector<DeviceCaps> caps{
            protocol_.device_caps(channel_.devices[0])};
        // The stall watch's third, the cap of every wait, above WAKE_FLOOR.
        worker_.assign(channel_, protocol_, names_,
                       std::make_unique<SimTransport>(bus_, clock_, 0),
                       std::move(caps), 9 * WAKE_FLOOR, std::nullopt);
        worker_.set_link(&link_);
        if (gate) {
            worker_.set_offer_gate(std::move(gate));
        }
        ASSERT_TRUE(worker_.prepare().ok());
        SystemTagHandles system;
        system.write = &no_write;
        worker_.begin(PointHandles{}, std::move(system));
        ASSERT_TRUE(within_limit([this] {
            return link_.device(0).state() == DeviceStatus::RUNNING;
        }));
    }

    // Admits a write order of `value` to the output, as the command thread
    // does after its checks.
    // Its claim cell, or none when the link refused it.
    std::optional<std::uint32_t> post(std::uint64_t ticket,
                                      std::uint64_t value) {
        Order order{};
        order.ticket = ticket;
        order.epoch = link_.device(0).epoch();
        order.device = 0;
        order.point = 0;
        order.output = 0;
        order.request.expiry_mono_ns = clock_.monotonic_ns() + 60 * SECOND;
        order.value.pattern = value;
        order.value.width = 16;
        if (!link_.admit(order)) {
            return std::nullopt;
        }
        return order.cell;
    }

    // The worker, its order link and the command thread's outcome eventfd,
    // for the tests' checks and gates.
    [[nodiscard]] detail::Worker& worker() { return worker_; }
    [[nodiscard]] OrderLink& link() { return link_; }
    [[nodiscard]] int outcome_wake() const { return outcome_wake_; }

    // Waits for the next outcome: the outcome eventfd readable, its count
    // read so that it can be waited on again, and the outcome taken. None
    // when any of these does not come within the limit.
    std::optional<Outcome> next_outcome() {
        if (!readable_within_limit(outcome_wake_)) {
            return std::nullopt;
        }
        std::uint64_t count = 0;
        if (::read(outcome_wake_, &count, sizeof(count)) !=
            static_cast<ssize_t>(sizeof(count))) {
            return std::nullopt;
        }
        Outcome outcome{};
        if (!link_.take_outcome(outcome)) {
            return std::nullopt;
        }
        return outcome;
    }

private:
    CompiledChannel channel_;
    SimBus bus_;
    SimClock clock_;  // frozen: never moved while the worker runs
    TestProtocol protocol_;
    SpaceNames names_;
    OrderLink link_;
    detail::Worker worker_;
    int outcome_wake_ = -1;
};

// #622: the order wakes the worker, which takes it and sends it in the
// same turn. Before the fix the worker took it after its step and slept
// to its next timed wake, at least WAKE_FLOOR away, before sending it.
TEST_F(WorkerOrders, AnOrderToAnIdleChannelIsSentAtItsOrderWake) {
    start();
    ASSERT_TRUE(post(1, 0x1234).has_value());
    ASSERT_TRUE(readable_within_limit(outcome_wake()));
    Outcome outcome{};
    ASSERT_TRUE(link().take_outcome(outcome));
    EXPECT_EQ(outcome.ticket, 1U);
    EXPECT_EQ(outcome.status, SCADA_RESULT_OK);
    EXPECT_TRUE(outcome.sent);
}

// A second order, posted after the first was answered and the worker went
// back to its wait, is sent at its own wake too.
TEST_F(WorkerOrders, EachLaterOrderIsSentAtItsOwnWake) {
    start();
    for (std::uint64_t ticket = 1; ticket <= 3; ++ticket) {
        ASSERT_TRUE(post(ticket, 0x1000 + ticket).has_value());
        const std::optional<Outcome> outcome = next_outcome();
        if (!outcome.has_value()) {
            FAIL() << "no outcome for order " << ticket;
        }
        EXPECT_EQ(outcome->ticket, ticket);
        EXPECT_EQ(outcome->status, SCADA_RESULT_OK);
    }
}

// The stop eventfd wakes the end-of-turn wait unless the stop came with an
// order in progress (D-400). Before #622 a stop seen there was always left
// out, so a stop between the loop's check and the wait slept to the next
// timed wake.
TEST(StopWakesWait, WhenNotStopping) {
    EXPECT_TRUE(detail::stop_wakes_wait(false, false));
    EXPECT_TRUE(detail::stop_wakes_wait(false, true));
}

TEST(StopWakesWait, WhenStoppingWithNoOrderInProgress) {
    EXPECT_TRUE(detail::stop_wakes_wait(true, false));
}

TEST(StopWakesWait, NotWhenStoppingWithAnOrderInProgress) {
    EXPECT_FALSE(detail::stop_wakes_wait(true, true));
}

// The stop placed in the window, every run. The offer gate is asked in a
// turn after the loop checked for a stop and before the wait's arguments;
// it asks for the stop in the first idle turn, the first whose step asks
// to wake a second or more away (the clock is frozen at 0), with no order
// in progress. The wait must return at once and end the loop; before
// D-400 it left the stop eventfd out and slept to the counters' next due,
// WAKE_FLOOR away.
TEST_F(WorkerOrders, AStopInAnIdleTurnEndsTheWaitAtOnce) {
    std::atomic<bool> asked{false};
    start([this, &asked](std::int64_t next_ns) {
        if (next_ns >= SECOND && !asked.exchange(true)) {
            worker().request_stop();
        }
        return false;  // no offer is ever taken over here
    });
    ASSERT_TRUE(within_limit([&asked] { return asked.load(); }));
    EXPECT_TRUE(within_limit([this] { return worker().returned(); }));
}

// The order eventfd is read when the orders are taken (OrderLink::
// take_order), so that an idle worker waits on it again: at the first idle
// turn after an order's outcome it is not readable. Left readable, every
// wait would return at once and the idle worker would turn without end.
TEST_F(WorkerOrders, TheOrderWakeIsReadOnceTheOrdersAreTaken) {
    std::atomic<int> idle_after{0};  // 0: not yet; 1: clear; 2: readable
    // On the worker's thread: the outcome posted (the command thread's
    // eventfd readable, left unread here) and the turn idle.
    start([this, &idle_after](std::int64_t next_ns) {
        if (next_ns >= SECOND && idle_after.load() == 0 &&
            readable_now(outcome_wake())) {
            idle_after.store(readable_now(link().order_wake()) ? 2 : 1);
        }
        return false;
    });
    ASSERT_TRUE(post(1, 0x1234).has_value());
    ASSERT_TRUE(within_limit([&idle_after] { return idle_after.load() != 0; }));
    EXPECT_EQ(idle_after.load(), 1);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
