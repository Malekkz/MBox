// The store lock across processes (configuration schemas 13.2; decision
// D-195): another process's lock makes a command wait, and a holder killed
// with SIGKILL leaves the lock free at once, since the kernel releases a
// flock with its holder.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"
#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGKILL is a POSIX signal, declared here

#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confstore {
namespace {

using std::chrono::milliseconds;

constexpr milliseconds START_LIMIT{10'000};
constexpr milliseconds END_LIMIT{10'000};

// SCADA_CONFSTORE_LOCK_HOLDER_COMMAND, set by CTest: elements separated by
// `|` (the emulator of a cross build, then the program), then the store.
std::vector<std::string> holder_command(const std::string& store) {
    std::vector<std::string> command;
    constexpr const char* NAME = "SCADA_CONFSTORE_LOCK_HOLDER_COMMAND";
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const value = std::getenv(NAME);
    if (value == nullptr) {
        return command;
    }
    std::string_view rest(value);
    while (!rest.empty()) {
        const std::size_t bar = rest.find('|');
        command.emplace_back(rest.substr(0, bar));
        rest = bar == std::string_view::npos ? std::string_view{}
                                             : rest.substr(bar + 1);
    }
    command.push_back(store);
    return command;
}

// The holder, started on the store at `root`, once it holds the lock.
std::optional<test::ChildProcess> start_holder(const std::string& root) {
    const std::vector<std::string> command = holder_command(root);
    if (command.empty()) {
        ADD_FAILURE() << "SCADA_CONFSTORE_LOCK_HOLDER_COMMAND is not set";
        return std::nullopt;
    }
    std::optional<test::ChildProcess> holder =
        test::ChildProcess::start(command);
    if (!holder.has_value()) {
        ADD_FAILURE() << "the holder did not start";
        return std::nullopt;
    }
    if (!holder.value().wait_for_output(
            [](std::string_view out) { return out == "held\n"; },
            START_LIMIT)) {
        ADD_FAILURE() << "the holder did not take the lock: "
                      << holder.value().err();
        return std::nullopt;
    }
    return holder;
}

// While the holder lives, another command times out and names it.
void expect_held_by(const Store& store, int pid) {
    EXPECT_EQ(
        StoreLock::acquire(store, "second", milliseconds(0)).status().code(),
        StatusCode::TIMEOUT);
    const Result<LockHolder> named = read_lock_holder(store);
    ASSERT_TRUE(named.ok());
    EXPECT_EQ(named.value().pid, pid);
}

TEST(StoreLockAcrossProcesses, AKilledHoldersLockIsFreeAtOnce) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confstore-holder-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const std::string root = temp.value().path().string();
    std::optional<test::ChildProcess> holder = start_holder(root);
    if (!holder.has_value()) {
        GTEST_FAIL() << "no holder";
    }
    const Result<Store> store = Store::open(root);
    ASSERT_TRUE(store.ok());
    expect_held_by(store.value(), holder.value().pid());

    ASSERT_TRUE(holder.value().send_signal(SIGKILL));
    EXPECT_EQ(holder.value().wait_for_signal_exit(END_LIMIT),
              std::optional<int>(SIGKILL));
    // No wait: the kernel released the lock with its holder. The record it
    // left names a process that is gone; only the flock counts.
    EXPECT_TRUE(
        StoreLock::acquire(store.value(), "after the kill", milliseconds(0))
            .ok());
}

}  // namespace
}  // namespace scada::confstore
