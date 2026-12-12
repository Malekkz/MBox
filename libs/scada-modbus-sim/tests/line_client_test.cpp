// LineClient, the tests' client of the simulator's control socket: one
// deadline bounds the whole reply (the C++ review of PR 377).

#include "scada/test/line_client.h"
#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <thread>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

namespace scada::test {
namespace {

using std::chrono::milliseconds;

// A reply part every 20 ms, for at most 2 s: far longer than the client's
// limit.
constexpr milliseconds PART_EVERY{20};
constexpr int MOST_PARTS = 100;
constexpr milliseconds CLIENT_LIMIT{200};
// Room for the command line the replier reads.
constexpr std::size_t LINE_ROOM = 64;

// A listening Unix stream socket at `path`; invalid on a failure.
UniqueFd listen_at(const std::string& path) {
    sockaddr_un address{};
    if (path.size() >= sizeof address.sun_path) {
        return {};
    }
    UniqueFd server(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!server.valid()) {
        return {};
    }
    address.sun_family = AF_UNIX;
    std::copy(path.begin(), path.end(), std::begin(address.sun_path));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the sockets interface takes a sockaddr pointer
    if (::bind(server.get(), reinterpret_cast<sockaddr*>(&address),
               sizeof address) != 0 ||
        ::listen(server.get(), 1) != 0) {
        return {};
    }
    return server;
}

// Answers one command with a reply that never ends: one byte, no newline,
// every PART_EVERY, until the client closes; sets `all_sent` when
// MOST_PARTS were sent first.
void slow_replier(int server, std::atomic<bool>& all_sent) {
    const UniqueFd peer(::accept4(server, nullptr, nullptr, SOCK_CLOEXEC));
    std::array<char, LINE_ROOM> line{};
    if (peer.valid() && ::recv(peer.get(), line.data(), line.size(), 0) > 0) {
        int part = 0;
        for (; part < MOST_PARTS; ++part) {
            // The wait for the client's close paces the parts.
            pollfd closed{.fd = peer.get(), .events = POLLIN, .revents = 0};
            if (::poll(&closed, 1, static_cast<int>(PART_EVERY.count())) != 0) {
                break;  // the client closed (or a failure): stop
            }
            if (::send(peer.get(), "p", 1, MSG_NOSIGNAL) != 1) {
                break;
            }
        }
        all_sent.store(part == MOST_PARTS);
    }
}

TEST(LineClient, AReplyInSlowPartsEndsAtTheLimit) {
    // Before the fix each part restarted the whole limit, so the client
    // read on until the replier gave up after 2 s.
    const std::optional<TempDirectory> directory =
        TempDirectory::create("scada-line-client-");
    if (!directory.has_value()) {
        FAIL() << "no directory";
    }
    const std::string path = (directory->path() / "s").string();
    const UniqueFd server = listen_at(path);
    ASSERT_TRUE(server.valid());
    std::atomic<bool> all_sent{false};
    std::thread replier(slow_replier, server.get(), std::ref(all_sent));
    LineClient client(path);
    const std::string reply = client.command("ping", CLIENT_LIMIT);
    replier.join();  // ends at the client's close
    EXPECT_EQ(reply, "no reply");
    EXPECT_FALSE(all_sent.load()) << "the client waited for every part";
}

}  // namespace
}  // namespace scada::test
