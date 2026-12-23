// The tracer's own test for `trace_named_threads` (scada/test/syscall_trace.h;
// #107, 107-c1b3): of a program with several threads making system calls at
// the same time, the calls of the threads of one name are recorded, and no
// other. Native builds without a sanitizer only.

#include "scada/test/syscall_trace.h"

#include <gtest/gtest.h>
#include <linux/bpf_common.h>
#include <linux/filter.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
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

// One instruction of a classic BPF program (linux/filter.h), built without
// the kernel's macros, whose C casts the coding standard bans.
sock_filter bpf(unsigned code, std::uint32_t operand,
                std::uint8_t if_false = 0) {
    return sock_filter{.code = static_cast<std::uint16_t>(code),
                       .jt = 0,
                       .jf = if_false,
                       .k = operand};
}

// Has the kernel refuse ptrace to this process and its children with EPERM,
// as kernel.yama.ptrace_scope 2 and 3 do. For good: in a child only.
bool refuse_ptrace() {
    // NOLINTBEGIN(hicpp-signed-bitwise): the BPF opcode bits of the kernel's interface
    std::array<sock_filter, 4> program{
        bpf(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        bpf(BPF_JMP | BPF_JEQ | BPF_K, SYS_ptrace, 1),
        bpf(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        bpf(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)};
    // NOLINTEND(hicpp-signed-bitwise)
    const sock_fprog filter{.len = program.size(), .filter = program.data()};
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): prctl has no other form
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &filter) == 0;
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
}

// Traces the probe where tracing is refused; exits 0 if it was not traced.
[[noreturn]] void trace_where_refused() {
    const bool untraced =
        refuse_ptrace() &&
        !scada::test::trace_named_threads(probe({}), "traced", LIMIT).traced;
    ::_exit(untraced ? 0 : 1);
}

// The reason is said, not only that the program was not traced.
TEST(ThreadTraceDeathTest, ARefusedTraceSaysWhy) {
    // NOLINTNEXTLINE(scada-banned): the goto is inside the framework's death-test macro
    EXPECT_EXIT(trace_where_refused(), ::testing::ExitedWithCode(0),
                "refuses to let this process be traced.*ptrace_scope");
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
