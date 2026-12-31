// The probe of conformance test 29 (driver interface contract 2.5, 13.3;
// #287, D-252, D-265): the scan loop of local I/O on this program's main
// thread, which the tracer follows, between the trace markers. 300 cycles
// of 1 ms on the test HAL, every 20th read failing. With no argument the
// channel takes no orders. With `--orders` a second thread, which the
// tracer does not follow, plays the command thread: it keeps the link full
// of orders of the one output and reads their outcomes, so that the scan
// thread's order calls are traced. With `--orders-full-wake` the same, with
// the command thread's eventfd counter full and never read, so that every
// wake meets EAGAIN. With `--orders-idle` the link is there and no order
// comes. With orders, the run goes on past 300 cycles until one order has
// been written, and fails at 30,000 (#669). It prints one line: "cycles=N
// failures=F slow=S overruns=O answered=A written=W order_fd=R
// command_fd=C still_full=B answers=S:R=N,...": `still_full` is 1 when the
// command thread's eventfd counter is still full after the run, and
// `answers` counts the outcomes read by status and reason. The slow-call
// count is indicative only: the tracer slows every call.

#include "scan_worker.h"

#include "command_link.h"

#include "hal_fixture.h"
#include "scada/common/fd.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/syscall_trace.h"
#include "scan_engine.h"
#include "scan_hosts.h"
#include "test_hal.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>

namespace {

using scada::driver::DeviceStatus;
using scada::driver::HalChannelState;
using scada::driver::HalStatus;
using scada::driver::ProcessedSample;
using scada::driver::SystemClock;
using scada::driver::TagSink;
using scada::driver::detail::ScanChannel;
using scada::driver::detail::ScanEngine;
using scada::driver::detail::ScanWorker;
using scada::driver::test::compile_with;
using scada::driver::test::HalCompiled;
using scada::driver::test::io_tree;
using scada::driver::test::TestHal;
using scada::driver::test::TestLines;

using scada::driver::OrderList;
using scada::driver::detail::Order;
using scada::driver::detail::OrderLink;
using scada::driver::detail::OrderWake;
using scada::driver::detail::Outcome;

constexpr std::uint64_t CYCLES = 300;
// With orders, the most cycles a run takes to write one order (#669): 30 s
// at 1 ms, under the test's limit of 60 s.
constexpr std::uint64_t MOST_CYCLES = 30'000;
constexpr std::size_t LINK_CAPACITY = 4;
constexpr int COMMAND_POLL_MS = 1;
constexpr std::uint64_t FULL_EVENTFD_COUNT = 0xFFFF'FFFF'FFFF'FFFEU;
constexpr std::int64_t ORDER_LIFE_NS = 60'000'000'000;
// A failed read demotes the device, and only RECOVERY_CYCLES OK reads in a
// row make it RUNNING again (DI 3.5; D-344); an order meets DEVICE_UNAVAILABLE
// until then. Failing every 7th read, the device never recovered after the
// 7th, so orders could be written only in the first 6 cycles (#669). Twice
// RECOVERY_CYCLES leaves each period a failure, its refusals and as many
// cycles again in which orders are written.
constexpr std::uint64_t FAILING_EVERY =
    std::uint64_t{2} * scada::driver::detail::RECOVERY_CYCLES;
constexpr std::int64_t PERIOD_NS = 1'000'000;

// Writes nothing: the scan's own calls, not a sink's.
class NullTags final : public TagSink {
public:
    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const ProcessedSample& /*sample*/) noexcept override {}
    SCADA_RT void device_state(std::uint32_t /*device*/,
                               DeviceStatus /*state*/) noexcept override {}
};

// The outcomes the command thread read: how many, and how many of each
// status and reason, so that a failure shows why (#669).
class Answers {
public:
    void add(const Outcome& outcome) {
        ++answered_;
        ++by_reason_[{outcome.status, outcome.reason}];
    }
    [[nodiscard]] std::uint64_t answered() const noexcept { return answered_; }
    // "status:reason=count", comma-separated.
    [[nodiscard]] std::string line() const {
        std::string out;
        for (const auto& [key, count] : by_reason_) {
            out += (out.empty() ? "" : ",") + std::to_string(key.first) + ":" +
                   std::to_string(key.second) + "=" + std::to_string(count);
        }
        return out;
    }

private:
    std::uint64_t answered_ = 0;
    std::map<std::pair<int, int>, std::uint64_t> by_reason_;
};

// The command thread's part: keeps `link` full of orders of output 0 of
// device 0, alternately ON and OFF, and reads their outcomes, until `done`,
// then once more for the outcomes of the scan thread's last cycle (the
// systems review of PR 332). With `read_wake` false it never reads the
// eventfd, so a counter filled before the run stays full and every wake
// of the scan thread meets EAGAIN. Returns the outcomes it read.
Answers command(OrderLink& link, int wake, bool read_wake, std::uint32_t point,
                const SystemClock& clock, const std::atomic<bool>& done) {
    Answers answers;
    std::uint64_t tickets = 0;
    Outcome outcome{};
    while (!done.load(std::memory_order_acquire)) {
        // Empties the wake; nothing to read (EAGAIN) is as good.
        std::uint64_t count = 0;
        if (read_wake && ::read(wake, &count, sizeof(count)) < 0) {
            count = 0;
        }
        while (link.take_outcome(outcome)) {
            answers.add(outcome);
        }
        while (link.in_flight() < link.capacity()) {
            Order order{};
            order.ticket = ++tickets;
            order.device = 0;
            order.output = 0;
            order.point = point;
            order.list = (tickets % 2) == 0 ? OrderList::OFF : OrderList::ON;
            order.epoch = link.device(0).epoch();
            order.request.source = SCADA_SOURCE_OPERATOR;
            order.request.expiry_mono_ns = clock.monotonic_ns() + ORDER_LIFE_NS;
            if (!link.admit(order)) {
                break;
            }
        }
        pollfd entry{.fd = wake, .events = POLLIN, .revents = 0};
        // A full counter is always readable: then only the timeout paces.
        (void)::poll(&entry, read_wake ? 1 : 0, COMMAND_POLL_MS);
    }
    // The scan thread has stopped: what its last cycle posted is all there.
    while (link.take_outcome(outcome)) {
        answers.add(outcome);
    }
    return answers;
}

// Whether the run ends after `reads` reads: at CYCLES, with orders not
// before one is written (#669), and at MOST_CYCLES in any case. The count
// is an atomic, read with no call.
bool run_ends(std::uint64_t reads, bool commanded, const ScanEngine& engine) {
    const bool written = !commanded || engine.counts(0).orders_written > 0;
    return (reads >= CYCLES && written) || reads >= MOST_CYCLES;
}

// Whether the eventfd `wake` still holds FULL_EVENTFD_COUNT: then every
// wake of the scan thread met EAGAIN, and none was taken.
bool still_full(int wake) {
    std::uint64_t left = 0;
    return ::read(wake, &left, sizeof(left)) ==
               static_cast<ssize_t>(sizeof(left)) &&
           left == FULL_EVENTFD_COUNT;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view mode =
        argc > 1 ? std::string_view(*std::next(argv)) : std::string_view();
    const bool full_wake = mode == "--orders-full-wake";
    const bool commanded = mode == "--orders" || full_wake;
    const bool with_link = commanded || mode == "--orders-idle";
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, io_tree("hold"));
    if (!compiled.status.ok()) {
        (void)std::fputs(("compile: " + compiled.errors + "\n").c_str(),
                         stderr);
        return 1;
    }
    std::unique_ptr<HalChannelState> state;
    if (hal.open_channel(compiled.config.channels.at(0),
                         scada::driver::OpenKind::START,
                         state) != HalStatus::OK) {
        return 1;
    }
    const SystemClock clock;
    NullTags tags;
    const scada::Fd wake(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    OrderLink link(LINK_CAPACITY,
                   compiled.config.channels.at(0).devices.size());
    if (!wake.valid() || !link.open(wake.get(), OrderWake::POLLED).ok()) {
        return 1;
    }
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .state = state.get(),
                    .tags = &tags,
                    .link = with_link ? &link : nullptr,
                    .host = &scada::driver::test::no_control()}};
    auto made = ScanEngine::create(hal, channels, clock);
    if (!made.ok()) {
        return 1;
    }
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    ScanWorker worker(*engine, PERIOD_NS, 0);
    std::uint64_t reads = 0;
    lines.before_read = [&] {
        ++reads;
        if (with_link) {
            // The probe's own mark of a cycle, no call of the scan's: the
            // trace then tells one cycle from the next also where a slow
            // one skipped its sleep.
            (void)::getppid();
        }
        lines.lines[3].level = (reads % 2) == 0;
        if (reads % FAILING_EVERY == 0) {
            lines.failing_reads = 1;
        }
        if (run_ends(reads, commanded, *engine)) {
            worker.request_stop();
        }
    };
    std::atomic<bool> done{false};
    Answers answers;
    if (full_wake) {
        // The largest count an eventfd holds: each wake of the scan thread
        // then meets EAGAIN, which it must not retry (13.3, 0.16).
        const std::uint64_t full = FULL_EVENTFD_COUNT;
        if (::write(wake.get(), &full, sizeof(full)) !=
            static_cast<ssize_t>(sizeof(full))) {
            return 1;
        }
    }
    std::thread commander;
    if (commanded) {
        const std::uint32_t point =
            compiled.config.channels.at(0).devices.at(0).outputs.at(0).point;
        commander = std::thread([&] {
            answers = command(link, wake.get(), !full_wake, point, clock, done);
        });
    }
    scada::test::mark_trace_begin();
    worker.run();
    scada::test::mark_trace_end();
    done.store(true, std::memory_order_release);
    if (commander.joinable()) {
        commander.join();
    }
    const auto counts = engine->counts(0);
    const bool full_after = full_wake && still_full(wake.get());
    const std::string line =
        "cycles=" + std::to_string(worker.progress()) +
        " failures=" + std::to_string(counts.read_failures) +
        " slow=" + std::to_string(counts.slow_calls) +
        " overruns=" + std::to_string(worker.overruns()) +
        " answered=" + std::to_string(answers.answered()) +
        " written=" + std::to_string(counts.orders_written) +
        " order_fd=" + std::to_string(link.order_wake()) +
        " command_fd=" + std::to_string(link.command_wake()) +
        " still_full=" + std::to_string(full_after ? 1 : 0) +
        " answers=" + answers.line() + "\n";
    (void)std::fputs(line.c_str(), stdout);
    // Failed when the run reached MOST_CYCLES with no order written.
    const bool written = !commanded || counts.orders_written > 0;
    return worker.progress() >= CYCLES && written ? 0 : 1;
}
