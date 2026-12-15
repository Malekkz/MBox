#include "scada/modbus_sim/options.h"

#include "scada/common/status.h"
#include "scada/modbus_sim/command.h"
#include "scada/modbus_sim/frame.h"
#include "scada/modbus_sim/server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace scada::modbus_sim {

namespace {

constexpr std::uint32_t MAX_PORT = 65'535;
constexpr std::size_t MAX_NAME_BYTES = 64;
// The largest user id: (uid_t)-1 means "no change" to chown(2).
constexpr std::uint32_t MAX_UID = 4'294'967'294;

// A listener's name: 1 to 64 letters, digits, `-` and `_`.
bool good_name(std::string_view name) {
    return !name.empty() && name.size() <= MAX_NAME_BYTES &&
           std::all_of(name.begin(), name.end(), [](char each) {
               return (each >= 'a' && each <= 'z') ||
                      (each >= 'A' && each <= 'Z') ||
                      (each >= '0' && each <= '9') || each == '-' ||
                      each == '_';
           });
}

// True when `name` names no listener or pty yet; `given` is the option and
// its value, which a reason starts with.
bool unused(const Options& options, std::string_view name,
            const std::string& given, std::string& why) {
    const std::vector<std::string>& names = options.server.listeners;
    const std::vector<std::string>& ptys = options.server.ptys;
    if (std::find(names.begin(), names.end(), name) != names.end() ||
        std::find(ptys.begin(), ptys.end(), name) != ptys.end()) {
        why = given + ": listener " + std::string(name) + " given twice";
        return false;
    }
    return true;
}

bool add_pty(std::string_view name, Options& options, std::string& why) {
    const std::string given = "--pty " + std::string(name);
    if (!good_name(name)) {
        why = given + ": not a listener name: " + std::string(name);
        return false;
    }
    if (!unused(options, name, given, why)) {
        return false;
    }
    options.server.ptys.emplace_back(name);
    return true;
}

// The IPv4 address `text` (dotted decimal), in host order. A NUL would end
// the text inet_pton reads early, so text with one is no address.
std::optional<std::uint32_t> ipv4_of(std::string_view text) {
    if (text.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string copy(text);
    in_addr parsed{};
    if (::inet_pton(AF_INET, copy.c_str(), &parsed) != 1) {
        return std::nullopt;
    }
    return ntohl(parsed.s_addr);
}

// `NAME`, `NAME:PORT` or `NAME:ADDRESS:PORT` (D-293): NAME ends at the
// first colon, PORT starts after the last one, and ADDRESS is what lies
// between, IPv4 only. `option` names the option in a reason.
bool add_listener(std::string_view text, std::string_view option,
                  Framing framing, Options& options, std::string& why) {
    const std::size_t first = text.find(':');
    const std::size_t last = text.rfind(':');
    const std::string_view name = text.substr(0, first);
    const std::string given = std::string(option) + " " + std::string(text);
    if (!good_name(name)) {
        why = name.empty()
                  ? given + ": no listener name before the colon"
                  : given + ": not a listener name: " + std::string(name);
        return false;
    }
    std::uint32_t port = 0;
    std::uint32_t address = LOOPBACK_ADDRESS;
    if (first != std::string_view::npos) {
        const std::string_view digits = text.substr(last + 1);
        if (first != last) {
            const std::string_view host =
                text.substr(first + 1, last - first - 1);
            const std::optional<std::uint32_t> bound = ipv4_of(host);
            if (!bound) {
                why = given + ": not an IPv4 address: " + std::string(host) +
                      " (only dotted IPv4 is taken)";
                return false;
            }
            address = *bound;
            if (digits.empty()) {
                why = given + ": no port after the address";
                return false;
            }
        } else if (digits.find('.') != std::string_view::npos) {
            why = given + ": an address needs a port, as NAME:ADDRESS:PORT";
            return false;
        }
        const auto [end, error] =
            std::from_chars(digits.data(), digits.data() + digits.size(), port);
        if (digits.empty() || error != std::errc{} ||
            end != digits.data() + digits.size() || port > MAX_PORT) {
            why = given + ": not a port (0 to 65,535): " + std::string(digits);
            return false;
        }
    }
    if (!unused(options, name, given, why)) {
        return false;
    }
    options.server.listeners.emplace_back(name);
    options.server.ports.push_back(static_cast<std::uint16_t>(port));
    options.server.addresses.push_back(address);
    options.server.framings.push_back(framing);
    return true;
}

// `--pty-owner DIGITS` (#106, r-3c): a user id up to MAX_UID, given once.
bool set_pty_owner(std::string_view digits, Options& options,
                   std::string& why) {
    const std::string given = "--pty-owner " + std::string(digits);
    if (options.server.pty_owner.has_value()) {
        why = given + ": --pty-owner given twice";
        return false;
    }
    std::uint32_t uid = 0;
    const auto [end, error] =
        std::from_chars(digits.data(), digits.data() + digits.size(), uid);
    if (digits.empty() || error != std::errc{} ||
        end != digits.data() + digits.size() || uid > MAX_UID) {
        why = given + ": not a user id";
        return false;
    }
    options.server.pty_owner = uid;
    return true;
}

// The option `option` with its `value`; false, with `why`, for a bad
// value. `option` is one takes_value() names.
bool take_value(std::string_view option, std::string_view value,
                Options& options, std::string& why) {
    if (option == "--listen" || option == "--listen-rtu") {
        const Framing framing =
            option == "--listen" ? Framing::TCP : Framing::RTU;
        return add_listener(value, option, framing, options, why);
    }
    if (option == "--pty") {
        return add_pty(value, options, why);
    }
    if (option == "--pty-owner") {
        return set_pty_owner(value, options, why);
    }
    if (option == "--control") {
        options.server.control_path = std::string(value);
    } else {
        options.map_file = std::string(value);
    }
    return true;
}

// The options as a whole: something to serve, and no --pty-owner without
// a pty; false, with `why`, otherwise.
bool complete(const Options& options, std::string& why) {
    if (options.server.listeners.empty() && options.server.ptys.empty()) {
        why = "no --listen, --listen-rtu or --pty given";
        return false;
    }
    if (options.server.pty_owner.has_value() && options.server.ptys.empty()) {
        why = "--pty-owner without a --pty";
        return false;
    }
    return true;
}

// True for an option that takes a value.
bool takes_value(std::string_view option) {
    constexpr std::array<std::string_view, 6> WITH_VALUE{
        "--listen",    "--listen-rtu", "--pty",
        "--pty-owner", "--control",    "--map"};
    return std::find(WITH_VALUE.begin(), WITH_VALUE.end(), option) !=
           WITH_VALUE.end();
}

}  // namespace

std::optional<Options> parse_options(
    std::span<const std::string_view> arguments, std::string& why) {
    Options options;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string_view argument = arguments[index];
        const bool has_value = index + 1 < arguments.size();
        if (argument == "--help") {
            options.help = true;
            return options;
        }
        if (!takes_value(argument)) {
            why = "unknown option: " + std::string(argument);
            return std::nullopt;
        }
        if (!has_value) {
            why = std::string(argument) + ": no value after it";
            return std::nullopt;
        }
        if (!take_value(argument, arguments[++index], options, why)) {
            return std::nullopt;
        }
    }
    if (!complete(options, why)) {
        return std::nullopt;
    }
    return options;
}

std::string usage() {
    return "usage: scada-modbus-sim [--listen NAME[:[ADDRESS:]PORT]]...\n"
           "                        [--listen-rtu NAME[:[ADDRESS:]PORT]]...\n"
           "                        [--pty NAME]... [--pty-owner UID] "
           "[--control PATH]\n"
           "                        [--map FILE]\n"
           "       scada-modbus-sim --help\n"
           "\n"
           "A Modbus simulator for tests (driver interface contract 14). "
           "Each\n"
           "--listen opens a Modbus TCP listener, each --listen-rtu one in "
           "RTU\n"
           "framing (rtu_over_tcp). NAME alone or NAME:PORT listens on "
           "127.0.0.1;\n"
           "NAME:ADDRESS:PORT on the IPv4 ADDRESS (dotted decimal only): "
           "NAME\n"
           "ends at the first colon, PORT follows the last. PORT 0 or none: "
           "any\n"
           "port. A test gives an ADDRESS only in a network namespace of its "
           "own.\n"
           "Each --pty opens a pseudo-terminal in RTU framing, whose path "
           "is\n"
           "reported as `pty NAME PATH`. At least one of the three is "
           "needed.\n"
           "--pty-owner gives each pty's other end to the user UID, mode "
           "0600,\n"
           "before it is reported (needs the right to chown, as root).\n"
           "--control opens a Unix socket that takes one command per line "
           "and\n"
           "answers `ok` or `error REASON`; --map applies a file of the same\n"
           "commands at start. Commands (see "
           "libs/scada-modbus-sim/README.md):\n"
           "  device L U [gap illegal|zero|sentinel V]\n"
           "  set L U TABLE ADDRESS VALUE...\n"
           "  ramp L U TABLE ADDRESS STEP PERIOD_MS\n"
           "  range L U atomic|side_effect|write_only TABLE FIRST LAST\n"
           "  fault L U KIND [VALUE] [function F] [addresses FIRST LAST] "
           "[times N]\n"
           "    (KIND includes noise BYTES and split BYTES MS)\n"
           "  clear L U | restart L U MS\n"
           "  listener L refuse|accept|silent|answer|close\n"
           "  listener L stop_reading MS | idle_close MS | max_connections N\n"
           "Events are reported on standard output, one line each, with the\n"
           "CLOCK_MONOTONIC time in nanoseconds.\n";
}

Status apply_map(Server& server, const std::string& path, std::string& why) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        why = "cannot read map " + path;
        return {StatusCode::IO_ERROR, "cannot read the map file"};
    }
    std::string line;
    std::size_t number = 0;
    std::size_t total = 0;
    while (std::getline(input, line)) {
        ++number;
        total += line.size() + 1;
        if (total > MAX_MAP_BYTES) {
            why = path + ": larger than 16 MiB";
            return {StatusCode::OUT_OF_RANGE, "map file too large"};
        }
        if (line.empty() || line.front() == '#') {
            continue;
        }
        std::string reason;
        const Status applied = server.apply(parse_command(line), reason);
        if (!applied.ok()) {
            why = path;
            why += ":" + std::to_string(number) + ": ";
            why += reason;
            return applied;
        }
    }
    return {};
}

}  // namespace scada::modbus_sim
