#ifndef SCADA_DRIVER_SRC_RUNNING_CONFIG_H
#define SCADA_DRIVER_SRC_RUNNING_CONFIG_H

// The configuration `scada-io` last served, kept in its runtime directory
// for its stop step (#107 slice 107-c2b-2, D-354). After a crash nothing
// else names it: `current` and `active` may already name the next one,
// whose lines and safe values can differ.
//
// `scada-io` replaces the file before it opens a line under a new
// configuration, or before a live reload applies a new version to the open
// lines, and never otherwise. The step reads it as
// untrusted input. Main thread only; not real-time.

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace scada::driver::detail {

inline constexpr std::string_view RUNNING_NAME = "running";
inline constexpr std::string_view RUNNING_TEMPORARY_NAME = "running.tmp";
// The largest file read.
inline constexpr std::size_t MAX_RUNNING_BYTES = 256;

struct RunningConfig {
    // Lower-case hex, as in the version's `meta.json`.
    std::string config_id;
    std::string config_hash;
    std::uint64_t generation = 0;

    friend bool operator==(const RunningConfig&,
                           const RunningConfig&) = default;
};

// Why a file gives no configuration: REASON of the step's record.
enum class RunningFailure : std::uint8_t {
    MISSING,  // no file, or no directory
    REFUSED,  // cannot be read, not a file to trust, or not the format
    VERSION,  // the format's name with a version this build does not know
};
[[nodiscard]] std::string_view name_of(RunningFailure failure) noexcept;

using RunningRead = std::variant<RunningConfig, RunningFailure>;

// The file's text: four lines, each ended by '\n', with nothing before,
// between or after:
//   scada-io-running 1
//   config_id <64 lower-case hex digits>
//   config_hash <64 lower-case hex digits>
//   generation <decimal, no leading zero>
// INVALID_ARGUMENT when a hash is not of that form. May throw
// std::bad_alloc.
[[nodiscard]] Result<std::string> running_text(const RunningConfig& config);

// The configuration of `text`, which must be exactly what `running_text`
// writes. May throw std::bad_alloc.
[[nodiscard]] RunningRead parse_running(std::string_view text);

// Replaces the file in the existing directory `directory` atomically and
// durably: a temporary file beside it, mode 0640, synced, renamed over it,
// and the directory synced. On an error `detail` says which step failed;
// before the rename the old file is as it was. May throw std::bad_alloc.
[[nodiscard]] Status write_running(const std::string& directory,
                                   const RunningConfig& config,
                                   std::string& detail);

// Reads the file in `directory`. Refused when `directory` itself is a link
// or no directory, and unless the file is a regular one (never through a
// link), owned by `owner`, without a write bit for group
// or others, and at most MAX_RUNNING_BYTES long. May throw std::bad_alloc.
[[nodiscard]] RunningRead read_running(const std::string& directory,
                                       uid_t owner);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_RUNNING_CONFIG_H
