#ifndef SCADA_TESTS_INTEGRATION_RUN_AS_H
#define SCADA_TESTS_INTEGRATION_RUN_AS_H

// Parts of the root tests that become other users (CTest label `root`).

#include <grp.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <optional>
#include <vector>

namespace scada::test {

// The exit code of a child that could not become its user.
inline constexpr int CHILD_NO_USER = 100;

// Becomes `uid` with primary group `gid` and the supplementary `groups`.
inline bool become(uid_t uid, gid_t gid, const std::vector<gid_t>& groups) {
    return ::setgroups(groups.size(), groups.data()) == 0 &&
           ::setgid(gid) == 0 && ::setuid(uid) == 0 && ::geteuid() == uid;
}

// Runs `body` in a child that has become `uid`, `gid`, `groups`, and
// returns its exit code, or nothing if it did not exit.
template <typename Body>
std::optional<int> run_as(uid_t uid, gid_t gid,
                          const std::vector<gid_t>& groups, Body body) {
    const pid_t child = ::fork();
    if (child < 0) {
        return std::nullopt;
    }
    if (child == 0) {
        ::_exit(become(uid, gid, groups) ? body() : CHILD_NO_USER);
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
        return std::nullopt;
    }
    return WEXITSTATUS(status);
}

}  // namespace scada::test

#endif  // SCADA_TESTS_INTEGRATION_RUN_AS_H
