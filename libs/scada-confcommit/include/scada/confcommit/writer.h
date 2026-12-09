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

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/static_string.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <functional>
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

// The bounds of a tree, those of configuration schemas 1 and 1.3, so that
// a caller's mistake cannot fill the disk and a damaged store cannot make a
// reader run away. One depth bounds writing, `read_tree` and removal: the
// deepest path the tree's grammar allows, `drivers/<protocol>/<file>`.
inline constexpr std::size_t MAX_TREE_FILES = 20'000;
inline constexpr std::size_t MAX_TREE_BYTES = std::size_t{256} << 20U;
inline constexpr std::size_t MAX_TREE_PATH_BYTES = 1024;
inline constexpr std::size_t MAX_TREE_DEPTH = 3;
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

// The `config_id` of `tree` (12.8) as lower-case hexadecimal digits, from
// the same streaming digest as root's (`scada::ConfigIdStream`), with the
// files in byte order of their paths.
[[nodiscard]] std::string config_id_of(const std::vector<TreeFile>& tree);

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

// What a commit did.
struct CommitOutcome {
    VersionNumber version = 0;
    // False if `active` was renamed to the new version but the `fsync` of
    // the root after it failed: the switch has happened, and may or may not
    // survive a power cut. The caller observes and records the apply as for
    // any commit, and says the durability is unknown.
    bool durable = true;
};

// What a commit records of a version that its caller wrote into
// `versions/<n>.tmp` (13.4 step 1): the validation child streamed the tag
// set, its names and the expanded files there, and the caller added
// `tree/` and `meta.json` (D-205, D-210). `meta.json` gives the author,
// the time and the comment of the history's `started` entry.
struct PreparedCommit {
    VersionNumber version = 0;
    // The processes whose expanded files `<n>.tmp/expanded/` holds, each
    // once; none means no `expanded/`.
    std::vector<std::string> processes;

    confstore::ApplyKind kind = confstore::ApplyKind::RELOAD;
    std::vector<std::string> not_installed;
    // Any warnings; `set_warnings` fits them (D-194).
    std::vector<std::string> warnings;
    confstore::Origin origin = confstore::Origin::COMMIT;
    std::optional<VersionNumber> rollback_of;
    // `<n>.tmp` holds `validator-build` (D-271).
    bool validator_build = false;
};

// A commit's steps 1 to 3 (13.4) on a `<n>.tmp` the caller wrote, after
// the caller recovered (`recover`) and took `n` from
// `next_version_number`. It runs no recovery itself, which would remove
// the caller's `<n>.tmp` (the review of slice 102d, B2).
//
// Before the rename it checks `<n>.tmp` (B3): it must hold exactly
// `tree/`, `meta.json`, `tag-set.json`, `tag-set-names.json`,
// `validator-build` when `validator_build` is set, and, when
// `processes` is not empty, `expanded/` with one `<p>.json` for each of
// them; `tree/` must hold at least one file and be within the tree
// bounds above, its names tree names. Each entry is opened without
// following a link and must be a directory, or a regular file with one
// link, owned by `owner.uid`. `meta.json`, read through its checked
// descriptor, must name `n` and the version `active` names as its parent,
// and hold a comment (12.4 step 4). The `config_id` of the files of
// `tree/`, read again in byte order of their paths with the streaming
// digest, must be `meta.json`'s: the committed bytes are the validated
// ones. What was streamed is never written again: each entry gets `owner`
// and its mode (FILE_MODE, DIRECTORY_MODE) and is `fsync`ed as soon as it
// is checked, a directory after what it holds, `<n>.tmp` last; only the
// directories on the way down are open at a time. Then steps 2 and 3, as
// for `commit`.
//
// FAILED_PRECONDITION (APPLY_IN_PROGRESS) while `apply.json` says
// `started` or `reverting`, or for a lock that is not this store's;
// INVALID_ARGUMENT for a request outside its form (a process name, a
// number that is not the next one, a not-installed list naming
// `scada-tagd`, a field the records refuse);
// DATA_CORRUPT for a `<n>.tmp` that fails its checks, its `config_id`
// included; FAILED_PRECONDITION for an empty comment. On any other error
// before the rename (DATA_CORRUPT, APPLY_IN_PROGRESS, a failed call),
// `<n>.tmp` is removed; nothing else is touched. A wrong lock and
// INVALID_ARGUMENT leave it: the number may not name the caller's.
[[nodiscard]] Result<CommitOutcome> commit_prepared(
    const confstore::Store& store, const confstore::StoreLock& lock,
    const PreparedCommit& request, const StoreOwner& owner,
    FileOps& ops = system_file_ops());

// Makes `versions/<n>.tmp` for the commit of `version`, the number
// `next_version_number` gave, and opens it: private (0700, the caller's
// owner) while the caller fills it, until `commit_prepared` gives it
// `owner` and DIRECTORY_MODE (13.4 step 1; D-210). `versions/` is made,
// with `owner`, if the store has none yet (the first commit).
// FAILED_PRECONDITION for a lock that is not this store's; INVALID_ARGUMENT
// for 0 or a number past MAX_VERSION; ALREADY_EXISTS if the name is taken.
[[nodiscard]] Result<Fd> make_prepared(const confstore::Store& store,
                                       const confstore::StoreLock& lock,
                                       VersionNumber version,
                                       const StoreOwner& owner,
                                       FileOps& ops = system_file_ops());

// Removes `versions/<n>.tmp` with all it holds, never following a link: a
// commit its caller gave up before `commit_prepared` (a refused tree, a
// refused prompt). Nothing there is not an error. FAILED_PRECONDITION for a
// lock that is not this store's.
[[nodiscard]] Status discard_prepared(const confstore::Store& store,
                                      const confstore::StoreLock& lock,
                                      VersionNumber version,
                                      FileOps& ops = system_file_ops());

// A commit's steps 1 to 3 (13.4) from bytes in memory: the version written
// as `<n>.tmp`, each file and then each directory `fsync`ed, deepest
// first, then `commit_prepared` on it, so that steps 2 and 3, the history
// and `<n>.del` have one path: renamed to `<n>` and `versions/` `fsync`ed;
// the `started` history entry appended (if it cannot be, the version is
// removed by way of `<n>.del` and nothing else is touched); `apply.json`
// written `started`; `active` switched. Returns the new version's number.
// FAILED_PRECONDITION (APPLY_IN_PROGRESS) while `apply.json` says `started`
// or `reverting`: the caller finishes that record first (13.4).
// INVALID_ARGUMENT for a request outside its form (a tree path, a process
// name, a field the records refuse, a `config_id` that is not the tree's, a
// not-installed list naming `scada-tagd`);
// FAILED_PRECONDITION for an empty comment (12.4 step 4). Before anything
// else it checks that `lock` is this store's, and runs the store part of
// recovery (`recover`, not after a boot), so that one failed commit does not
// block every later command until the next boot.
[[nodiscard]] Result<CommitOutcome> commit(const confstore::Store& store,
                                           const confstore::StoreLock& lock,
                                           const CommitRequest& request,
                                           const StoreOwner& owner,
                                           FileOps& ops = system_file_ops());

// Records the result of the apply `apply.json` names (13.6): `record`
// with its result state, `finished_ms` and reports. The history's result
// entry is written first, once per version, with the last version known to
// be good; then `apply.json` takes its final state, so that a failure
// between the two leaves an unfinished record that the next command
// finishes, never a result in one file only (D-196). FAILED_PRECONDITION
// unless `apply.json` names `record.version` with state `started`;
// INVALID_ARGUMENT for a state that is not a result, or for REVERTING's
// field `revert_to` (see `switch_back`).
[[nodiscard]] Status record_apply_result(const confstore::Store& store,
                                         const confstore::StoreLock& lock,
                                         const confstore::ApplyRecord& record,
                                         const StoreOwner& owner,
                                         FileOps& ops = system_file_ops());

// The switch back after a refused G2 (13.5): `apply.json` written
// `reverting` with `revert_to` its previous version, `active` switched to
// that version, then the result `failed` recorded as `record_apply_result`
// does, with the reports and the version switched back to. `record` is the
// started record with the reports, `finished_ms` and `after_restart` to
// keep. FAILED_PRECONDITION unless `apply.json` names `record.version`
// with state `started` and has a previous version that opens; a cut at any
// point is finished by `recover`.
[[nodiscard]] Status switch_back(const confstore::Store& store,
                                 const confstore::StoreLock& lock,
                                 const confstore::ApplyRecord& record,
                                 const StoreOwner& owner,
                                 FileOps& ops = system_file_ops());

// The message of a status that a finisher of a switch back at boot gives
// when its own history entry cannot be written: nothing moved (13.5, 0.16).
inline constexpr StaticString BOOT_SWITCH_NOT_RECORDED =
    "the switch back at boot could not be recorded in the history: nothing "
    "moved";

// The reason a `switch_back` history entry gives.
inline constexpr std::string_view BOOT_SWITCH_REASON =
    "scada-tagd refused the tag set of the active version at boot";

// A switch back at boot (13.5, configuration schemas 0.16; D-215).
struct BootSwitchRequest {
    // The version `scada-tagd` refused: the one `active` names.
    VersionNumber refused = 0;
    // The newest version whose result was `applied` or `late`.
    VersionNumber target = 0;
    // This boot's `boot_id` (`confstore::is_boot_id`).
    std::string boot_id;
    std::int64_t now_ms = 0;
    // Called under the lock before anything is written: the check that no
    // generation exists (13.5, with the tag library's own reader). An error
    // withholds the switch back and nothing is written; none means no
    // check.
    std::function<Status()> before_first_write;
};

// How a switch back at boot went, when it raised no error.
struct BootSwitchOutcome {
    // `active` names the target and `apply.json` says `switched_back`.
    bool moved = false;
    // The history already holds a `switch_back` entry of this boot, of any
    // version: nothing written (at most one per boot, 13.5).
    bool already_done = false;
    // The target does not open: nothing written (13.5: no target).
    bool no_target = false;
    // `before_first_write` said no; nothing written. `withheld_status` says
    // why.
    bool withheld = false;
    Status withheld_status;
    // The `switch_back` entry could not be written, so nothing moved and
    // `apply.json` was written back (the owner's ruling of 2026-12-03);
    // `history_status` says why.
    bool history_failed = false;
    Status history_status;
};

// The switch back at boot of the version `scada-tagd` refused (13.5, 0.16
// with its erratum). Every check comes first and writes nothing: a
// `switch_back` entry of this boot already (`already_done`), a target that
// does not open (`no_target`), `request.before_first_write` (`withheld`).
// Then:
// 1. `apply.json` in state `reverting_at_boot`, naming both versions;
// 2. the `switch_back` history entry, with the boot id;
// 3. `active` renamed to the target;
// 4. `apply.json` `switched_back`.
// Each write is `fsync`ed with its directory. A failure at 2 writes
// `apply.json` back (`history_failed`); a failure at 3 or 4 is finished by
// `recover` or the next holder of the lock. INVALID_ARGUMENT for a request
// outside its form; FAILED_PRECONDITION when `active` does not name
// `refused` or an apply is unfinished (`APPLY_IN_PROGRESS`).
[[nodiscard]] Result<BootSwitchOutcome> switch_back_at_boot(
    const confstore::Store& store, const confstore::StoreLock& lock,
    const BootSwitchRequest& request, const StoreOwner& owner,
    FileOps& ops = system_file_ops());

// Every entry of the history, `history.1` first, then `history`, each in
// the order written (13.2): what `scadactl config history` shows. A torn
// tail is not an entry. DATA_CORRUPT or UNSUPPORTED for a file a reader
// refuses (`confstore::read_history`); RESOURCE_EXHAUSTED without memory.
// The caller holds the store lock while it reads, so that both files are
// seen whole and from one moment.
[[nodiscard]] Result<std::vector<confstore::HistoryEntry>> read_history_entries(
    const confstore::Store& store);

// Whether the history holds a `switch_back` entry of the boot `boot_id`,
// of any version: at most one switch back at boot per boot (13.5).
[[nodiscard]] Result<bool> switched_back_in_boot(const confstore::Store& store,
                                                 std::string_view boot_id);

// The target of a switch back at boot of `other_than` (13.5, 0.17): the
// newest version other than `other_than` whose result was `applied` or
// `late` and that no `switch_back` entry names as refused, from the
// history. A version refused at boot is never a target again, so a cascade
// never alternates between two versions. None if there is none.
[[nodiscard]] Result<std::optional<VersionNumber>> last_good_version(
    const confstore::Store& store, VersionNumber other_than);

// Removes `version` in two steps (13.2): renamed to `<n>.del`, `versions/`
// `fsync`ed, then its contents and the directory removed.
[[nodiscard]] Status remove_version(const confstore::Store& store,
                                    const confstore::StoreLock& lock,
                                    VersionNumber version,
                                    FileOps& ops = system_file_ops());

// Retention (13.2): keeps the newest `keep` versions, the active one, the
// newest whose `config_hash` is `current_config_hash`, the target a switch
// back at boot of the active version would go to (always, 0.17:
// `last_good_version`), and, while an apply is unfinished, its
// version, the one before it and the one it switches back to; removes the
// others, oldest first. Returns the numbers
// removed. A version that cannot be read is kept and not counted toward
// `keep`, and a record that cannot be read stops it before any removal:
// retention never deletes what it does not understand.
[[nodiscard]] Result<std::vector<VersionNumber>> apply_retention(
    const confstore::Store& store, const confstore::StoreLock& lock,
    std::size_t keep, const std::string& current_config_hash,
    FileOps& ops = system_file_ops());

// Removes the entry `name` of the store's root: a file, or a directory
// with what it holds, never following a link. `removed` tells whether it
// was there. For `staging.tmp` (13.2, 0.15), which holds the old staged
// tree once `scadactl config stage` exchanged the two. FAILED_PRECONDITION
// for a lock that is not this store's; INVALID_ARGUMENT for a name that is
// not a single entry.
[[nodiscard]] Status remove_root_entry(const confstore::Store& store,
                                       const confstore::StoreLock& lock,
                                       const std::string& name, bool& removed,
                                       FileOps& ops = system_file_ops());

// What `recover` did, for the log.
struct RecoveryReport {
    // `.tmp` and `.del` entries removed, stale `apply.json.tmp` or
    // `active.tmp`, and after a boot what checks left in `check/`, as
    // `check/<name>`.
    std::vector<std::string> removed_entries;
    // Versions whose `started` entry had no result, now recorded `not
    // applied` and removed if they never became active.
    std::vector<VersionNumber> not_applied;
    // The version `apply.json` names, whose final state there had no
    // result in the history: that state now recorded as its result. It ran
    // or was refused, and is not removed.
    std::vector<VersionNumber> results_from_apply;
    // Versions removed without a `started` entry: only logged.
    std::vector<VersionNumber> removed_unreported;
    // A switch back that `reverting` or `reverting_at_boot` left,
    // completed.
    std::optional<VersionNumber> switched_back_to;
    // Set, with an error, when the finisher of a `reverting_at_boot` could
    // not write its `switch_back` entry: nothing moved (13.5, 0.16;
    // `--observe` exits 5).
    bool boot_switch_not_recorded = false;
};

// The part of start-time recovery that needs no service (13, `scada-conf
// --recover`; 13.4; 13.5). It reconciles from the history as well as from
// `versions/`: every version with a `started` entry and no result, that is
// neither active nor the version of an unfinished apply, gets its result
// first (exactly once), and is then removed if it is still there. An
// `apply.json` that cannot be read, or a missing one beside a history with
// a result entry, stops it with an error and it deletes nothing; a history
// that cannot be read stops it too, after it has finished a switch back
// from `apply.json` alone (D-196). With `after_boot`, it empties `check/`
// (13.1): a check's file there outlives its check only if the process died,
// and after a boot no check is running yet. `now_ms` stamps the records it
// writes;
// `after_boot` marks its results "after restart" (13.5).
[[nodiscard]] Result<RecoveryReport> recover(const confstore::Store& store,
                                             const confstore::StoreLock& lock,
                                             std::int64_t now_ms,
                                             const StoreOwner& owner,
                                             bool after_boot = true,
                                             FileOps& ops = system_file_ops());

// As `recover`, with what it did in `report` also when it fails, so that a
// caller can tell a finisher's unwritten entry
// (`report.boot_switch_not_recorded`) from any other error.
[[nodiscard]] Status recover_into(const confstore::Store& store,
                                  const confstore::StoreLock& lock,
                                  std::int64_t now_ms, const StoreOwner& owner,
                                  bool after_boot, RecoveryReport& report,
                                  FileOps& ops = system_file_ops());

// The tree of `version`, for a rollback (13.2: a new version whose tree
// equals an older one). Its files are read as outside input, within the
// bounds above.
[[nodiscard]] Result<std::vector<TreeFile>> read_tree(
    const confstore::Store& store, VersionNumber version);

}  // namespace scada::confcommit

#endif  // SCADA_CONFCOMMIT_WRITER_H
