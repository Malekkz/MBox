// run_child with real children (configuration schemas 13.1): the limits,
// the descriptors, the environment, the process group and its kill, and
// every way a child ends. As root the child drops to nobody; otherwise it
// is a test build and runs as the caller.

#include "scada/confchild/child.h"
#include "child_testing.h"
#include "probe_support.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confchild/check_user.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(SCADA_CONFCHILD_TEST_SANITIZER)
#include <sys/resource.h>
#endif

#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace scada::confchild {
namespace {

#if defined(SCADA_CONFCHILD_TEST_SANITIZER)
// RLIM_INFINITY, which the C library defines with a C-style cast.
constexpr rlim_t UNLIMITED = ~rlim_t{0};
#endif

using test::probe;
using test::report_of;
using test::test_target;

constexpr std::uint64_t MIB = std::uint64_t{1} << 20U;

ChildOutcome run(const ChildSpec& spec) {
    const Result<ChildOutcome> outcome = run_child(spec, test_target());
    if (!outcome.ok()) {
        ADD_FAILURE() << outcome.status().message();
        return {};
    }
    return outcome.value();
}

// A file with `text`, open read-only, for the child's input.
Fd input_with(const std::string& text) {
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("scada-confchild-input-" + std::to_string(::getpid()));
    std::ofstream(path, std::ios::binary) << text;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    Fd opened(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    std::filesystem::remove(path);
    return opened;
}

#if !defined(SCADA_CONFCHILD_NO_DATA_LIMIT)
constexpr std::uint64_t TEST_DATA = 256 * MIB;
#endif
// Above every descriptor the child places, so that only close_range can
// remove it.
constexpr int STRAY_FD = 20;

// /dev/null at descriptor `lowest` or above, not close-on-exec: a
// descriptor of the parent that must not reach the child.
Fd stray_at(int lowest) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd opened(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    return Fd(::fcntl(opened.get(), F_DUPFD, lowest));
}
constexpr std::uint64_t TEST_CPU_SECONDS = 5;

// The probe's report, run with an input and limits of its own, and a stray
// descriptor in the parent that is not close-on-exec, which must not reach
// the child.
std::map<std::string, std::string> report_with_input() {
    const Fd input = input_with("the expanded file");
    const Fd stray = stray_at(STRAY_FD);
    EXPECT_TRUE(stray.valid());
    ChildSpec spec = probe({"report"});
    spec.input = input.get();
#if !defined(SCADA_CONFCHILD_NO_DATA_LIMIT)
    spec.limits.data_bytes = TEST_DATA;
#endif
    spec.limits.cpu_seconds = TEST_CPU_SECONDS;
    spec.limits.open_files = DEFAULT_OPEN_FILES;
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::EXITED) << to_string(outcome.step);
    EXPECT_EQ(outcome.code, 0) << outcome.errors;
    return report_of(outcome.output);
}

TEST(Child, TheChildIsItsUser) {
    std::map<std::string, std::string> report = report_with_input();
    const ChildTarget target = test_target();
    const std::string uid = std::to_string(target.user.uid);
    const std::string gid = std::to_string(target.user.gid);
    EXPECT_EQ(report["uids"], uid + ":" + uid + ":" + uid);
    EXPECT_EQ(report["gids"], gid + ":" + gid + ":" + gid);
    if (target.drop == Drop::TO_CHECK_USER) {
        EXPECT_EQ(report["groups"], "0");
    }
}

TEST(Child, TheChildHoldsNoPrivilege) {
    std::map<std::string, std::string> report = report_with_input();
    EXPECT_EQ(report["capabilities"], "0:0:0");
    EXPECT_EQ(report["raise_data"], "refused");
    EXPECT_EQ(report["setuid0"], "refused");
}

TEST(Child, TheChildHasItsLimits) {
    std::map<std::string, std::string> report = report_with_input();
    EXPECT_EQ(report["core"], "0:0");
    EXPECT_EQ(report["fsize"], "0:0");
    EXPECT_EQ(report["nofile"], "16:16");
    // Soft N, hard N + 1 (D-418).
    EXPECT_EQ(report["cpu"], "5:6");
#if !defined(SCADA_CONFCHILD_NO_DATA_LIMIT)
    EXPECT_EQ(report["data"],
              std::to_string(TEST_DATA) + ":" + std::to_string(TEST_DATA));
#endif
}

TEST(Child, TheChildHasItsDescriptorsAndNothingElse) {
    std::map<std::string, std::string> report = report_with_input();
    EXPECT_EQ(report["descriptors"], "0,1,2,3");
    EXPECT_EQ(report["input"], "ro:the expanded file");
    EXPECT_EQ(report["environment"], "0");
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    EXPECT_EQ(report["death"], std::to_string(SIGKILL));
    EXPECT_EQ(report["nnp"], "1");
    EXPECT_EQ(report["group_leader"], "1");
}

// Puts a descriptor of the parent, not close-on-exec, at INPUT_FD for the
// life of the object, and puts back what was there.
class ParentDescriptorThree {
public:
    ParentDescriptorThree()
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
        : saved_(::fcntl(INPUT_FD, F_DUPFD_CLOEXEC, STRAY_FD)) {
        const Fd stray = stray_at(STRAY_FD);
        placed_ = stray.valid() && ::dup2(stray.get(), INPUT_FD) == INPUT_FD;
    }
    ~ParentDescriptorThree() {
        if (saved_.valid()) {
            ::dup2(saved_.get(), INPUT_FD);
        } else {
            ::close(INPUT_FD);
        }
    }
    ParentDescriptorThree(const ParentDescriptorThree&) = delete;
    ParentDescriptorThree& operator=(const ParentDescriptorThree&) = delete;
    ParentDescriptorThree(ParentDescriptorThree&&) = delete;
    ParentDescriptorThree& operator=(ParentDescriptorThree&&) = delete;

    [[nodiscard]] bool placed() const { return placed_; }

private:
    Fd saved_;
    bool placed_ = false;
};

// ChildSpec::executable_fd (#259): the descriptor runs, not the path,
// which here names nothing; the child keeps 13.1's limits and gets no
// descriptor beyond 0 to 3, the executable's being close-on-exec.
TEST(Child, TheExecutableDescriptorRunsNotItsPath) {
    const Fd input = input_with("the expanded file");
    ChildSpec spec = probe({"report"});
    constexpr int PROGRAM_FLAGS = O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd program(::open(spec.executable.c_str(), PROGRAM_FLAGS));
    ASSERT_TRUE(program.valid());
    spec.executable = "/nonexistent/scada-confchild-probe";
    spec.executable_fd = program.get();
    spec.input = input.get();
    spec.limits.open_files = DEFAULT_OPEN_FILES;
    const ChildOutcome outcome = run(spec);
    ASSERT_EQ(outcome.ending, Ending::EXITED) << to_string(outcome.step);
    EXPECT_EQ(outcome.code, 0) << outcome.errors;
    std::map<std::string, std::string> report = report_of(outcome.output);
    EXPECT_EQ(report["descriptors"], "0,1,2,3");
    EXPECT_EQ(report["nofile"], "16:16");
    EXPECT_EQ(report["nproc"], "1:1");
}

TEST(Child, AnExecutableDescriptorNeedsSixOpenFiles) {
    ChildSpec spec = probe({"report"});
    // Room for 0 to 4, not for the executable's descriptor 5.
    constexpr std::uint64_t WITHOUT_ROOM = 5;
    spec.executable_fd = STDIN_FILENO;
    spec.limits.open_files = WITHOUT_ROOM;
    EXPECT_EQ(run_child(spec, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    spec.executable_fd = -2;
    spec.limits.open_files = DEFAULT_OPEN_FILES;
    EXPECT_EQ(run_child(spec, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

TEST(Child, WithoutAnInputDescriptorThreeIsClosed) {
    const ParentDescriptorThree three;
    ASSERT_TRUE(three.placed());
    const ChildOutcome outcome = run(probe({"report"}));
    ASSERT_EQ(outcome.ending, Ending::EXITED);
    const std::map<std::string, std::string> report = report_of(outcome.output);
    EXPECT_EQ(report.at("descriptors"), "0,1,2");
    EXPECT_EQ(report.at("input"), "none");
}

// A sanitizer build sets no data limit (13.1).
// No data limit is a sanitizer build's setting alone (13.1).
#if defined(SCADA_CONFCHILD_TEST_SANITIZER)
TEST(Child, ADataLimitOfZeroSetsNoneInASanitizerBuild) {
    ChildSpec spec = probe({"report"});
    spec.limits.data_bytes = 0;
    const ChildOutcome outcome = run(spec);
    ASSERT_EQ(outcome.ending, Ending::EXITED);
    rlimit own{};
    ASSERT_EQ(::getrlimit(RLIMIT_DATA, &own), 0);
    const auto text = [](rlim_t value) {
        return value == UNLIMITED ? std::string("inf") : std::to_string(value);
    };
    // The caller's own limit, inherited, not one of its own.
    EXPECT_EQ(report_of(outcome.output).at("data"),
              text(own.rlim_cur) + ":" + text(own.rlim_max));
}
#else
TEST(Child, ADataLimitOfZeroIsRefused) {
    ChildSpec spec = probe({"report"});
    spec.limits.data_bytes = 0;
    EXPECT_EQ(run_child(spec, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
}
#endif

TEST(Child, AnExitStatusIsReported) {
    for (const int code : {0, 1, 2, 42}) {
        const ChildOutcome outcome = run(probe({"exit", std::to_string(code)}));
        EXPECT_EQ(outcome.ending, Ending::EXITED);
        EXPECT_EQ(outcome.code, code);
        // wait4's peak resident set: every program that ran has one.
        EXPECT_GT(outcome.peak_rss_kib, 0U);
    }
}

TEST(Child, ACrashIsASignal) {
    const ChildOutcome outcome = run(probe({"abort"}));
    EXPECT_EQ(outcome.ending, Ending::SIGNALED);
    EXPECT_EQ(outcome.code, SIGABRT);
}

// A one-thread child cannot be charged more CPU than the time it has been
// alive, whatever the load, up to one tick: so the CPU limit is not reached
// before its wall-clock time from the fork (D-418).
constexpr std::chrono::milliseconds TICK_SLACK{10};

// How `outcome` ended, for a failure message: a child that could not start
// (another process of the user at once, RLIMIT_NPROC 1) is not a CPU limit.
std::string ended(const ChildOutcome& outcome, const ChildLimits& limits) {
    return describe(outcome, limits) + " (step error " +
           std::to_string(outcome.error_number) + ", CPU " +
           std::to_string(outcome.cpu_time.count()) + " us, wall " +
           std::to_string(outcome.wall_time.count()) + " us)";
}

// The soft CPU limit ends a child that spins with SIGXCPU, never SIGKILL,
// and `describe` names it by the signal alone: `wait4`'s CPU time can be a
// third short of the limit on a loaded machine (#696, D-418).
TEST(Child, TheCpuLimitEndsAChildThatSpins) {
    constexpr std::uint64_t CPU_SECONDS = 3;
    ChildSpec spec = probe({"spin"});
    spec.limits.cpu_seconds = CPU_SECONDS;
    const ChildOutcome outcome = run(spec);
    const std::string why = ended(outcome, spec.limits);
    EXPECT_EQ(outcome.ending, Ending::SIGNALED) << why;
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    EXPECT_EQ(outcome.code, SIGXCPU) << why;
    EXPECT_EQ(describe(outcome, spec.limits),
              "it exceeded its CPU limit of 3 s")
        << why;
    EXPECT_GE(outcome.wall_time + TICK_SLACK, std::chrono::seconds(CPU_SECONDS))
        << why;
    EXPECT_LT(outcome.wall_time, spec.limits.wall) << why;
    EXPECT_GT(outcome.cpu_time.count(), 0) << why;
}

// The child empties the signal mask it inherits: SIGXCPU blocked in the
// parent still ends it at the soft CPU limit (D-418).
TEST(Child, ABlockedSigxcpuOfTheParentDoesNotReachTheChild) {
    constexpr std::uint64_t CPU_SECONDS = 1;
    sigset_t blocked;
    sigset_t before;
    ASSERT_EQ(::sigemptyset(&blocked), 0);
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    ASSERT_EQ(::sigaddset(&blocked, SIGXCPU), 0);
    ASSERT_EQ(::pthread_sigmask(SIG_BLOCK, &blocked, &before), 0);
    ChildSpec spec = probe({"spin"});
    spec.limits.cpu_seconds = CPU_SECONDS;
    const ChildOutcome outcome = run(spec);
    ASSERT_EQ(::pthread_sigmask(SIG_SETMASK, &before, nullptr), 0);
    const std::string why = ended(outcome, spec.limits);
    EXPECT_EQ(outcome.ending, Ending::SIGNALED) << why;
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    EXPECT_EQ(outcome.code, SIGXCPU) << why;
    EXPECT_EQ(describe(outcome, spec.limits),
              "it exceeded its CPU limit of 1 s")
        << why;
}

// Containment: a child that ignores SIGXCPU runs on only to the hard CPU
// limit, one second later, where SIGKILL ends it. That is "signal 9", as
// every SIGKILL the parent did not send (D-418).
TEST(Child, AChildIgnoringSigxcpuEndsAtTheHardCpuLimit) {
    constexpr std::uint64_t CPU_SECONDS = 1;
    constexpr std::chrono::seconds HARD{CPU_SECONDS + 1};
    ChildSpec spec = probe({"spin-ignoring-xcpu"});
    spec.limits.cpu_seconds = CPU_SECONDS;
    const ChildOutcome outcome = run(spec);
    const std::string why = ended(outcome, spec.limits);
    EXPECT_EQ(outcome.ending, Ending::SIGNALED) << why;
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    EXPECT_EQ(outcome.code, SIGKILL) << why;
    EXPECT_EQ(describe(outcome, spec.limits), "it ended by signal 9") << why;
    EXPECT_GE(outcome.wall_time + TICK_SLACK, HARD) << why;
    EXPECT_LT(outcome.wall_time, spec.limits.wall) << why;
}

TEST(Child, TheWallClockLimitKillsAChildThatWaits) {
    ChildSpec spec = probe({"sleep"});
    constexpr std::chrono::milliseconds SHORT_WALL{300};
    spec.limits.wall = SHORT_WALL;
    const auto start = std::chrono::steady_clock::now();
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::TIMED_OUT);
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::seconds(5));
}

// Not under a sanitizer, whose shadow memory a data limit would refuse, nor
// under qemu-user, which does not apply it.
#if !defined(SCADA_CONFCHILD_NO_DATA_LIMIT)
TEST(Child, TheDataLimitStopsAnAllocation) {
    ChildSpec spec = probe({"allocate"});
    constexpr std::uint64_t SMALL_DATA = 64 * MIB;
    spec.limits.data_bytes = SMALL_DATA;
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::EXITED);
    EXPECT_EQ(outcome.code, 3);
}
#endif

TEST(Child, OutputUpToItsLimitIsKept) {
    ChildSpec spec = probe({"flood", std::to_string(MIB)});
    spec.output_limit = MIB;
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::EXITED);
    EXPECT_EQ(outcome.output.size(), MIB);
}

TEST(Child, OutputPastItsLimitKillsTheChild) {
    ChildSpec spec = probe({"flood", std::to_string(MIB + 1)});
    spec.output_limit = MIB;
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::OUTPUT_OVER);
    EXPECT_EQ(outcome.output.size(), MIB);
}

// The validation child's parts are streamed to files (13.1): output handed
// to a sink is all of it, in order, and none of it is kept.
TEST(Child, OutputHandedToASinkIsNotKept) {
    ChildSpec spec = probe({"flood", std::to_string(MIB)});
    spec.output_limit = MIB;
    std::string sunk;
    std::size_t calls = 0;
    spec.output_sink = [&](std::string_view chunk) {
        ++calls;
        sunk += chunk;
        return true;
    };
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::EXITED);
    EXPECT_EQ(outcome.output, "");
    EXPECT_EQ(outcome.output_bytes, MIB);
    EXPECT_EQ(sunk, std::string(MIB, 'x'));
    EXPECT_GT(calls, 1U);
}

TEST(Child, OutputPastItsLimitIsNotHandedToTheSink) {
    ChildSpec spec = probe({"flood", std::to_string(MIB + 1)});
    spec.output_limit = MIB;
    std::size_t sunk = 0;
    spec.output_sink = [&](std::string_view chunk) {
        sunk += chunk.size();
        return true;
    };
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::OUTPUT_OVER);
    EXPECT_LE(sunk, MIB);
    EXPECT_GT(outcome.output_bytes, MIB);
}

// A sink that refuses ends the child at once, also one that would write on.
TEST(Child, ASinkThatRefusesEndsTheChild) {
    ChildSpec spec = probe({"flood-forever"});
    constexpr std::chrono::seconds LONG_WALL{20};
    spec.limits.wall = LONG_WALL;
    spec.output_limit = std::numeric_limits<std::size_t>::max();
    std::size_t calls = 0;
    spec.output_sink = [&](std::string_view) {
        ++calls;
        return calls < 3;
    };
    const auto start = std::chrono::steady_clock::now();
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::OUTPUT_REFUSED);
    EXPECT_EQ(calls, 3U);
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::seconds(10));
}

TEST(Child, ErrorsPastTheirLimitAreCutAndTheChildRuns) {
    constexpr std::size_t LIMIT = std::size_t{64} << 10U;
    ChildSpec spec = probe({"flood-errors", std::to_string(2 * LIMIT)});
    spec.error_limit = LIMIT;
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::EXITED);
    EXPECT_EQ(outcome.code, 0);
    EXPECT_EQ(outcome.errors.size(), LIMIT);
    EXPECT_TRUE(outcome.errors_cut);
}

// RLIMIT_NPROC 1 (13.1): the child starts no process, so nothing of it
// can leave its group and outlive run_child.
TEST(Child, TheChildStartsNoProcess) {
    const ChildOutcome forked = run(probe({"fork"}));
    EXPECT_EQ(forked.ending, Ending::EXITED);
    EXPECT_EQ(forked.output, "fork=refused\n");
    EXPECT_EQ(report_of(run(probe({"report"})).output).at("nproc"), "1:1");
}

// The output limit kills a child that would write on: one that ignores
// SIGPIPE stops only by the kill, well before the wall-clock limit.
TEST(Child, TheOutputLimitKillsAChildThatIgnoresSigpipe) {
    ChildSpec spec = probe({"flood-forever"});
    constexpr std::chrono::seconds LONG_WALL{20};
    spec.limits.wall = LONG_WALL;
    const auto start = std::chrono::steady_clock::now();
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::OUTPUT_OVER);
    EXPECT_EQ(outcome.output.size(), spec.output_limit);
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::seconds(10));
}

// A child stuck before exec is killed at the wall-clock limit: the wait
// for its set-up report has the deadline too.
TEST(Child, AChildStuckBeforeExecIsKilledAtTheDeadline) {
    ChildSpec spec = probe({"report"});
    constexpr std::chrono::milliseconds SHORT_WALL{300};
    spec.limits.wall = SHORT_WALL;
    const auto start = std::chrono::steady_clock::now();
    const Result<ChildOutcome> outcome = testing::run_child_with_faults(
        spec, test_target(), testing::Faults{.hang_before_exec = true});
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value().ending, Ending::TIMED_OUT);
    EXPECT_TRUE(outcome.value().output.empty());
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::seconds(5));
}

// The caller's ignored and blocked signals and its directory do not reach
// the child.
TEST(Child, SignalsAndTheDirectoryAreReset) {
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigset_t saved;
    ASSERT_EQ(::pthread_sigmask(SIG_BLOCK, &block, &saved), 0);
    struct sigaction ignore {};
    // SIG_IGN, which the C library defines with a C-style cast: the
    // handler whose value is 1.
    ignore.sa_handler = std::bit_cast<sighandler_t>(std::uintptr_t{1});
    struct sigaction old_pipe {};
    ASSERT_EQ(::sigaction(SIGPIPE, &ignore, &old_pipe), 0);
    const ChildOutcome outcome = run(probe({"report"}));
    ::sigaction(SIGPIPE, &old_pipe, nullptr);
    ::pthread_sigmask(SIG_SETMASK, &saved, nullptr);
    ASSERT_EQ(outcome.ending, Ending::EXITED);
    std::map<std::string, std::string> report = report_of(outcome.output);
    EXPECT_EQ(report["blocked"], "0");
    EXPECT_EQ(report["ignored"], "0");
    EXPECT_EQ(report["cwd"], "/");
}

// Standard error reaches a log as one line with no control character or
// terminal escape.
TEST(Child, StandardErrorIsMadeSafeToLog) {
    const ChildOutcome outcome = run(probe({"escape"}));
    EXPECT_EQ(outcome.ending, Ending::EXITED);
    EXPECT_EQ(outcome.errors, "\\x1b[31mred\\x0a\\x07\\\\");
}

// How a child ended, in the words of CF-1012.
TEST(Child, EachEndingIsDescribed) {
    constexpr std::uint64_t CPU_SECONDS = 10;
    constexpr std::chrono::seconds WALL{30};
    constexpr std::chrono::milliseconds LOW_CPU{100};
    constexpr int EXEC_FAILED = 127;
    ChildLimits limits;
    limits.cpu_seconds = CPU_SECONDS;
    limits.wall = WALL;
    ChildOutcome outcome;
    outcome.ending = Ending::SIGNALED;
    outcome.code = SIGXCPU;
    EXPECT_EQ(describe(outcome, limits), "it exceeded its CPU limit of 10 s");
    // The signal alone decides: `wait4` can report far less CPU than the
    // tick-sampled time the limit is measured on (D-418).
    outcome.cpu_time = LOW_CPU;
    EXPECT_EQ(describe(outcome, limits), "it exceeded its CPU limit of 10 s");
    // A SIGKILL the parent did not send, at the limit or past it (the hard
    // limit's), is a signal.
    outcome.code = SIGKILL;
    outcome.cpu_time = std::chrono::seconds(CPU_SECONDS);
    EXPECT_EQ(describe(outcome, limits), "it ended by signal 9");
    outcome.cpu_time = std::chrono::seconds(CPU_SECONDS + 1);
    EXPECT_EQ(describe(outcome, limits), "it ended by signal 9");
    outcome.code = SIGXFSZ;
    EXPECT_EQ(describe(outcome, limits), "it tried to write a file");
    outcome.code = SIGSEGV;
    EXPECT_EQ(describe(outcome, limits), "it ended by signal 11");
    outcome.ending = Ending::TIMED_OUT;
    EXPECT_EQ(describe(outcome, limits),
              "it ran past its wall-clock limit of 30 s");
    outcome.ending = Ending::OUTPUT_OVER;
    // One byte past a limit of 4.
    constexpr std::uint64_t PAST_FOUR = 5;
    outcome.output_bytes = PAST_FOUR;
    EXPECT_EQ(describe(outcome, limits),
              "it wrote more than 4 bytes to its standard output");
    outcome.ending = Ending::OUTPUT_REFUSED;
    EXPECT_EQ(describe(outcome, limits), "its output was refused");
    outcome.ending = Ending::NOT_STARTED;
    outcome.step = SetupStep::UID;
    outcome.error_number = EPERM;
    EXPECT_EQ(describe(outcome, limits),
              "it could not start: setuid (Operation not permitted)");
    outcome.ending = Ending::EXITED;
    outcome.code = EXEC_FAILED;
    EXPECT_EQ(describe(outcome, limits), "it exited with status 127");
}

TEST(Child, AFailedStepIsReportedAndNothingRuns) {
    ChildSpec missing = probe({"report"});
    missing.executable = "/nonexistent/scada-drv-x";
    missing.arguments = {"--check"};
    ChildOutcome outcome = run(missing);
    EXPECT_EQ(outcome.ending, Ending::NOT_STARTED);
    EXPECT_EQ(outcome.step, SetupStep::EXEC);
    EXPECT_EQ(outcome.error_number, ENOENT);

    // More open files than the kernel allows anyone.
    ChildSpec too_many = probe({"report"});
    constexpr std::uint64_t PAST_ANY_LIMIT = std::uint64_t{1} << 40U;
    too_many.limits.open_files = PAST_ANY_LIMIT;
    outcome = run(too_many);
    EXPECT_EQ(outcome.ending, Ending::NOT_STARTED);
    EXPECT_EQ(outcome.step, SetupStep::LIMITS);
}

// The verification fails closed: a child that is not the user it should
// be never runs, and uid 0 is never accepted.
TEST(Child, AChildThatIsNotItsUserDoesNotRun) {
    ChildTarget target = test_target();
    target.drop = Drop::CALLER_TEST_BUILD;
    target.user.uid = 0;
    const Result<ChildOutcome> outcome = run_child(probe({"report"}), target);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value().ending, Ending::NOT_STARTED);
    EXPECT_EQ(outcome.value().step, SetupStep::VERIFY_UIDS);
    EXPECT_TRUE(outcome.value().output.empty());
}

// A child whose uid is not its target's never runs, whatever the target.
TEST(Child, AChildOfAnotherUidDoesNotRun) {
    // As root a test build keeps uid 0, not nobody's; otherwise the caller's
    // uid is not one more than itself.
    const uid_t other = ::getuid() == 0 ? test::NOBODY_UID : ::getuid() + 1;
    const Result<ChildOutcome> outcome = run_child(
        probe({"report"}), {.drop = Drop::CALLER_TEST_BUILD,
                            .user = {.uid = other, .gid = ::getgid()}});
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value().ending, Ending::NOT_STARTED);
    EXPECT_EQ(outcome.value().step, SetupStep::VERIFY_UIDS);
}

// Children run one at a time across the process (RLIMIT_NPROC counts a
// user's processes): two threads that each start a child that lingers
// 300 ms take at least 600 ms between them.
TEST(Child, ChildrenRunOneAtATime) {
    constexpr int LINGER_MS = 300;
    const ChildSpec spec = probe({"linger", std::to_string(LINGER_MS)});
    std::array<ChildOutcome, 2> outcomes;
    const auto start = std::chrono::steady_clock::now();
    std::thread other([&] { outcomes[1] = run(spec); });
    outcomes[0] = run(spec);
    other.join();
    EXPECT_GE(std::chrono::steady_clock::now() - start,
              std::chrono::milliseconds(2 * LINGER_MS));
    for (const ChildOutcome& outcome : outcomes) {
        EXPECT_EQ(outcome.ending, Ending::EXITED) << to_string(outcome.step);
    }
}

// Children run one at a time across the host too (the host lock, 13.1):
// this process and a second one, forked, each start a child that lingers
// 300 ms on the one lock file, and take at least 600 ms between them. Run
// as root, a second child of nobody at once would also fail: its execve
// gives EAGAIN under RLIMIT_NPROC 1, on every kernel.
TEST(Child, TwoProcessesRunOneAtATime) {
    constexpr int LINGER_MS = 300;
    const ChildSpec spec = probe({"linger", std::to_string(LINGER_MS)});
    const auto start = std::chrono::steady_clock::now();
    const pid_t other = ::fork();
    ASSERT_GE(other, 0);
    if (other == 0) {
        const Result<ChildOutcome> outcome = run_child(spec, test_target());
        // The forked test process reports through its exit status only.
        ::_exit(outcome.ok() && outcome.value().ending == Ending::EXITED &&
                        outcome.value().code == 0
                    ? 0
                    : 1);
    }
    const ChildOutcome mine = run(spec);
    int status = 0;
    ASSERT_EQ(::waitpid(other, &status, 0), other);
    EXPECT_GE(std::chrono::steady_clock::now() - start,
              std::chrono::milliseconds(2 * LINGER_MS));
    EXPECT_EQ(mine.ending, Ending::EXITED) << to_string(mine.step);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status;
}

// How long a test waits for the shared test lock, which another test
// process may hold for a moment (the review of #245): a bound, never 0.
constexpr std::chrono::seconds SHARED_LOCK_WAIT{1};

// The lock taken here, through its own descriptor, as another process
// would hold it; an empty lock if it was not free within SHARED_LOCK_WAIT.
HostLock held_lock(const std::string& path) {
    Result<HostLock> lock = take_host_lock(path, SHARED_LOCK_WAIT);
    EXPECT_TRUE(lock.ok()) << lock.status().message();
    return lock.ok() ? std::move(lock).value() : HostLock();
}

// A child that cannot take the host lock waits, bounded, and does not
// start: "another check is running", not a fault of the checker.
TEST(Child, AHostLockHeldElsewhereIsWaitedForThenRefused) {
    constexpr std::chrono::milliseconds WAIT{200};
    ChildSpec spec = probe({"report"});
    spec.lock_wait = WAIT;
    HostLock lock = held_lock(spec.host_lock);
    const auto start = std::chrono::steady_clock::now();
    const ChildOutcome refused = run(spec);
    EXPECT_GE(std::chrono::steady_clock::now() - start, WAIT);
    EXPECT_EQ(refused.ending, Ending::NOT_STARTED);
    EXPECT_EQ(refused.step, SetupStep::HOST_LOCK);
    EXPECT_EQ(describe(refused, spec.limits),
              "it could not start: another check is running");
    lock = HostLock();
    EXPECT_EQ(run(spec).ending, Ending::EXITED);
}

// The lock taken by the caller: `run_child` takes none while the caller
// holds it across the child, and a second taker waits for it to go.
TEST(Child, ALockTheCallerHoldsCoversItsChildren) {
    const std::string path = test::test_lock_file();
    Result<HostLock> lock = take_host_lock(path, test::TEST_WALL);
    ASSERT_TRUE(lock.ok()) << lock.status().message();
    ASSERT_TRUE(lock.value().held());
    ChildSpec spec = probe({"report"});
    spec.host_lock.clear();
    spec.held_lock = &lock.value();
    EXPECT_EQ(run(spec).ending, Ending::EXITED);
    EXPECT_EQ(
        take_host_lock(path, std::chrono::milliseconds(50)).status().code(),
        StatusCode::UNAVAILABLE);
    lock = HostLock();
    EXPECT_TRUE(take_host_lock(path, SHARED_LOCK_WAIT).ok());
    // A lock that is not held is refused.
    const HostLock none;
    spec.held_lock = &none;
    EXPECT_EQ(run_child(spec, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

// The test build's lock (the systems re-check of #240, the review of
// #245): in $XDG_RUNTIME_DIR when it is an absolute path to a directory of
// the caller's that no one else may write; else in a 0700 directory of the
// caller's in the temporary directory, made if missing, and refused if
// another may use it. Each test has a temporary directory of its own
// (TMPDIR) and no $XDG_RUNTIME_DIR unless it sets one.
class TestBuildLock : public ::testing::Test {
public:
    TestBuildLock()
        : base_(std::filesystem::temp_directory_path() /
                ("scada-confchild-xdg-" + std::to_string(::getpid()))),
          base_tmp_((base_ / "tmp").string()) {
        std::filesystem::create_directories(base_ / "tmp");
        private_dir(base_ / "runtime");
        tmp_.emplace("TMPDIR", base_tmp_.c_str());
        xdg_.emplace("XDG_RUNTIME_DIR", nullptr);
    }
    ~TestBuildLock() override {
        xdg_.reset();
        tmp_.reset();
        std::error_code error;
        std::filesystem::remove_all(base_, error);
    }
    TestBuildLock(const TestBuildLock&) = delete;
    TestBuildLock& operator=(const TestBuildLock&) = delete;
    TestBuildLock(TestBuildLock&&) = delete;
    TestBuildLock& operator=(TestBuildLock&&) = delete;

protected:
    static void private_dir(const std::filesystem::path& dir) {
        std::filesystem::create_directories(dir);
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all);
    }
    // The fallback directory and its lock file.
    [[nodiscard]] std::filesystem::path fallback_dir() const {
        return base_ / "tmp" / ("scada-check-" + std::to_string(::geteuid()));
    }
    [[nodiscard]] std::string fallback() const {
        return (fallback_dir() / "scada-check-test.lock").string();
    }
    [[nodiscard]] const std::filesystem::path& base() const { return base_; }

private:
    std::filesystem::path base_;
    std::string base_tmp_;
    std::optional<test::EnvironmentGuard> tmp_;
    std::optional<test::EnvironmentGuard> xdg_;
};

TEST_F(TestBuildLock, TheFallbackIsAPrivateDirectory) {
    const Result<std::string> lock = test_build_lock_file();
    ASSERT_TRUE(lock.ok()) << lock.status().message();
    EXPECT_EQ(lock.value(), fallback());
    EXPECT_EQ(std::filesystem::status(fallback_dir()).permissions(),
              std::filesystem::perms::owner_all);
    // One another user may enter is refused.
    std::filesystem::permissions(
        fallback_dir(),
        std::filesystem::perms::group_read | std::filesystem::perms::group_exec,
        std::filesystem::perm_options::add);
    std::string reason;
    EXPECT_EQ(test_build_lock_file(&reason).status().code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(reason,
              fallback_dir().string() + " has mode 0750, which others may use");
}

TEST_F(TestBuildLock, ThePrivateRuntimeDirectoryComesFirst) {
    const std::string runtime = (base() / "runtime").string();
    const test::EnvironmentGuard xdg("XDG_RUNTIME_DIR", runtime.c_str());
    const Result<std::string> lock = test_build_lock_file();
    ASSERT_TRUE(lock.ok());
    EXPECT_EQ(lock.value(),
              (base() / "runtime" / "scada-check-test.lock").string());
}

// Group write alone, other write alone: the fallback instead.
TEST_F(TestBuildLock, ARuntimeDirectoryOthersMayWriteIsSkipped) {
    const std::string runtime = (base() / "runtime").string();
    const test::EnvironmentGuard xdg("XDG_RUNTIME_DIR", runtime.c_str());
    for (const std::filesystem::perms open_to :
         {std::filesystem::perms::group_write,
          std::filesystem::perms::others_write}) {
        std::filesystem::permissions(
            base() / "runtime", std::filesystem::perms::owner_all | open_to);
        EXPECT_EQ(test_build_lock_file().value(), fallback());
    }
}

// Not even where it names a private directory from the working directory.
TEST_F(TestBuildLock, ARelativeRuntimeDirectoryIsSkipped) {
    const std::filesystem::path before = std::filesystem::current_path();
    std::filesystem::current_path(base());
    const test::EnvironmentGuard xdg("XDG_RUNTIME_DIR", "runtime");
    const Result<std::string> lock = test_build_lock_file();
    std::filesystem::current_path(before);
    EXPECT_EQ(lock.value(), fallback());
}

// A link to a private directory, as $XDG_RUNTIME_DIR or as the fallback,
// is not followed.
TEST_F(TestBuildLock, LinksAreNotFollowed) {
    const std::filesystem::path real = base() / "real";
    private_dir(real);
    std::filesystem::create_directory_symlink(real, base() / "runtime-link");
    const std::string link = (base() / "runtime-link").string();
    const test::EnvironmentGuard xdg("XDG_RUNTIME_DIR", link.c_str());
    std::filesystem::create_directory_symlink(real, fallback_dir());
    std::string reason;
    EXPECT_EQ(test_build_lock_file(&reason).status().code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(reason, fallback_dir().string() +
                          " is not a directory (a link is not followed)");
}

// A lock file that another user could open, and so hold, or a link, is
// refused: no child starts.
TEST(Child, AHostLockFileOthersCouldHoldIsRefused) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("scada-confchild-lock-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const std::filesystem::path open_file = dir / "open.lock";
    std::ofstream(open_file) << "";
    std::filesystem::permissions(open_file,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write |
                                     std::filesystem::perms::others_read);
    const std::filesystem::path link = dir / "link.lock";
    std::filesystem::create_symlink(open_file, link);
    for (const std::filesystem::path& path : {open_file, link}) {
        ChildSpec spec = probe({"report"});
        spec.host_lock = path.string();
        const ChildOutcome refused = run(spec);
        EXPECT_EQ(refused.ending, Ending::NOT_STARTED) << path;
        EXPECT_EQ(refused.step, SetupStep::HOST_LOCK) << path;
        EXPECT_NE(describe(refused, spec.limits),
                  "it could not start: another check is running");
        // A file others could hold, or a link that O_NOFOLLOW refuses.
        EXPECT_EQ(take_host_lock(path.string(), std::chrono::milliseconds(0))
                      .status()
                      .code(),
                  path == link ? StatusCode::IO_ERROR
                               : StatusCode::FAILED_PRECONDITION)
            << path;
    }
    std::filesystem::remove_all(dir);
}

// The child's oom_score_adj: 1000 when asked, for the validation child, so
// that the kernel kills it before any control process (the review of
// 102c-5); the parent's when not asked.
TEST(Child, TheOomScoreIsSetWhenAsked) {
    std::ifstream own("/proc/self/oom_score_adj");
    std::string parent;
    std::getline(own, parent);
    EXPECT_EQ(report_of(run(probe({"report"})).output).at("oom"), parent);
    constexpr int HIGHEST = 1000;
    ChildSpec spec = probe({"report"});
    spec.oom_score_adj = HIGHEST;
    EXPECT_EQ(report_of(run(spec).output).at("oom"), "1000");
}

TEST(Child, ASpecOutsideItsRangesIsRefused) {
    ChildSpec relative = probe({"report"});
    relative.executable = "scada-drv-x";
    EXPECT_EQ(run_child(relative, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec no_cpu = probe({"report"});
    no_cpu.limits.cpu_seconds = 0;
    EXPECT_EQ(run_child(no_cpu, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    // Its hard limit, one more, would not be finite (D-418).
    ChildSpec endless_cpu = probe({"report"});
    endless_cpu.limits.cpu_seconds = MAX_CPU_SECONDS + 1;
    EXPECT_EQ(run_child(endless_cpu, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec few_files = probe({"report"});
    few_files.limits.open_files = 4;
    EXPECT_EQ(run_child(few_files, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec bad_input = probe({"report"});
    bad_input.input = -2;
    EXPECT_EQ(run_child(bad_input, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec no_output = probe({"report"});
    no_output.output_limit = 0;
    EXPECT_EQ(run_child(no_output, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec relative_lock = probe({"report"});
    relative_lock.host_lock = "check.lock";
    EXPECT_EQ(run_child(relative_lock, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec oom_low = probe({"report"});
    oom_low.oom_score_adj = -1;
    EXPECT_EQ(run_child(oom_low, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    constexpr int PAST_HIGHEST = 1001;
    ChildSpec oom_high = probe({"report"});
    oom_high.oom_score_adj = PAST_HIGHEST;
    EXPECT_EQ(run_child(oom_high, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec negative_wait = probe({"report"});
    negative_wait.lock_wait = std::chrono::milliseconds(-1);
    EXPECT_EQ(run_child(negative_wait, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

}  // namespace
}  // namespace scada::confchild
