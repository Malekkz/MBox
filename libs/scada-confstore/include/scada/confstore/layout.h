#ifndef SCADA_CONFSTORE_LAYOUT_H
#define SCADA_CONFSTORE_LAYOUT_H

// The names of the version store (configuration schemas contract 13.2):
// what lies under `/var/lib/scada/conf/` and how a version is named. Names
// only; nothing here touches the file system.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace scada::confstore {

// The number of a committed version: 1, 2, 3 and on (13.2).
using VersionNumber = std::uint64_t;

// The largest version number: 18 decimal digits, so that a name is parsed
// without overflow. At one commit a second it is never reached.
inline constexpr VersionNumber MAX_VERSION = 999'999'999'999'999'999;

// Where the store lives on a unit (13.2). Tests pass another root.
inline constexpr std::string_view DEFAULT_STORE_ROOT = "/var/lib/scada/conf";

// Entries of the store's root.
inline constexpr std::string_view VERSIONS_DIR = "versions";
inline constexpr std::string_view ACTIVE_LINK = "active";
inline constexpr std::string_view ACTIVE_TMP = "active.tmp";
inline constexpr std::string_view APPLY_FILE = "apply.json";
inline constexpr std::string_view APPLY_TMP = "apply.json.tmp";
inline constexpr std::string_view HISTORY_FILE = "history";
inline constexpr std::string_view HISTORY_OLD = "history.1";
inline constexpr std::string_view LOCK_FILE = "lock";
inline constexpr std::string_view STAGING_DIR = "staging";
// The new staged tree while `scadactl config stage` writes it, then the old
// one once the two are exchanged (13.2, 0.15); recovery removes it.
inline constexpr std::string_view STAGING_TMP = "staging.tmp";
// The copy of the active tree an automatic commit validates (0.16, 13.2):
// made, validated and removed under the store lock; recovery removes a
// leftover one.
inline constexpr std::string_view RECHECKED_TMP = "rechecked.tmp";
// The files of stage 7's checks while they run (13.1), one per check,
// removed after it; what a process that died left, `--recover` removes.
inline constexpr std::string_view CHECK_DIR = "check";

// Entries of a version directory.
inline constexpr std::string_view TREE_DIR = "tree";
inline constexpr std::string_view META_FILE = "meta.json";
inline constexpr std::string_view TAG_SET_FILE = "tag-set.json";
inline constexpr std::string_view TAG_SET_NAMES_FILE = "tag-set-names.json";
inline constexpr std::string_view EXPANDED_DIR = "expanded";
// The build of the validation child that validated the version (13.2,
// D-271); none in a version made before 0.21. A file of its own, so that
// `meta.json` stays format 1 and a build from before 0.21, which reads a
// version's files by name, is never locked out.
inline constexpr std::string_view VALIDATOR_BUILD_FILE = "validator-build";

// What an entry of `versions/` is (13.2, 13.4).
enum class EntryKind : std::uint8_t {
    VERSION,    // `<n>`: a committed version
    TEMPORARY,  // `<n>.tmp`: commit step 1 not finished
    REMOVING,   // `<n>.del`: retention or recovery is removing it
    OTHER,      // anything else; the store never writes it
};

struct VersionEntry {
    EntryKind kind = EntryKind::OTHER;
    // The number in the name; 0 for OTHER.
    VersionNumber number = 0;
};

// The number that `text` names: 1 to MAX_VERSION in decimal, with no sign,
// no leading zero and nothing else. Empty for anything else.
[[nodiscard]] std::optional<VersionNumber> parse_version_number(
    std::string_view text) noexcept;

// What the entry `name` of `versions/` is.
[[nodiscard]] VersionEntry classify_version_entry(
    std::string_view name) noexcept;

// `<n>`, `<n>.tmp` and `<n>.del`. `number` must be 1 to MAX_VERSION.
[[nodiscard]] std::string version_name(VersionNumber number);
[[nodiscard]] std::string temporary_name(VersionNumber number);
[[nodiscard]] std::string removing_name(VersionNumber number);

// The target of `active` for version `number`: `versions/<n>`, relative to
// the store's root, so that the store can be moved or mounted elsewhere.
[[nodiscard]] std::string link_target(VersionNumber number);

// The version a target of `active` names. Only the exact form `link_target`
// writes is accepted; anything else is empty.
[[nodiscard]] std::optional<VersionNumber> parse_link_target(
    std::string_view target) noexcept;

// `expanded/<process>.json`, relative to a version directory (13.3).
// `process` must be a process name (`is_process_name`).
[[nodiscard]] std::string expanded_file_path(std::string_view process);

// A process name of the tag set (configuration schemas 12.2): `tagd`,
// `control`, `cmd`, `alarm`, `hist`, `api`, `audit`, `io`, or
// `drv-<protocol>` for a protocol other than `io`, whose process is `io`.
// The rule of `libscada-conf`, which this library does not link (D-190).
[[nodiscard]] bool is_process_name(std::string_view text) noexcept;

// A protocol name: `[a-z0-9]+`, 1 to 10 bytes, as `libscada-conf` checks it.
[[nodiscard]] bool is_protocol_name(std::string_view text) noexcept;

}  // namespace scada::confstore

#endif  // SCADA_CONFSTORE_LAYOUT_H
