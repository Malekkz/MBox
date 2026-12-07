#include "scada/modbus_sim/options.h"

#include "scada/common/status.h"
#include "scada/modbus_sim/command.h"
#include "scada/modbus_sim/server.h"

#include <algorithm>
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

bool add_listener(std::string_view text, Options& options, std::string& why) {
    const std::size_t colon = text.find(':');
    const std::string_view name = text.substr(0, colon);
    std::uint32_t port = 0;
    if (colon != std::string_view::npos) {
        const std::string_view digits = text.substr(colon + 1);
        const auto [end, error] =
            std::from_chars(digits.data(), digits.data() + digits.size(), port);
        if (digits.empty() || error != std::errc{} ||
            end != digits.data() + digits.size() || port > MAX_PORT) {
            why = "not a port: " + std::string(digits);
            return false;
        }
    }
    if (!good_name(name)) {
        why = "not a listener name: " + std::string(name);
        return false;
    }
    std::vector<std::string>& names = options.server.listeners;
    if (std::find(names.begin(), names.end(), name) != names.end()) {
        why = "listener " + std::string(name) + " given twice";
        return false;
    }
    names.emplace_back(name);
    options.server.ports.push_back(static_cast<std::uint16_t>(port));
    return true;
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
        if (argument == "--listen" && has_value) {
            if (!add_listener(arguments[++index], options, why)) {
                return std::nullopt;
            }
        } else if (argument == "--control" && has_value) {
            options.server.control_path = std::string(arguments[++index]);
        } else if (argument == "--map" && has_value) {
            options.map_file = std::string(arguments[++index]);
        } else {
            why = "unknown or incomplete option: " + std::string(argument);
            return std::nullopt;
        }
    }
    if (options.server.listeners.empty()) {
        why = "no --listen given";
        return std::nullopt;
    }
    return options;
}

std::string usage() {
    return "usage: scada-modbus-sim --listen NAME[:PORT]... [--control PATH] "
           "[--map FILE]\n"
           "       scada-modbus-sim --help\n"
           "\n"
           "A Modbus TCP simulator for tests (driver interface contract 14). "
           "Each\n"
           "--listen opens a listener on 127.0.0.1 (port 0 or none: any "
           "port).\n"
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
