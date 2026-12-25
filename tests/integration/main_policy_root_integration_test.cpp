// The main thread of scada-conf leaves the policy the process was started
// with, and says so when it may not (#545, D-360). Its modes act on the
// unit's own store, so they run here as an unprivileged user (65533) through
// scada-test-as-user, which needs root: the label `root`. As that user
// `--observe` finds no store it may use and ends, after its logger has
// written the main thread's record, if any. The other services are checked
// by the unprivileged tests of their processes.

#include "scada/test/child_process.h"
#include "scada/test/scheduling.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using scada::test::ChildProcess;

constexpr std::string_view RECORD =
    R"(MESSAGE_ID="conf-thread-policy-inherited")";
constexpr std::chrono::seconds EXIT_WAIT{30};

// The command in the environment variable `variable`, set by CTest: words
// separated by `|`, then `extra`. Empty, with a failure, if it is not set.
std::vector<std::string> command_from(const char* variable,
                                      const std::vector<std::string>& extra) {
    std::vector<std::string> command;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const value = std::getenv(variable);
    if (value == nullptr) {
        ADD_FAILURE() << variable << " is not set";
        return command;
    }
    std::string_view rest(value);
    while (!rest.empty()) {
        const std::size_t end = rest.find('|');
        command.emplace_back(rest.substr(0, end));
        rest = end == std::string_view::npos ? std::string_view{}
                                             : rest.substr(end + 1);
    }
    command.insert(command.end(), extra.begin(), extra.end());
    return command;
}

// A directory the user 65533 may enter (the runner's home, which holds the
// build, is not one), and the mode of the programs copied into it.
constexpr mode_t TRAVERSABLE = 0711;
constexpr mode_t RUNNABLE = 0755;

// `command` with each element that is an absolute path to a regular file
// replaced by a copy in `bin` that the user 65533 can run, as the other
// root tests do; nothing if a copy fails.
std::optional<std::vector<std::string>> copies_in(
    const std::filesystem::path& bin, std::vector<std::string> command) {
    for (std::string& element : command) {
        const std::filesystem::path original(element);
        std::error_code error;
        if (!original.is_absolute() ||
            !std::filesystem::is_regular_file(original, error)) {
            continue;
        }
        const std::filesystem::path copy = bin / original.filename();
        std::filesystem::copy_file(
            original, copy, std::filesystem::copy_options::overwrite_existing,
            error);
        if (error || ::chmod(copy.c_str(), RUNNABLE) != 0) {
            return std::nullopt;
        }
        element = copy.string();
    }
    return command;
}

// What scada-conf --observe as the user 65533 (with `as_user_options`
// before it) wrote to its standard error, and whether it started and ended.
struct Observed {
    bool ended = false;
    std::string err;
};

Observed observe_as_user(const std::vector<std::string>& as_user_options) {
    // The programs as copies the user can reach, as the other root tests run
    // theirs.
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-conf-main-policy-");
    if (!temp.has_value() || ::chmod(temp->path().c_str(), TRAVERSABLE) != 0) {
        return {};
    }
    const std::filesystem::path bin = temp->path() / "bin";
    if (::mkdir(bin.c_str(), RUNNABLE) != 0) {
        return {};
    }
    std::optional<std::vector<std::string>> command =
        copies_in(bin, command_from("SCADA_TEST_AS_USER_COMMAND", {}));
    const std::optional<std::vector<std::string>> conf =
        copies_in(bin, command_from("SCADA_CONF_COMMAND", {"--observe"}));
    if (!command.has_value() || !conf.has_value()) {
        return {};
    }
    command->insert(command->end(), as_user_options.begin(),
                    as_user_options.end());
    command->insert(command->end(), {"65533", "65533"});
    command->insert(command->end(), conf->begin(), conf->end());
    std::optional<ChildProcess> child = ChildProcess::start(*command);
    if (!child.has_value() || !child->wait_for_exit(EXIT_WAIT).has_value()) {
        return {};
    }
    return {.ended = true, .err = child->err()};
}

std::size_t count_of(std::string_view text, std::string_view part) {
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string_view::npos;
         at = text.find(part, at + part.size())) {
        ++count;
    }
    return count;
}

// Started under SCHED_BATCH (no privilege needed; it stands for a real-time
// policy), the main thread leaves it: no record. Without the call, the
// record would name SCHED_BATCH. The log is its standard error: it has the
// observer's own record (here that it must run as root).
TEST(ConfMainThread, LeavesThePolicyItWasStartedWith) {
    Observed observed;
    {
        const scada::test::UnderPolicy batch(SCHED_BATCH);
        ASSERT_TRUE(batch.set());
        observed = observe_as_user({});
    }
    ASSERT_TRUE(observed.ended) << "scada-conf --observe did not end";
    EXPECT_NE(observed.err.find("scada-conf: "), std::string::npos)
        << observed.err;
    EXPECT_EQ(count_of(observed.err, RECORD), 0U) << observed.err;
}

// Started under SCHED_IDLE by a user who may not leave it (RLIMIT_NICE 0,
// no CAP_SYS_NICE: scada-test-as-user --idle), the process runs on under
// SCHED_IDLE and says so once, for its main thread.
TEST(ConfMainThread, SaysOnceThatItKeepsSchedIdle) {
    const Observed observed = observe_as_user({"--idle"});
    ASSERT_TRUE(observed.ended) << "scada-conf --observe did not end";
    EXPECT_EQ(count_of(observed.err, RECORD), 1U) << observed.err;
    EXPECT_NE(observed.err.find(R"(THREAD="main")"), std::string::npos)
        << observed.err;
    EXPECT_NE(observed.err.find("runs under SCHED_IDLE and may not leave it"),
              std::string::npos)
        << observed.err;
}

}  // namespace
