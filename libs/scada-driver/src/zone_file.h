#ifndef SCADA_DRIVER_SRC_ZONE_FILE_H
#define SCADA_DRIVER_SRC_ZONE_FILE_H

// Reading a zone file beneath the zone directory (decision D-130; coding
// standard 10: a path is built from a validated name under a fixed
// directory, and the resolved path is checked to stay inside it).

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <cerrno>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scada::driver::detail {

// How the file is opened beneath the directory.
enum class BeneathMethod : std::uint8_t {
    // openat2 with RESOLVE_BENEATH (Linux 5.6; the minimum kernel is 5.16),
    // falling back to RESOLVED where the call is not available (ENOSYS).
    AUTOMATIC = 1,
    // The path resolved in user space, checked to lie inside the directory,
    // then opened without following a link (for tests of the fallback).
    RESOLVED,
};

// Reads the file `zone_name` (a name `is_zone_name` accepts) beneath
// `directory`, an absolute path. A link inside the directory is followed
// while its target stays beneath it; one that leads out is refused with
// PERMISSION_DENIED. Fails with NOT_FOUND for no such file, DATA_CORRUPT for
// a file that is not a regular file or is larger than TZIF_MAX_BYTES,
// UNAVAILABLE when every one of OPENAT2_ATTEMPTS lookups was interrupted by a
// rename (#216), IO_ERROR otherwise. Opens with O_NONBLOCK, so that a FIFO
// never blocks.
[[nodiscard]] Result<std::vector<std::byte>> read_zone_file_beneath(
    const std::string& directory, std::string_view zone_name,
    BeneathMethod method);

// How often openat2 is tried for one file (decision D-173). With
// RESOLVE_BENEATH the kernel fails a lookup through `..` with EAGAIN when
// any rename on the system ran during it; another lookup usually succeeds.
constexpr int OPENAT2_ATTEMPTS = 8;

// A descriptor, or -1 with the error of the call that failed.
struct Opened {
    int descriptor = -1;
    int error = 0;
};

// Calls `open_once` (returning an Opened) until it gives anything but
// EAGAIN, at most OPENAT2_ATTEMPTS times, and returns its last result.
template <typename OpenOnce>
[[nodiscard]] Opened open_retrying(OpenOnce open_once) noexcept {
    Opened opened = open_once();
    for (int attempt = 1; attempt < OPENAT2_ATTEMPTS && opened.error == EAGAIN;
         ++attempt) {
        opened = open_once();
    }
    return opened;
}

// The status of a failed open with error `error`: NOT_FOUND, PERMISSION_DENIED
// (outside the directory), UNAVAILABLE (EAGAIN) or IO_ERROR.
[[nodiscard]] Status open_failure(int error) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_ZONE_FILE_H
