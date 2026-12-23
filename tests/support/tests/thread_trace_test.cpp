// The tracer's own test for `trace_named_threads` (scada/test/syscall_trace.h;
// #107, 107-c1b3): of a program with several threads making system calls at
// the same time, the calls of the threads of one name are recorded, and no
// other. Native builds without a sanitizer only.

#include "scada/test/syscall_trace.h"

#include <gtest/gtest.h>
#include <sys/syscall.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr std::chrono::seconds LIMIT{60};
constexpr std::size_t SEEKS = 200;
constexpr int FIRST_TRACED_FD = -5001;
constexpr int SECOND_TRACED_FD = -5002;

std::vector<std::string> probe(const std::vector<std::string>& arguments) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const program = std::getenv("SCADA_THREAD_TRACE_PROBE");
    if (program == nullptr) {
        ADD_FAILURE() << "SCADA_THREAD_TRACE_PROBE is not set";
        return {};
    }
    std::vector<std::string> command{program};
    command.insert(command.end(), arguments.begin(), arguments.end());
    return command;
}

// How often the probe's threads seek on each descriptor, of the calls
// recorded for one thread.
std::map<int, std::size_t> seeks(
    const std::vector<scada::test::ThreadCall>& calls) {
    std::map<int, std::size_t> counts;
    for (const scada::test::ThreadCall& call : calls) {
        if (call.number == SYS_lseek) {
            ++counts[call.first];
        }
    }
    return counts;
}

// Each thread that took the name, in order, with its own seeks: none made
// before it took the name or after it gave it up, and none of another thread.
TEST(ThreadTrace, OnlyTheNamedThreadsCallsAreRecorded) {
    int started = 0;
    const scada::test::NamedThreadsResult result =
        scada::test::trace_named_threads(
            probe({}), "traced", LIMIT, [&started](int pid) { started = pid; });
    ASSERT_TRUE(result.traced);
    EXPECT_GT(started, 0);
    EXPECT_EQ(result.exit_code, 7);
    ASSERT_EQ(result.threads.size(), 2U);
    EXPECT_EQ(seeks(result.threads.at(0)),
              (std::map<int, std::size_t>{{FIRST_TRACED_FD, SEEKS}}));
    EXPECT_EQ(seeks(result.threads.at(1)),
              (std::map<int, std::size_t>{{SECOND_TRACED_FD, SEEKS}}));
}

TEST(ThreadTrace, ANameNoThreadTakesRecordsNothing) {
    const scada::test::NamedThreadsResult result =
        scada::test::trace_named_threads(probe({}), "absent", LIMIT);
    ASSERT_TRUE(result.traced);
    EXPECT_EQ(result.exit_code, 7);
    EXPECT_TRUE(result.threads.empty());
}

// A process that ends while its threads are stopped at their calls is
// followed to its end, and has no exit code.
TEST(ThreadTrace, AProgramEndedByASignalHasNoExitCode) {
    const scada::test::NamedThreadsResult result =
        scada::test::trace_named_threads(probe({"--killed"}), "traced", LIMIT);
    EXPECT_TRUE(result.traced);
    EXPECT_FALSE(result.exit_code.has_value());
}

TEST(ThreadTrace, AProgramThatDoesNotStartIsNotTraced) {
    const std::vector<std::string> command{"/nonexistent/program"};
    EXPECT_FALSE(
        scada::test::trace_named_threads(command, "traced", LIMIT).traced);
}

// The marked trace still follows the first thread alone.
TEST(ThreadTrace, TheMarkedTraceFollowsNoThread) {
    const scada::test::TraceResult result =
        scada::test::trace_marked_syscalls(probe({}), LIMIT);
    ASSERT_TRUE(result.traced);
    EXPECT_EQ(result.exit_code, 7);
    EXPECT_EQ(result.marked_parts, 0);
    EXPECT_TRUE(result.syscalls.empty());
}

}  // namespace
