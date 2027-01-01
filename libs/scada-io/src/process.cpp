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
    "                [--tagd-uid N] [--runtime-dir DIR]\n"
    "       scada-io --check\n"
    "       scada-io --help\n"
    "\n"
    "The local I/O process (process io). --store runs the configuration of\n"
    "the version store DIR's active version and follows it (configuration\n"
    "schemas 13.2, 13.5). The scan runs every 10 ms (driver interface 13.1).\n"
    "--base-dir, --retain-dir and --tagd-uid give the tag database's\n"
    "directories and scada-tagd's user id, for tests; by default those of\n"
    "the tag library. --runtime-dir gives the directory in which the\n"
    "configuration served is recorded for scada-io-safe (default\n"
    "/run/scada-io); no line is opened while it cannot be written.\n"
    "Each option is given at most once. Exit status: 0\n"
    "stopped on request, 1 could not start or lost the database, 2 a\n"
    "malformed command line, 4 a stalled scan, 5 a first configuration\n"
    "that needs more file descriptors than the process may hold. The unit\n"
    "this build installs allows " SCADA_IO_UNIT_FILES_LIMIT_TEXT
    " file descriptors (LimitNOFILE).\n"
    "\n"
    "--check is the check mode of configuration validation (configuration\n"
    "schemas 13.1): it reads process io's expanded file on descriptor 3,\n"
    "compiles it as the start does, writes its diagnostics to standard\n"
    "output and exits 0 (accepted), 1 (refused) or 2 (it could not run).\n"
    "It opens no device and attaches to nothing; it takes no other\n"
    "argument. A tree that needs more file descriptors than the unit this\n"
    "build installs allows gets CW-1015.\n";

constexpr std::string_view SAFE_USAGE =
    "usage: scada-io-safe --store DIR [--base-dir DIR] [--retain-dir DIR]\n"
    "                     [--tagd-uid N] [--runtime-dir DIR]\n"
    "       scada-io-safe --help\n"
    "\n"
    "The stop step of scada-io, run by the service manager after every stop\n"
    "of it, as the same user. Writes the on_shutdown value of each local\n"
    "output of the configuration scada-io last served, which it finds in\n"
    "--runtime-dir (default /run/scada-io), and releases the lines, within\n"
    "5 s (driver interface 13.4). The other options are scada-io's. Exit\n"
    "status: 0 done, or no channel; 1 no configuration could be loaded, or\n"
    "an output could not be written; 2 a malformed command line.\n";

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

// The word at `index`; empty for a null one.
[[nodiscard]] std::string_view word_at(std::span<const char* const> argv,
                                       std::size_t index) noexcept {
    return argv[index] == nullptr ? std::string_view{} : argv[index];
}

// The value after the option at `index`; empty when it has none. A value
// that starts with "--" is the next option, not a value.
[[nodiscard]] std::string_view value_after(std::span<const char* const> argv,
                                           std::size_t index) noexcept {
    if (index + 1 >= argv.size()) {
        return {};
    }
    const std::string_view value = word_at(argv, index + 1);
    return value.starts_with("--") ? std::string_view{} : value;
}

// Where the value of the directory option `arg` goes; null when `arg` is
// none.
[[nodiscard]] std::string* directory_of(ProcessOptions& options,
                                        std::string_view arg) noexcept {
    if (arg == "--store") {
        return &options.store_dir;
    }
    if (arg == "--base-dir") {
        return &options.base_dir;
    }
    if (arg == "--retain-dir") {
        return &options.retain_dir;
    }
    return arg == "--runtime-dir" ? &options.runtime_dir : nullptr;
}

}  // namespace

bool io_process(std::string_view process) noexcept {
    return process == PROCESS;
}

std::string_view usage(Program program) noexcept {
    return program == Program::SAFE ? SAFE_USAGE : USAGE;
}

std::optional<ProcessOptions> parse_options(std::span<const char* const> argv,
                                            std::ostream& err,
                                            Program program) {
    ProcessOptions options;
    const auto refused = [&err, program](std::string_view reason) {
        err << (program == Program::SAFE ? "scada-io-safe: " : "scada-io: ")
            << reason << "\n"
            << usage(program);
        return std::nullopt;
    };
    for (std::size_t index = 1; index < argv.size(); ++index) {
        const std::string_view arg = word_at(argv, index);
        if (arg == "--help") {
            options.help = true;
            continue;
        }
        if (arg == "--check" && program == Program::IO) {
            // run_process takes `--check` first, alone (D-358); here it
            // came after another argument.
            return refused("--check must be the only argument");
        }
        std::string* const directory = directory_of(options, arg);
        if (directory == nullptr && arg != "--tagd-uid") {
            return refused("unknown argument " + std::string(arg));
        }
        const std::string_view value = value_after(argv, index);
        if (value.empty()) {
            return refused(std::string(arg) + " needs a value");
        }
        ++index;
        // A repeated option is refused rather than the last one winning, so
        // that a unit and its drop-in cannot disagree unseen. A value is
        // never empty and a user id never -1, so a set field means given.
        if (directory != nullptr ? !directory->empty()
                                 : options.tagd_uid != -1) {
            return refused(std::string(arg) + " is given twice");
        }
        if (directory != nullptr) {
            *directory = std::string(value);
            continue;
        }
        const std::optional<std::int64_t> uid = uid_of(value);
        if (!uid) {
            return refused("--tagd-uid is not a user id");
        }
        options.tagd_uid = *uid;
    }
    if (!options.help && options.store_dir.empty()) {
        return refused("--store is required");
    }
    if (options.runtime_dir.empty()) {
        options.runtime_dir = std::string(DEFAULT_RUNTIME_DIR);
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
