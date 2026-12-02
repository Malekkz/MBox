// A protocol check mode for the tests of stage 7 (configuration schemas
// 13.1). Not installed. Run as `scada-drv-<protocol> --check` or
// `scada-io --check` (the process comes from its own name, as a real
// driver knows it) with the expanded file on descriptor 3. It reads the
// file with the driver's loader, then does what the name of the first
// channel asks, up to its first `_` (so that two protocols' channels, whose
// names must differ, can ask the same, as `accept_io` and `accept_rtu`):
//
//   accept       exits 0 with nothing written
//   refuse       CF-650 at the channel's name, with a note, and CW-650; exit 1
//   warn         CW-641 with no place; exit 0
//   more         CF-699 at the name, then `more 5`; exit 1
//   crash        ends by SIGABRT
//   exit2        exits 2
//   status3      exits 3
//   malformed    writes a line outside the format; exit 1
//   liar         writes CF-650 and exits 0
//   flood        writes 2 MiB
//   elsewhere    CF-650 at a file that is not in the expanded file; exit 1
//   memory       allocates until it fails, then exits 3
//   identity     CW-641 "uid=<real>:<effective> gid=<real>:<effective>"; exit 0
//   linger       waits 300 ms, then exits 0 with nothing written
//   rewrite      tries to open descriptor 3 again for writing, then to
//                write it; CF-650 for each that works, exit 1; else exit 0
//
// A file that does not load is exit 2, as a real check mode.

#include "scada/common/result.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using scada::conf::Diagnostic;
using scada::conf::Document;
using scada::conf::ExpandedConfig;
using scada::conf::Location;
using scada::conf::NodeId;
using scada::conf::Severity;

constexpr int INPUT_FD = 3;
constexpr int COULD_NOT_RUN = 2;
constexpr int STATUS_THREE = 3;
constexpr std::size_t FLOOD_BYTES = std::size_t{2} << 20U;
constexpr std::size_t CHUNK = std::size_t{1} << 20U;
constexpr std::uint16_t PROTOCOL_CODE = 650;
constexpr std::uint16_t LAST_PROTOCOL_CODE = 699;
constexpr std::uint16_t FRAMEWORK_CODE = 641;
constexpr std::chrono::milliseconds LINGER{300};

// The process a check mode named `name` serves.
std::string process_of(std::string_view name) {
    constexpr std::string_view DRIVER = "scada-drv-";
    if (name.starts_with(DRIVER)) {
        return "drv-" + std::string(name.substr(DRIVER.size()));
    }
    return "io";
}

// The `name` node of the first channel, if any.
std::optional<NodeId> first_channel_name(const Document& document) {
    const std::optional<NodeId> channels =
        document.find(document.root(), "channels");
    if (!channels || document.items(*channels).empty()) {
        return std::nullopt;
    }
    const NodeId channel = document.items(*channels).front();
    const std::optional<NodeId> header = document.find(channel, "channel");
    return document.find(header ? *header : channel, "name");
}

Diagnostic diagnostic(Severity severity, std::uint16_t code, Location place,
                      std::string message) {
    Diagnostic made;
    made.severity = severity;
    made.code = code;
    made.location = std::move(place);
    made.message = std::move(message);
    return made;
}

int allocate() {
    std::vector<std::vector<char>> kept;
    try {
        while (true) {
            kept.emplace_back(CHUNK, 1);
        }
    } catch (const std::bad_alloc&) {
        return STATUS_THREE;
    }
}

// What `rewrite` finds: a line for each way to write the input that
// worked. The open first: under RLIMIT_FSIZE 0 a write to a regular file
// ends the process with SIGXFSZ, at any offset (Linux refuses a write at
// or past the limit), so a write that the descriptor's mode let through
// is CF-1012, and the line of the open is written before it.
int rewrite(const Location& place) {
    int status = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const int again = ::open("/proc/self/fd/3", O_RDWR | O_CLOEXEC);
    if (again >= 0) {
        ::close(again);
        std::cout << scada::conf::check_output_lines(
            diagnostic(Severity::ERROR, PROTOCOL_CODE, place,
                       "descriptor 3 opened again for writing"));
        status = 1;
    }
    std::cout.flush();
    const char byte = 'x';
    if (::pwrite(INPUT_FD, &byte, 1, 0) >= 0) {
        std::cout << scada::conf::check_output_lines(diagnostic(
            Severity::ERROR, PROTOCOL_CODE, place, "descriptor 3 written"));
        status = 1;
    }
    return status;
}

int act(std::string_view mode, const Location& place) {
    if (mode == "accept") {
        return 0;
    }
    if (mode == "refuse") {
        Diagnostic refused = diagnostic(Severity::ERROR, PROTOCOL_CODE, place,
                                        "no block plan for this channel");
        refused.notes.push_back(
            {.kind = "template", .location = place, .detail = "point x"});
        std::cout << scada::conf::check_output_lines(refused)
                  << scada::conf::check_output_lines(diagnostic(
                         Severity::WARNING, PROTOCOL_CODE, place, "slow"));
        return 1;
    }
    if (mode == "warn") {
        std::cout << scada::conf::check_output_lines(diagnostic(
            Severity::WARNING, FRAMEWORK_CODE,
            Location{.file = "", .line = 0, .column = 0}, "framework warning"));
        return 0;
    }
    if (mode == "more") {
        std::cout << scada::conf::check_output_lines(diagnostic(
                         Severity::ERROR, LAST_PROTOCOL_CODE, place, "first"))
                  << "more\t5\n";
        return 1;
    }
    if (mode == "crash") {
        std::abort();
    }
    if (mode == "exit2") {
        return COULD_NOT_RUN;
    }
    if (mode == "status3") {
        return STATUS_THREE;
    }
    if (mode == "malformed") {
        std::cout << "CF-650 no tabs here\n";
        return 1;
    }
    if (mode == "liar") {
        std::cout << scada::conf::check_output_lines(
            diagnostic(Severity::ERROR, PROTOCOL_CODE, place, "an error"));
        return 0;
    }
    if (mode == "flood") {
        std::cout << std::string(FLOOD_BYTES, 'x');
        return 0;
    }
    if (mode == "elsewhere") {
        std::cout << scada::conf::check_output_lines(diagnostic(
            Severity::ERROR, PROTOCOL_CODE,
            Location{.file = "/etc/passwd", .line = 1, .column = 1}, "x"));
        return 1;
    }
    if (mode == "memory") {
        return allocate();
    }
    if (mode == "linger") {
        std::this_thread::sleep_for(LINGER);
        return 0;
    }
    if (mode == "rewrite") {
        return rewrite(place);
    }
    if (mode == "identity") {
        std::cout << scada::conf::check_output_lines(
            diagnostic(Severity::WARNING, FRAMEWORK_CODE,
                       Location{.file = "", .line = 0, .column = 0},
                       "uid=" + std::to_string(::getuid()) + ":" +
                           std::to_string(::geteuid()) +
                           " gid=" + std::to_string(::getgid()) + ":" +
                           std::to_string(::getegid())));
        return 0;
    }
    return COULD_NOT_RUN;
}

}  // namespace

int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() != 2 || std::string_view(args[1]) != "--check") {
        return COULD_NOT_RUN;
    }
    const std::string name = std::filesystem::path(args[0]).filename().string();
    const scada::Result<ExpandedConfig> config =
        scada::conf::read_expanded_file(INPUT_FD, process_of(name));
    if (!config.ok()) {
        std::cerr << "the expanded file did not load: "
                  << config.status().message() << "\n";
        return COULD_NOT_RUN;
    }
    const Document& document = config.value().tree.document;
    const std::optional<NodeId> channel_name = first_channel_name(document);
    if (!channel_name) {
        return COULD_NOT_RUN;
    }
    const std::string_view channel = document.text(*channel_name);
    const int status = act(channel.substr(0, channel.find('_')),
                           document.location(*channel_name));
    std::cout.flush();
    return status;
}
