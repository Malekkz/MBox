// run_child with real children (configuration schemas 13.1): the limits,
// the descriptors, the environment, the process group and its kill, and
// every way a child ends. As root the child drops to nobody; otherwise it
// is a test build and runs as the caller.

#include "scada/confchild/child.h"
#include "probe_support.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confchild/check_user.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <string>

namespace scada::confchild {
namespace {

// RLIM_INFINITY, which the C library defines with a C-style cast.
constexpr rlim_t UNLIMITED = ~rlim_t{0};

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
    EXPECT_EQ(report["cpu"], "5:5");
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
TEST(Child, ADataLimitOfZeroSetsNone) {
    const ChildOutcome outcome = run(probe({"report"}));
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

TEST(Child, AnExitStatusIsReported) {
    for (const int code : {0, 1, 2, 42}) {
        const ChildOutcome outcome = run(probe({"exit", std::to_string(code)}));
        EXPECT_EQ(outcome.ending, Ending::EXITED);
        EXPECT_EQ(outcome.code, code);
    }
}

TEST(Child, ACrashIsASignal) {
    const ChildOutcome outcome = run(probe({"abort"}));
    EXPECT_EQ(outcome.ending, Ending::SIGNALED);
    EXPECT_EQ(outcome.code, SIGABRT);
}

TEST(Child, TheCpuLimitEndsAChildThatSpins) {
    ChildSpec spec = probe({"spin"});
    spec.limits.cpu_seconds = 1;
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::SIGNALED);
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    EXPECT_TRUE(outcome.code == SIGXCPU || outcome.code == SIGKILL)
        << outcome.code;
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

// A descendant holding the output does not keep the parent waiting: the
// group goes when the child ends.
TEST(Child, TheGroupIsKilledWhenTheChildEnds) {
    ChildSpec spec = probe({"orphan"});
    constexpr std::chrono::seconds LONG_WALL{20};
    spec.limits.wall = LONG_WALL;
    const auto start = std::chrono::steady_clock::now();
    const ChildOutcome outcome = run(spec);
    EXPECT_EQ(outcome.ending, Ending::EXITED);
    EXPECT_EQ(outcome.code, 0);
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::seconds(10));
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

TEST(Child, ASpecOutsideItsRangesIsRefused) {
    ChildSpec relative = probe({"report"});
    relative.executable = "scada-drv-x";
    EXPECT_EQ(run_child(relative, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec no_cpu = probe({"report"});
    no_cpu.limits.cpu_seconds = 0;
    EXPECT_EQ(run_child(no_cpu, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec few_files = probe({"report"});
    few_files.limits.open_files = 4;
    EXPECT_EQ(run_child(few_files, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ChildSpec bad_input = probe({"report"});
    bad_input.input = -2;
    EXPECT_EQ(run_child(bad_input, test_target()).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

}  // namespace
}  // namespace scada::confchild
