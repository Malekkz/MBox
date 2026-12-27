// The test protocol's simulator as a process of its own, for the
// integration tests of the real transports (driver interface contract 14:
// "a separate process that serves simulated devices over the real
// transport (a TCP port, a pseudo-terminal pair)"). It answers with the
// in-process SimBus (loopback.h) and reports, on standard output, its
// endpoint and every request and answer with its CLOCK_MONOTONIC time
// (item 11), which the test reads; the clock is the same for both
// processes. The Modbus simulators of #105 and #106 add the control socket
// and the faults of items 2 to 10; this one has the few the transport
// tests need, set on the command line:
//
//   scada-driver-test-sim (--tcp | --pty)
//       [--map UNIT SPACE FIRST LAST] [--set UNIT SPACE ADDRESS VALUE]
//       [--silent UNIT] [--silent-for UNIT REQUESTS] [--device-invalid UNIT]
//       [--device-invalid-after UNIT REQUESTS]
//       [--refuse-service UNIT]
//       [--silent-between UNIT AFTER REQUESTS] [--close-after ANSWERS]
//       [--hold-writes UNIT] [--target-silent-write UNIT]
//       [--unreachable-write UNIT] [--delay-writes UNIT MS]
//       [--delay-writes-from UNIT MS N]
//       [--refuse-write UNIT CODE] [--busy-write UNIT] [--transactions]
//       [--stop-reading-at-write UNIT] [--close-at-write UNIT]
//
// `--stop-reading-at-write` (TCP): once the next frame waiting on the
// connection is a write to UNIT (its first bytes looked at, not taken), the
// simulator stops reading that connection, with a `stopped reading` line,
// until a SIGUSR2, and then reads on as usual, with a `reading again`
// line, or `reading again, reset` when the driver reset the connection
// while it was stopped (the socket's TCP state, read without taking its
// error). The write the kernel took before the reset is read and executed
// then: a device acknowledged it (DI conformance test 24, D-235).
// `--close-at-write` (TCP): the next write to UNIT is executed (its `write
// N` line) and the connection closed without an answer, with a `closed`
// line: a connection lost while a write waits (DI conformance test 25).
//
// `--transactions`: after each `request` line, a `transaction ID` line
// with the id its frame carries (a connection kept across a generation
// change goes on with its ids, D-226).
// `--target-silent-write` and `--unreachable-write`: the next write to UNIT
// is answered as a gateway's 0x0B (forwarded, executed, the unit did not
// answer) or 0x0A (not forwarded, not executed) would be (R-19, D-182).
// `--device-invalid`: every read of UNIT is answered, as a whole, that the
// device cannot serve its values now (#364); `--device-invalid-after`,
// every read after its first REQUESTS requests, which are answered as
// usual, so that the point was read first (#628). `--refuse-service`: every
// read of UNIT is answered that the device refuses service (a Modbus
// exception 04; DI 0.19, D-278).
//
// `--refuse-write`: the next write to UNIT is refused with CODE, and not
// executed; `--busy-write`: answered busy, not executed (D-181).
//
// `--hold-writes` (TCP): a write to UNIT is executed at once but its answer
// is held, with a `held N` line, N counted from the start; each SIGUSR1
// writes the oldest held answer
// (D-181: the test decides when a write's answer comes, without a sleep).
//
// `--delay-writes` (TCP): a write to UNIT is executed at once and answered
// MS ms later, with a `delayed N` line, N counted over every unit;
// `--delay-writes-from` from the unit's Nth write on, the earlier ones at
// once. Each may be given for several units: a slow device (the stop budget,
// D-181).
//
// Output lines: `tcp PORT` or `pty PATH` once ready; `request TIME UNIT
// FIRST` when a request's last byte was read; `answer TIME` just before its
// answer was written; `accepted` for each connection taken; `pending`
// once a connection served sees another one waiting to be taken, read
// after what the served one sent, so that a test sees whether a new
// connection was opened before the old one was closed (D-226); `closed`
// when it closed a connection after
// `--close-after` answers (it then accepts the next one); `peer closed`
// or `peer reset` when the driver ended a TCP connection with a FIN or a
// reset (the stop's orderly close, DI 10). A connection the driver resets
// while an answer is being written ends as any other (`peer reset` or `peer
// closed`): SIGPIPE is blocked, so the write fails instead of ending the
// simulator.

#include "loopback.h"
#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "test_protocol.h"

#include <signal.h>  // NOLINT(modernize-deprecated-headers): pthread_sigmask is declared here, not in <csignal>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace {

using scada::driver::test::REQUEST_BYTES;
using scada::driver::test::request_length;
using scada::driver::test::SimBus;

constexpr int EXIT_USAGE = 2;
constexpr std::size_t READ_CHUNK = 512;
constexpr std::size_t PATH_CAPACITY = 128;

// Writes one line to standard output at once, so that the test sees it
// when it is written.
void say(std::string_view line) {
    std::string text(line);
    text.push_back('\n');
    std::span<const char> rest(text);
    while (!rest.empty()) {
        const ssize_t wrote = ::write(STDOUT_FILENO, rest.data(), rest.size());
        if (wrote < 0 && errno == EINTR) {
            continue;
        }
        if (wrote <= 0) {
            std::_Exit(1);  // the test has gone
        }
        rest = rest.subspan(static_cast<std::size_t>(wrote));
    }
}

template <class T>
std::optional<T> number(std::string_view text) {
    T value{};
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

// A register that changes once unit `unit` received `after` requests: a
// device that restarts during the test (`--set-after`).
struct LaterSet {
    std::uint8_t unit = 0;
    std::uint8_t space = 0;
    std::uint32_t address = 0;
    std::uint16_t value = 0;
    std::uint32_t after = 0;
    bool done = false;
};

// A unit silent for its first `left` requests, then answering again: a
// device that dies and comes back (`--silent-for`); with `answered`, only
// after answering that many first (`--silent-between`, D-183).
struct SilentFor {
    std::uint8_t unit = 0;
    std::uint32_t left = 0;
    std::uint32_t answered = 0;
};

// A unit answering as usual for its first `left` requests, then that it
// cannot serve its values now (`--device-invalid-after`, #628).
struct InvalidAfter {
    std::uint8_t unit = 0;
    std::uint32_t left = 0;
};

struct Options {
    bool tcp = false;
    bool pty = false;
    bool transactions = false;  // `--transactions`
    std::optional<std::size_t> close_after;
    std::vector<LaterSet> later;
    std::vector<SilentFor> silent_for;
    std::vector<InvalidAfter> invalid_after;
    std::optional<std::uint8_t> hold_writes;
    // The answers held, oldest first, and how many were held in all.
    std::vector<std::vector<std::byte>> held;
    std::size_t held_count = 0;
    // The units whose writes are answered late, how late, and from which
    // of their writes on (1: every one); `seen` counts their writes.
    struct Delay {
        std::uint8_t unit = 0;
        std::int64_t ns = 0;
        std::uint32_t from = 1;
        std::uint32_t seen = 0;
    };
    std::vector<Delay> delays;
    // The answers delayed, oldest first, each with its time.
    std::vector<std::pair<std::int64_t, std::vector<std::byte>>> delayed;
    std::size_t delayed_count = 0;
    // `--stop-reading-at-write`: the unit, until it has stopped once.
    std::optional<std::uint8_t> stop_at_write;
    // `--close-at-write`: the unit, until its write closed the connection;
    // `close_now` once it did.
    std::optional<std::uint8_t> close_at_write;
    bool close_now = false;
};

// The `count` numbers after `args[index]`; empty when they are not there.
std::vector<std::uint32_t> numbers_after(std::span<char*> args,
                                         std::size_t index, std::size_t count) {
    std::vector<std::uint32_t> values;
    if (args.size() - index <= count) {
        return values;
    }
    for (char* const arg : args.subspan(index + 1, count)) {
        const auto value = number<std::uint32_t>(arg);
        if (!value) {
            return {};
        }
        values.push_back(*value);
    }
    return values;
}

// Applies an option of what a write to a unit meets (`values[0]` the
// unit); false when `arg` is none of them.
bool apply_write_fault(std::string_view arg,
                       const std::vector<std::uint32_t>& values, SimBus& bus,
                       Options& options) {
    const auto unit = static_cast<std::uint8_t>(values[0]);
    if (arg == "--target-silent-write") {
        bus.script_writes(unit, {{SimBus::WriteAnswer::TARGET_SILENT, 0}});
    } else if (arg == "--unreachable-write") {
        bus.script_writes(unit, {{SimBus::WriteAnswer::UNREACHABLE, 0}});
    } else if (arg == "--refuse-write") {
        bus.script_writes(unit, {{SimBus::WriteAnswer::REFUSED,
                                  static_cast<std::uint16_t>(values[1])}});
    } else if (arg == "--busy-write") {
        bus.script_writes(unit, {{SimBus::WriteAnswer::BUSY, 0}});
    } else if (arg == "--stop-reading-at-write") {
        options.stop_at_write = unit;
    } else if (arg == "--close-at-write") {
        options.close_at_write = unit;
    } else {
        return false;
    }
    return true;
}

// Applies the option at `args[index]` that takes numbers, and moves `index`
// past them; false on a malformed one.
bool apply(std::span<char*> args, std::size_t& index, SimBus& bus,
           Options& options) {
    const std::string_view arg = args[index];
    // The numbers each option takes: unit, space, address or first, and
    // value or last; `--set-after` adds its count of requests.
    constexpr std::size_t REGISTER_NUMBERS = 4;
    constexpr std::size_t LATER_NUMBERS = REGISTER_NUMBERS + 1;
    std::size_t count = 1;
    if (arg == "--map" || arg == "--set") {
        count = REGISTER_NUMBERS;
    } else if (arg == "--set-after") {
        count = LATER_NUMBERS;
    } else if (arg == "--delay-writes-from" || arg == "--silent-between") {
        count = 3;
    } else if (arg == "--silent-for" || arg == "--delay-writes" ||
               arg == "--refuse-write" || arg == "--device-invalid-after") {
        count = 2;
    }
    const std::vector<std::uint32_t> values = numbers_after(args, index, count);
    if (values.empty()) {
        return false;
    }
    index += count;
    const auto unit = static_cast<std::uint8_t>(values[0]);
    if (arg == "--map") {
        bus.map(unit, static_cast<std::uint8_t>(values[1]), values[2],
                values[3]);
    } else if (arg == "--set") {
        bus.set(unit, static_cast<std::uint8_t>(values[1]), values[2],
                static_cast<std::uint16_t>(values[3]));
    } else if (arg == "--set-after") {
        options.later.push_back(
            LaterSet{.unit = unit,
                     .space = static_cast<std::uint8_t>(values[1]),
                     .address = values[2],
                     .value = static_cast<std::uint16_t>(values[3]),
                     .after = values[4]});
    } else if (arg == "--silent") {
        bus.fault(unit, SimBus::Fault::SILENT);
    } else if (arg == "--device-invalid") {
        bus.fault(unit, SimBus::Fault::DEVICE_INVALID);
    } else if (arg == "--device-invalid-after") {
        options.invalid_after.push_back(
            InvalidAfter{.unit = unit, .left = values[1]});
    } else if (arg == "--refuse-service") {
        bus.fault(unit, SimBus::Fault::REFUSES_SERVICE);
    } else if (arg == "--silent-for") {
        bus.fault(unit, SimBus::Fault::SILENT);
        options.silent_for.push_back(
            SilentFor{.unit = unit, .left = values[1]});
    } else if (arg == "--silent-between") {
        options.silent_for.push_back(
            SilentFor{.unit = unit, .left = values[2], .answered = values[1]});
    } else if (arg == "--close-after") {
        options.close_after = values[0];
    } else if (arg == "--hold-writes") {
        options.hold_writes = unit;
    } else if (arg == "--delay-writes" || arg == "--delay-writes-from") {
        constexpr std::int64_t MS_NS = 1'000'000;
        options.delays.push_back(
            Options::Delay{.unit = unit,
                           .ns = std::int64_t{values[1]} * MS_NS,
                           .from = arg == "--delay-writes" ? 1U : values[2]});
    } else {
        return apply_write_fault(arg, values, bus, options);
    }
    return true;
}

// Reads the options into `bus`; false on a malformed command line.
bool parse(std::span<char*> args, SimBus& bus, Options& options) {
    for (std::size_t index = 0; index < args.size(); ++index) {
        const std::string_view arg = args[index];
        if (arg == "--tcp") {
            options.tcp = true;
        } else if (arg == "--pty") {
            options.pty = true;
        } else if (arg == "--transactions") {
            options.transactions = true;
        } else if (!apply(args, index, bus, options)) {
            return false;
        }
    }
    return options.tcp != options.pty;
}

bool write_all(int descriptor, std::span<const std::byte> bytes) {
    std::span<const std::byte> rest = bytes;
    while (!rest.empty()) {
        const ssize_t wrote = ::write(descriptor, rest.data(), rest.size());
        if (wrote < 0 && (errno == EINTR || errno == EAGAIN)) {
            pollfd entry{.fd = descriptor, .events = POLLOUT, .revents = 0};
            (void)::poll(&entry, 1, -1);
            continue;
        }
        if (wrote <= 0) {
            return false;
        }
        rest = rest.subspan(static_cast<std::size_t>(wrote));
    }
    return true;
}

// Prints the request's line.
void note_request(std::int64_t now, unsigned unit, std::uint32_t first) {
    say("request " + std::to_string(now) + " " + std::to_string(unit) + " " +
        std::to_string(first));
}

// A change due after this many requests to its unit, before the answer:
// the answer to request `after` + 1 has the new value.
void apply_later(std::vector<LaterSet>& later, unsigned unit, SimBus& bus) {
    for (LaterSet& change : later) {
        if (change.unit != unit || change.done) {
            continue;
        }
        if (change.after == 0) {
            bus.set(change.unit, change.space, change.address, change.value);
            change.done = true;
        } else {
            --change.after;
        }
    }
}

// The bus's answer to `request`, with a `write N` line for every write
// frame, counted from the start, so that a process test counts the writes
// that reach the device exactly (D-180).
std::vector<std::byte> answer_counted(SimBus& bus,
                                      std::span<const std::byte> request,
                                      std::int64_t now) {
    const std::uint64_t writes = bus.writes();
    std::vector<std::byte> answer = bus.answer(request, now);
    if (bus.writes() != writes) {
        say("write " + std::to_string(bus.writes()));
    }
    return answer;
}

// Writes `answer` on `descriptor` with its `answer TIME` line; false when
// the connection failed.
bool write_answer(int descriptor, std::span<const std::byte> answer) {
    // Stamped before the write: the driver cannot have read a byte of the
    // answer before this time.
    const std::int64_t written = scada::monotonic_ns();
    if (!write_all(descriptor, answer)) {
        return false;
    }
    say("answer " + std::to_string(written));
    return true;
}

// How late a write to `unit` is answered, counting it; none: at once.
std::optional<std::int64_t> delay_of(Options& options, unsigned unit) {
    for (Options::Delay& delay : options.delays) {
        if (delay.unit == unit) {
            ++delay.seen;
            if (delay.seen >= delay.from) {
                return delay.ns;
            }
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// Counts a request to `unit` against each `--silent-for` and
// `--silent-between` of it: after its answered requests the unit goes
// silent, and after its last silent request it answers from the next one on.
void count_silent(std::vector<SilentFor>& silent_for, unsigned unit,
                  SimBus& bus) {
    for (SilentFor& silent : silent_for) {
        if (silent.unit != unit || silent.left == 0) {
            continue;
        }
        if (silent.answered > 0) {
            --silent.answered;
            if (silent.answered == 0) {
                bus.fault(silent.unit, SimBus::Fault::SILENT);
            }
            continue;
        }
        --silent.left;
        if (silent.left == 0) {
            bus.fault(silent.unit, SimBus::Fault::NONE);
        }
    }
}

// Counts a request to `unit` against each `--device-invalid-after` of it:
// after its last request answered as usual, every later read is answered
// DEVICE_INVALID.
void count_invalid_after(std::vector<InvalidAfter>& invalid_after,
                         unsigned unit, SimBus& bus) {
    for (InvalidAfter& after : invalid_after) {
        if (after.unit != unit || after.left == 0) {
            continue;
        }
        --after.left;
        if (after.left == 0) {
            bus.fault(after.unit, SimBus::Fault::DEVICE_INVALID);
        }
    }
}

// Takes the whole requests out of `pending` and answers each on `fd`, but
// holds the answer to a write to `options.hold_writes`. Returns the answers
// written.
std::size_t serve(std::vector<std::byte>& pending, SimBus& bus, int descriptor,
                  Options& options) {
    std::vector<LaterSet>& later = options.later;
    std::size_t answered = 0;
    while (pending.size() >= REQUEST_BYTES &&
           pending.size() >= request_length(pending)) {
        const std::size_t length = request_length(pending);
        const std::span<const std::byte> request =
            std::span(pending).first(length);
        const std::int64_t now = scada::monotonic_ns();
        const auto unit = std::to_integer<unsigned>(request[2]);
        const auto first = (std::to_integer<std::uint32_t>(request[5]) << 24U) |
                           (std::to_integer<std::uint32_t>(request[6]) << 16U) |
                           (std::to_integer<std::uint32_t>(request[7]) << 8U) |
                           std::to_integer<std::uint32_t>(request[8]);
        note_request(now, unit, first);
        if (options.transactions) {
            // The id the frame's first two bytes carry (test protocol).
            constexpr unsigned BYTE_BITS = 8;
            const unsigned transaction =
                (std::to_integer<unsigned>(request[0]) << BYTE_BITS) |
                std::to_integer<unsigned>(request[1]);
            say("transaction " + std::to_string(transaction));
        }
        apply_later(later, unit, bus);
        const std::vector<std::byte> answer = answer_counted(bus, request, now);
        count_silent(options.silent_for, unit, bus);
        count_invalid_after(options.invalid_after, unit, bus);
        pending.erase(pending.begin(),
                      pending.begin() + static_cast<std::ptrdiff_t>(length));
        if (answer.empty()) {
            continue;  // a silent unit
        }
        const bool write = request[3] == scada::driver::test::WRITE_KIND;
        if (write && options.close_at_write == unit) {
            // Executed, its answer never written: the connection ends here.
            options.close_at_write.reset();
            options.close_now = true;
            return answered;
        }
        if (write && options.hold_writes && *options.hold_writes == unit) {
            options.held.push_back(answer);
            ++options.held_count;
            say("held " + std::to_string(options.held_count));
            continue;
        }
        const std::optional<std::int64_t> late =
            write ? delay_of(options, unit) : std::nullopt;
        if (late.has_value()) {
            options.delayed.emplace_back(now + *late, answer);
            ++options.delayed_count;
            say("delayed " + std::to_string(options.delayed_count));
            continue;
        }
        if (!write_answer(descriptor, answer)) {
            return answered;
        }
        ++answered;
    }
    return answered;
}

// How the peer ended a connection.
enum class Input : std::uint8_t { MORE = 1, END, RESET };

// Reads what `descriptor` has: MORE, or how the connection ended.
Input take_input(int descriptor, std::vector<std::byte>& pending) {
    std::array<std::byte, READ_CHUNK> chunk{};
    const ssize_t got = ::read(descriptor, chunk.data(), chunk.size());
    if (got < 0 && (errno == EINTR || errno == EAGAIN)) {
        return Input::MORE;
    }
    if (got < 0) {
        return errno == ECONNRESET ? Input::RESET : Input::END;
    }
    if (got == 0) {
        return Input::END;
    }
    pending.insert(pending.end(), chunk.begin(),
                   chunk.begin() + static_cast<std::ptrdiff_t>(got));
    return Input::MORE;
}

// What a signal taken on the signalfd asks for.
enum class Signal : std::uint8_t { NONE = 1, RELEASE, READ_AGAIN };

// The signal waiting on `signals`: SIGUSR1 releases a held answer, SIGUSR2
// ends a stop of reading.
Signal take_signal(int signals) {
    signalfd_siginfo info{};
    if (::read(signals, &info, sizeof(info)) < 0) {
        return Signal::NONE;  // EAGAIN: no signal after all
    }
    return info.ssi_signo == SIGUSR2 ? Signal::READ_AGAIN : Signal::RELEASE;
}

// Writes the oldest held answer; false when the connection failed.
bool release_one(int client, Options& options) {
    if (options.held.empty()) {
        return true;
    }
    const std::vector<std::byte> answer = options.held.front();
    options.held.erase(options.held.begin());
    return write_answer(client, answer);
}

// Writes the delayed answers whose time came; false when the connection
// failed. The poll's time-out until the next one, -1 when none waits.
bool write_due(int client, Options& options, int& timeout_ms) {
    constexpr std::int64_t MS_NS = 1'000'000;
    timeout_ms = -1;
    while (!options.delayed.empty()) {
        const std::int64_t left =
            options.delayed.front().first - scada::monotonic_ns();
        if (left > 0) {
            timeout_ms = static_cast<int>((left + MS_NS - 1) / MS_NS);
            return true;
        }
        const std::vector<std::byte> answer = options.delayed.front().second;
        options.delayed.erase(options.delayed.begin());
        if (!write_answer(client, answer)) {
            return false;
        }
    }
    return true;
}

// True when the next frame waiting on `client`, `pending` empty, is a write
// to `unit`: its first bytes are looked at and left in the socket.
bool write_waits(int client, const std::vector<std::byte>& pending,
                 std::uint8_t unit) {
    constexpr std::size_t HEAD = 4;  // id (2), unit, kind
    if (!pending.empty()) {
        return false;
    }
    std::array<std::byte, HEAD> head{};
    const ssize_t got =
        ::recv(client, head.data(), head.size(), MSG_PEEK | MSG_DONTWAIT);
    return got == static_cast<ssize_t>(HEAD) &&
           std::to_integer<unsigned>(head[2]) == unit &&
           head[3] == scada::driver::test::WRITE_KIND;
}

// True when `client`'s TCP state is closed: the peer reset it (a FIN alone
// leaves it in CLOSE_WAIT). Nothing of the socket is taken: its data and
// its error are read as usual after.
bool reset_arrived(int client) {
    tcp_info info{};
    socklen_t length = sizeof(info);
    return ::getsockopt(client, IPPROTO_TCP, TCP_INFO, &info, &length) == 0 &&
           info.tcpi_state == TCP_CLOSE;
}

// What a signal did to the connection `served` watches.
enum class AfterSignal : std::uint8_t { GO_ON = 1, RESET, READ_AGAIN };

// Takes the signal waiting on `release`: releases a held answer, or ends a
// stop of reading (`served` watched again).
AfterSignal on_signal(int client, int release, pollfd& served,
                      Options& options) {
    const Signal signal = take_signal(release);
    if (signal == Signal::RELEASE && !release_one(client, options)) {
        return AfterSignal::RESET;
    }
    if (signal != Signal::READ_AGAIN || served.fd >= 0) {
        return AfterSignal::GO_ON;
    }
    say(reset_arrived(client) ? "reading again, reset" : "reading again");
    served.fd = client;
    return AfterSignal::READ_AGAIN;
}

// Stops reading `client` (`served` not watched, so that a reset does not
// show as POLLERR) when the next frame is the write `--stop-reading-at-write`
// waits for; true when it did.
bool stopped_at_write(int client, const std::vector<std::byte>& pending,
                      pollfd& served, Options& options) {
    if (served.revents == 0 || !options.stop_at_write.has_value() ||
        !write_waits(client, pending, *options.stop_at_write)) {
        return false;
    }
    options.stop_at_write.reset();
    served.fd = -1;
    say("stopped reading");
    return true;
}

// Says `pending` once a connection waits on `listener`, then stops
// watching it.
void note_pending(pollfd& listener) {
    if ((listener.revents & POLLIN) != 0) {
        say("pending");
        listener.fd = -1;
    }
}

// True when the simulator ends the connection here: `--close-at-write`
// met its write, or `--close-after` its count of answers.
bool closes_now(Options& options, std::size_t answered) {
    const bool close = options.close_now || (options.close_after &&
                                             answered >= *options.close_after);
    options.close_now = false;
    return close;
}

// Serves one connection until it ends: MORE when `--close-after` or
// `--close-at-write` closed it, END or RESET when the peer did.
Input serve_client(int client, int release, int listener, SimBus& bus,
                   Options& options) {
    std::vector<std::byte> pending;
    std::size_t answered = 0;
    // The listener is watched until a connection waits on it, said once.
    std::array<pollfd, 3> waits{
        pollfd{.fd = client, .events = POLLIN, .revents = 0},
        pollfd{.fd = release, .events = POLLIN, .revents = 0},
        pollfd{.fd = listener, .events = POLLIN, .revents = 0}};
    for (;;) {
        int timeout_ms = -1;
        if (!write_due(client, options, timeout_ms)) {
            return Input::RESET;
        }
        if (::poll(waits.data(), waits.size(), timeout_ms) < 0) {
            continue;  // EINTR: wait again
        }
        if ((waits[1].revents & POLLIN) != 0) {
            const AfterSignal after =
                on_signal(client, release, waits[0], options);
            if (after == AfterSignal::RESET) {
                return Input::RESET;
            }
            if (after == AfterSignal::READ_AGAIN) {
                continue;
            }
        }
        if (stopped_at_write(client, pending, waits[0], options)) {
            continue;
        }
        if (waits[0].revents != 0) {
            // The served connection first: its close, read in the same
            // wake as a new connection, is said before it.
            const Input input = take_input(client, pending);
            if (input != Input::MORE) {
                return input;
            }
        }
        note_pending(waits[2]);
        if (waits[0].revents == 0) {
            continue;
        }
        answered += serve(pending, bus, client, options);
        if (closes_now(options, answered)) {
            return Input::MORE;
        }
    }
}

int run_tcp(SimBus& bus, Options& options) {
    const scada::Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!listener.valid()) {
        return 1;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    address.sin_port = 0;
    socklen_t length = sizeof(address);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the socket interface takes every address type through a sockaddr pointer
    auto* generic = reinterpret_cast<sockaddr*>(&address);
    if (::bind(listener.get(), generic, sizeof(address)) != 0 ||
        ::listen(listener.get(), 1) != 0 ||
        ::getsockname(listener.get(), generic, &length) != 0) {
        return 1;
    }
    // SIGUSR1, blocked in main, releases a held answer (`--hold-writes`);
    // SIGUSR2 ends a stop of reading (`--stop-reading-at-write`).
    sigset_t released{};
    (void)::sigemptyset(&released);
    (void)::sigaddset(&released, SIGUSR1);
    (void)::sigaddset(&released, SIGUSR2);
    const scada::Fd release_fd(::signalfd(-1, &released, SFD_CLOEXEC));
    if (!release_fd.valid()) {
        return 1;
    }
    const int release = release_fd.get();
    say("tcp " + std::to_string(ntohs(address.sin_port)));
    for (;;) {
        scada::Fd client(
            ::accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC));
        if (!client.valid()) {
            if (errno == EINTR) {
                continue;
            }
            return 1;
        }
        // Each connection said, so that a test counts them (a reload that
        // keeps the connection, D-218).
        say("accepted");
        const Input input =
            serve_client(client.get(), release, listener.get(), bus, options);
        // A held or delayed answer goes with its connection.
        options.held.clear();
        options.delayed.clear();
        client.reset();  // closed before it says so
        if (input == Input::END) {
            say("peer closed");
        } else if (input == Input::RESET) {
            say("peer reset");
        } else {
            say("closed");
        }
    }
}

int run_pty(SimBus& bus, Options& options) {
    const scada::Fd master(::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC));
    std::array<char, PATH_CAPACITY> path{};
    if (!master.valid() || ::grantpt(master.get()) != 0 ||
        ::unlockpt(master.get()) != 0 ||
        ::ptsname_r(master.get(), path.data(), path.size()) != 0) {
        return 1;
    }
    // The simulator holds the other end open too, so that the master does
    // not see a hang-up before the transport opens it, or between two of
    // its connects.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const scada::Fd held(::open(path.data(), O_RDWR | O_NOCTTY | O_CLOEXEC));
    if (!held.valid()) {
        return 1;
    }
    say(std::string("pty ") + path.data());
    std::vector<std::byte> pending;
    while (take_input(master.get(), pending) == Input::MORE) {
        (void)serve(pending, bus, master.get(), options);
    }
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    // A driver that gives up a read resets the connection, at any time
    // (DI 10): the write of an answer then fails with EPIPE, and the
    // simulator goes on to the next connection. Blocked, as the driver
    // blocks it (D-142): the simulator has one thread.
    // SIGUSR1 and SIGUSR2 too, taken through a signalfd (`--hold-writes`,
    // `--stop-reading-at-write`).
    sigset_t pipe{};
    if (::sigemptyset(&pipe) != 0 || ::sigaddset(&pipe, SIGPIPE) != 0 ||
        ::sigaddset(&pipe, SIGUSR1) != 0 || ::sigaddset(&pipe, SIGUSR2) != 0 ||
        ::pthread_sigmask(SIG_BLOCK, &pipe, nullptr) != 0) {
        return 1;
    }
    SimBus bus;
    Options options;
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() < 2 || !parse(args.subspan(1), bus, options)) {
        say("usage: scada-driver-test-sim (--tcp | --pty) [--map U S F L] "
            "[--set U S A V] [--set-after U S A V N] [--silent U] "
            "[--silent-for U N] [--silent-between U A N] "
            "[--device-invalid U] [--device-invalid-after U N] "
            "[--close-after N] [--hold-writes U] [--target-silent-write U] "
            "[--unreachable-write U] [--delay-writes U MS] "
            "[--delay-writes-from U MS N] "
            "[--refuse-write U CODE] [--busy-write U] "
            "[--stop-reading-at-write U] [--close-at-write U]");
        return EXIT_USAGE;
    }
    return options.tcp ? run_tcp(bus, options) : run_pty(bus, options);
}
