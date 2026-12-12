#include "scada/test/line_client.h"

#include "scada/test/child_process.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <iterator>
#include <string>

#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>

namespace scada::test {

namespace {
// The bytes of one read of a reply.
constexpr std::size_t REPLY_CHUNK = 256;
}  // namespace

UniqueFd connect_unix(const std::string& path) {
    sockaddr_un address{};
    if (path.size() >= sizeof address.sun_path) {
        return {};
    }
    UniqueFd peer(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!peer.valid()) {
        return {};
    }
    address.sun_family = AF_UNIX;
    std::copy(path.begin(), path.end(), std::begin(address.sun_path));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the sockets interface takes a sockaddr pointer
    if (::connect(peer.get(), reinterpret_cast<sockaddr*>(&address),
                  sizeof address) != 0) {
        return {};
    }
    return peer;
}

std::string LineClient::command(const std::string& line,
                                std::chrono::milliseconds limit) {
    if (!peer_.valid()) {
        peer_ = connect_unix(path_);
        if (!peer_.valid()) {
            return "connect failed";
        }
    }
    const std::string text = line + "\n";
    if (::send(peer_.get(), text.data(), text.size(), MSG_NOSIGNAL) !=
        static_cast<ssize_t>(text.size())) {
        peer_.reset();
        return "send failed";
    }
    std::string reply;
    std::array<char, REPLY_CHUNK> chunk{};
    while (reply.find('\n') == std::string::npos) {
        pollfd ready{.fd = peer_.get(), .events = POLLIN, .revents = 0};
        // A signal is no answer: wait again (the C++ review of PR 370). The
        // wait restarts with the whole limit, so a stream of signals can
        // lengthen it; tests send none.
        int polled = ::poll(&ready, 1, static_cast<int>(limit.count()));
        while (polled < 0 && errno == EINTR) {
            polled = ::poll(&ready, 1, static_cast<int>(limit.count()));
        }
        if (polled != 1) {
            peer_.reset();
            return "no reply";
        }
        const ssize_t got = ::recv(peer_.get(), chunk.data(), chunk.size(), 0);
        if (got <= 0) {
            peer_.reset();
            return "closed";
        }
        reply.append(chunk.data(), static_cast<std::size_t>(got));
    }
    return reply.substr(0, reply.find('\n'));
}

}  // namespace scada::test
