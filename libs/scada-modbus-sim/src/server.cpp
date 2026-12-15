#include "scada/modbus_sim/server.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/modbus_sim/command.h"
#include "scada/modbus_sim/device.h"
#include "scada/modbus_sim/frame.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): posix_openpt, grantpt, unlockpt and ptsname_r are POSIX, declared here
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

namespace scada::modbus_sim {

namespace {

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr int BACKLOG = 64;
constexpr std::size_t READ_CHUNK = 512;
// A connection's bytes not yet a frame: more than two of the largest frames
// is a peer that does not speak Modbus TCP.
constexpr std::size_t MAX_PENDING_BYTES = 2 * MAX_FRAME_BYTES;
constexpr std::size_t MAX_CONTROL_LINE = 4096;
constexpr mode_t OWNER_ONLY = 0600;
constexpr int MAX_WAIT_MS = 1000;
// A pseudo-terminal whose other end is closed reports a hang-up at every
// poll: it is looked at again this often, not at once (D-288).
constexpr std::int64_t HANGUP_RECHECK_NS = 10 * NS_PER_MS;
constexpr std::size_t PTY_PATH_BYTES = 128;
// NOLINTBEGIN(misc-include-cleaner): reached through <sys/socket.h>
constexpr int SOCKET_LEVEL = SOL_SOCKET;
constexpr int REUSE_ADDRESS = SO_REUSEADDR;
// NOLINTEND(misc-include-cleaner)

// One answer waiting for its time, in monotonic nanoseconds: a delay is
// never cut short by rounding to milliseconds.
struct Pending {
    std::int64_t due_ns = 0;
    std::vector<std::byte> bytes;  // what is left to write
    std::size_t total = 0;         // the answer's bytes
    std::uint32_t piece = 0;       // bytes per write (split); 0: all
    std::int64_t piece_gap_ns = 0;
    // When its first byte was about to be written; 0 until then. The
    // answer line carries this time (the committee's lower-bound rule,
    // D-288).
    std::int64_t stamp_ns = 0;
};

struct Connection {
    Fd socket;  // a pseudo-terminal's master for a pty listener
    std::size_t listener = 0;
    std::uint64_t client = 0;
    std::vector<std::byte> received;
    // When the read that brought `received`'s first byte returned: the
    // request line's time.
    std::int64_t first_byte_ns = 0;
    std::deque<Pending> answers;
    std::int64_t last_activity_ms = 0;
    // A pty whose other end is closed (EIO): kept open, looked at again
    // from `recheck_ns` on.
    bool hung = false;
    std::int64_t recheck_ns = 0;
};

struct Listener {
    std::string name;
    Framing framing = Framing::TCP;
    bool pty = false;  // a pseudo-terminal, served as one connection
    std::string path;  // a pty's other end
    std::uint16_t port = 0;
    std::uint32_t address = LOOPBACK_ADDRESS;  // IPv4, host order
    Fd socket;
    bool refusing = false;
    bool silent = false;
    std::int64_t stop_reading_until_ms = 0;
    bool stopped = false;
    std::uint32_t idle_close_ms = 0;
    std::uint32_t max_connections = std::numeric_limits<std::uint32_t>::max();
    std::map<std::uint8_t, Device> devices;
};

struct ControlClient {
    Fd socket;
    std::string received;
};

// What an entry of the poll set is.
enum class Watched : std::uint8_t {
    STOP,
    LISTENER,
    CONNECTION,
    CONTROL,
    CLIENT
};

// A listening TCP socket on `host` (IPv4, host order) and `port`; the port
// bound is written back (0 asks for any).
Result<Fd> listen_tcp(std::uint32_t host, std::uint16_t& port) {
    Fd socket_fd(
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!socket_fd.valid()) {
        return Status(StatusCode::IO_ERROR, "socket failed");
    }
    const int yes = 1;
    if (::setsockopt(socket_fd.get(), SOCKET_LEVEL, REUSE_ADDRESS, &yes,
                     sizeof yes) != 0) {
        return Status(StatusCode::IO_ERROR, "SO_REUSEADDR failed");
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(host);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the sockets interface takes a sockaddr pointer
    if (::bind(socket_fd.get(), reinterpret_cast<const sockaddr*>(&address),
               sizeof address) != 0 ||
        ::listen(socket_fd.get(), BACKLOG) != 0) {
        return Status(StatusCode::IO_ERROR, "bind or listen failed");
    }
    socklen_t length = sizeof address;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the sockets interface takes a sockaddr pointer
    if (::getsockname(socket_fd.get(), reinterpret_cast<sockaddr*>(&address),
                      &length) != 0) {
        return Status(StatusCode::IO_ERROR, "getsockname failed");
    }
    port = ntohs(address.sin_port);
    return socket_fd;
}

// A socket file already at `path` (D-243): one a process listens on is
// refused, one that nobody listens on is left from a run that ended without
// its clean-up and is removed; anything else at `path` is refused.
Status clear_stale(const std::string& path, const sockaddr_un& address) {
    struct stat found {};
    if (::lstat(path.c_str(), &found) != 0) {
        return errno == ENOENT ? Status{}
                               : Status(StatusCode::IO_ERROR,
                                        "control path cannot be examined");
    }
    if (!S_ISSOCK(found.st_mode)) {
        return {StatusCode::ALREADY_EXISTS,
                "control path exists and is not a socket"};
    }
    const Fd probe(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!probe.valid()) {
        return {StatusCode::IO_ERROR, "socket failed"};
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the sockets interface takes a sockaddr pointer
    if (::connect(probe.get(), reinterpret_cast<const sockaddr*>(&address),
                  sizeof address) == 0) {
        return {StatusCode::ALREADY_EXISTS,
                "control socket in use by another process"};
    }
    if (errno != ECONNREFUSED || ::unlink(path.c_str()) != 0) {
        return {StatusCode::IO_ERROR, "stale control socket cannot be removed"};
    }
    return {};
}

// The control socket, readable and writable by its owner only (0600): a
// client can set faults, so another user must not reach it in a shared
// directory. The mode is set before `listen`, so no connection is taken
// before it holds; on a failure after `bind` the file is removed.
Result<Fd> listen_unix(const std::string& path) {
    sockaddr_un address{};
    if (path.size() + 1 > sizeof address.sun_path) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "control socket path too long");
    }
    address.sun_family = AF_UNIX;
    std::copy(path.begin(), path.end(), std::begin(address.sun_path));
    if (const Status cleared = clear_stale(path, address); !cleared.ok()) {
        return cleared;
    }
    Fd socket_fd(
        ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!socket_fd.valid()) {
        return Status(StatusCode::IO_ERROR, "socket failed");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the sockets interface takes a sockaddr pointer
    if (::bind(socket_fd.get(), reinterpret_cast<const sockaddr*>(&address),
               sizeof address) != 0) {
        return Status(StatusCode::IO_ERROR, "control bind failed");
    }
    if (::chmod(path.c_str(), OWNER_ONLY) != 0 ||
        ::listen(socket_fd.get(), BACKLOG) != 0) {
        (void)::unlink(path.c_str());
        return Status(StatusCode::IO_ERROR, "control chmod or listen failed");
    }
    return socket_fd;
}

// A pseudo-terminal's master (D-288): non-blocking, closed on exec, never
// the simulator's controlling terminal, its line raw until the driver sets
// its own. `path` is set to the other end's path.
Result<Fd> open_pty(std::string& path) {
    Fd master(::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC));
    std::array<char, PTY_PATH_BYTES> name{};
    if (!master.valid() || ::grantpt(master.get()) != 0 ||
        ::unlockpt(master.get()) != 0 ||
        ::ptsname_r(master.get(), name.data(), name.size()) != 0) {
        return Status(StatusCode::IO_ERROR, "pseudo-terminal failed");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    const int flags = ::fcntl(master.get(), F_GETFL);
    termios raw{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    if (flags < 0 || ::fcntl(master.get(), F_SETFL, flags | O_NONBLOCK) != 0 ||
        ::tcgetattr(master.get(), &raw) != 0) {
        return Status(StatusCode::IO_ERROR, "pseudo-terminal setup failed");
    }
    ::cfmakeraw(&raw);
    if (::tcsetattr(master.get(), TCSANOW, &raw) != 0) {
        return Status(StatusCode::IO_ERROR, "pseudo-terminal setup failed");
    }
    path = name.data();
    return master;
}

// Writes `bytes` without blocking, to a socket or a pty's master; returns
// the bytes left unwritten, or 0 with `gone` when the peer is gone.
std::size_t send_some(int socket_fd, std::span<const std::byte> bytes,
                      bool& gone, bool pty = false) {
    const ssize_t sent =
        pty ? ::write(socket_fd, bytes.data(), bytes.size())
            : ::send(socket_fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (sent < 0) {
        gone = errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR;
        return gone ? 0 : bytes.size();
    }
    return bytes.size() - static_cast<std::size_t>(sent);
}

[[nodiscard]] bool reading(const Listener& listener,
                           std::int64_t now) noexcept {
    return now >= listener.stop_reading_until_ms;
}

std::string time_text() {
    return std::to_string(monotonic_ns());
}

}  // namespace

class Server::State {
public:
    explicit State(Say say) : say_(std::move(say)) {}

    Status open(const ServerOptions& options);
    Status apply(const Command& command, std::string& why);
    Status run(int stop_fd);
    [[nodiscard]] const std::string& control_path() const noexcept {
        return control_path_;
    }

private:
    [[nodiscard]] std::int64_t now_ms() const noexcept {
        return (monotonic_ns() - start_ns_) / NS_PER_MS;
    }

    Listener* listener(const std::string& name) {
        const auto found = std::find_if(
            listeners_.begin(), listeners_.end(),
            [&name](const Listener& each) { return each.name == name; });
        return found == listeners_.end() ? nullptr : &*found;
    }

    void close_connection(std::size_t index, std::string_view why) {
        const Connection& connection = connections_[index];
        say_("closed " + time_text() + " " +
             listeners_[connection.listener].name + " " +
             std::to_string(connection.client) + " " + std::string(why));
        connections_.erase(connections_.begin() +
                           static_cast<std::ptrdiff_t>(index));
    }

    void close_all(std::size_t listener, std::string_view why) {
        for (std::size_t index = connections_.size(); index-- > 0;) {
            if (connections_[index].listener == listener) {
                close_connection(index, why);
            }
        }
    }

    [[nodiscard]] std::size_t open_on(std::size_t listener) const noexcept {
        return static_cast<std::size_t>(
            std::count_if(connections_.begin(), connections_.end(),
                          [listener](const Connection& each) {
                              return each.listener == listener;
                          }));
    }

    // The pty of `index` (D-288): what was received and not yet answered is
    // dropped, and the master kept open for the driver's next open.
    void hang_up(std::size_t index) {
        Connection& connection = connections_[index];
        connection.received.clear();
        connection.answers.clear();
        connection.recheck_ns = monotonic_ns() + HANGUP_RECHECK_NS;
        if (!connection.hung) {
            connection.hung = true;
            say_("hangup " + time_text() + " " +
                 listeners_[connection.listener].name);
        }
    }

    // The `close` fault on a pty (#106, r-3c): the line is hung up
    // (TIOCVHANGUP on its other end), so that every descriptor the driver
    // holds on it reads end of file and fails to write, as a USB adapter
    // pulled out does, while the master stays open and the path the driver
    // reopens stays the same. It needs CAP_SYS_ADMIN (the root tests); it
    // says `vanished` or `vanish failed`.
    void vanish(const Listener& listener) {
        bool done = false;
#ifdef TIOCVHANGUP
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd line(::open(listener.path.c_str(),
                             O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC));
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        done = line.valid() && ::ioctl(line.get(), TIOCVHANGUP, 0) == 0;
#endif
        say_((done ? "vanished " + time_text() + " " : "vanish failed ") +
             listener.name);
    }

    [[nodiscard]] bool on_pty(const Connection& connection) const noexcept {
        return listeners_[connection.listener].pty;
    }

    void accept_on(std::size_t index);
    bool serve(std::size_t index);
    bool read_from(std::size_t index);
    bool write_due(std::size_t index, std::int64_t now_ns);
    void housekeeping(std::int64_t now);
    [[nodiscard]] int wait_ms(std::int64_t now) const noexcept;
    void control_line(const ControlClient& client, std::string_view line);
    bool read_control(std::size_t index);
    void accept_control();
    void build_poll_set(std::int64_t now, int stop_fd);
    // True when poll-set entry `entry` is a pty looked at after a hang-up.
    [[nodiscard]] bool probing(std::size_t entry) const {
        if (watched_[entry].first != Watched::CONNECTION) {
            return false;
        }
        const std::uint64_t key = watched_[entry].second;
        return std::any_of(connections_.begin(), connections_.end(),
                           [key](const Connection& each) {
                               return each.client == key && each.hung;
                           });
    }
    void handle(Watched kind, std::uint64_t key, short revents);
    Status apply_listener(const ListenerCommand& command, std::string& why);
    Status apply_device(const DeviceCommand& command, std::string& why);

    Say say_;
    std::vector<Listener> listeners_;
    std::vector<Connection> connections_;
    Fd control_;
    std::string control_path_;
    std::vector<ControlClient> control_clients_;
    // The answer of the control command being applied, when it is a query
    // (`writes`); empty for the others, which answer "ok".
    std::string answer_;
    std::uint64_t clients_ = 0;
    std::int64_t start_ns_ = monotonic_ns();
    std::vector<pollfd> poll_set_;
    std::vector<std::pair<Watched, std::uint64_t>> watched_;
};

void Server::State::accept_on(std::size_t index) {
    const Listener& listener = listeners_[index];
    while (true) {
        Fd accepted(::accept4(listener.socket.get(), nullptr, nullptr,
                              SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!accepted.valid()) {
            return;
        }
        if (open_on(index) >= listener.max_connections) {
            say_("refused " + listener.name);
            continue;  // closed at once by the Fd
        }
        ++clients_;
        say_("accepted " + listener.name + " " + std::to_string(clients_));
        connections_.push_back(Connection{.socket = std::move(accepted),
                                          .listener = index,
                                          .client = clients_,
                                          .received = {},
                                          .first_byte_ns = 0,
                                          .answers = {},
                                          .last_activity_ms = now_ms(),
                                          .hung = false,
                                          .recheck_ns = 0});
    }
}

bool Server::State::serve(std::size_t index) {
    Connection& connection = connections_[index];
    Listener& listener = listeners_[connection.listener];
    const Framing framing = listener.framing;
    while (true) {
        const Parsed parsed = parse_request(framing, connection.received);
        if (parsed.kind == Parsed::Kind::NEED_MORE &&
            connection.received.size() <= MAX_PENDING_BYTES) {
            return true;
        }
        if ((parsed.kind == Parsed::Kind::NEED_MORE ||
             parsed.kind == Parsed::Kind::BROKEN) &&
            framing == Framing::RTU) {
            // A device on a line drops what it cannot frame and waits for
            // the next request; nothing is answered (D-288).
            say_("discarded " + time_text() + " " + listener.name + " " +
                 std::to_string(connection.client) + " " +
                 std::to_string(connection.received.size()));
            connection.received.clear();
            return true;
        }
        if (parsed.kind == Parsed::Kind::NEED_MORE ||
            parsed.kind == Parsed::Kind::BROKEN) {
            close_connection(index, "broken");
            return false;
        }
        const Request& request = parsed.request;
        connection.received.erase(
            connection.received.begin(),
            connection.received.begin() +
                static_cast<std::ptrdiff_t>(parsed.length));
        say_("request " + std::to_string(connection.first_byte_ns) + " " +
             listener.name + " " + std::to_string(connection.client) + " " +
             std::to_string(request.unit_id) + " " +
             std::to_string(request.function) + " " +
             std::to_string(request.address) + " " +
             std::to_string(request.quantity) + " " +
             std::to_string(request.transaction_id));
        const auto device = listener.devices.find(request.unit_id);
        // On RTU unit 0 is a broadcast, which no device answers (D-288).
        const bool broadcast = framing == Framing::RTU && request.unit_id == 0;
        if (listener.silent || device == listener.devices.end() || broadcast) {
            continue;  // read, never answered
        }
        const std::int64_t now = now_ms();
        const std::int64_t received_ns = monotonic_ns();
        const Reply reply =
            parsed.kind == Parsed::Kind::READ ||
                    parsed.kind == Parsed::Kind::WRITE
                ? device->second.reply(request, connection.client, now)
                : device->second.unsupported(request, now);
        if (reply.kind == Reply::Kind::CLOSE) {
            if (!listener.pty) {
                close_connection(index, "fault");
                return false;
            }
            vanish(listener);  // a port that goes away, its path kept
            continue;
        }
        if (reply.kind == Reply::Kind::ANSWER) {
            std::vector<std::byte> bytes = wire_bytes(reply, request, framing);
            const std::size_t total = bytes.size();
            connection.answers.push_back(Pending{
                .due_ns =
                    received_ns + (std::int64_t{reply.delay_ms} * NS_PER_MS),
                .bytes = std::move(bytes),
                .total = total,
                .piece = reply.piece,
                .piece_gap_ns = std::int64_t{reply.piece_gap_ms} * NS_PER_MS,
                .stamp_ns = 0});
        }
    }
}

bool Server::State::read_from(std::size_t index) {
    Connection& connection = connections_[index];
    std::array<std::byte, READ_CHUNK> chunk{};
    const bool pty = on_pty(connection);
    const ssize_t got =
        pty ? ::read(connection.socket.get(), chunk.data(), chunk.size())
            : ::recv(connection.socket.get(), chunk.data(), chunk.size(),
                     MSG_DONTWAIT);
    if (got < 0 &&
        (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return true;
    }
    if (got <= 0 && pty) {
        hang_up(index);  // EIO: the other end is closed
        return true;
    }
    if (got == 0) {
        close_connection(index, "peer");
        return false;
    }
    if (got < 0) {
        close_connection(index, "error");
        return false;
    }
    if (connection.received.empty()) {
        connection.first_byte_ns = monotonic_ns();
    }
    connection.last_activity_ms = now_ms();
    connection.received.insert(connection.received.end(), chunk.begin(),
                               chunk.begin() + got);
    return serve(index);
}

bool Server::State::write_due(std::size_t index, std::int64_t now_ns) {
    Connection& connection = connections_[index];
    const bool pty = on_pty(connection);
    while (!connection.hung && !connection.answers.empty() &&
           connection.answers.front().due_ns <= now_ns) {
        Pending& answer = connection.answers.front();
        if (answer.stamp_ns == 0) {
            answer.stamp_ns = monotonic_ns();
        }
        const std::size_t size =
            answer.piece == 0
                ? answer.bytes.size()
                : std::min<std::size_t>(answer.piece, answer.bytes.size());
        bool gone = false;
        const std::size_t left =
            send_some(connection.socket.get(),
                      std::span(answer.bytes).first(size), gone, pty);
        if (gone && pty) {
            hang_up(index);
            return true;
        }
        if (gone) {
            close_connection(index, "peer");
            return false;
        }
        answer.bytes.erase(
            answer.bytes.begin(),
            answer.bytes.begin() + static_cast<std::ptrdiff_t>(size - left));
        if (!answer.bytes.empty()) {
            if (left == 0) {
                // A piece written whole: the next one after its gap.
                answer.due_ns = monotonic_ns() + answer.piece_gap_ns;
            }
            return true;  // otherwise the socket is full: the rest later
        }
        say_("answer " + std::to_string(answer.stamp_ns) + " " +
             listeners_[connection.listener].name + " " +
             std::to_string(connection.client) + " " +
             std::to_string(answer.total));
        connection.answers.pop_front();
        connection.last_activity_ms = now_ms();
    }
    return true;
}

void Server::State::housekeeping(std::int64_t now) {
    for (Listener& listener : listeners_) {
        if (listener.stopped && reading(listener, now)) {
            listener.stopped = false;
            say_("reading " + listener.name);
        }
    }
    for (std::size_t index = connections_.size(); index-- > 0;) {
        const Connection& connection = connections_[index];
        const Listener& listener = listeners_[connection.listener];
        if (listener.idle_close_ms != 0 && connection.answers.empty() &&
            now - connection.last_activity_ms >=
                std::int64_t{listener.idle_close_ms}) {
            close_connection(index, "idle");
        }
    }
}

int Server::State::wait_ms(std::int64_t now) const noexcept {
    std::int64_t wait = MAX_WAIT_MS;
    for (const Connection& connection : connections_) {
        if (connection.hung) {
            const std::int64_t left_ns = connection.recheck_ns - monotonic_ns();
            wait = std::min(wait, (left_ns + NS_PER_MS - 1) / NS_PER_MS);
            continue;
        }
        if (!connection.answers.empty()) {
            // Rounded up: waking early only loops once more.
            const std::int64_t left_ns =
                connection.answers.front().due_ns - monotonic_ns();
            wait = std::min(wait, (left_ns + NS_PER_MS - 1) / NS_PER_MS);
        }
        const Listener& listener = listeners_[connection.listener];
        if (listener.idle_close_ms != 0) {
            wait = std::min(wait, connection.last_activity_ms +
                                      listener.idle_close_ms - now);
        }
    }
    for (const Listener& listener : listeners_) {
        if (listener.stopped) {
            wait = std::min(wait, listener.stop_reading_until_ms - now);
        }
    }
    return static_cast<int>(std::max<std::int64_t>(wait, 0));
}

void Server::State::control_line(const ControlClient& client,
                                 std::string_view line) {
    std::string why;
    answer_.clear();
    std::string reply = "ok\n";
    if (!apply(parse_command(line), why).ok()) {
        reply = "error ";
        reply += why;
        reply += '\n';
    } else if (!answer_.empty()) {
        reply = answer_ + "\n";  // a query's answer instead of "ok"
    }
    bool gone = false;
    // A control client that is gone is dropped at its next read.
    (void)send_some(client.socket.get(),
                    std::as_bytes(std::span(reply.data(), reply.size())), gone);
}

bool Server::State::read_control(std::size_t index) {
    ControlClient& client = control_clients_[index];
    std::array<char, READ_CHUNK> chunk{};
    const ssize_t got =
        ::recv(client.socket.get(), chunk.data(), chunk.size(), MSG_DONTWAIT);
    if (got < 0 && (errno == EAGAIN || errno == EINTR)) {
        return true;
    }
    if (got <= 0) {
        control_clients_.erase(control_clients_.begin() +
                               static_cast<std::ptrdiff_t>(index));
        return false;
    }
    client.received.append(chunk.data(), static_cast<std::size_t>(got));
    std::size_t end = 0;
    while ((end = client.received.find('\n')) != std::string::npos) {
        const std::string line = client.received.substr(0, end);
        client.received.erase(0, end + 1);
        control_line(client, line);
    }
    if (client.received.size() > MAX_CONTROL_LINE) {
        control_clients_.erase(control_clients_.begin() +
                               static_cast<std::ptrdiff_t>(index));
        return false;
    }
    return true;
}

void Server::State::accept_control() {
    Fd accepted(::accept4(control_.get(), nullptr, nullptr,
                          SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (accepted.valid()) {
        control_clients_.push_back(
            ControlClient{.socket = std::move(accepted), .received = {}});
    }
}

Status Server::State::apply(const Command& command, std::string& why) {
    if (const auto* error = std::get_if<CommandError>(&command)) {
        why = error->message;
        return {StatusCode::INVALID_ARGUMENT, "not a command"};
    }
    if (const auto* listener = std::get_if<ListenerCommand>(&command)) {
        return apply_listener(*listener, why);
    }
    return apply_device(std::get<DeviceCommand>(command), why);
}

Status Server::State::apply_listener(const ListenerCommand& command,
                                     std::string& why) {
    Listener* listener = this->listener(command.listener);
    if (listener == nullptr) {
        why = "no listener " + command.listener;
        return {StatusCode::NOT_FOUND, "no such listener"};
    }
    const auto index = static_cast<std::size_t>(listener - listeners_.data());
    if (listener->pty && command.kind != ListenerCommand::Kind::SILENT &&
        command.kind != ListenerCommand::Kind::ANSWER &&
        command.kind != ListenerCommand::Kind::STOP_READING) {
        why = "listener " + command.listener +
              " is a pty: only silent, answer and stop_reading apply";
        return {StatusCode::INVALID_ARGUMENT, "not on a pty"};
    }
    switch (command.kind) {
        case ListenerCommand::Kind::REFUSE:
            // A closed listening socket: a connect is refused (RST).
            listener->socket.reset();
            listener->refusing = true;
            break;
        case ListenerCommand::Kind::ACCEPT:
            if (listener->refusing) {
                std::uint16_t port = listener->port;
                Result<Fd> opened = listen_tcp(listener->address, port);
                if (!opened.ok()) {
                    why = "cannot listen again on port " +
                          std::to_string(listener->port);
                    return opened.status();
                }
                listener->socket = std::move(opened).value();
                listener->refusing = false;
            }
            break;
        case ListenerCommand::Kind::SILENT:
            listener->silent = true;
            break;
        case ListenerCommand::Kind::ANSWER:
            listener->silent = false;
            break;
        case ListenerCommand::Kind::CLOSE:
            close_all(index, "command");
            break;
        case ListenerCommand::Kind::STOP_READING:
            listener->stop_reading_until_ms = now_ms() + command.number;
            listener->stopped = true;
            say_("stopped " + listener->name);
            break;
        case ListenerCommand::Kind::IDLE_CLOSE:
            listener->idle_close_ms = command.number;
            break;
        case ListenerCommand::Kind::MAX_CONNECTIONS:
            listener->max_connections = command.number;
            break;
    }
    return {};
}

Status Server::State::apply_device(const DeviceCommand& command,
                                   std::string& why) {
    Listener* listener = this->listener(command.listener);
    if (listener == nullptr) {
        why = "no listener " + command.listener;
        return {StatusCode::NOT_FOUND, "no such listener"};
    }
    if (command.kind == DeviceCommand::Kind::CREATE) {
        listener->devices[command.unit].set_gap(command.gap, command.sentinel);
        return {};
    }
    const auto found = listener->devices.find(command.unit);
    if (found == listener->devices.end()) {
        why = "no device of unit " + std::to_string(command.unit) + " on " +
              command.listener;
        return {StatusCode::NOT_FOUND, "no such device"};
    }
    Device& device = found->second;
    switch (command.kind) {
        case DeviceCommand::Kind::SET:
            device.set(command.table, command.address, command.values);
            break;
        case DeviceCommand::Kind::RAMP:
            device.ramp(command.table, command.address,
                        command.values.empty() ? 1 : command.values.front(),
                        command.number);
            break;
        case DeviceCommand::Kind::RANGE:
            device.add_range(command.range);
            break;
        case DeviceCommand::Kind::FAULT:
            device.add_fault(command.fault);
            break;
        case DeviceCommand::Kind::CLEAR:
            device.clear_faults();
            break;
        case DeviceCommand::Kind::RESTART:
            device.restart(now_ms(), command.number);
            break;
        case DeviceCommand::Kind::WRITES:
            answer_ = "writes " + std::to_string(device.writes(
                                      command.table, command.address));
            break;
        case DeviceCommand::Kind::CREATE:
            break;
    }
    return {};
}

void Server::State::build_poll_set(std::int64_t now, int stop_fd) {
    poll_set_.clear();
    watched_.clear();
    const auto watch = [this](int socket_fd, short events, Watched kind,
                              std::uint64_t key) {
        poll_set_.push_back(
            pollfd{.fd = socket_fd, .events = events, .revents = 0});
        watched_.emplace_back(kind, key);
    };
    watch(stop_fd, POLLIN, Watched::STOP, 0);
    for (std::size_t index = 0; index < listeners_.size(); ++index) {
        if (listeners_[index].socket.valid()) {
            watch(listeners_[index].socket.get(), POLLIN, Watched::LISTENER,
                  index);
        }
    }
    const std::int64_t now_ns = monotonic_ns();
    for (const Connection& connection : connections_) {
        if (connection.hung && now_ns < connection.recheck_ns) {
            continue;  // looked at again later (HANGUP_RECHECK_NS)
        }
        short events = 0;
        if (reading(listeners_[connection.listener], now)) {
            events = static_cast<short>(events | POLLIN);
        }
        if (!connection.answers.empty() &&
            connection.answers.front().due_ns <= now_ns) {
            events = static_cast<short>(events | POLLOUT);
        }
        // Connections are found again by client id: a close moves them.
        watch(connection.socket.get(), events, Watched::CONNECTION,
              connection.client);
    }
    if (control_.valid()) {
        watch(control_.get(), POLLIN, Watched::CONTROL, 0);
    }
    for (std::size_t index = 0; index < control_clients_.size(); ++index) {
        watch(control_clients_[index].socket.get(), POLLIN, Watched::CLIENT,
              index);
    }
}

void Server::State::handle(Watched kind, std::uint64_t key, short revents) {
    switch (kind) {
        case Watched::STOP:
            return;
        case Watched::LISTENER:
            accept_on(key);
            return;
        case Watched::CONTROL:
            accept_control();
            return;
        case Watched::CLIENT:
            if (key < control_clients_.size()) {
                (void)read_control(key);
            }
            return;
        case Watched::CONNECTION:
            break;
    }
    const auto found = std::find_if(
        connections_.begin(), connections_.end(),
        [key](const Connection& each) { return each.client == key; });
    if (found != connections_.end() && found->hung) {
        if ((revents & POLLHUP) != 0) {
            found->recheck_ns = monotonic_ns() + HANGUP_RECHECK_NS;
            return;  // still closed at the other end
        }
        found->hung = false;
        say_("opened " + time_text() + " " + listeners_[found->listener].name);
    }
    if (found != connections_.end() &&
        (revents & (POLLIN | POLLHUP | POLLERR)) != 0 &&
        reading(listeners_[found->listener], now_ms())) {
        (void)read_from(static_cast<std::size_t>(found - connections_.begin()));
    }
}

Status Server::State::run(int stop_fd) {
    while (true) {
        const std::int64_t now = now_ms();
        housekeeping(now);
        const std::int64_t now_ns = monotonic_ns();
        for (std::size_t index = connections_.size(); index-- > 0;) {
            (void)write_due(index, now_ns);
        }
        build_poll_set(now, stop_fd);
        if (::poll(poll_set_.data(), poll_set_.size(), wait_ms(now)) < 0) {
            if (errno == EINTR) {
                continue;
            }
            return {StatusCode::IO_ERROR, "poll failed"};
        }
        if ((poll_set_.front().revents & POLLIN) != 0) {
            return {};
        }
        // In reverse, so that a close does not move the entries not yet
        // handled.
        for (std::size_t entry = watched_.size(); entry-- > 1;) {
            // A pty looked at again after a hang-up is handled whatever
            // its events: none means its other end is open again.
            if (poll_set_[entry].revents != 0 || probing(entry)) {
                handle(watched_[entry].first, watched_[entry].second,
                       poll_set_[entry].revents);
            }
        }
    }
}

Status Server::State::open(const ServerOptions& options) {
    for (std::size_t index = 0; index < options.listeners.size(); ++index) {
        std::uint16_t port =
            index < options.ports.size() ? options.ports[index] : 0;
        const std::uint32_t address = index < options.addresses.size()
                                          ? options.addresses[index]
                                          : LOOPBACK_ADDRESS;
        Result<Fd> opened = listen_tcp(address, port);
        if (!opened.ok()) {
            return opened.status();
        }
        Listener listener;
        listener.name = options.listeners[index];
        listener.framing = index < options.framings.size()
                               ? options.framings[index]
                               : Framing::TCP;
        listener.port = port;
        listener.address = address;
        listener.socket = std::move(opened).value();
        listeners_.push_back(std::move(listener));
    }
    std::vector<std::string> paths;
    for (const std::string& name : options.ptys) {
        std::string path;
        Result<Fd> opened = open_pty(path);
        if (!opened.ok()) {
            return opened.status();
        }
        // The other end given away before it is reported: the driver never
        // finds it with the wrong owner.
        if (options.pty_owner.has_value() &&
            (::chown(path.c_str(), *options.pty_owner,
                     static_cast<gid_t>(-1)) != 0 ||
             ::chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0)) {
            return {StatusCode::IO_ERROR,
                    "cannot give the pseudo-terminal to --pty-owner"};
        }
        Listener listener;
        listener.name = name;
        listener.framing = Framing::RTU;
        listener.pty = true;
        listener.path = path;
        listeners_.push_back(std::move(listener));
        ++clients_;
        connections_.push_back(Connection{.socket = std::move(opened).value(),
                                          .listener = listeners_.size() - 1,
                                          .client = clients_,
                                          .received = {},
                                          .first_byte_ns = 0,
                                          .answers = {},
                                          .last_activity_ms = now_ms(),
                                          .hung = false,
                                          .recheck_ns = 0});
        paths.push_back(std::move(path));
    }
    if (!options.control_path.empty()) {
        Result<Fd> opened = listen_unix(options.control_path);
        if (!opened.ok()) {
            return opened.status();
        }
        control_ = std::move(opened).value();
        control_path_ = options.control_path;
    }
    // The TCP listeners first, then the ptys: a test reads the listening
    // lines in order.
    for (const Listener& listener : listeners_) {
        if (!listener.pty) {
            say_("listening " + listener.name + " " +
                 std::to_string(listener.port));
        }
    }
    for (std::size_t index = 0; index < paths.size(); ++index) {
        say_("pty " + options.ptys[index] + " " + paths[index]);
    }
    if (control_.valid()) {
        say_("control " + control_path_);
    }
    return {};
}

Server::Server(Key /*key*/, std::unique_ptr<State> state)
    : state_(std::move(state)) {}

Server::~Server() {
    if (state_ && !state_->control_path().empty()) {
        (void)::unlink(state_->control_path().c_str());
    }
}

Result<std::unique_ptr<Server>> Server::create(const ServerOptions& options,
                                               Say say) {
    auto state = std::make_unique<State>(std::move(say));
    if (const Status opened = state->open(options); !opened.ok()) {
        return opened;
    }
    return std::make_unique<Server>(Key{}, std::move(state));
}

Status Server::apply(const Command& command, std::string& why) {
    return state_->apply(command, why);
}

Status Server::run(int stop_fd) {
    return state_->run(stop_fd);
}

}  // namespace scada::modbus_sim
