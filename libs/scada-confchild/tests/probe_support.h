#ifndef SCADA_CONFCHILD_TESTS_PROBE_SUPPORT_H
#define SCADA_CONFCHILD_TESTS_PROBE_SUPPORT_H

// What the tests of run_child share: the probe's command from CTest, the
// target the test runs it as, and the probe's report as a map.

#include "scada/common/result.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"

#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::confchild::test {

// The user a root test drops to: nobody.
inline constexpr uid_t NOBODY_UID = 65534;
inline constexpr gid_t NOBODY_GID = 65534;

// The limits of a test's child unless it sets its own: far above what the
// probe needs, as 13.1's are for a check.
inline constexpr std::chrono::seconds TEST_WALL{10};
inline constexpr std::size_t TEST_OUTPUT_LIMIT = std::size_t{1} << 20U;
inline constexpr std::size_t TEST_ERROR_LIMIT = std::size_t{64} << 10U;
// The data limit of a test's child unless it sets its own: none in a
// sanitizer build, where only that is allowed; far above the probe's needs
// elsewhere, an emulator's included.
#if defined(SCADA_CONFCHILD_TEST_SANITIZER)
inline constexpr std::uint64_t TEST_DATA_LIMIT = 0;
#else
inline constexpr std::uint64_t TEST_DATA_LIMIT = std::uint64_t{4} << 30U;
#endif

// Removes the directory of the test build's lock when the test process
// ends, if it is the fallback one and empty. The lock file itself stays:
// unlinking a lock that another test process may be about to take would
// let two processes hold "the" lock at once (the review of #245). The test
// processes that share it run one at a time (the CTest resource lock
// `scada-check-user`); a fork that ends with _exit runs no destructor.
class LockRemover {
public:
    explicit LockRemover(std::string path) : path_(std::move(path)) {}
    ~LockRemover() {
        std::error_code error;
        // The file stays: unlinking a lock another process may be about
        // to take would let two hold "the" lock at once (the review of
        // #245). Its directory goes only if it is empty.
        const std::filesystem::path dir = path_.parent_path();
        if (dir.filename().string().starts_with("scada-check-")) {
            std::filesystem::remove(dir, error);  // only if empty
        }
    }
    LockRemover(const LockRemover&) = delete;
    LockRemover& operator=(const LockRemover&) = delete;
    LockRemover(LockRemover&&) = delete;
    LockRemover& operator=(LockRemover&&) = delete;

private:
    std::filesystem::path path_;
};

// The test build's lock file (empty if it has no safe directory, which
// run_child then refuses), removed when the process ends. As root too:
// every root test takes this one fixed file (the review of #245).
inline std::string test_lock_file() {
    const Result<std::string> lock = test_build_lock_file();
    if (!lock.ok()) {
        return {};
    }
    static const LockRemover REMOVER(lock.value());
    return lock.value();
}

// Sets an environment variable for one test and puts it back after.
class EnvironmentGuard {
public:
    EnvironmentGuard(const char* name, const char* value) : name_(name) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the test runs alone; nothing else reads it now
        const char* old = std::getenv(name);
        if (old != nullptr) {
            old_ = old;
        }
        set(value);
    }
    ~EnvironmentGuard() { set(old_ ? old_->c_str() : nullptr); }
    EnvironmentGuard(const EnvironmentGuard&) = delete;
    EnvironmentGuard& operator=(const EnvironmentGuard&) = delete;
    EnvironmentGuard(EnvironmentGuard&&) = delete;
    EnvironmentGuard& operator=(EnvironmentGuard&&) = delete;

private:
    void set(const char* value) {
        if (value == nullptr) {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): the test runs alone
            ::unsetenv(name_);
        } else {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): the test runs alone
            ::setenv(name_, value, 1);
        }
    }
    const char* name_;
    std::optional<std::string> old_;
};

// `name` if it holds a `/`, else its first match in PATH.
inline std::string absolute(const std::string& name) {
    if (name.find('/') != std::string::npos) {
        return name;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv("PATH");
    std::stringstream dirs(path == nullptr ? "" : path);
    for (std::string dir; std::getline(dirs, dir, ':');) {
        const std::filesystem::path candidate =
            std::filesystem::path(dir) / name;
        if (::access(candidate.c_str(), X_OK) == 0) {
            return candidate.string();
        }
    }
    return name;
}

// A copy of an executable that a dropped child can reach, made once per
// test process and removed with it. As root the child runs as nobody, who
// may not pass the directories of a build tree (a CI runner's home is
// 0750); the copy lies in a directory of the system's temporary directory
// that everyone may enter.
class ReachableCopy {
public:
    explicit ReachableCopy(const std::string& executable) {
        namespace fs = std::filesystem;
        std::string pattern =
            (fs::temp_directory_path() / "scada-confchild-XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) {
            return;
        }
        dir_ = pattern;
        std::error_code error;
        fs::permissions(dir_,
                        fs::perms::owner_all | fs::perms::group_read |
                            fs::perms::group_exec | fs::perms::others_read |
                            fs::perms::others_exec,
                        error);
        const fs::path copy = dir_ / fs::path(executable).filename();
        if (fs::copy_file(executable, copy, error)) {
            path_ = copy.string();
        }
    }
    ~ReachableCopy() {
        std::error_code error;
        if (!dir_.empty()) {
            std::filesystem::remove_all(dir_, error);
        }
    }
    ReachableCopy(const ReachableCopy&) = delete;
    ReachableCopy& operator=(const ReachableCopy&) = delete;
    ReachableCopy(ReachableCopy&&) = delete;
    ReachableCopy& operator=(ReachableCopy&&) = delete;

    [[nodiscard]] const std::string& path() const { return path_; }

private:
    std::filesystem::path dir_;
    std::string path_;
};

// `executable`, or as root its reachable copy.
inline std::string reachable(const std::string& executable) {
    if (::geteuid() != 0) {
        return executable;
    }
    static const ReachableCopy COPY(executable);
    return COPY.path().empty() ? executable : COPY.path();
}

// `spec` running the probe with `arguments`: the command CTest gives,
// `|`-separated (an emulator first in a cross build).
inline ChildSpec probe(const std::vector<std::string>& arguments) {
    ChildSpec spec;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* command = std::getenv("SCADA_CONFCHILD_PROBE_COMMAND");
    std::vector<std::string> parts;
    std::stringstream text(command == nullptr ? "" : command);
    for (std::string part; std::getline(text, part, '|');) {
        parts.push_back(part);
    }
    if (!parts.empty()) {
        // An emulator named without a path is found as a shell would;
        // run_child takes absolute paths only.
        spec.executable = absolute(parts.front());
        spec.arguments.assign(parts.begin() + 1, parts.end());
        if (spec.arguments.empty()) {
            spec.executable = reachable(spec.executable);
        }
    }
    spec.arguments.insert(spec.arguments.end(), arguments.begin(),
                          arguments.end());
    spec.limits.wall = TEST_WALL;
    spec.limits.data_bytes = TEST_DATA_LIMIT;
    spec.output_limit = TEST_OUTPUT_LIMIT;
    spec.error_limit = TEST_ERROR_LIMIT;
    spec.host_lock = test_lock_file();
    return spec;
}

// The target a test runs the probe as: nobody when it is root (the drop of
// 13.1), else the caller in a test build.
inline ChildTarget test_target() {
    if (::geteuid() == 0) {
        return {.drop = Drop::TO_CHECK_USER,
                .user = {.uid = NOBODY_UID, .gid = NOBODY_GID}};
    }
    return {.drop = Drop::CALLER_TEST_BUILD,
            .user = {.uid = ::getuid(), .gid = ::getgid()}};
}

// The probe's `key=value` lines.
inline std::map<std::string, std::string> report_of(std::string_view output) {
    std::map<std::string, std::string> report;
    std::stringstream text{std::string(output)};
    for (std::string line; std::getline(text, line);) {
        const std::size_t equals = line.find('=');
        if (equals != std::string::npos) {
            report[line.substr(0, equals)] = line.substr(equals + 1);
        }
    }
    return report;
}

}  // namespace scada::confchild::test

#endif  // SCADA_CONFCHILD_TESTS_PROBE_SUPPORT_H
