#ifndef SCADA_TEST_SOCKET_PATH_H
#define SCADA_TEST_SOCKET_PATH_H

// Test support: whether a path fits a Unix socket address, and if not, the
// message a test fails with (#435). Linux only.

#include <sys/un.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace scada::test {

// The longest path a Unix socket address holds: sun_path less its NUL.
inline constexpr std::size_t UNIX_SOCKET_PATH_MAX =
    sizeof(sockaddr_un{}.sun_path) - 1;

// Nothing if `path` fits a Unix socket address; otherwise why not, naming
// the path, its length and the limit. A path under a temporary directory
// grows with TMPDIR, which is the usual cause.
[[nodiscard]] inline std::optional<std::string> unix_socket_path_problem(
    std::string_view path) {
    if (path.size() <= UNIX_SOCKET_PATH_MAX) {
        return std::nullopt;
    }
    return std::string(path) + " is " + std::to_string(path.size()) +
           " bytes; a Unix socket path holds at most " +
           std::to_string(UNIX_SOCKET_PATH_MAX) + "; use a shorter TMPDIR";
}

}  // namespace scada::test

#endif  // SCADA_TEST_SOCKET_PATH_H
