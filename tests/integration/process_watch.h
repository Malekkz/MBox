#ifndef SCADA_TESTS_INTEGRATION_PROCESS_WATCH_H
#define SCADA_TESTS_INTEGRATION_PROCESS_WATCH_H

// Watching processes that are not children of the test, for the tests that
// kill a test binary and look for what it left (issue #64, decision D-48).

#include "tagd_fixture.h"

#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <sys/poll.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace scada::test::tagd {

// The user the killed runner's KilledRunnerAsUser case runs its process as:
// no other test uses it, so the root cleanup test can look for any process
// of that user.
inline constexpr uid_t AS_USER_UID = 65531;

// A descriptor that becomes readable when the process `pid` ends, whether
// or not it is a child of the test. Invalid if the process is already gone.
inline UniqueFd watch_process(int pid) {
    const auto pidfd =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
        ::syscall(SYS_pidfd_open, pid, 0U);
    return UniqueFd(static_cast<int>(pidfd));
}

// Waits until the process watched by `pidfd` has ended.
inline ::testing::AssertionResult ends(const UniqueFd& pidfd) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + WAIT_LIMIT;
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
        if (left.count() < 0) {
            return ::testing::AssertionFailure() << "still running";
        }
        pollfd wait{.fd = pidfd.get(), .events = POLLIN, .revents = 0};
        const int ready = ::poll(&wait, 1, static_cast<int>(left.count()) + 1);
        if (ready > 0) {
            return ::testing::AssertionSuccess();
        }
        if (ready < 0 && errno != EINTR) {
            return ::testing::AssertionFailure() << "poll failed";
        }
    }
}

// The process id in `text`, which holds nothing else; nothing if it is not
// a positive number.
inline std::optional<int> parse_pid(std::string_view text) {
    int pid = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), pid);
    if (error != std::errc{} || end != text.data() + text.size() || pid <= 0) {
        return std::nullopt;
    }
    return pid;
}

// The ids of the live processes whose real user is `uid`, read from
// /proc. A zombie is left out: it has ended and only waits for its new
// parent to reap it. So is a process that ends while it is read.
inline std::vector<int> processes_of_user(uid_t uid) {
    std::vector<int> found;
    const std::string wanted = "Uid:\t" + std::to_string(uid) + "\t";
    std::error_code error;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator("/proc", error)) {
        const std::optional<int> pid =
            parse_pid(entry.path().filename().string());
        if (!pid.has_value()) {
            continue;
        }
        std::ifstream status(entry.path() / "status");
        bool zombie = false;
        std::string line;
        while (std::getline(status, line)) {
            // The State line comes before the Uid line.
            if (line.starts_with("State:\tZ")) {
                zombie = true;
            } else if (line.starts_with(wanted)) {
                if (!zombie) {
                    found.push_back(*pid);
                }
                break;
            }
        }
    }
    return found;
}

}  // namespace scada::test::tagd

#endif  // SCADA_TESTS_INTEGRATION_PROCESS_WATCH_H
