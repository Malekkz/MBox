#ifndef SCADA_TAGD_REFUSED_RECORD_H
#define SCADA_TAGD_REFUSED_RECORD_H

// The record `scada-tagd` writes when it refuses the tag set of `active`
// with no generation to keep (configuration schemas contract 13.5, "G2
// refused with no generation"; decision D-227). `scada-conf` reads it with
// its own strict reader (libscada-confcommit's `read_tagd_refusal`), which
// this library does not link: a test checks that the reader takes what
// this writer writes. Private to libscada-tagd.

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace scada::tagd {

// The directory only `scada-tagd` writes, made at boot by the tmpfiles line
// `d /run/scada/tagd 0750 scada-tagd scada -`, and the record in it (13.5).
inline constexpr std::string_view RUN_DIR = "/run/scada/tagd";
inline constexpr std::string_view REFUSED_NAME = "refused.json";
inline constexpr std::string_view REFUSED_TEMPORARY_NAME = "refused.json.tmp";
// Where this boot's id is read from (13.5).
inline constexpr std::string_view BOOT_ID_PATH =
    "/proc/sys/kernel/random/boot_id";

// The bounds of 13.5: the whole file and its `reason`.
inline constexpr std::size_t MAX_REFUSED_BYTES = 4096;
inline constexpr std::size_t MAX_REFUSED_REASON_BYTES = 1024;

// What the record says.
struct Refusal {
    // The refused tag set's, 64 lower-case hexadecimal digits.
    std::string config_hash;
    // This boot's, as `read_boot_id` gives it.
    std::string boot_id;
    // Milliseconds since 1970, UTC.
    std::int64_t time_ms = 0;
    // Free text; a byte that starts no valid UTF-8 sequence, and a control
    // character, replaced by `?`, then cut to MAX_REFUSED_REASON_BYTES
    // between two characters.
    std::string reason;
};

// The record's bytes: an object with exactly the keys `format`
// (`scada-tagd-refused`), `format_version` (`1`), `config_hash`, `boot_id`,
// `time_ms` (decimal digits) and `reason`, in the strings-only JSON subset
// of 13.3 (D-191), and a line feed. INVALID_ARGUMENT if `config_hash` is
// not 64 lower-case hexadecimal digits, `boot_id` is empty or not printable
// ASCII, or `time_ms` is negative.
[[nodiscard]] Result<std::string> refusal_text(const Refusal& refusal);

// Writes the record into the directory open as `dir_fd`: the temporary
// file is removed if it is there, created with O_EXCL and O_NOFOLLOW, given
// mode 0640 by fchmod (whatever the umask), written whole and renamed over
// `refused.json`. A link at either name is never followed: the rename
// replaces the link itself. The temporary file is removed on a failure.
// IO_ERROR or RESOURCE_EXHAUSTED with `detail` saying what failed.
[[nodiscard]] Status write_refusal(int dir_fd, const Refusal& refusal,
                                   std::string& detail);

// Removes the record from the directory open as `dir_fd`, and a leftover
// temporary file; done if there is none (13.5: before any build, and once a
// generation is built). IO_ERROR with `detail` if it cannot.
[[nodiscard]] Status remove_refusal(int dir_fd, std::string& detail);

// This boot's id from `path`, without its line feed: printable ASCII of
// at most 64 bytes. IO_ERROR or INVALID_ARGUMENT with `detail` otherwise.
[[nodiscard]] Result<std::string> read_boot_id(const std::string& path,
                                               std::string& detail);

}  // namespace scada::tagd

#endif  // SCADA_TAGD_REFUSED_RECORD_H
