#ifndef SCADA_CONFCHILD_TESTS_PROBE_SUPPORT_H
#define SCADA_CONFCHILD_TESTS_PROBE_SUPPORT_H

// What the tests of run_child share: the probe's command from CTest, the
// target the test runs it as, and the probe's report as a map.

#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"

#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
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
    }
    spec.arguments.insert(spec.arguments.end(), arguments.begin(),
                          arguments.end());
    spec.limits.wall = TEST_WALL;
    spec.output_limit = TEST_OUTPUT_LIMIT;
    spec.error_limit = TEST_ERROR_LIMIT;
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
