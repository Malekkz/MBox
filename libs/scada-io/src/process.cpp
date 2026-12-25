// The command line of scada-io (process.h).

#include "scada/io/process.h"

#include "scada/common/log.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace scada::io {

namespace {

constexpr std::string_view USAGE =
    "usage: scada-io --store DIR [--base-dir DIR] [--retain-dir DIR]\n"
    "                [--tagd-uid N]\n"
    "       scada-io --check\n"
    "       scada-io --help\n"
    "\n"
    "The local I/O process (process io). --store runs the configuration of\n"
    "the version store DIR's active version and follows it (configuration\n"
    "schemas 13.2, 13.5). The scan runs every 10 ms (driver interface 13.1).\n"
    "--base-dir, --retain-dir and --tagd-uid give the tag database's\n"
    "directories and scada-tagd's user id, for tests; by default those of\n"
    "the tag library. Each option is given at most once. Exit status: 0\n"
    "stopped on request, 1 could not start or lost the database, 2 a\n"
    "malformed command line, 4 a stalled scan.\n"
    "\n"
    "--check is the check mode of configuration validation (configuration\n"
    "schemas 13.1): it reads process io's expanded file on descriptor 3,\n"
    "compiles it as the start does, writes its diagnostics to standard\n"
    "output and exits 0 (accepted), 1 (refused) or 2 (it could not run).\n"
    "It opens no device and attaches to nothing; it takes no other\n"
    "argument.\n";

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

// Whether the value option `arg` is already set in `options`. A value is
// never empty and a user id never -1, so a set field means given.
[[nodiscard]] bool already_given(const ProcessOptions& options,
                                 std::string_view arg) noexcept {
    if (arg == "--store") {
        return !options.store_dir.empty();
    }
    if (arg == "--base-dir") {
        return !options.base_dir.empty();
    }
    if (arg == "--retain-dir") {
        return !options.retain_dir.empty();
    }
    return options.tagd_uid != -1;
}

}  // namespace

bool io_process(std::string_view process) noexcept {
    return process == PROCESS;
}

std::string_view usage() noexcept {
    return USAGE;
}

std::optional<ProcessOptions> parse_options(std::span<const char* const> argv,
                                            std::ostream& err) {
    ProcessOptions options;
    const auto refused = [&err](std::string_view reason) {
        err << "scada-io: " << reason << "\n" << USAGE;
        return std::nullopt;
    };
    for (std::size_t index = 1; index < argv.size(); ++index) {
        const std::string_view arg = argv[index] == nullptr ? "" : argv[index];
        if (arg == "--help") {
            options.help = true;
            continue;
        }
        if (arg == "--check") {
            // run_process takes `--check` first, alone (D-358); here it
            // came after another argument.
            return refused("--check must be the only argument");
        }
        if (arg != "--store" && arg != "--base-dir" && arg != "--retain-dir" &&
            arg != "--tagd-uid") {
            return refused("unknown argument " + std::string(arg));
        }
        // A value that starts with "--" is the next option, not a value.
        if (index + 1 >= argv.size() || argv[index + 1] == nullptr ||
            std::string_view(argv[index + 1]).empty() ||
            std::string_view(argv[index + 1]).starts_with("--")) {
            return refused(std::string(arg) + " needs a value");
        }
        const std::string_view value = argv[++index];
        // A repeated option is refused rather than the last one winning, so
        // that a unit and its drop-in cannot disagree unseen.
        if (already_given(options, arg)) {
            return refused(std::string(arg) + " is given twice");
        }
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

void warn_if_locked_pages_movable(Logger& logger, const std::string& path) {
    // A missing file (a kernel without compaction) fails the open, and the
    // stream then reads nothing: no exception, no record.
    std::ifstream file(path);
    std::string line;
    if (!std::getline(file, line) || line != "1" ||
        file.peek() != std::ifstream::traits_type::eof()) {
        return;
    }
    logger.log(LogLevel::WARNING,
               "vm.compact_unevictable_allowed is 1: the kernel's compaction "
               "can move locked pages, and the scan thread can take a minor "
               "page fault",
               {{"MESSAGE_ID", "io-locked-pages-movable"}});
}

}  // namespace scada::io
