// Fuzz target for the command line of scada-modbus-sim, which is input from
// outside the process. The input is split at NUL bytes into arguments. A
// command line that parses must give one port, address and framing per
// listener, and a pty owner only with a pty; a refused one must say why;
// anything else aborts, so the fuzzer reports it.

#include "scada/modbus_sim/options.h"
#include "scada/modbus_sim/server.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

// More arguments than any valid command line needs.
constexpr std::size_t MAX_ARGUMENTS = 256;

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> input(data, size);
    std::string text;
    text.reserve(input.size());
    for (const std::uint8_t byte : input) {
        text.push_back(static_cast<char>(byte));
    }
    std::vector<std::string_view> args;
    std::string_view rest(text);
    while (!rest.empty() && args.size() < MAX_ARGUMENTS) {
        const std::size_t end = rest.find('\0');
        args.push_back(rest.substr(0, end));
        rest = end == std::string_view::npos ? std::string_view()
                                             : rest.substr(end + 1);
    }
    std::string why;
    const std::optional<scada::modbus_sim::Options> options =
        scada::modbus_sim::parse_options(args, why);
    if (!options.has_value()) {
        // Refusing input is correct behaviour, with a reason.
        require(!why.empty());
        return 0;
    }
    if (options->help) {
        return 0;
    }
    const scada::modbus_sim::ServerOptions& server = options->server;
    require(server.ports.size() == server.listeners.size());
    require(server.addresses.size() == server.listeners.size());
    require(server.framings.size() == server.listeners.size());
    require(!server.listeners.empty() || !server.ptys.empty());
    require(!server.pty_owner.has_value() || !server.ptys.empty());
    return 0;
}
