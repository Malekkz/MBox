// A killed test binary leaves no process of another user behind (PR 538's
// review): scada-test-as-user changes its user after ChildProcess set its
// parent-death signal, and the kernel clears that signal on the change, so
// the helper must set it again. Runs as root, to start a process as
// another user: the CTest label `root` keeps it out of the presets that
// run unprivileged.

#include "process_watch.h"
#include "tagd_fixture.h"

#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): kill is declared here, not in <csignal>
#include <unistd.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::tagd {
namespace {

// The process the runner printed, once it has printed `ready`.
std::optional<int> reported_process(ChildProcess& runner) {
    const bool ready = runner.wait_for_output(
        [](std::string_view out) {
            return out.find("\nready\n") != std::string_view::npos;
        },
        WAIT_LIMIT);
    if (!ready) {
        return std::nullopt;
    }
    const std::string_view out = runner.out();
    constexpr std::string_view PREFIX = "process ";
    const std::size_t start = out.find(PREFIX);
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    const std::size_t from = start + PREFIX.size();
    return parse_pid(out.substr(from, out.find('\n', from) - from));
}

// Runs the runner's as-user case and returns the process it started as
// AS_USER_UID, once that runs as the user, with the runner; nothing, after
// a failure, if either did not start.
struct Started {
    ChildProcess runner;
    int pid = 0;
};

std::optional<Started> start_runner() {
    const std::vector<std::string> command =
        command_from("SCADA_KILLED_RUNNER_COMMAND",
                     {"--gtest_filter=KilledRunnerAsUser."
                      "StartsAProcessAsAnotherUserAndWaitsToBeKilled"});
    if (command.empty()) {
        return std::nullopt;
    }
    std::optional<ChildProcess> runner = ChildProcess::start(command);
    if (!runner.has_value()) {
        ADD_FAILURE() << "could not start " << command.front();
        return std::nullopt;
    }
    const std::optional<int> pid = reported_process(*runner);
    if (!pid.has_value()) {
        ADD_FAILURE() << "the runner did not report: " << runner->out()
                      << runner->err();
        return std::nullopt;
    }
    return Started{.runner = std::move(*runner), .pid = *pid};
}

// Whether the process `pid`, watched by `process`, ends now that its
// runner is killed. If it does not, it is killed here, so that it is not
// left running for the tests after this one.
::testing::AssertionResult ends_with_the_runner(const UniqueFd& process,
                                                int pid) {
    if (ends(process)) {
        return ::testing::AssertionSuccess();
    }
    ::kill(pid, SIGKILL);
    static_cast<void>(ends(process));
    return ::testing::AssertionFailure()
           << "process " << pid << " outlived the runner";
}

TEST(KilledTestBinary, LeavesNoProcessOfAnotherUser) {
    ASSERT_EQ(::geteuid(), 0U) << "a root test: run it with the root preset";
    ASSERT_TRUE(processes_of_user(AS_USER_UID).empty())
        << "a process of user " << AS_USER_UID << " runs before the test";
    std::optional<Started> started = start_runner();
    if (!started.has_value()) {
        return;
    }
    const int pid = started->pid;
    // Watched while the runner still waits, so it is known to be alive.
    const UniqueFd process = watch_process(pid);
    ASSERT_TRUE(process.valid()) << "process " << pid << " is not running";

    kill(started->runner);

    EXPECT_TRUE(ends_with_the_runner(process, pid));
    EXPECT_TRUE(processes_of_user(AS_USER_UID).empty());
}

}  // namespace
}  // namespace scada::test::tagd
