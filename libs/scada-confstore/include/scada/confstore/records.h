#ifndef SCADA_CONFSTORE_RECORDS_H
#define SCADA_CONFSTORE_RECORDS_H

// The files `scada-conf` writes beside the versions (configuration schemas
// contract 13.2, 13.4, 13.6): `meta.json` of a version, `apply.json` of the
// store, and the entries of `history`. Each is written and read in the
// strings-only JSON subset of `scada/common/json_strings.h` (D-191), with
// its keys in a fixed order. The readers take untrusted bytes: a file
// edited by hand, cut short or of another format is refused whole, never
// half read. Decision D-194 records the formats. Each kind keeps its own
// `format_version`: a record is written in version 2 only when it uses what
// version 1 lacks (the switch back at boot of 0.16; D-215), so a store that
// never had one stays readable by a build from before it.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace scada::confstore {

// The bounds of a field, checked by the writers and the readers alike.
inline constexpr std::size_t MAX_COMMENT_BYTES = 1024;
inline constexpr std::size_t MAX_USER_NAME_BYTES = 32;
inline constexpr std::size_t MAX_BUILD_BYTES = 128;
inline constexpr std::size_t MAX_PROTOCOLS = 64;
inline constexpr std::size_t MAX_RECORD_PROCESSES = 1024;
inline constexpr std::size_t MAX_WARNINGS = 100;
inline constexpr std::size_t MAX_WARNING_BYTES = 512;
// The warnings of one validation that a `started` entry may count beyond
// those it holds.
inline constexpr std::uint64_t MAX_WARNINGS_OMITTED = 1'000'000'000;
// The largest uid: `(uid_t) -1` is "no uid" to the kernel.
inline constexpr std::uint32_t MAX_UID = 4'294'967'294U;
// 9999-12-31T23:59:59.999Z in milliseconds since the Unix epoch.
inline constexpr std::int64_t MAX_TIME_MS = 253'402'300'799'999;
// `/proc/sys/kernel/random/boot_id`: 36 characters, lower-case hexadecimal
// in groups of 8, 4, 4, 4 and 12 separated by `-`.
inline constexpr std::size_t BOOT_ID_BYTES = 36;
// 24 hours: no apply step is waited for longer.
inline constexpr std::uint64_t MAX_ELAPSED_MS = 86'400'000;

// The largest file of each kind; a reader refuses a larger one before
// reading it.
inline constexpr std::size_t MAX_META_BYTES = std::size_t{64} << 10U;
// The bound of `validator` (D-271).
inline constexpr std::size_t MAX_VALIDATOR_BYTES = 512;
inline constexpr std::size_t MAX_APPLY_BYTES = std::size_t{64} << 10U;
inline constexpr std::size_t MAX_HISTORY_ENTRY_BYTES = std::size_t{128} << 10U;
// `history` is renamed to `history.1` before an entry would take it past
// this (13.2), so neither file is ever larger.
inline constexpr std::size_t MAX_HISTORY_BYTES = std::size_t{4} << 20U;

// The SHA-256 digests `config_id` (12.8) and `config_hash` (12.7) are 64
// lower-case hexadecimal digits in these files, as in the expanded file.
inline constexpr std::size_t DIGEST_TEXT_BYTES = 64;

// Who committed: the real uid of the committing process and the user name it
// mapped to when it committed (13, "who scada-conf is").
struct Author {
    std::uint32_t uid = 0;
    std::string name;

    friend bool operator==(const Author&, const Author&) = default;
};

// The build of a protocol's driver executable that ran the check of a
// version (13.1, "after a driver update").
struct CheckedBuild {
    std::string protocol;
    std::string build;

    friend bool operator==(const CheckedBuild&, const CheckedBuild&) = default;
};

// `meta.json` of a version (13.2).
struct Meta {
    VersionNumber version = 0;
    // The version that was active when this one was committed; none for the
    // first.
    std::optional<VersionNumber> parent;
    Author author;
    std::int64_t time_ms = 0;
    std::string comment;
    std::string config_id;
    std::string config_hash;
    // The `format_version` of the expanded files of this version (13.3).
    std::string expanded_format;
    // By protocol, in byte order, each once.
    std::vector<CheckedBuild> checked;

    friend bool operator==(const Meta&, const Meta&) = default;
};

// The kind of apply (13.4).
enum class ApplyKind : std::uint8_t { RELOAD, RESTART };

// The state of the last apply (13.4, 13.5), then its result (13.6).
enum class ApplyState : std::uint8_t {
    STARTED,
    REVERTING,
    APPLIED,
    LATE,
    FAILED,
    NOT_APPLIED,
    INCOMPLETE,
    // The switch back at boot of a version `scada-tagd` refused (13.5,
    // 0.16): moving, then done. Neither is a result; written in version 2.
    REVERTING_AT_BOOT,
    SWITCHED_BACK,
};

// True for the states that are a result of 13.6: APPLIED, LATE, FAILED,
// NOT_APPLIED and INCOMPLETE.
[[nodiscard]] bool is_result(ApplyState state) noexcept;
// True for the states of a switch back at boot.
[[nodiscard]] bool is_boot_switch(ApplyState state) noexcept;
// True for the states no one finishes: a result, and SWITCHED_BACK (13.4).
[[nodiscard]] bool is_final(ApplyState state) noexcept;
// A `boot_id` in the form of BOOT_ID_BYTES.
[[nodiscard]] bool is_boot_id(std::string_view text) noexcept;

// How a process reported in an apply (13.5 R3, G5; 13.6).
struct ProcessReport {
    std::string process;
    // From the switch of `active` to its report with the new `config_id`;
    // none if it did not report.
    std::optional<std::uint64_t> elapsed_ms;
    // Its last `config_state` (0 to 3); none if it has none.
    std::optional<std::uint8_t> config_state;

    friend bool operator==(const ProcessReport&,
                           const ProcessReport&) = default;
};

// `apply.json` (13.4, 13.5, 13.6).
struct ApplyRecord {
    VersionNumber version = 0;
    // The version `active` named before; none at the first start.
    std::optional<VersionNumber> previous;
    ApplyKind kind = ApplyKind::RELOAD;
    // The processes of the tag set the install tree does not ship (13.6),
    // in byte order, each once.
    std::vector<std::string> not_installed;
    ApplyState state = ApplyState::STARTED;
    std::int64_t started_ms = 0;
    // When the result was recorded: present exactly when `state` is final
    // (`is_final`).
    std::optional<std::int64_t> finished_ms;
    // The version a switch back goes to: for REVERTING (G2 refused, the
    // previous version), kept with the FAILED that follows it; for
    // REVERTING_AT_BOOT and SWITCHED_BACK, the newest `applied` or `late`
    // version. Absent otherwise.
    std::optional<VersionNumber> revert_to;
    // The boot whose `scada-tagd` refused `version`: present exactly for
    // REVERTING_AT_BOOT and SWITCHED_BACK.
    std::optional<std::string> boot_id;
    // The result was waited for again after a restart (13.5, power cut).
    bool after_restart = false;
    // By process, in byte order, each once.
    std::vector<ProcessReport> reports;

    friend bool operator==(const ApplyRecord&, const ApplyRecord&) = default;
};

// Why a version was committed (13.2): the origin of its `started` entry.
enum class Origin : std::uint8_t {
    COMMIT,
    ROLLBACK,   // `rollback_of` names the version restored
    UID,        // automatic: a service uid changed
    FORMAT,     // automatic: the expanded format changed
    INITIAL,    // automatic: the first start
    GENERATED,  // automatic: the generated tags changed (D-271)
};

// The first entry of a commit in `history`, written before the link moves
// (13.2).
struct StartedEntry {
    VersionNumber version = 0;
    std::optional<VersionNumber> parent;
    Author author;
    std::int64_t time_ms = 0;
    std::string comment;
    ApplyKind kind = ApplyKind::RELOAD;
    std::vector<std::string> not_installed;
    // The warnings of the validation, at most MAX_WARNINGS of at most
    // MAX_WARNING_BYTES each; `set_warnings` fits them.
    std::vector<std::string> warnings;
    // The warnings not held in `warnings`.
    std::uint64_t warnings_omitted = 0;
    Origin origin = Origin::COMMIT;
    // Present exactly when `origin` is ROLLBACK; older than `version`.
    std::optional<VersionNumber> rollback_of;

    friend bool operator==(const StartedEntry&, const StartedEntry&) = default;
};

// Puts the warnings of a validation into `entry` so that they never refuse
// a commit (D-194): the first MAX_WARNINGS, each cut to MAX_WARNING_BYTES
// on a UTF-8 boundary, a control character replaced by `?` and an empty one
// by `(empty)`; the rest counted in `warnings_omitted`. RESOURCE_EXHAUSTED
// if memory runs out; `entry` is then unchanged.
[[nodiscard]] Status set_warnings(StartedEntry& entry,
                                  std::span<const std::string> warnings);

// The one result entry of a version in `history` (13.2, 13.6).
struct ResultEntry {
    VersionNumber version = 0;
    std::int64_t time_ms = 0;
    // Always a result (`is_result`).
    ApplyState result = ApplyState::APPLIED;
    bool after_restart = false;
    std::vector<ProcessReport> reports;
    // The version `active` went back to after a refused G2 (13.5): only
    // with FAILED.
    std::optional<VersionNumber> switched_back_to;
    // The last version known to be good: the newest whose result was
    // `applied` or `late`; not newer than `version`.
    std::optional<VersionNumber> last_good;

    friend bool operator==(const ResultEntry&, const ResultEntry&) = default;
};

// The switch back at boot of a version `scada-tagd` refused (13.2, 13.5;
// 0.16): written in version 2, once per refused version and boot.
struct SwitchBackEntry {
    // The version `scada-tagd` refused, and the one `active` went back to.
    VersionNumber refused = 0;
    VersionNumber target = 0;
    std::int64_t time_ms = 0;
    std::string boot_id;
    // Free text, at most MAX_COMMENT_BYTES.
    std::string reason;

    friend bool operator==(const SwitchBackEntry&,
                           const SwitchBackEntry&) = default;
};

// One line of `history`.
using HistoryEntry = std::variant<StartedEntry, ResultEntry, SwitchBackEntry>;

// The file's text: one object, ending in a line break. Every writer and
// reader returns RESOURCE_EXHAUSTED when memory runs out. INVALID_ARGUMENT for
// a record a reader would refuse (a field out of its bounds, a list out of
// order); nothing is written then.
[[nodiscard]] Result<std::string> write_meta(const Meta& meta);
[[nodiscard]] Result<std::string> write_apply_record(const ApplyRecord& record);

// One entry as one line, ending in a line break, so that `history` is
// appended to a line at a time. INVALID_ARGUMENT as above. Every entry
// within the bounds of its fields fits MAX_HISTORY_ENTRY_BYTES.
[[nodiscard]] Result<std::string> write_history_entry(
    const HistoryEntry& entry);

// The readers. DATA_CORRUPT for bytes outside the format (a field missing,
// out of order, out of its bounds or of the wrong type; a list out of
// order); OUT_OF_RANGE for input over the file's bound; UNSUPPORTED for
// another `format_version`.
[[nodiscard]] Result<Meta> read_meta(std::string_view text);

// The file identity of the validation child's executable (13.2, D-271):
// what `stat` gives for it. Any reinstall or update of the file changes it.
struct ValidatorIdentity {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::uint64_t size = 0;
    std::uint64_t mtime_ns = 0;  // modification time, ns since the epoch

    friend bool operator==(const ValidatorIdentity&,
                           const ValidatorIdentity&) = default;
};

// `validator` of a version (13.2, D-271): one object, format 1, with the
// four fields as decimal text. The reader's codes as above.
[[nodiscard]] Result<std::string> write_validator(
    const ValidatorIdentity& identity);
[[nodiscard]] Result<ValidatorIdentity> read_validator(std::string_view text);
[[nodiscard]] Result<ApplyRecord> read_apply_record(std::string_view text);

// A whole `history` or `history.1` file.
struct History {
    std::vector<HistoryEntry> entries;
    // The bytes up to the end of the last complete line. An append after a
    // power cut starts here: what follows was never a reported entry.
    std::size_t complete_bytes = 0;
    // Bytes after the last line break: an append that a power cut cut
    // short. They are not an entry and are not read.
    bool torn_tail = false;
};

// Where `read_history` refused a file.
struct HistoryError {
    // The byte offset and the 1-based number of the refused line.
    std::size_t offset = 0;
    std::size_t line = 0;
};

// Each complete line must be an entry, or the file is refused
// (DATA_CORRUPT, or UNSUPPORTED for a line of another format version), and
// `error`, if given, says where; 102b-2 gives the repair path (D-194). A
// torn tail is reported, not refused: the bytes after the last line feed,
// and a last line that holds a NUL byte, the zeros a power cut can leave.
// OUT_OF_RANGE over MAX_HISTORY_BYTES.
[[nodiscard]] Result<History> read_history(std::string_view text,
                                           HistoryError* error = nullptr);

// The texts of the enumerators, as the files hold them.
[[nodiscard]] std::string_view to_text(ApplyKind kind) noexcept;
[[nodiscard]] std::string_view to_text(ApplyState state) noexcept;
[[nodiscard]] std::string_view to_text(Origin origin) noexcept;

}  // namespace scada::confstore

#endif  // SCADA_CONFSTORE_RECORDS_H
