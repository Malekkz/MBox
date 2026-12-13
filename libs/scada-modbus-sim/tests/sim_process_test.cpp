// Process tests of `scada-modbus-sim` (driver interface contract 14; D-243):
// the executable over a real TCP socket, driven through its control socket,
// with what it reports on standard output. No sleeps: every wait is for a
// condition with a timeout; timing is checked as a lower bound only.

#include "scada/common/clock.h"
#include "scada/test/child_process.h"
#include "scada/test/line_client.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <csignal>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the frames, ports and times are the test data, each beside the rule it checks
namespace scada::modbus_sim {
namespace {

using scada::test::ChildProcess;
using scada::test::connect_unix;
using scada::test::LineClient;
using scada::test::TempDirectory;
using scada::test::UniqueFd;
using std::chrono::milliseconds;

constexpr milliseconds WAIT{10'000};
constexpr std::uint32_t LOOPBACK = 0x7F00'0001U;  // 127.0.0.1

std::vector<std::string> sim_command(const std::vector<std::string>& extra) {
    std::vector<std::string> command;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const value = std::getenv("SCADA_MODBUS_SIM_COMMAND");
    if (value == nullptr) {
        ADD_FAILURE() << "SCADA_MODBUS_SIM_COMMAND is not set";
        return command;
    }
    std::string_view rest(value);
    while (!rest.empty()) {
        const std::size_t end = rest.find('|');
        command.emplace_back(rest.substr(0, end));
        rest = end == std::string_view::npos ? std::string_view{}
                                             : rest.substr(end + 1);
    }
    command.insert(command.end(), extra.begin(), extra.end());
    return command;
}

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    for (const unsigned value : values) {
        out.push_back(static_cast<std::byte>(value));
    }
    return out;
}

// A read of holding registers by transaction `tid`.
std::vector<std::byte> read_holding(unsigned tid, unsigned unit,
                                    unsigned address, unsigned quantity) {
    return bytes({tid >> 8U, tid & 0xFFU, 0, 0, 0, 6, unit, 3, address >> 8U,
                  address & 0xFFU, quantity >> 8U, quantity & 0xFFU});
}

// The simulator started with listener `gw` and the control socket `control`.
std::optional<ChildProcess> start_child(
    const std::string& control, const std::vector<std::string>& extra = {}) {
    std::vector<std::string> arguments{"--listen", "gw", "--control", control};
    arguments.insert(arguments.end(), extra.begin(), extra.end());
    return ChildProcess::start(sim_command(arguments));
}

bool says_ready(std::string_view out) {
    return out.find("ready\n") != std::string_view::npos;
}

// The simulator running with listener `gw`, its port and its control
// socket.
class Sim {
public:
    Sim(TempDirectory dir, ChildProcess child, std::uint16_t port,
        std::string control)
        : dir_(std::move(dir)),
          child_(std::move(child)),
          port_(port),
          control_path_(std::move(control)),
          control_(control_path_) {}

    static std::unique_ptr<Sim> start(
        const std::vector<std::string>& extra = {}) {
        std::optional<TempDirectory> dir = TempDirectory::create("/tmp/mbsim-");
        if (!dir) {
            ADD_FAILURE() << "no temporary directory";
            return nullptr;
        }
        const std::string control = (dir->path() / "control").string();
        std::optional<ChildProcess> child = start_child(control, extra);
        if (!child || !child->wait_for_output(says_ready, WAIT)) {
            ADD_FAILURE() << "the simulator did not start: "
                          << (child ? child->err() : std::string());
            return nullptr;
        }
        const std::string& out = child->out();
        constexpr std::string_view LISTENING = "listening gw ";
        const std::size_t found = out.find(LISTENING);
        if (found == std::string::npos) {
            ADD_FAILURE() << out;
            return nullptr;
        }
        const std::size_t digits = found + LISTENING.size();
        const auto port = static_cast<std::uint16_t>(
            std::stoul(out.substr(digits, out.find('\n', digits) - digits)));
        return std::make_unique<Sim>(std::move(*dir), std::move(*child), port,
                                     control);
    }

    // Sends `line` on the control socket and returns its reply line.
    std::string command(const std::string& line) {
        return control_.command(line, WAIT);
    }

    // A TCP connection to the listener; invalid when refused.
    [[nodiscard]] UniqueFd connect() const {
        UniqueFd peer(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port_);
        address.sin_addr.s_addr = htonl(LOOPBACK);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the sockets interface takes a sockaddr pointer
        if (::connect(peer.get(), reinterpret_cast<sockaddr*>(&address),
                      sizeof address) != 0) {
            return {};
        }
        return peer;
    }

    ChildProcess& child() { return child_; }
    [[nodiscard]] const std::string& control_path() const {
        return control_path_;
    }

private:
    TempDirectory dir_;
    ChildProcess child_;
    std::uint16_t port_;
    std::string control_path_;
    LineClient control_;
};

bool send_all(const UniqueFd& peer, const std::vector<std::byte>& frame) {
    return ::send(peer.get(), frame.data(), frame.size(), MSG_NOSIGNAL) ==
           static_cast<ssize_t>(frame.size());
}

// The bytes received within `timeout`, until `want` bytes or the peer
// closed; `closed` says whether it did.
std::vector<std::byte> receive(const UniqueFd& peer, std::size_t want,
                               milliseconds timeout, bool* closed = nullptr) {
    std::vector<std::byte> got;
    const std::int64_t end = monotonic_ns() + (timeout.count() * 1'000'000);
    while (got.size() < want) {
        const std::int64_t left = (end - monotonic_ns()) / 1'000'000;
        if (left <= 0) {
            break;
        }
        pollfd ready{.fd = peer.get(), .events = POLLIN, .revents = 0};
        if (::poll(&ready, 1, static_cast<int>(left)) != 1) {
            break;
        }
        std::array<std::byte, 512> chunk{};
        const ssize_t read = ::recv(peer.get(), chunk.data(), chunk.size(), 0);
        if (read <= 0) {
            if (closed != nullptr) {
                *closed = true;
            }
            break;
        }
        got.insert(got.end(), chunk.begin(), chunk.begin() + read);
    }
    return got;
}

TEST(SimProcess, AReadIsAnsweredAndReported) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("device gw 1"), "ok");
    EXPECT_EQ(sim->command("set gw 1 holding 100 0x1234 0x5678"), "ok");
    const UniqueFd peer = sim->connect();
    ASSERT_TRUE(peer.valid());
    ASSERT_TRUE(send_all(peer, read_holding(9, 1, 100, 2)));
    EXPECT_EQ(receive(peer, 13, WAIT),
              bytes({0, 9, 0, 0, 0, 7, 1, 3, 4, 0x12, 0x34, 0x56, 0x78}));
    EXPECT_TRUE(sim->child().wait_for_output(
        [](std::string_view out) {
            return out.find(" gw 1 1 3 100 2 9\n") != std::string_view::npos &&
                   out.find("answer ") != std::string_view::npos;
        },
        WAIT))
        << sim->child().out();
}

// A write over the socket (DI 14, item 8): applied and echoed, reported in
// the `request` line, read back, and counted per register by the `writes`
// query on the control socket; a coil write too.
TEST(SimProcess, AWriteIsAppliedEchoedAndCounted) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("device gw 1"), "ok");
    EXPECT_EQ(sim->command("set gw 1 holding 100 0 0"), "ok");
    EXPECT_EQ(sim->command("set gw 1 coil 7 0"), "ok");
    const UniqueFd peer = sim->connect();
    ASSERT_TRUE(peer.valid());
    ASSERT_TRUE(send_all(peer, bytes({0, 4, 0, 0, 0, 11, 1, 16, 0, 100, 0, 2, 4,
                                      0x12, 0x34, 0x56, 0x78})));
    EXPECT_EQ(receive(peer, 12, WAIT),
              bytes({0, 4, 0, 0, 0, 6, 1, 16, 0, 100, 0, 2}));
    ASSERT_TRUE(send_all(peer, read_holding(5, 1, 100, 2)));
    EXPECT_EQ(receive(peer, 13, WAIT),
              bytes({0, 5, 0, 0, 0, 7, 1, 3, 4, 0x12, 0x34, 0x56, 0x78}));
    ASSERT_TRUE(
        send_all(peer, bytes({0, 6, 0, 0, 0, 6, 1, 5, 0, 7, 0xFF, 0x00})));
    EXPECT_EQ(receive(peer, 12, WAIT),
              bytes({0, 6, 0, 0, 0, 6, 1, 5, 0, 7, 0xFF, 0x00}));
    EXPECT_EQ(sim->command("writes gw 1 holding 101"), "writes 1");
    EXPECT_EQ(sim->command("writes gw 1 coil 7"), "writes 1");
    EXPECT_EQ(sim->command("writes gw 1 holding 102"), "writes 0");
    EXPECT_TRUE(sim->child().wait_for_output(
        [](std::string_view out) {
            return out.find(" gw 1 1 16 100 2 4\n") != std::string_view::npos;
        },
        WAIT))
        << sim->child().out();
}

TEST(SimProcess, ACommandThatIsNotOneIsAnError) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("set gw 1 holding 1 1").rfind("error no device", 0),
              0U);
    EXPECT_EQ(sim->command("frobnicate").rfind("error ", 0), 0U);
    EXPECT_EQ(sim->command("listener nowhere refuse").rfind("error ", 0), 0U);
}

TEST(SimProcess, ALateAnswerComesNoEarlierThanItsDelay) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("device gw 1 gap zero"), "ok");
    EXPECT_EQ(sim->command("fault gw 1 delay 300 times 1"), "ok");
    const UniqueFd peer = sim->connect();
    ASSERT_TRUE(peer.valid());
    const std::int64_t sent = monotonic_ns();
    ASSERT_TRUE(send_all(peer, read_holding(1, 1, 0, 1)));
    EXPECT_EQ(receive(peer, 11, WAIT).size(), 11U);
    EXPECT_GE(monotonic_ns() - sent, 300'000'000);
}

// One read answered with exception `code`, set for that read alone.
void expect_exception(Sim& sim, const UniqueFd& peer, unsigned tid,
                      unsigned code) {
    EXPECT_EQ(sim.command("fault gw 1 exception " + std::to_string(code) +
                          " times 1"),
              "ok");
    ASSERT_TRUE(send_all(peer, read_holding(tid, 1, 0, 1)));
    EXPECT_EQ(receive(peer, 9, WAIT),
              bytes({0, tid, 0, 0, 0, 3, 1, 0x83, code}))
        << code;
}

TEST(SimProcess, AnExceptionOfEachCode) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("device gw 1 gap zero"), "ok");
    const UniqueFd peer = sim->connect();
    ASSERT_TRUE(peer.valid());
    unsigned tid = 0;
    for (const unsigned code :
         {0x01U, 0x02U, 0x03U, 0x04U, 0x06U, 0x0AU, 0x0BU}) {
        expect_exception(*sim, peer, ++tid, code);
    }
}

TEST(SimProcess, ARefusedConnectionThenAcceptedAgainOnItsPort) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("listener gw refuse"), "ok");
    EXPECT_FALSE(sim->connect().valid());
    EXPECT_EQ(sim->command("listener gw accept"), "ok");
    EXPECT_TRUE(sim->connect().valid());
}

TEST(SimProcess, AFaultClosesTheConnection) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("device gw 1 gap zero"), "ok");
    EXPECT_EQ(sim->command("fault gw 1 close times 1"), "ok");
    const UniqueFd peer = sim->connect();
    ASSERT_TRUE(peer.valid());
    ASSERT_TRUE(send_all(peer, read_holding(1, 1, 0, 1)));
    bool closed = false;
    EXPECT_TRUE(receive(peer, 1, WAIT, &closed).empty());
    EXPECT_TRUE(closed);
}

TEST(SimProcess, ASilentListenerReadsAndNeverAnswers) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("device gw 1 gap zero"), "ok");
    EXPECT_EQ(sim->command("listener gw silent"), "ok");
    const UniqueFd peer = sim->connect();
    ASSERT_TRUE(peer.valid());
    ASSERT_TRUE(send_all(peer, read_holding(1, 1, 0, 1)));
    // The request is reported; then a later request after `answer` is
    // answered, and the silent one never was.
    ASSERT_TRUE(sim->child().wait_for_output(
        [](std::string_view out) {
            return out.find(" gw 1 1 3 0 1 1\n") != std::string_view::npos;
        },
        WAIT));
    EXPECT_EQ(sim->command("listener gw answer"), "ok");
    ASSERT_TRUE(send_all(peer, read_holding(2, 1, 0, 1)));
    const std::vector<std::byte> got = receive(peer, 11, WAIT);
    ASSERT_EQ(got.size(), 11U);
    EXPECT_EQ(got[1], std::byte{2});
}

TEST(SimProcess, AStopOfReadingHoldsTheAnswerUntilItEnds) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("device gw 1 gap zero"), "ok");
    const UniqueFd peer = sim->connect();
    ASSERT_TRUE(peer.valid());
    ASSERT_TRUE(sim->child().wait_for_output(
        [](std::string_view out) {
            return out.find("accepted gw 1\n") != std::string_view::npos;
        },
        WAIT));
    EXPECT_EQ(sim->command("listener gw stop_reading 400"), "ok");
    const std::int64_t sent = monotonic_ns();
    ASSERT_TRUE(send_all(peer, read_holding(1, 1, 0, 1)));
    EXPECT_EQ(receive(peer, 11, WAIT).size(), 11U);
    EXPECT_GE(monotonic_ns() - sent, 300'000'000);
    EXPECT_NE(sim->child().out().find("reading gw\n"), std::string::npos);
}

TEST(SimProcess, AnIdleConnectionIsClosedAndAConnectionPastTheLimitRefused) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    EXPECT_EQ(sim->command("listener gw idle_close 200"), "ok");
    EXPECT_EQ(sim->command("listener gw max_connections 1"), "ok");
    const UniqueFd first = sim->connect();
    ASSERT_TRUE(first.valid());
    ASSERT_TRUE(sim->child().wait_for_output(
        [](std::string_view out) {
            return out.find("accepted gw 1\n") != std::string_view::npos;
        },
        WAIT));
    const UniqueFd second = sim->connect();  // taken by the kernel, then closed
    ASSERT_TRUE(second.valid());
    bool closed = false;
    (void)receive(second, 1, WAIT, &closed);
    EXPECT_TRUE(closed);
    closed = false;
    (void)receive(first, 1, WAIT, &closed);
    EXPECT_TRUE(closed);
    EXPECT_NE(sim->child().out().find(" gw 1 idle\n"), std::string::npos);
    EXPECT_NE(sim->child().out().find("refused gw\n"), std::string::npos);
}

TEST(SimProcess, AMapFileSetsUpDevicesAtStart) {
    std::optional<TempDirectory> made = TempDirectory::create("/tmp/mbmap-");
    if (!made.has_value()) {
        ADD_FAILURE() << "no temporary directory";
        return;
    }
    const std::string map = (made->path() / "map.txt").string();
    {
        std::ofstream file(map);
        file << "# two devices\ndevice gw 5\nset gw 5 holding 1 77\n"
                "device gw 6 gap zero\n";
        ASSERT_TRUE(file.good());
    }
    std::unique_ptr<Sim> sim = Sim::start({"--map", map});
    ASSERT_NE(sim, nullptr);
    const UniqueFd peer = sim->connect();
    ASSERT_TRUE(peer.valid());
    ASSERT_TRUE(send_all(peer, read_holding(3, 5, 1, 1)));
    EXPECT_EQ(receive(peer, 11, WAIT),
              bytes({0, 3, 0, 0, 0, 5, 5, 3, 2, 0, 77}));
}

TEST(SimProcess, AStopSignalEndsItWithZero) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    ASSERT_TRUE(sim->child().send_signal(SIGTERM));
    EXPECT_EQ(sim->child().wait_for_exit(WAIT), 0);
}

// The control socket can set faults: it is its owner's only (D-243).
TEST(SimProcess, TheControlSocketIsItsOwnersOnly) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    struct stat found {};
    ASSERT_EQ(::lstat(sim->control_path().c_str(), &found), 0);
    EXPECT_TRUE(S_ISSOCK(found.st_mode));
    EXPECT_EQ(found.st_mode & 0777U, 0600U);
}

// True when `client`'s peer closes it within WAIT without answering.
bool dropped(const UniqueFd& client) {
    pollfd ready{.fd = client.get(), .events = POLLIN, .revents = 0};
    if (::poll(&ready, 1, static_cast<int>(WAIT.count())) != 1) {
        return false;
    }
    std::array<char, 64> chunk{};
    return ::recv(client.get(), chunk.data(), chunk.size(), 0) <= 0;
}

// A control client that never ends its line is dropped at 4,096 bytes, so
// that it cannot grow the simulator's memory; the simulator goes on.
TEST(SimProcess, AControlLineOverTheLimitDropsTheClient) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    const UniqueFd client = connect_unix(sim->control_path());
    ASSERT_TRUE(client.valid());
    const std::string line(4097, 'x');
    ASSERT_EQ(::send(client.get(), line.data(), line.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(line.size()));
    EXPECT_TRUE(dropped(client));
    EXPECT_EQ(sim->command("device gw 1"), "ok");
}

// Starts the simulator on `control` and expects it to end with 1 and say
// `why`.
void expect_refused(const std::string& control, std::string_view why) {
    std::optional<ChildProcess> child = start_child(control);
    if (!child) {
        ADD_FAILURE() << "the simulator did not start";
        return;
    }
    EXPECT_EQ(child->wait_for_exit(WAIT), 1);
    EXPECT_NE(child->err().find(why), std::string::npos) << child->err();
}

// Leaves a socket file at `path` that nobody listens on, as a run that was
// killed does.
bool leave_stale_socket(const std::string& path) {
    const UniqueFd left(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::copy(path.begin(), path.end(), std::begin(address.sun_path));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the sockets interface takes a sockaddr pointer
    return ::bind(left.get(), reinterpret_cast<sockaddr*>(&address),
                  sizeof address) == 0;
}

// A socket file a running simulator listens on is refused, and the running
// one goes on (D-243).
TEST(SimProcess, AControlSocketInUseIsRefused) {
    std::unique_ptr<Sim> sim = Sim::start();
    ASSERT_NE(sim, nullptr);
    expect_refused(sim->control_path(), "in use");
    EXPECT_EQ(sim->command("device gw 1"), "ok");
}

// A socket file nobody listens on, left by a run that was killed, is
// replaced (D-243).
TEST(SimProcess, AStaleControlSocketIsReplaced) {
    std::optional<TempDirectory> dir = TempDirectory::create("/tmp/mbsim-");
    if (!dir) {
        FAIL() << "no temporary directory";
    }
    const std::string stale = (dir->path() / "stale").string();
    ASSERT_TRUE(leave_stale_socket(stale));
    std::optional<ChildProcess> replaced = start_child(stale);
    if (!replaced) {
        FAIL() << "the simulator did not start";
    }
    EXPECT_TRUE(replaced->wait_for_output(says_ready, WAIT)) << replaced->err();
    EXPECT_TRUE(connect_unix(stale).valid());
}

// Any other file at the control path is refused and left as it is (D-243).
TEST(SimProcess, AControlPathThatIsNotASocketIsRefusedAndKept) {
    std::optional<TempDirectory> dir = TempDirectory::create("/tmp/mbsim-");
    if (!dir) {
        FAIL() << "no temporary directory";
    }
    const std::string plain = (dir->path() / "plain").string();
    std::ofstream(plain) << "not a socket\n";
    expect_refused(plain, "not a socket");
    std::ifstream kept(plain);
    std::string text;
    EXPECT_TRUE(std::getline(kept, text) && text == "not a socket");
}

}  // namespace
}  // namespace scada::modbus_sim
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
