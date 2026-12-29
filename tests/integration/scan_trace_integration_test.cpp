// Conformance test 29 of the driver interface contract, its first part
// (2.5, 13.3, 0.16; #287, D-252, D-265): the scan thread of local I/O, over
// polls, HAL read errors and orders on the test HAL, makes only the system
// calls of 13.3: with orders, no call to look for them (D-335), and at most
// one write per cycle, of the command thread's eventfd only, none in a
// cycle that posted no outcome. The probe runs the scan loop on its
// main thread, which the tracer follows. A generation change and
// scada_tag_notify on the scan thread come with #107. Native builds
// without a sanitizer only.

#include "scada/test/syscall_trace.h"

#include <gtest/gtest.h>
#include <sys/syscall.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

constexpr std::chrono::seconds PROBE_LIMIT{60};

// The calls 13.3 allows the scan thread with a backend that reaches no
// device (the test HAL, as the simulator backend): the sleep to the next
// period, and the clock where the vDSO does not serve it (TD 13.1). A
// sleep interrupted under the tracer, as on a loaded runner, is resumed by
// the kernel as restart_syscall: the same clock_nanosleep, not a new call.
const std::set<long>& allowed_calls() {
    static const std::set<long> ALLOWED{SYS_clock_nanosleep, SYS_clock_gettime,
                                        SYS_restart_syscall};
    return ALLOWED;
}

// What the traced calls held: those outside 13.3, by number, and the sleeps.
struct Sorted {
    std::string outside;
    std::size_t sleeps = 0;
};

Sorted sort_calls(const std::vector<long>& calls) {
    std::set<long> outside;
    Sorted sorted;
    for (const long call : calls) {
        if (!allowed_calls().contains(call)) {
            outside.insert(call);
        }
        sorted.sleeps += call == SYS_clock_nanosleep ? 1 : 0;
    }
    for (const long call : outside) {
        sorted.outside += std::to_string(call) + " ";
    }
    return sorted;
}

// The probe traced with `argument` (empty: none).
scada::test::TraceResult trace_probe(const std::string& argument) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const probe = std::getenv("SCADA_SCAN_TRACE_PROBE");
    if (probe == nullptr) {
        ADD_FAILURE() << "SCADA_SCAN_TRACE_PROBE is not set";
        return {};
    }
    std::vector<std::string> command{probe};
    if (!argument.empty()) {
        command.push_back(argument);
    }
    return scada::test::trace_marked_syscalls(command, PROBE_LIMIT);
}

// The number after `key=` in the probe's line, or -1 when there is none.
long field(const std::string& out, const std::string& key) {
    const std::size_t found = out.find(key + "=");
    if (found == std::string::npos) {
        return -1;
    }
    const std::string_view rest =
        std::string_view(out).substr(found + key.size() + 1);
    long value = -1;
    const auto parsed =
        std::from_chars(rest.data(), rest.data() + rest.size(), value);
    return parsed.ec == std::errc{} ? value : -1;
}

// What the order calls of a traced run held, cycle by cycle: the probe
// marks each cycle with one getppid of its own, before the cycle's wake.
struct OrderCalls {
    std::size_t cycles = 0;           // the probe's marks
    std::size_t writes = 0;           // of the command thread's eventfd
    std::size_t most_in_a_cycle = 0;  // writes between two marks
    std::string strays;               // calls outside 13.3, by number
};

OrderCalls order_calls(const scada::test::TraceResult& result, int command_fd) {
    OrderCalls calls;
    std::size_t in_cycle = 0;
    for (std::size_t index = 0; index < result.syscalls.size(); ++index) {
        const long call = result.syscalls[index];
        const int descriptor = result.first_descriptors.at(index);
        if (call == SYS_getppid) {
            ++calls.cycles;
            in_cycle = 0;
        } else if (call == SYS_write && descriptor == command_fd) {
            ++calls.writes;
            ++in_cycle;
            calls.most_in_a_cycle = std::max(calls.most_in_a_cycle, in_cycle);
        } else if (!allowed_calls().contains(call)) {
            calls.strays +=
                std::to_string(call) + "(" + std::to_string(descriptor) + ") ";
        }
    }
    return calls;
}

TEST(ScanTrace, PollsAndReadErrorsMakeOnlyTheCallsOf13_3) {
    const scada::test::TraceResult result = trace_probe("");
    ASSERT_TRUE(result.traced);
    ASSERT_EQ(result.exit_code, 0) << result.out;
    ASSERT_EQ(result.marked_parts, 1) << result.out;
    EXPECT_NE(result.out.find("cycles=300 "), std::string::npos) << result.out;
    EXPECT_EQ(result.out.find("failures=0 "), std::string::npos) << result.out;
    const Sorted sorted = sort_calls(result.syscalls);
    EXPECT_TRUE(sorted.outside.empty())
        << "calls outside 13.3, by number: " << sorted.outside;
    // One sleep per cycle that did not overrun: at least one.
    EXPECT_GT(sorted.sleeps, 0U);
    // Reported, indicative only: the tracer slows each call.
    (void)std::fputs(("probe: " + result.out).c_str(), stdout);
}

// Orders reached write_outputs, at most one per cycle on one line, and
// every one written was answered: the command thread reads the last
// cycle's outcomes after the stop. With orders the probe runs on past 300
// cycles until one is written (#669).
void expect_orders_answered(const std::string& out) {
    const long answered = field(out, "answered");
    const long written = field(out, "written");
    const long cycles = field(out, "cycles");
    EXPECT_GE(cycles, 300) << out;
    EXPECT_GT(written, 0) << out;
    EXPECT_LE(written, cycles) << out;
    EXPECT_GE(answered, written) << out;
}

// At most one write per cycle, and no call outside 13.3: no read among
// them, so none of an order eventfd.
void expect_order_calls(const scada::test::TraceResult& result,
                        int command_fd) {
    const OrderCalls calls = order_calls(result, command_fd);
    EXPECT_TRUE(calls.strays.empty())
        << "calls outside 13.3, by number(descriptor): " << calls.strays;
    // One mark per cycle the probe ran.
    EXPECT_EQ(static_cast<long>(calls.cycles), field(result.out, "cycles"))
        << result.out;
    EXPECT_GT(calls.writes, 0U);
    EXPECT_LE(calls.most_in_a_cycle, 1U);
}

// The probe run with orders every cycle (`--orders`, or `--orders-full-wake`
// with the command thread's eventfd counter full): at most one write per
// cycle, of the command thread's eventfd only, and every order written
// answered. The link has no order eventfd (-1). Returns the probe's line.
std::string expect_no_read_and_at_most_one_wake(const std::string& mode) {
    const scada::test::TraceResult result = trace_probe(mode);
    EXPECT_TRUE(result.traced);
    EXPECT_EQ(result.exit_code, 0) << result.out;
    EXPECT_EQ(result.marked_parts, 1) << result.out;
    const long command_fd = field(result.out, "command_fd");
    EXPECT_EQ(field(result.out, "order_fd"), -1) << result.out;
    EXPECT_GE(command_fd, 0) << result.out;
    if (!result.traced || result.exit_code != 0 || result.marked_parts != 1 ||
        command_fd < 0) {
        return result.out;
    }
    expect_orders_answered(result.out);
    expect_order_calls(result, static_cast<int>(command_fd));
    (void)std::fputs(("probe: " + result.out).c_str(), stdout);
    return result.out;
}

TEST(ScanTrace, OrdersMakeNoReadAndAtMostOneWakePerCycle) {
    (void)expect_no_read_and_at_most_one_wake("--orders");
}

// Every wake meets EAGAIN (the counter is full and never read): it is not
// retried, so still at most one write per cycle (13.3, 0.16; the C++
// review of PR 332).
TEST(ScanTrace, AWakeThatMeetsAFullCounterIsNotRetried) {
    const std::string out =
        expect_no_read_and_at_most_one_wake("--orders-full-wake");
    // The counter was still full after the run: each traced wake met
    // EAGAIN, none of them was taken.
    EXPECT_EQ(field(out, "still_full"), 1) << out;
}

// A link but no order: no call for the orders at all.
TEST(ScanTrace, ACycleThatPostsNoOutcomeMakesNoCallForTheOrders) {
    const scada::test::TraceResult result = trace_probe("--orders-idle");
    ASSERT_TRUE(result.traced);
    ASSERT_EQ(result.exit_code, 0) << result.out;
    const long command_fd = field(result.out, "command_fd");
    EXPECT_EQ(field(result.out, "order_fd"), -1) << result.out;
    ASSERT_GE(command_fd, 0) << result.out;
    const OrderCalls calls = order_calls(result, static_cast<int>(command_fd));
    EXPECT_TRUE(calls.strays.empty())
        << "calls outside 13.3, by number(descriptor): " << calls.strays;
    EXPECT_EQ(calls.cycles, 300U);
    EXPECT_EQ(calls.writes, 0U);
}

}  // namespace
