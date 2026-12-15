#include "scada/drv_modbus/process.h"

#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/transport.h"
#include "scada/drv_modbus/binding.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace scada::drv_modbus {

namespace {

constexpr std::string_view USAGE =
    "usage: scada-drv-modbus --store DIR [--base-dir DIR] [--retain-dir DIR]\n"
    "                        [--tagd-uid N]\n"
    "       scada-drv-modbus --check ...\n"
    "       scada-drv-modbus --help\n"
    "\n"
    "The Modbus driver (process drv-modbus). --store runs the configuration\n"
    "of the version store DIR's active version and follows it (configuration\n"
    "schemas 13.2, 13.5). --base-dir, --retain-dir and --tagd-uid give the "
    "tag\n"
    "database's directories and scada-tagd's user id, for tests; by default\n"
    "those of the tag library. --check is the check mode of configuration\n"
    "schemas 13.1, run by scada-conf. Exit status: 0 stopped on request, 1\n"
    "could not start or lost the database, 2 a malformed command line, 4 a\n"
    "stalled channel.\n";

// The largest user id a `--tagd-uid` may give.
constexpr std::int64_t MAX_UID = std::numeric_limits<std::uint32_t>::max();

[[nodiscard]] std::optional<std::int64_t> uid_of(std::string_view text) {
    std::int64_t value = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} ||
        end != text.data() + text.size() || value < 0 || value > MAX_UID) {
        return std::nullopt;
    }
    return value;
}

}  // namespace

bool modbus_process(std::string_view process) noexcept {
    return process == PROCESS;
}

std::string_view usage() noexcept {
    return USAGE;
}

std::optional<ProcessOptions> parse_options(std::span<const char* const> argv,
                                            std::ostream& err) {
    ProcessOptions options;
    const auto refused = [&err](std::string_view reason) {
        err << "scada-drv-modbus: " << reason << "\n" << USAGE;
        return std::nullopt;
    };
    for (std::size_t index = 1; index < argv.size(); ++index) {
        const std::string_view arg = argv[index] == nullptr ? "" : argv[index];
        if (arg == "--help") {
            options.help = true;
            continue;
        }
        if (arg != "--store" && arg != "--base-dir" && arg != "--retain-dir" &&
            arg != "--tagd-uid") {
            return refused("unknown argument " + std::string(arg));
        }
        // A value that starts with "--" is the next option, not a value:
        // `--store --help` lacks its directory (the C++ review of PR 338).
        if (index + 1 >= argv.size() || argv[index + 1] == nullptr ||
            std::string_view(argv[index + 1]).empty() ||
            std::string_view(argv[index + 1]).starts_with("--")) {
            return refused(std::string(arg) + " needs a value");
        }
        const std::string_view value = argv[++index];
        if (arg == "--store") {
            options.store_dir = std::string(value);
        } else if (arg == "--base-dir") {
            options.base_dir = std::string(value);
        } else if (arg == "--retain-dir") {
            options.retain_dir = std::string(value);
        } else {
            const std::optional<std::int64_t> uid = uid_of(value);
            if (!uid) {
                return refused("--tagd-uid is not a user id");
            }
            options.tagd_uid = *uid;
        }
    }
    if (!options.help && options.store_dir.empty()) {
        return refused("--store is required");
    }
    return options;
}

namespace {

// CS A.1's `parity` as the serial transport takes it.
driver::Parity parity_of(LineParity parity) noexcept {
    switch (parity) {
        case LineParity::NONE:
            return driver::Parity::NONE;
        case LineParity::ODD:
            return driver::Parity::ODD;
        case LineParity::EVEN:
            break;
    }
    return driver::Parity::EVEN;
}

}  // namespace

std::unique_ptr<driver::Transport> make_transport(
    const driver::CompiledChannel& channel, const driver::Clock& clock) {
    const auto* keys =
        dynamic_cast<const ModbusChannel*>(channel.protocol.get());
    if (keys == nullptr) {
        return nullptr;
    }
    if (keys->type == ChannelType::RTU) {
        return std::make_unique<driver::SerialTransport>(
            driver::SerialSettings{.device = keys->device,
                                   .baud = keys->baud,
                                   .parity = parity_of(keys->parity),
                                   .stop_bits = keys->stop_bits},
            clock);
    }
    return std::make_unique<driver::TcpTransport>(
        driver::TcpEndpoint{
            .host = keys->host,
            .port = keys->port,
            .user_timeout_ns = driver::tcp_user_timeout_ns(channel)},
        clock);
}

}  // namespace scada::drv_modbus
