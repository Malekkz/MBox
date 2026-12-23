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

#include <unistd.h>

#include <csignal>
#include <optional>
#include <string>
#include <string_view>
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

TEST(KilledTestBinary, LeavesNoProcessOfAnotherUser) {
    ASSERT_EQ(::geteuid(), 0U) << "a root test: run it with the root preset";
    ASSERT_TRUE(processes_of_user(AS_USER_UID).empty())
        << "a process of user " << AS_USER_UID << " runs before the test";
    const std::vector<std::string> command =
        command_from("SCADA_KILLED_RUNNER_COMMAND",
                     {"--gtest_filter=KilledRunnerAsUser."
                      "StartsAProcessAsAnotherUserAndWaitsToBeKilled"});
    if (command.empty()) {
        return;
    }
    std::optional<ChildProcess> runner = ChildProcess::start(command);
    ASSERT_TRUE(runner.has_value()) << "could not start " << command.front();
    const std::optional<int> pid = reported_process(*runner);
    ASSERT_TRUE(pid.has_value())
        << "the runner did not report: " << runner->out() << runner->err();
    // Watched while the runner still waits, so it is known to be alive.
    const UniqueFd process = watch_process(*pid);
    ASSERT_TRUE(process.valid()) << "process " << *pid << " is not running";

    kill(*runner);

    const ::testing::AssertionResult ended = ends(process);
    EXPECT_TRUE(ended) << "process " << *pid << " outlived the runner";
    if (!ended) {
        // Not left running for the tests after this one.
        ::kill(*pid, SIGKILL);
        EXPECT_TRUE(ends(process));
    }
    EXPECT_TRUE(processes_of_user(AS_USER_UID).empty());
}

}  // namespace
}  // namespace scada::test::tagd
