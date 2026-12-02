#ifndef SCADA_CONFCOMMIT_REFUSED_H
#define SCADA_CONFCOMMIT_REFUSED_H

// The record `scada-tagd` writes when it refuses the tag set of `active`
// at its start with no generation to keep (configuration schemas contract
// 13.5, "G2 refused with no generation"; ruled by the lead on #223;
// decision D-210). The reader takes it as a refusal only if every check
// holds; anything else counts as no record, and says why for the log, so
// that a malformed, stale or foreign file never causes a switch back.

#include <sys/types.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace scada::confcommit {

// Where the record and this boot's id are on a unit (13.5).
inline constexpr std::string_view TAGD_REFUSED_PATH =
    "/run/scada/tagd/refused.json";
inline constexpr std::string_view BOOT_ID_PATH =
    "/proc/sys/kernel/random/boot_id";

// The bounds of 13.5: the file and its `reason`.
inline constexpr std::size_t MAX_REFUSED_BYTES = 4096;
inline constexpr std::size_t MAX_REFUSED_REASON_BYTES = 1024;
// The file's mode (13.5).
inline constexpr mode_t REFUSED_MODE = 0640;

// Where to look; a test gives its own paths and its own uid.
struct RefusedRecordPlace {
    std::string path{TAGD_REFUSED_PATH};
    // The uid of `scada-tagd`, which must own the file.
    uid_t tagd_uid = 0;
    std::string boot_id_path{BOOT_ID_PATH};
};

// A record that passed every check.
struct RefusedRecord {
    std::string config_hash;
    std::string boot_id;
    std::string time_ms;
    std::string reason;
};

// What a look found.
struct RefusalReading {
    // Present only for a record that passed every check.
    std::optional<RefusedRecord> record;
    // Why a file that is there was not taken, for the log; empty when there
    // is no file or the record was taken.
    std::string ignored;
};

// Looks for the record at `place.path`: opened with `O_NOFOLLOW` and
// `O_NONBLOCK` (a FIFO in its place cannot hang the reader), and taken only
// if, through the opened descriptor, it is a regular file owned by
// `place.tagd_uid` with mode 0640 and at most MAX_REFUSED_BYTES, it reads
// whole within that bound, it is an object in the strings-only JSON subset
// (D-191) with exactly the keys `format` (`scada-tagd-refused`),
// `format_version` (`1`), `config_hash` (64 lower-case hexadecimal digits,
// equal to `active_config_hash`), `boot_id` (this boot's, read from
// `place.boot_id_path`), `time_ms` (decimal digits) and `reason` (at most
// MAX_REFUSED_REASON_BYTES), each once. Never fails: what cannot be read is
// no record.
[[nodiscard]] RefusalReading read_tagd_refusal(
    const RefusedRecordPlace& place, std::string_view active_config_hash);

}  // namespace scada::confcommit

#endif  // SCADA_CONFCOMMIT_REFUSED_H
