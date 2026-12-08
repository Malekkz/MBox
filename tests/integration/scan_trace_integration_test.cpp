// Conformance test 29 of the driver interface contract, its first part
// (2.5, 13.3; #287, D-252): the scan thread of local I/O, over polls and
// HAL read errors on the test HAL, makes only the system calls of 13.3.
// The probe runs the scan loop on its main thread, which the tracer
// follows. The writes join with slice 287-b2; a generation change and
// scada_tag_notify on the scan thread with #107. Native builds without a
// sanitizer only.

#include "scada/test/syscall_trace.h"

#include <gtest/gtest.h>
#include <sys/syscall.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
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

TEST(ScanTrace, PollsAndReadErrorsMakeOnlyTheCallsOf13_3) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const probe = std::getenv("SCADA_SCAN_TRACE_PROBE");
    ASSERT_NE(probe, nullptr) << "SCADA_SCAN_TRACE_PROBE is not set";
    const std::vector<std::string> command{probe};
    const scada::test::TraceResult result =
        scada::test::trace_marked_syscalls(command, PROBE_LIMIT);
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

}  // namespace
