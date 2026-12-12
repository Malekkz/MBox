#ifndef SCADA_TEST_LINE_CLIENT_H
#define SCADA_TEST_LINE_CLIENT_H

// Test support: a client of a line protocol on a Unix stream socket, such
// as the control socket of scada-modbus-sim (D-243). Linux only.

#include "scada/test/child_process.h"

#include <chrono>
#include <string>
#include <utility>

namespace scada::test {

// How long LineClient::command waits for a reply unless told otherwise.
inline constexpr std::chrono::milliseconds LINE_REPLY_WAIT{10'000};

// A connection to the Unix stream socket at `path`; invalid when the
// connect is refused or the path does not fit a socket address.
[[nodiscard]] UniqueFd connect_unix(const std::string& path);

// Sends one line at a time and returns the one-line reply. Connects at the
// first command, and again after a failure.
class LineClient {
public:
    explicit LineClient(std::string path) : path_(std::move(path)) {}

    // Sends `line` and a newline, and returns the reply without its
    // newline, waiting at most `limit` for all of it; on a failure a text that
    // says which step failed ("connect failed", "send failed", "no reply",
    // "closed"), never a reply.
    [[nodiscard]] std::string command(
        const std::string& line,
        std::chrono::milliseconds limit = LINE_REPLY_WAIT);

    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
    UniqueFd peer_;
};

}  // namespace scada::test

#endif  // SCADA_TEST_LINE_CLIENT_H
