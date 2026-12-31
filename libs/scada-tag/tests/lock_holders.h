#ifndef SCADA_TAG_TESTS_LOCK_HOLDERS_H
#define SCADA_TAG_TESTS_LOCK_HOLDERS_H

// Whether the lock of a base directory is free once its GenerationHost is
// gone, and, when it is not, who holds it (#638): the open file description
// the lock is on stays locked until its last reference goes, so a stale
// reference shows here at once, with its holder, rather than as a refused
// start in a later round. Test code only.
//
// The check opens the base directory and tries the lock once: it never
// retries, sleeps or waits. The report reads only links and text under
// /proc: the targets of /proc/self/fd as text (readlink), never opening
// them, each thread's /proc/self/task/<tid>/syscall, and /proc/locks. It
// runs only after the check failed, so it cannot cause what it reports.

#include "scada/common/fd.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <system_error>

namespace scada::tag::testing {

// The holders of the lock on `base`, one line each: this process's fds
// whose link names `base`, each thread's system call, and the /proc/locks
// line of `base`'s inode with the holder's pid.
inline std::string base_lock_holders(const std::filesystem::path& base) {
    std::string report;
    std::error_code error;
    const std::filesystem::path real = std::filesystem::canonical(base, error);
    const std::string want = error ? base.string() : real.string();
    for (const auto& entry :
         std::filesystem::directory_iterator("/proc/self/fd", error)) {
        std::error_code link_error;
        const std::filesystem::path target =
            std::filesystem::read_symlink(entry.path(), link_error);
        if (!link_error && target.string() == want) {
            report += "fd " + entry.path().filename().string() +
                      " of this process names the base directory\n";
        }
    }
    for (const auto& task :
         std::filesystem::directory_iterator("/proc/self/task", error)) {
        std::ifstream syscall(task.path() / "syscall");
        std::ifstream comm(task.path() / "comm");
        std::string call;
        std::string name;
        std::getline(syscall, call);
        std::getline(comm, name);
        report.append("thread ")
            .append(task.path().filename().string())
            .append(" (")
            .append(name)
            .append("): syscall ")
            .append(call)
            .append("\n");
    }
    struct statx info {};
    if (::statx(AT_FDCWD, base.c_str(), AT_SYMLINK_NOFOLLOW, STATX_INO,
                &info) == 0) {
        // /proc/locks names an inode as "<major>:<minor>:<inode>", the
        // device numbers in two-digit hexadecimal.
        std::ostringstream text;
        text << ' ' << std::hex << std::setfill('0') << std::setw(2)
             << info.stx_dev_major << ':' << std::setw(2) << info.stx_dev_minor
             << ':' << std::dec << info.stx_ino << ' ';
        const std::string key = text.str();
        std::ifstream locks("/proc/locks");
        bool found = false;
        for (std::string line; std::getline(locks, line);) {
            if ((line + " ").find(key) != std::string::npos) {
                report += "/proc/locks: " + line + "\n";
                found = true;
            }
        }
        if (!found) {
            report += "/proc/locks has no line for" + std::string(key) + "\n";
        }
    }
    return report;
}

// Empty when the lock of `base` can be taken at once; else why not, with
// its holders. The lock taken here goes with the descriptor, before this
// returns.
inline std::string base_lock_refused(const std::filesystem::path& base) {
    const scada::Fd probe(
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        ::open(base.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!probe.valid()) {
        return "cannot open the base directory to try its lock\n";
    }
    if (::flock(probe.get(), LOCK_EX | LOCK_NB) == 0) {
        return {};
    }
    const int error = errno;
    std::string refused = "the base directory is still locked: ";
    refused.append(std::system_category().message(error))
        .append("\n")
        .append(base_lock_holders(base));
    return refused;
}

}  // namespace scada::tag::testing

#endif  // SCADA_TAG_TESTS_LOCK_HOLDERS_H
