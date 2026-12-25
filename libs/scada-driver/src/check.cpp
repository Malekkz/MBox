// The check mode of a driver executable (see check.h).

#include "scada/driver/check.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/hal.h"
#include "scada/driver/load.h"
#include "scada/driver/protocol.h"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <functional>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace scada::driver {
namespace {

// Writes all of `text` to `descriptor`, a piece at a time, again after an
// interruption. False if a write fails.
bool write_all(int descriptor, std::string_view text) noexcept {
    while (!text.empty()) {
        const ssize_t wrote = ::write(descriptor, text.data(), text.size());
        if (wrote < 0 && errno == EINTR) {
            continue;
        }
        if (wrote <= 0) {
            return false;
        }
        text.remove_prefix(static_cast<std::size_t>(wrote));
    }
    return true;
}

// Why the check could not run, on the error descriptor; CHECK_NOT_RUN.
int not_run(const CheckDescriptors& descriptors,
            std::string_view why) noexcept {
    // Best effort: the status says it all to the caller.
    (void)write_all(descriptors.error, "check: ");
    (void)write_all(descriptors.error, why);
    (void)write_all(descriptors.error, "\n");
    return CHECK_NOT_RUN;
}

// The input is a descriptor open read-only (13.1: the check can neither
// write its file through it nor open it again for writing); the loader
// then refuses anything but a regular file (a FIFO, a directory).
bool read_only(int descriptor) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    const int flags = ::fcntl(descriptor, F_GETFL);
    return flags >= 0 && (flags & O_ACCMODE) == O_RDONLY;
}

// The compile of the start, on a file the check has loaded: a protocol's or
// a HAL's (`compile_file`'s two forms).
using Compile = std::function<FileCompile(std::unique_ptr<conf::ExpandedConfig>,
                                          const ZoneSource&)>;

// The check, whichever compile it runs: the same arguments, loader, zones,
// range of codes and exit statuses for a protocol and a HAL (D-358).
int check(std::span<const std::string_view> arguments, const Compile& compile,
          conf::ProcessPredicate accepts, const CheckDescriptors& descriptors) {
    if (arguments.size() != 1 || arguments.front() != "--check") {
        // A path is refused too: the file comes as descriptor 3 (the
        // review of 8a-4, Q6).
        return not_run(descriptors,
                       "usage: --check, with the expanded file on "
                       "descriptor 3");
    }
    if (!read_only(descriptors.input)) {
        return not_run(descriptors,
                       "descriptor 3 is not a file open read-only");
    }
    conf::ExpandedLoadError where;
    Result<conf::ExpandedConfig> read =
        conf::read_expanded_file(descriptors.input, accepts, {}, &where);
    if (!read.ok()) {
        std::string why = "the expanded file is refused";
        if (read.status().code() != StatusCode::IO_ERROR &&
            read.status().code() != StatusCode::FAILED_PRECONDITION) {
            why += " at byte " + std::to_string(where.offset);
        }
        why += ": " + std::string(read.status().message());
        if (!where.reason.empty()) {
            why += ", " + where.reason;
        }
        return not_run(descriptors, why);
    }
    // The zones of the start (8a-3; the review of 8a-3, Q4).
    const DirectoryZones zones{std::string(zone_directory())};
    FileCompile compiled = compile(
        std::make_unique<conf::ExpandedConfig>(std::move(read.value())), zones);
    if (compiled.status.code() == StatusCode::RESOURCE_EXHAUSTED) {
        return not_run(descriptors, "out of memory");
    }
    if (!compiled.status.ok() && zones.transient_failure()) {
        // A zone file not readable now is no refusal of the tree (D-213).
        return not_run(descriptors, "a zone file cannot be read now");
    }
    const bool refused =
        !compiled.status.ok() || compiled.report.error_count > 0;
    // The configuration is not needed: freed before the output is made.
    compiled.config.reset();
    const conf::CheckLines lines = conf::check_mode_lines(compiled.report);
    if (lines.code_out_of_range.has_value()) {
        // 13.1: a check writes only codes of its range; one outside it is
        // a fault of the driver, never a refusal of the tree (the review
        // of PR 260).
        return not_run(descriptors,
                       "the compile gave code " +
                           std::to_string(*lines.code_out_of_range) +
                           ", which a check may not give");
    }
    if (refused && lines.errors_written == 0) {
        // 13.1: exit 1 has at least one error line (the review of 8a-4).
        return not_run(descriptors,
                       "the compile failed without an error to report: " +
                           std::string(compiled.status.message()));
    }
    if (!write_all(descriptors.output, lines.text)) {
        return not_run(descriptors, "standard output cannot be written");
    }
    return refused ? CHECK_REFUSED : CHECK_ACCEPTED;
}

// `check` with its faults as statuses: never throws.
int guarded_check(std::span<const std::string_view> arguments,
                  const Compile& compile, conf::ProcessPredicate accepts,
                  const CheckDescriptors& descriptors) noexcept {
    try {
        return check(arguments, compile, accepts, descriptors);
    } catch (const std::bad_alloc&) {
        return not_run(descriptors, "out of memory");
    } catch (...) {
        return not_run(descriptors, "an internal fault");
    }
}

}  // namespace

int run_check(std::span<const std::string_view> arguments,
              const FrameProtocol& protocol, conf::ProcessPredicate accepts,
              const CheckDescriptors& descriptors) noexcept {
    return guarded_check(
        arguments,
        [&protocol](std::unique_ptr<conf::ExpandedConfig> file,
                    const ZoneSource& zones) {
            return compile_file(std::move(file), protocol, zones);
        },
        accepts, descriptors);
}

int run_check(std::span<const std::string_view> arguments, const Hal& hal,
              conf::ProcessPredicate accepts,
              const CheckDescriptors& descriptors) noexcept {
    return guarded_check(
        arguments,
        [&hal](std::unique_ptr<conf::ExpandedConfig> file,
               const ZoneSource& zones) {
            return compile_file(std::move(file), hal, zones);
        },
        accepts, descriptors);
}

bool asks_for_check(std::span<const std::string_view> arguments) noexcept {
    return !arguments.empty() && arguments.front() == "--check";
}

bool argv_asks_for_check(std::span<const char* const> argv) noexcept {
    if (argv.size() < 2 || argv[1] == nullptr) {
        return false;
    }
    const std::array<std::string_view, 1> first{argv[1]};
    return asks_for_check(first);
}

}  // namespace scada::driver
