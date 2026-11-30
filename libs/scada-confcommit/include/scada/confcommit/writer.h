#ifndef SCADA_CONFCOMMIT_WRITER_H
#define SCADA_CONFCOMMIT_WRITER_H

// Writing the version store (configuration schemas contract 13.2, 13.4,
// 13.5): a commit's steps 1 to 3, the history, `apply.json`, the switch of
// `active`, retention and the part of start-time recovery that needs no
// service (`scada-conf --recover`). Every function here is called with the
// store lock held (13.2), which it takes as a reference so that it cannot
// be called without one. Decision D-196.
//
// What is written comes from the caller, already validated: this library
// does not link `libscada-conf` (D-190); it writes bytes, names and records
// and checks their form, not the configuration in them.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace scada::confcommit {

using confstore::VersionNumber;

// Who owns what is written: root and group `scada` on a unit (13.2); a
// test passes its own uid and gid.
struct StoreOwner {
    uid_t uid = 0;
    gid_t gid = 0;
};

// The modes of 13.2: directories 2750, files 0640.
inline constexpr mode_t DIRECTORY_MODE = 02750;
inline constexpr mode_t FILE_MODE = 0640;

// The bounds of a tree to write, those of configuration schemas 1.3, so
// that a caller's mistake cannot fill the disk.
inline constexpr std::size_t MAX_TREE_FILES = 20'000;
inline constexpr std::size_t MAX_TREE_PATH_BYTES = 1024;
inline constexpr std::size_t MAX_TREE_DEPTH = 16;
inline constexpr std::size_t MAX_NAME_BYTES = 255;

// A file of the configuration tree: its path below `tree/`, `/` between
// names, and its bytes.
struct TreeFile {
    std::string path;
    std::string bytes;
};

// The expanded file of one process (13.3).
struct ExpandedFile {
    std::string process;
    std::string bytes;
};

// What a commit writes into the new version (13.2) and its history entry.
struct CommitRequest {
    std::vector<TreeFile> tree;
    std::string tag_set;
    std::string tag_set_names;
    std::vector<ExpandedFile> expanded;

    confstore::Author author;
    std::int64_t time_ms = 0;
    std::string comment;
    std::string config_id;
    std::string config_hash;
    std::string expanded_format;
    std::vector<confstore::CheckedBuild> checked;

    confstore::ApplyKind kind = confstore::ApplyKind::RELOAD;
    std::vector<std::string> not_installed;
    // Any warnings; `set_warnings` fits them (D-194).
    std::vector<std::string> warnings;
    confstore::Origin origin = confstore::Origin::COMMIT;
    std::optional<VersionNumber> rollback_of;
};

// The number the next version gets: one more than the highest found in
// `history`, `history.1` and `versions/` (`<n>`, `<n>.tmp`, `<n>.del`), so
// that no number is given twice (13.2). DATA_CORRUPT for a history that
// cannot be read; OUT_OF_RANGE past MAX_VERSION.
[[nodiscard]] Result<VersionNumber> next_version_number(
    const confstore::Store& store);

// Appends `entry` to `history` as one line, written with one write and
// `fsync`ed (13.2). Bytes after the last line feed, and a last line holding
// a NUL byte, are first truncated away; before the line would take
// `history` past MAX_HISTORY_BYTES, `history` is renamed over `history.1`.
// A new file belongs to `owner`, mode 0640.
[[nodiscard]] Status append_history(const confstore::Store& store,
                                    const confstore::StoreLock& lock,
                                    const confstore::HistoryEntry& entry,
                                    const StoreOwner& owner,
                                    FileOps& ops = system_file_ops());

// Whether the history (`history.1`, then `history`) holds the result entry
// of `version`, so that it is written at most once (13.2).
[[nodiscard]] Result<bool> has_result(const confstore::Store& store,
                                      VersionNumber version);

// Writes `apply.json` by `apply.json.tmp`, `fsync` and rename, then
// `fsync`s the store's root (13.4 step 3).
[[nodiscard]] Status write_apply(const confstore::Store& store,
                                 const confstore::StoreLock& lock,
                                 const confstore::ApplyRecord& record,
                                 const StoreOwner& owner,
                                 FileOps& ops = system_file_ops());

// Points `active` at `versions/<version>` by a link `active.tmp` renamed
// over it, then `fsync`s the store's root (13.4 step 3, 13.5).
[[nodiscard]] Status switch_active(const confstore::Store& store,
                                   const confstore::StoreLock& lock,
                                   VersionNumber version,
                                   FileOps& ops = system_file_ops());

// A commit's steps 1 to 3 (13.4): the version written as `<n>.tmp`, each
// file and then each directory `fsync`ed, deepest first; renamed to `<n>`
// and `versions/` `fsync`ed; the `started` history entry appended (if it
// cannot be, the version is removed by way of `<n>.del` and nothing else
// is touched); `apply.json` written `started`; `active` switched. Returns
// the new version's number. FAILED_PRECONDITION (APPLY_IN_PROGRESS) while
// `apply.json` says `started` or `reverting`: the caller finishes that
// record first (13.4). INVALID_ARGUMENT for a request outside its form (a
// tree path, a process name, a field the records refuse).
[[nodiscard]] Result<VersionNumber> commit(const confstore::Store& store,
                                           const confstore::StoreLock& lock,
                                           const CommitRequest& request,
                                           const StoreOwner& owner,
                                           FileOps& ops = system_file_ops());

// Removes `version` in two steps (13.2): renamed to `<n>.del`, `versions/`
// `fsync`ed, then its contents and the directory removed.
[[nodiscard]] Status remove_version(const confstore::Store& store,
                                    const confstore::StoreLock& lock,
                                    VersionNumber version,
                                    FileOps& ops = system_file_ops());

// Retention (13.2): keeps the newest `keep` versions, the active one and
// the newest whose `config_hash` is `current_config_hash`; removes the
// others, oldest first. Returns the numbers removed. A version that cannot
// be read is kept and not counted toward `keep`: retention never deletes
// what it does not understand.
[[nodiscard]] Result<std::vector<VersionNumber>> apply_retention(
    const confstore::Store& store, const confstore::StoreLock& lock,
    std::size_t keep, const std::string& current_config_hash,
    FileOps& ops = system_file_ops());

// What `recover` did, for the log.
struct RecoveryReport {
    // `.tmp` and `.del` entries removed, and stale `apply.json.tmp` or
    // `active.tmp`.
    std::vector<std::string> removed_entries;
    // Versions that never reached commit step 3, removed and recorded `not
    // applied` when the history holds their `started` entry.
    std::vector<VersionNumber> not_applied;
    // Versions removed without a `started` entry: only logged.
    std::vector<VersionNumber> removed_unreported;
    // A switch back that `reverting` left, completed.
    std::optional<VersionNumber> switched_back_to;
};

// The part of start-time recovery that needs no service (13, `scada-conf
// --recover`; 13.4; 13.5). An `apply.json` that cannot be read, or a
// missing one beside a history with a result entry, stops it with an error
// and it deletes nothing (D-196). `now_ms` stamps the records it writes.
[[nodiscard]] Result<RecoveryReport> recover(const confstore::Store& store,
                                             const confstore::StoreLock& lock,
                                             std::int64_t now_ms,
                                             const StoreOwner& owner,
                                             FileOps& ops = system_file_ops());

// The tree of `version`, for a rollback (13.2: a new version whose tree
// equals an older one). Its files are read as outside input, within the
// bounds above.
[[nodiscard]] Result<std::vector<TreeFile>> read_tree(
    const confstore::Store& store, VersionNumber version);

}  // namespace scada::confcommit

#endif  // SCADA_CONFCOMMIT_WRITER_H
