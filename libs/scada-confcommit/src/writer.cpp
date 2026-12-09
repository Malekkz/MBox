// Commit, the switch of `active`, retention and recovery (configuration
// schemas 13.2, 13.4, 13.5; decision D-196).

#include "scada/confcommit/writer.h"

#include "scada/common/config_id_stream.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "tree_io.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <new>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confcommit {

namespace {

using confstore::ApplyKind;
using confstore::ApplyRecord;
using confstore::ApplyState;
using confstore::EntryKind;
using confstore::HistoryEntry;
using confstore::ResultEntry;
using confstore::StartedEntry;
using confstore::Store;
using confstore::SwitchBackEntry;

constexpr Status NO_MEMORY{StatusCode::RESOURCE_EXHAUSTED,
                           "no memory to write the store"};
constexpr Status APPLY_IN_PROGRESS{
    StatusCode::FAILED_PRECONDITION,
    "APPLY_IN_PROGRESS: apply.json says started or reverting; finish that "
    "record first"};
constexpr Status BAD_REQUEST{StatusCode::INVALID_ARGUMENT,
                             "a commit request is outside its form"};
constexpr Status NO_APPLY_BESIDE_RESULTS{
    StatusCode::FAILED_PRECONDITION,
    "apply.json is missing beside a history with results; recovery deletes "
    "nothing"};
constexpr Status LOCK_NOT_THIS_STORE{
    StatusCode::FAILED_PRECONDITION,
    "the lock held is not the lock of this store"};
constexpr Status NO_SWITCH_BACK_TARGET{
    StatusCode::FAILED_PRECONDITION,
    "the version apply.json switches back to cannot be opened"};
constexpr Status NOT_THE_ACTIVE{
    StatusCode::FAILED_PRECONDITION,
    "the refused version is not the one active names"};
constexpr Status BAD_BOOT_SWITCH{
    StatusCode::INVALID_ARGUMENT,
    "a switch back at boot needs a boot id and a target other than the "
    "refused version"};
constexpr Status TREE_TOO_LARGE{StatusCode::DATA_CORRUPT,
                                "a stored tree is larger than its bound"};

// The largest file of a tree read back (configuration schemas 1.3).
constexpr std::size_t MAX_TREE_FILE_BYTES = std::size_t{8} << 20U;

Status sync_directory(FileOps& ops, int dir) {
    if (const int error = ops.sync(dir); error != 0) {
        return detail::status_of(error,
                                 "a directory of the store cannot be "
                                 "synced");
    }
    return {};
}

// The lock is this store's: its open file is the store's `lock` (the same
// device and inode), so that a caller cannot write one store under the lock
// of another.
Status check_lock(const Store& store, const confstore::StoreLock& lock) {
    struct stat held {};
    if (::fstat(lock.descriptor(), &held) != 0) {
        return detail::status_of(errno, "the lock cannot be read");
    }
    struct stat named {};
    if (::fstatat(store.descriptor(), std::string(confstore::LOCK_FILE).c_str(),
                  &named, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? LOCK_NOT_THIS_STORE
                               : detail::status_of(
                                     errno, "the store's lock cannot be read");
    }
    if (held.st_dev != named.st_dev || held.st_ino != named.st_ino) {
        return LOCK_NOT_THIS_STORE;
    }
    return {};
}

// Removes the entry `name` of `dir` if it is there; a missing one is fine.
Status remove_if_there(FileOps& ops, int dir, const std::string& name,
                       bool& removed) {
    removed = false;
    struct stat info {};
    if (::fstatat(dir, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT
                   ? Status()
                   : detail::status_of(errno, "an entry cannot be read");
    }
    if (S_ISDIR(info.st_mode)) {
        if (const Status status = detail::remove_tree(ops, dir, name);
            !status.ok()) {
            return status;
        }
    } else if (const int error = ops.remove(dir, name, false); error != 0) {
        return detail::status_of(error, "an entry cannot be removed");
    }
    removed = true;
    return {};
}

// Moves `active` to `version` through `active.tmp`; `renamed` tells whether
// the rename happened, whatever the sync after it gives.
Status switch_link(const Store& store, VersionNumber version, FileOps& ops,
                   bool& renamed) {
    renamed = false;
    const int root = store.descriptor();
    const std::string temporary(confstore::ACTIVE_TMP);
    bool removed = false;
    if (const Status status = remove_if_there(ops, root, temporary, removed);
        !status.ok()) {
        return status;
    }
    if (const int error =
            ops.make_link(confstore::link_target(version), root, temporary);
        error != 0) {
        return detail::status_of(error, "active.tmp cannot be made");
    }
    if (const int error =
            ops.rename(root, temporary, std::string(confstore::ACTIVE_LINK));
        error != 0) {
        return detail::status_of(error, "active cannot be switched");
    }
    renamed = true;
    return sync_directory(ops, root);
}

// The checks of a request that the records do not make: the tree's paths
// and the processes of the expanded files.
bool valid_request(const CommitRequest& request) {
    if (request.tree.empty() || request.tree.size() > MAX_TREE_FILES) {
        return false;
    }
    std::set<std::string> files;
    std::set<std::string> directories;
    std::vector<std::string> parts;
    for (const TreeFile& file : request.tree) {
        if (!detail::split_tree_path(file.path, parts) ||
            !files.insert(file.path).second) {
            return false;
        }
        std::string prefix;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            prefix += (i == 0 ? "" : "/") + parts[i];
            directories.insert(prefix);
        }
    }
    // A path that is a file and a directory at once.
    if (std::ranges::any_of(files, [&directories](const std::string& path) {
            return directories.contains(path);
        })) {
        return false;
    }
    std::set<std::string> processes;
    return std::ranges::all_of(
        request.expanded, [&processes](const ExpandedFile& file) {
            return confstore::is_process_name(file.process) &&
                   processes.insert(file.process).second;
        });
}

// Writes the files of the tree below `tree`, making its directories; each
// directory made is kept open in `made`, in the order it was made.
Status write_tree(FileOps& ops, int tree, const std::vector<TreeFile>& files,
                  const StoreOwner& owner, std::vector<Fd>& made) {
    std::map<std::string, int> opened;  // directory path -> descriptor
    std::vector<std::string> parts;
    for (const TreeFile& file : files) {
        static_cast<void>(detail::split_tree_path(file.path, parts));
        int parent = tree;
        std::string prefix;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            prefix += (i == 0 ? "" : "/") + parts[i];
            if (const auto found = opened.find(prefix); found != opened.end()) {
                parent = found->second;
                continue;
            }
            Result<Fd> dir =
                detail::make_owned_directory(ops, parent, parts[i], owner);
            if (!dir.ok()) {
                return dir.status();
            }
            parent = dir.value().get();
            opened.emplace(prefix, parent);
            made.push_back(std::move(dir).value());
        }
        if (const Status status = detail::write_new_file(
                ops, parent, parts.back(), file.bytes, owner);
            !status.ok()) {
            return status;
        }
    }
    return {};
}

// Commit step 1 (13.4): the whole version under `<n>.tmp`, each file and
// then each directory synced, deepest first.
Status write_version(FileOps& ops, int versions, const std::string& name,
                     const CommitRequest& request, const std::string& meta,
                     const StoreOwner& owner) {
    std::vector<Fd> made;
    Result<Fd> root = detail::make_owned_directory(ops, versions, name, owner);
    if (!root.ok()) {
        return root.status();
    }
    const int version = root.value().get();
    made.push_back(std::move(root).value());
    Result<Fd> tree = detail::make_owned_directory(
        ops, version, std::string(confstore::TREE_DIR), owner);
    if (!tree.ok()) {
        return tree.status();
    }
    const int tree_dir = tree.value().get();
    made.push_back(std::move(tree).value());
    if (const Status status =
            write_tree(ops, tree_dir, request.tree, owner, made);
        !status.ok()) {
        return status;
    }
    for (const auto& [file, bytes] :
         {std::pair{confstore::META_FILE, std::string_view(meta)},
          std::pair{confstore::TAG_SET_FILE, std::string_view(request.tag_set)},
          std::pair{confstore::TAG_SET_NAMES_FILE,
                    std::string_view(request.tag_set_names)}}) {
        if (const Status status = detail::write_new_file(
                ops, version, std::string(file), bytes, owner);
            !status.ok()) {
            return status;
        }
    }
    if (!request.expanded.empty()) {
        Result<Fd> expanded = detail::make_owned_directory(
            ops, version, std::string(confstore::EXPANDED_DIR), owner);
        if (!expanded.ok()) {
            return expanded.status();
        }
        for (const ExpandedFile& file : request.expanded) {
            if (const Status status = detail::write_new_file(
                    ops, expanded.value().get(), file.process + ".json",
                    file.bytes, owner);
                !status.ok()) {
                return status;
            }
        }
        made.push_back(std::move(expanded).value());
    }
    // Every directory was made after its parent: the reverse order syncs
    // the deepest first.
    for (const Fd& dir : std::views::reverse(made)) {
        if (const Status status = sync_directory(ops, dir.get());
            !status.ok()) {
            return status;
        }
    }
    return {};
}

// `versions/`, made if the store has none yet (the first commit).
Result<Fd> versions_directory(const Store& store, FileOps& ops,
                              const StoreOwner& owner) {
    const std::string name(confstore::VERSIONS_DIR);
    Result<Fd> versions = detail::open_directory(ops, store.descriptor(), name);
    if (versions.ok() || versions.status().code() != StatusCode::NOT_FOUND) {
        return versions;
    }
    versions =
        detail::make_owned_directory(ops, store.descriptor(), name, owner);
    if (!versions.ok()) {
        return versions;
    }
    if (const Status status = sync_directory(ops, store.descriptor());
        !status.ok()) {
        return status;
    }
    return versions;
}

// `apply.json`, or none when there is none.
Result<std::optional<ApplyRecord>> read_apply(const Store& store) {
    const Result<std::string> text = confstore::read_file_at(
        store.descriptor(), std::string(confstore::APPLY_FILE),
        confstore::MAX_APPLY_BYTES);
    if (!text.ok()) {
        if (text.status().code() == StatusCode::NOT_FOUND) {
            return std::optional<ApplyRecord>();
        }
        return text.status();
    }
    Result<ApplyRecord> record = confstore::read_apply_record(text.value());
    if (!record.ok()) {
        return record.status();
    }
    return std::optional<ApplyRecord>(std::move(record).value());
}

// The version `active` names, or none before the first commit.
Result<std::optional<VersionNumber>> active_or_none(const Store& store) {
    const Result<VersionNumber> active = store.active_number();
    if (active.ok()) {
        return std::optional<VersionNumber>(active.value());
    }
    if (active.status().code() == StatusCode::NOT_FOUND) {
        return std::optional<VersionNumber>();
    }
    return active.status();
}

// The newest version whose result was `applied` or `late`.
std::optional<VersionNumber> last_good(
    const std::vector<HistoryEntry>& history) {
    std::optional<VersionNumber> good;
    for (const HistoryEntry& entry : history) {
        const auto* result = std::get_if<ResultEntry>(&entry);
        if (result != nullptr && (result->result == ApplyState::APPLIED ||
                                  result->result == ApplyState::LATE)) {
            good = std::max(good.value_or(0), result->version);
        }
    }
    return good;
}

// The newest version a switch back at boot may go to (13.5, 0.17): its
// result was `applied` or `late`, no `switch_back` entry names it as
// refused, and it is not `other_than`. A version has one result entry, and
// a rollback is a new version, so no later result can make a version
// refused at boot a target again; none if there is none.
std::optional<VersionNumber> switch_back_target(
    const std::vector<HistoryEntry>& history,
    std::optional<VersionNumber> other_than) {
    std::set<VersionNumber> refused;
    for (const HistoryEntry& entry : history) {
        if (const auto* back = std::get_if<SwitchBackEntry>(&entry)) {
            refused.insert(back->refused);
        }
    }
    std::optional<VersionNumber> target;
    for (const HistoryEntry& entry : history) {
        const auto* result = std::get_if<ResultEntry>(&entry);
        if (result != nullptr && result->version != other_than &&
            !refused.contains(result->version) &&
            (result->result == ApplyState::APPLIED ||
             result->result == ApplyState::LATE)) {
            target = std::max(target.value_or(0), result->version);
        }
    }
    return target;
}

bool has_entry(const std::vector<HistoryEntry>& history, VersionNumber version,
               bool result) {
    return std::ranges::any_of(history, [&](const HistoryEntry& entry) {
        return detail::entry_version(entry) == version &&
               std::holds_alternative<ResultEntry>(entry) == result;
    });
}

// The result the history holds for `version`, if any.
std::optional<ApplyState> result_in(const std::vector<HistoryEntry>& history,
                                    VersionNumber version) {
    for (const HistoryEntry& entry : history) {
        const auto* result = std::get_if<ResultEntry>(&entry);
        if (result != nullptr && result->version == version) {
            return result->result;
        }
    }
    return std::nullopt;
}

// When and by whom a recovery's records are written: `after_boot` marks
// them "after restart" (13.5), which only `--recover` and `--observe` after
// a boot do (D-196).
struct Stamp {
    std::int64_t now_ms = 0;
    bool after_boot = false;
};

ResultEntry new_result(VersionNumber version, ApplyState state,
                       const Stamp& stamp) {
    ResultEntry result;
    result.version = version;
    result.time_ms = stamp.now_ms;
    result.result = state;
    result.after_restart = stamp.after_boot;
    return result;
}

// Writes the result entry of `version` unless the history has one (13.2:
// at most one per version). `history` is the history as read before. The
// last good version of an `applied` or `late` result is that version
// itself; of another result, the newest good one before it (D-196).
Status record_result(const Store& store, const confstore::StoreLock& lock,
                     std::vector<HistoryEntry>& history, ResultEntry entry,
                     const StoreOwner& owner, FileOps& ops) {
    if (has_entry(history, entry.version, true)) {
        return {};
    }
    if (entry.result == ApplyState::APPLIED ||
        entry.result == ApplyState::LATE) {
        entry.last_good = entry.version;
    } else {
        entry.last_good = last_good(history);
        if (entry.last_good.has_value() && entry.last_good > entry.version) {
            entry.last_good.reset();
        }
    }
    if (const Status status = append_history(store, lock, entry, owner, ops);
        !status.ok()) {
        return status;
    }
    history.emplace_back(std::move(entry));
    return {};
}

// A version that never reached commit step 3 (13.4). With a `started`
// entry, its result `not applied` is written first and the directory
// removed after: a cut between the two leaves a version whose result says
// it never ran, which the next recovery removes. Without one, it is only
// removed and logged.
Status remove_never_applied(const Store& store,
                            const confstore::StoreLock& lock,
                            std::vector<HistoryEntry>& history,
                            VersionNumber version, const Stamp& stamp,
                            const StoreOwner& owner, FileOps& ops,
                            RecoveryReport& report) {
    if (has_entry(history, version, false)) {
        const bool recording = !has_entry(history, version, true);
        if (const Status status = record_result(
                store, lock, history,
                new_result(version, ApplyState::NOT_APPLIED, stamp), owner,
                ops);
            !status.ok()) {
            return status;
        }
        if (recording) {
            report.not_applied.push_back(version);
        }
    } else {
        report.removed_unreported.push_back(version);
    }
    if (const Status status = remove_version(store, lock, version, ops);
        !status.ok() && status.code() != StatusCode::NOT_FOUND) {
        return status;
    }
    return {};
}

// Completes a switch back that `reverting` left (13.5): `active` to the
// version `apply.json` names, which must open, the history's result if
// `history` is given, then the record `failed`.
Status finish_switch_back(const Store& store, const confstore::StoreLock& lock,
                          std::vector<HistoryEntry>* history,
                          ApplyRecord record,
                          std::optional<VersionNumber> active,
                          const Stamp& stamp, const StoreOwner& owner,
                          FileOps& ops, RecoveryReport& report) {
    const VersionNumber target = record.revert_to.value_or(0);
    if (!store.open_version(target).ok()) {
        return NO_SWITCH_BACK_TARGET;
    }
    if (active != target) {
        if (const Status status = switch_active(store, lock, target, ops);
            !status.ok()) {
            return status;
        }
    }
    // The history's result first, then `apply.json`: a cut between the two
    // leaves `reverting`, the next recovery comes here again, and the result
    // already written is not written twice (13.2).
    const std::int64_t finished = std::max(stamp.now_ms, record.started_ms);
    if (history != nullptr) {
        ResultEntry result = new_result(record.version, ApplyState::FAILED,
                                        {finished, stamp.after_boot});
        result.reports = record.reports;
        result.switched_back_to = target;
        if (const Status status =
                record_result(store, lock, *history, result, owner, ops);
            !status.ok()) {
            return status;
        }
    }
    record.state = ApplyState::FAILED;
    record.finished_ms = finished;
    record.after_restart = stamp.after_boot;
    report.switched_back_to = target;
    return write_apply(store, lock, record, owner, ops);
}

// Whether the history holds the `switch_back` entry of `refused` in the
// boot `boot_id` (13.2: once per refused version and boot).
bool has_switch_back(const std::vector<HistoryEntry>& history,
                     VersionNumber refused, std::string_view boot_id) {
    return std::ranges::any_of(history, [&](const HistoryEntry& entry) {
        const auto* back = std::get_if<SwitchBackEntry>(&entry);
        return back != nullptr && back->refused == refused &&
               back->boot_id == boot_id;
    });
}

// Whether the history holds any `switch_back` entry of the boot `boot_id`:
// at most one switch back at boot happens per boot (13.5, 13.2).
bool has_switch_back_in_boot(const std::vector<HistoryEntry>& history,
                             std::string_view boot_id) {
    return std::ranges::any_of(history, [&](const HistoryEntry& entry) {
        const auto* back = std::get_if<SwitchBackEntry>(&entry);
        return back != nullptr && back->boot_id == boot_id;
    });
}

// Completes a switch back at boot that `reverting_at_boot` left (13.5,
// 0.16), from the record alone: the `switch_back` entry if the history has
// none for that version and boot, `active` to the target if it does not
// name it, then `switched_back`. Each step finds itself done when a cut
// brings it back here.
Status finish_boot_switch(const Store& store, const confstore::StoreLock& lock,
                          std::vector<HistoryEntry>& history,
                          ApplyRecord record,
                          std::optional<VersionNumber> active,
                          const Stamp& stamp, const StoreOwner& owner,
                          FileOps& ops, RecoveryReport& report) {
    const VersionNumber target = record.revert_to.value_or(0);
    const std::string boot_id = record.boot_id.value_or("");
    if (!has_switch_back(history, record.version, boot_id)) {
        SwitchBackEntry entry{.refused = record.version,
                              .target = target,
                              .time_ms = stamp.now_ms,
                              .boot_id = boot_id,
                              .reason = std::string(BOOT_SWITCH_REASON)};
        if (const Status status =
                append_history(store, lock, entry, owner, ops);
            !status.ok()) {
            // Nothing moves: `reverting_at_boot` stays for the next holder
            // of the lock (13.5, 0.16).
            report.boot_switch_not_recorded = true;
            return {status.code(), BOOT_SWITCH_NOT_RECORDED};
        }
        history.emplace_back(std::move(entry));
    }
    if (active != target) {
        if (!store.open_version(target).ok()) {
            return NO_SWITCH_BACK_TARGET;
        }
        if (const Status status = switch_active(store, lock, target, ops);
            !status.ok()) {
            return status;
        }
    }
    record.state = ApplyState::SWITCHED_BACK;
    record.finished_ms = std::max(stamp.now_ms, record.started_ms);
    report.switched_back_to = target;
    return write_apply(store, lock, record, owner, ops);
}

// Commit step 3 not reached by the version `apply.json` says `started`:
// `active` does not name it (13.4).
Status finish_not_applied(const Store& store, const confstore::StoreLock& lock,
                          std::vector<HistoryEntry>& history,
                          ApplyRecord record, const Stamp& stamp,
                          const StoreOwner& owner, FileOps& ops,
                          RecoveryReport& report) {
    // The history's result, then the version removed, then `apply.json`: a
    // cut before the last leaves `started`, and the next recovery repeats
    // the steps, each of which then finds itself done.
    if (const Status status = remove_never_applied(
            store, lock, history, record.version, stamp, owner, ops, report);
        !status.ok()) {
        return status;
    }
    record.state = ApplyState::NOT_APPLIED;
    record.finished_ms = std::max(stamp.now_ms, record.started_ms);
    record.after_restart = stamp.after_boot;
    return write_apply(store, lock, record, owner, ops);
}

// The result `apply.json`'s final state gives the version it names, when
// the history has none: the observer, like recovery, writes the history's
// result before `apply.json` takes its final state, so a record whose
// result is missing lost it to a failure between the two (D-196). Active or
// not, that version ran or was refused: it is never taken for one that
// never ran, and it is not removed.
Status record_final_apply(const Store& store, const confstore::StoreLock& lock,
                          std::vector<HistoryEntry>& history,
                          const std::optional<ApplyRecord>& apply,
                          const Stamp& stamp, const StoreOwner& owner,
                          FileOps& ops, RecoveryReport& report) {
    if (!apply.has_value() || !confstore::is_result(apply.value().state) ||
        has_entry(history, apply.value().version, true)) {
        return {};
    }
    const ApplyRecord& record = apply.value();
    ResultEntry result = new_result(
        record.version, record.state,
        {record.finished_ms.value_or(stamp.now_ms), stamp.after_boot});
    result.reports = record.reports;
    if (record.state == ApplyState::FAILED) {
        result.switched_back_to = record.revert_to;
    }
    if (const Status status =
            record_result(store, lock, history, result, owner, ops);
        !status.ok()) {
        return status;
    }
    report.results_from_apply.push_back(record.version);
    return {};
}

// Every version with a `started` entry and no result, that is neither
// active nor the version `apply.json` names, never reached step 3: its
// result `not applied`, first and once (13.2, D-196). The caller removes its
// directory after. The version `apply.json` names is left to the record:
// unfinished, it is not closed; final, `record_final_apply` wrote its result.
Status reconcile_pending(const Store& store, const confstore::StoreLock& lock,
                         std::vector<HistoryEntry>& history,
                         const std::optional<ApplyRecord>& apply,
                         std::optional<VersionNumber> active,
                         const Stamp& stamp, const StoreOwner& owner,
                         FileOps& ops, RecoveryReport& report) {
    if (const Status status = record_final_apply(store, lock, history, apply,
                                                 stamp, owner, ops, report);
        !status.ok()) {
        return status;
    }
    std::vector<VersionNumber> pending;
    for (const HistoryEntry& entry : history) {
        if (const auto* started = std::get_if<StartedEntry>(&entry);
            started != nullptr && active != started->version) {
            pending.push_back(started->version);
        }
    }
    for (const VersionNumber version : pending) {
        if (has_entry(history, version, true)) {
            continue;  // a result, or a second `started` of a reused number
        }
        if (apply.has_value() && apply.value().version == version) {
            continue;  // left to the record (see above)
        }
        if (const Status status = record_result(
                store, lock, history,
                new_result(version, ApplyState::NOT_APPLIED, stamp), owner,
                ops);
            !status.ok()) {
            return status;
        }
        report.not_applied.push_back(version);
    }
    return {};
}

// Stale temporary names in the store's root removed: `apply.json.tmp`,
// `active.tmp`, and `staging.tmp`, the staged tree a `stage` left, old or
// new (13.2, 0.15). Also when nothing was ever committed.
Status remove_root_leftovers(const Store& store, FileOps& ops,
                             RecoveryReport& report) {
    bool removed_any = false;
    for (const std::string_view name :
         {confstore::APPLY_TMP, confstore::ACTIVE_TMP, confstore::STAGING_TMP,
          confstore::RECHECKED_TMP}) {
        bool removed = false;
        if (const Status status = remove_if_there(ops, store.descriptor(),
                                                  std::string(name), removed);
            !status.ok()) {
            return status;
        }
        if (removed) {
            report.removed_entries.emplace_back(name);
            removed_any = true;
        }
    }
    return removed_any ? sync_directory(ops, store.descriptor()) : Status();
}

// The `.tmp` and `.del` entries of `versions/` removed.
Status remove_leftovers(FileOps& ops, int versions,
                        const confstore::VersionListing& listing,
                        RecoveryReport& report) {
    bool removed_any = false;
    for (const confstore::VersionEntry& entry : listing.entries) {
        if (entry.kind == EntryKind::VERSION) {
            continue;
        }
        const std::string name = entry.kind == EntryKind::TEMPORARY
                                     ? confstore::temporary_name(entry.number)
                                     : confstore::removing_name(entry.number);
        bool removed = false;
        if (const Status status = remove_if_there(ops, versions, name, removed);
            !status.ok()) {
            return status;
        }
        if (removed) {
            report.removed_entries.push_back(name);
            removed_any = true;
        }
    }
    return removed_any ? sync_directory(ops, versions) : Status();
}

// The most entries `check/` holds that recovery removes: one per check that
// died, which a unit does not reach; more is not a check directory.
constexpr std::size_t MAX_CHECK_ENTRIES = 4096;

// Empties `check/` of what checks that died left (13.1): each entry is
// removed as a name, a directory with what it holds, nothing followed.
Status clear_check_dir(const Store& store, FileOps& ops,
                       RecoveryReport& report) {
    const std::string name(confstore::CHECK_DIR);
    // A link or a file in its place is removed as a name: the runner
    // refuses it, and the next check makes the directory again.
    struct stat info {};
    if (::fstatat(store.descriptor(), name.c_str(), &info,
                  AT_SYMLINK_NOFOLLOW) == 0 &&
        !S_ISDIR(info.st_mode)) {
        if (const int error = ops.remove(store.descriptor(), name, false);
            error != 0) {
            return detail::status_of(error, "an entry cannot be removed");
        }
        report.removed_entries.push_back(name);
        return {};
    }
    Result<Fd> check = detail::open_directory(ops, store.descriptor(), name);
    if (!check.ok()) {
        return check.status().code() == StatusCode::NOT_FOUND ? Status()
                                                              : check.status();
    }
    const Result<std::vector<std::string>> names =
        detail::list_names(check.value().get(), MAX_CHECK_ENTRIES);
    if (!names.ok()) {
        return names.status();
    }
    for (const std::string& entry : names.value()) {
        bool removed = false;
        if (const Status status =
                remove_if_there(ops, check.value().get(), entry, removed);
            !status.ok()) {
            return status;
        }
        if (removed) {
            std::string removed_name = name;
            removed_name += '/';
            removed_name += entry;
            report.removed_entries.push_back(std::move(removed_name));
        }
    }
    return {};
}

// The state `apply.json` leaves to recovery (13.4, 13.5): a switch back
// to finish, or a version `started` that `active` does not name.
Status finish_apply(const Store& store, const confstore::StoreLock& lock,
                    std::vector<HistoryEntry>& history,
                    const std::optional<ApplyRecord>& apply,
                    std::optional<VersionNumber> active, const Stamp& stamp,
                    const StoreOwner& owner, FileOps& ops,
                    RecoveryReport& report) {
    if (!apply.has_value()) {
        return {};
    }
    const ApplyRecord& record = apply.value();
    if (record.state == ApplyState::REVERTING) {
        return finish_switch_back(store, lock, &history, record, active, stamp,
                                  owner, ops, report);
    }
    if (record.state == ApplyState::REVERTING_AT_BOOT) {
        return finish_boot_switch(store, lock, history, record, active, stamp,
                                  owner, ops, report);
    }
    if (record.state == ApplyState::STARTED && active != record.version) {
        return finish_not_applied(store, lock, history, record, stamp, owner,
                                  ops, report);
    }
    return {};
}

// A history that cannot be read stops recovery, but a switch back needs
// only `apply.json`: the services must not stay on a refused version while
// a person repairs the history. Its result is written by the first recovery
// that reads the history again, from the record (D-196).
Status switch_back_without_history(const Store& store,
                                   const confstore::StoreLock& lock,
                                   const std::optional<ApplyRecord>& apply,
                                   std::optional<VersionNumber> active,
                                   const Stamp& stamp, const StoreOwner& owner,
                                   FileOps& ops) {
    if (!apply.has_value() || apply.value().state != ApplyState::REVERTING) {
        return {};
    }
    RecoveryReport unused;
    return finish_switch_back(store, lock, nullptr, apply.value(), active,
                              stamp, owner, ops, unused);
}

// Removed: a version, not active, whose result says it never ran; and one
// above the version `apply.json` names that nothing reported, which never
// reached step 3 either (13.4).
Status remove_never_ran(const Store& store, const confstore::StoreLock& lock,
                        std::vector<HistoryEntry>& history,
                        const confstore::VersionListing& listing,
                        const std::optional<ApplyRecord>& apply,
                        std::optional<VersionNumber> active, const Stamp& stamp,
                        const StoreOwner& owner, FileOps& ops,
                        RecoveryReport& report) {
    const VersionNumber applied = apply.has_value() ? apply.value().version : 0;
    for (const confstore::VersionEntry& entry : listing.entries) {
        if (entry.kind != EntryKind::VERSION || active == entry.number) {
            continue;
        }
        const bool never_ran =
            result_in(history, entry.number) == ApplyState::NOT_APPLIED;
        const bool unreported =
            entry.number > applied && !has_entry(history, entry.number, false);
        if (!never_ran && !unreported) {
            continue;
        }
        if (const Status status = remove_never_applied(
                store, lock, history, entry.number, stamp, owner, ops, report);
            !status.ok()) {
            return status;
        }
    }
    return {};
}

Status recover_into_unguarded(const Store& store,
                              const confstore::StoreLock& lock,
                              const Stamp& stamp, const StoreOwner& owner,
                              FileOps& ops, RecoveryReport& report) {
    if (const Status status = check_lock(store, lock); !status.ok()) {
        return status;
    }
    // The records first: recovery decides nothing, and deletes nothing,
    // from a record it cannot read (D-196).
    const Result<std::optional<ApplyRecord>> apply = read_apply(store);
    if (!apply.ok()) {
        return apply.status();
    }
    const Result<std::optional<VersionNumber>> active = active_or_none(store);
    if (!active.ok()) {
        return active.status();
    }
    Result<std::vector<HistoryEntry>> history = detail::history_entries(store);
    if (!history.ok()) {
        const Status status = switch_back_without_history(
            store, lock, apply.value(), active.value(), stamp, owner, ops);
        return status.ok() ? history.status() : status;
    }
    const bool any_result =
        std::ranges::any_of(history.value(), [](const HistoryEntry& entry) {
            return std::holds_alternative<ResultEntry>(entry);
        });
    if (!apply.value().has_value() && any_result) {
        return NO_APPLY_BESIDE_RESULTS;
    }
    // Only after a boot, when no check can be running: the recovery a
    // commit runs first leaves `check/` alone, as an offline validation,
    // which takes no store lock, may be checking at that moment.
    if (stamp.after_boot) {
        if (const Status status = clear_check_dir(store, ops, report);
            !status.ok()) {
            return status;
        }
    }
    if (const Status status = remove_root_leftovers(store, ops, report);
        !status.ok()) {
        return status;
    }
    Result<Fd> versions = detail::open_directory(
        ops, store.descriptor(), std::string(confstore::VERSIONS_DIR));
    if (!versions.ok()) {
        if (versions.status().code() == StatusCode::NOT_FOUND &&
            !active.value().has_value()) {
            return {};  // nothing was ever committed
        }
        return versions.status();
    }
    const Result<confstore::VersionListing> listing = store.list_versions();
    if (!listing.ok()) {
        return listing.status();
    }
    if (const Status status = remove_leftovers(ops, versions.value().get(),
                                               listing.value(), report);
        !status.ok()) {
        return status;
    }
    if (const Status status =
            finish_apply(store, lock, history.value(), apply.value(),
                         active.value(), stamp, owner, ops, report);
        !status.ok()) {
        return status;
    }
    if (const Status status =
            reconcile_pending(store, lock, history.value(), apply.value(),
                              active.value(), stamp, owner, ops, report);
        !status.ok()) {
        return status;
    }
    if (const Status status = remove_never_ran(
            store, lock, history.value(), listing.value(), apply.value(),
            active.value(), stamp, owner, ops, report);
        !status.ok()) {
        return status;
    }
    return {};
}

Result<RecoveryReport> recover_unguarded(const Store& store,
                                         const confstore::StoreLock& lock,
                                         const Stamp& stamp,
                                         const StoreOwner& owner,
                                         FileOps& ops) {
    RecoveryReport report;
    if (const Status status =
            recover_into_unguarded(store, lock, stamp, owner, ops, report);
        !status.ok()) {
        return status;
    }
    return report;
}

// One file of a stored tree, within the bounds of the tree.
Status read_tree_file(int dir, const std::string& name, std::string path,
                      std::vector<TreeFile>& files, std::size_t& total) {
    if (files.size() == MAX_TREE_FILES) {
        return {StatusCode::DATA_CORRUPT, "a stored tree holds too many files"};
    }
    Result<std::string> bytes =
        confstore::read_file_at(dir, name, MAX_TREE_FILE_BYTES);
    if (!bytes.ok()) {
        return bytes.status().code() == StatusCode::FAILED_PRECONDITION
                   ? Status(StatusCode::DATA_CORRUPT,
                            "a stored tree holds a file that is not regular")
                   : bytes.status();
    }
    total += bytes.value().size();
    if (total > MAX_TREE_BYTES) {
        return TREE_TOO_LARGE;
    }
    files.push_back({std::move(path), std::move(bytes).value()});
    return {};
}

// NOLINTNEXTLINE(misc-no-recursion): bounded by MAX_TREE_DEPTH, checked first
Status read_tree_level(int dir, const std::string& prefix, std::size_t depth,
                       std::vector<TreeFile>& files, std::size_t& total) {
    if (depth > MAX_TREE_DEPTH) {
        return {StatusCode::DATA_CORRUPT, "a stored tree is nested too deeply"};
    }
    const Result<std::vector<std::string>> names =
        detail::list_names(dir, MAX_TREE_FILES);
    if (!names.ok()) {
        return names.status();
    }
    for (const std::string& name : names.value()) {
        if (!detail::is_tree_name(name)) {
            return {StatusCode::DATA_CORRUPT,
                    "a stored tree holds a name outside the tree's grammar"};
        }
        std::string path = prefix;
        if (!path.empty()) {
            path += '/';
        }
        path += name;
        struct stat info {};
        if (::fstatat(dir, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
            return detail::status_of(errno, "a stored tree cannot be read");
        }
        if (S_ISDIR(info.st_mode)) {
            const Result<Fd> child =
                detail::open_directory(system_file_ops(), dir, name);
            if (!child.ok()) {
                return child.status();
            }
            if (const Status status = read_tree_level(child.value().get(), path,
                                                      depth + 1, files, total);
                !status.ok()) {
                return status;
            }
            continue;
        }
        if (const Status status =
                read_tree_file(dir, name, std::move(path), files, total);
            !status.ok()) {
            return status;
        }
    }
    return {};
}

// What retention never removes, whatever `keep` is: the active version,
// the target a switch back at boot of it would go to (13.2, 0.17) and,
// while an apply is unfinished, its version, the one before it and the one
// a switch back goes to (13.5). Read before anything
// is removed: a record that cannot be read stops retention.
Result<std::set<VersionNumber>> versions_always_kept(
    const Store& store, std::optional<VersionNumber> active) {
    const Result<std::optional<ApplyRecord>> apply = read_apply(store);
    if (!apply.ok()) {
        return apply.status();
    }
    const Result<std::vector<HistoryEntry>> history =
        detail::history_entries(store);
    if (!history.ok()) {
        return history.status();
    }
    std::set<VersionNumber> kept;
    // The target a switch back at boot of the active version would go to
    // (13.2, 0.17).
    for (const std::optional<VersionNumber> number :
         {active, switch_back_target(history.value(), active)}) {
        if (number.has_value()) {
            kept.insert(number.value());
        }
    }
    if (const std::optional<ApplyRecord>& found = apply.value();
        found.has_value() && !confstore::is_final(found.value().state)) {
        kept.insert(found.value().version);
        for (const std::optional<VersionNumber> number :
             {found.value().previous, found.value().revert_to}) {
            if (number.has_value()) {
                kept.insert(number.value());
            }
        }
    }
    return kept;
}

constexpr Status BAD_PREPARED{
    StatusCode::DATA_CORRUPT,
    "versions/<n>.tmp is not what a commit writes; it was removed"};
constexpr Status NOT_NEXT{StatusCode::INVALID_ARGUMENT,
                          "a prepared version is not the next version"};
constexpr Status NOT_VALIDATED{
    StatusCode::DATA_CORRUPT,
    "the tree in versions/<n>.tmp is not the tree validated (its config_id "
    "differs from meta.json's); it was removed"};
constexpr Status NO_COMMENT{
    StatusCode::FAILED_PRECONDITION,
    "a commit needs a comment (configuration schemas 12.4 step 4)"};

// A digest as lower-case hexadecimal digits, two per byte.
std::string hex_digest(const Sha256Digest& digest) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned NIBBLE = 4;
    constexpr unsigned LOW = 0x0F;
    std::string text;
    text.reserve(digest.size() * 2);
    for (const std::uint8_t byte : digest) {
        text.push_back(DIGITS[byte >> NIBBLE]);
        text.push_back(DIGITS[byte & LOW]);
    }
    return text;
}

// A file of `tree/` as the check found it, for the digest after.
struct TreeFileSeen {
    std::string path;
    std::uint64_t size = 0;
    dev_t device = 0;
    ino_t inode = 0;
};

// What the check of a prepared `<n>.tmp` found (the review of slice 102d,
// B3). Each entry is given its owner and mode, synced and closed as soon as
// it is checked, so that only the directories on the way down are open at
// a time: a tree of 20,000 files needs no more descriptors than its depth
// (the review of PR 257).
struct PreparedCheck {
    StoreOwner owner;
    FileOps* ops = nullptr;
    std::vector<TreeFileSeen> tree_files;
    std::uint64_t tree_bytes = 0;
    std::string meta_text;
};

// Opens the entry `name` of `dir` without following a link: a directory,
// or a regular file with one link, owned by `uid`. It is looked at before
// it is opened, so that nothing else (a FIFO, a device) is ever opened,
// and again through the descriptor, which must be the entry looked at.
Result<Fd> open_checked(int dir, const std::string& name, bool directory,
                        uid_t uid, struct stat& info) {
    const auto expected = [directory, uid](const struct stat& seen) {
        return seen.st_uid == uid &&
               (directory ? S_ISDIR(seen.st_mode)
                          : S_ISREG(seen.st_mode) && seen.st_nlink == 1);
    };
    struct stat named {};
    if (::fstatat(dir, name.c_str(), &named, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? BAD_PREPARED
                               : detail::status_of(
                                     errno, "a prepared entry cannot be read");
    }
    if (!expected(named)) {
        return BAD_PREPARED;
    }
    const int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY |
                      O_CLOEXEC | (directory ? O_DIRECTORY : 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    Fd opened(::openat(dir, name.c_str(), flags));
    if (!opened.valid() || ::fstat(opened.get(), &info) != 0) {
        return errno == ENOENT || errno == ELOOP || errno == ENOTDIR
                   ? BAD_PREPARED
                   : detail::status_of(errno,
                                       "a prepared entry cannot be opened");
    }
    if (!expected(info) || info.st_dev != named.st_dev ||
        info.st_ino != named.st_ino) {
        return BAD_PREPARED;
    }
    return opened;
}

// Gives `entry` 13.2's owner and `mode` and syncs it. Nothing is written.
Status settle(const PreparedCheck& check, const Fd& entry, mode_t mode) {
    if (const int error =
            check.ops->set_owner(entry.get(), check.owner.uid, check.owner.gid);
        error != 0) {
        return detail::status_of(error,
                                 "a prepared entry cannot be given its owner");
    }
    if (const int error = check.ops->set_mode(entry.get(), mode); error != 0) {
        return detail::status_of(error,
                                 "a prepared entry cannot be given its mode");
    }
    if (const int error = check.ops->sync(entry.get()); error != 0) {
        return detail::status_of(error, "a prepared entry cannot be synced");
    }
    return {};
}

// The names of `dir`, which must be exactly `wanted` (sorted).
Status expect_names(int dir, const std::vector<std::string>& wanted) {
    const Result<std::vector<std::string>> names =
        detail::list_names(dir, wanted.size() + 1);
    if (!names.ok()) {
        return names.status().code() == StatusCode::OUT_OF_RANGE
                   ? BAD_PREPARED
                   : names.status();
    }
    return names.value() == wanted ? Status() : BAD_PREPARED;
}

// Reads all of the opened `file`, at most `limit` bytes, from its start.
Result<std::string> read_opened(int file, std::uint64_t size,
                                std::size_t limit) {
    if (size > limit) {
        return BAD_PREPARED;
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::size_t done = 0;
    while (done < text.size()) {
        const std::span<char> rest = std::span<char>(text).subspan(done);
        const ssize_t got =
            ::pread(file, rest.data(), rest.size(), static_cast<off_t>(done));
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return BAD_PREPARED;
        }
        done += static_cast<std::size_t>(got);
    }
    return text;
}

// Checks, settles and closes the file `name` of `dir`; `meta` reads it too.
Status check_file(int dir, const std::string& name, PreparedCheck& check,
                  bool meta = false) {
    struct stat info {};
    Result<Fd> file = open_checked(dir, name, false, check.owner.uid, info);
    if (!file.ok()) {
        return file.status();
    }
    if (meta) {
        Result<std::string> text = read_opened(
            file.value().get(), static_cast<std::uint64_t>(info.st_size),
            confstore::MAX_META_BYTES);
        if (!text.ok()) {
            return text.status();
        }
        check.meta_text = std::move(text).value();
    }
    return settle(check, file.value(), FILE_MODE);
}

Status check_tree_level(int dir, const std::string& prefix, std::size_t level,
                        PreparedCheck& check);

// One entry `name` of the level of `tree/` open as `dir`, at `path`: a file
// checked, recorded, settled and closed; a directory checked, its contents,
// then settled and closed, so that a directory is synced after what it
// holds.
// NOLINTNEXTLINE(misc-no-recursion): bounded by MAX_TREE_DEPTH, checked first
Status check_tree_entry(int dir, const std::string& name, std::string path,
                        std::size_t level, PreparedCheck& check) {
    struct stat named {};
    if (::fstatat(dir, name.c_str(), &named, AT_SYMLINK_NOFOLLOW) != 0) {
        return detail::status_of(errno, "a prepared entry cannot be read");
    }
    const bool directory = S_ISDIR(named.st_mode);
    // A file may be the last of MAX_TREE_DEPTH names; a directory holds at
    // least one more.
    if (directory && level + 1 >= MAX_TREE_DEPTH) {
        return BAD_PREPARED;
    }
    struct stat info {};
    Result<Fd> opened =
        open_checked(dir, name, directory, check.owner.uid, info);
    if (!opened.ok()) {
        return opened.status();
    }
    if (directory) {
        if (const Status status =
                check_tree_level(opened.value().get(), path, level + 1, check);
            !status.ok()) {
            return status;
        }
        return settle(check, opened.value(), DIRECTORY_MODE);
    }
    check.tree_bytes += static_cast<std::uint64_t>(info.st_size);
    check.tree_files.push_back(
        {.path = std::move(path),
         .size = static_cast<std::uint64_t>(info.st_size),
         .device = info.st_dev,
         .inode = info.st_ino});
    if (check.tree_files.size() > MAX_TREE_FILES ||
        check.tree_bytes > MAX_TREE_BYTES) {
        return BAD_PREPARED;
    }
    return settle(check, opened.value(), FILE_MODE);
}

// Checks the level of `tree/` open as `dir`, `level` names below it, whose
// path is `prefix` (empty at the top).
// NOLINTNEXTLINE(misc-no-recursion): bounded by MAX_TREE_DEPTH, checked first
Status check_tree_level(int dir, const std::string& prefix, std::size_t level,
                        PreparedCheck& check) {
    if (level >= MAX_TREE_DEPTH) {
        return BAD_PREPARED;
    }
    const Result<std::vector<std::string>> names =
        detail::list_names(dir, MAX_TREE_FILES + 1);
    if (!names.ok()) {
        return names.status().code() == StatusCode::OUT_OF_RANGE
                   ? BAD_PREPARED
                   : names.status();
    }
    for (const std::string& name : names.value()) {
        std::string path = prefix;
        if (!path.empty()) {
            path += '/';
        }
        path += name;
        if (!detail::is_tree_name(name) || path.size() > MAX_TREE_PATH_BYTES) {
            return BAD_PREPARED;
        }
        if (const Status status =
                check_tree_entry(dir, name, std::move(path), level, check);
            !status.ok()) {
            return status;
        }
    }
    return {};
}

// B3: `<n>.tmp`, open as `version`, holds exactly what a commit writes.
// Everything but `<n>.tmp` itself is settled on the way.
Status check_prepared(int version, const PreparedCommit& request,
                      PreparedCheck& check) {
    std::vector<std::string> top{std::string(confstore::META_FILE),
                                 std::string(confstore::TAG_SET_FILE),
                                 std::string(confstore::TAG_SET_NAMES_FILE),
                                 std::string(confstore::TREE_DIR)};
    if (!request.processes.empty()) {
        top.emplace_back(confstore::EXPANDED_DIR);
    }
    if (request.validator_build) {
        top.emplace_back(confstore::VALIDATOR_BUILD_FILE);
    }
    std::sort(top.begin(), top.end());
    if (const Status status = expect_names(version, top); !status.ok()) {
        return status;
    }
    if (const Status status = check_file(
            version, std::string(confstore::META_FILE), check, /*meta=*/true);
        !status.ok()) {
        return status;
    }
    for (const std::string_view name :
         {confstore::TAG_SET_FILE, confstore::TAG_SET_NAMES_FILE}) {
        if (const Status status = check_file(version, std::string(name), check);
            !status.ok()) {
            return status;
        }
    }
    if (request.validator_build) {
        if (const Status status = check_file(
                version, std::string(confstore::VALIDATOR_BUILD_FILE), check);
            !status.ok()) {
            return status;
        }
    }
    struct stat info {};
    Result<Fd> tree = open_checked(version, std::string(confstore::TREE_DIR),
                                   true, check.owner.uid, info);
    if (!tree.ok()) {
        return tree.status();
    }
    if (const Status status =
            check_tree_level(tree.value().get(), {}, 0, check);
        !status.ok()) {
        return status;
    }
    if (check.tree_files.empty()) {
        return BAD_PREPARED;
    }
    if (const Status status = settle(check, tree.value(), DIRECTORY_MODE);
        !status.ok()) {
        return status;
    }
    if (request.processes.empty()) {
        return {};
    }
    Result<Fd> expanded =
        open_checked(version, std::string(confstore::EXPANDED_DIR), true,
                     check.owner.uid, info);
    if (!expanded.ok()) {
        return expanded.status();
    }
    std::vector<std::string> files;
    files.reserve(request.processes.size());
    for (const std::string& process : request.processes) {
        files.push_back(process + ".json");
    }
    std::sort(files.begin(), files.end());
    if (const Status status = expect_names(expanded.value().get(), files);
        !status.ok()) {
        return status;
    }
    for (const std::string& file : files) {
        if (const Status status =
                check_file(expanded.value().get(), file, check);
            !status.ok()) {
            return status;
        }
    }
    return settle(check, expanded.value(), DIRECTORY_MODE);
}

// Opens the file at `path` below `tree` one name at a time, never following
// a link; it must still be the file the check saw.
Result<Fd> open_seen(int tree, const TreeFileSeen& seen) {
    std::vector<std::string> parts;
    if (!detail::split_tree_path(seen.path, parts)) {
        return BAD_PREPARED;
    }
    Fd parent;
    int dir = tree;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        Fd next(::openat(dir, parts[i].c_str(), FLAGS));
        if (!next.valid()) {
            return BAD_PREPARED;
        }
        parent = std::move(next);
        dir = parent.get();
    }
    constexpr int FLAGS =
        O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    Fd file(::openat(dir, parts.back().c_str(), FLAGS));
    struct stat info {};
    if (!file.valid() || ::fstat(file.get(), &info) != 0 ||
        !S_ISREG(info.st_mode) || info.st_dev != seen.device ||
        info.st_ino != seen.inode ||
        static_cast<std::uint64_t>(info.st_size) != seen.size) {
        return BAD_PREPARED;
    }
    return file;
}

// The `config_id` of the files below `tree`, as the check saw them, read
// again in byte order of their paths through the same streaming digest as
// root's (12.8): the committed bytes must be the validated ones.
Result<std::string> tree_config_id(int tree, std::vector<TreeFileSeen>& files) {
    std::sort(files.begin(), files.end(),
              [](const TreeFileSeen& left, const TreeFileSeen& right) {
                  return left.path < right.path;
              });
    ConfigIdStream stream;
    constexpr std::size_t CHUNK = std::size_t{64} << 10U;
    std::vector<char> buffer(CHUNK);
    for (const TreeFileSeen& seen : files) {
        const Result<Fd> file = open_seen(tree, seen);
        if (!file.ok()) {
            return file.status();
        }
        stream.begin_file(seen.path, seen.size);
        std::uint64_t left = seen.size;
        while (left > 0) {
            const ssize_t got = ::read(file.value().get(), buffer.data(),
                                       std::min<std::uint64_t>(left, CHUNK));
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got <= 0) {
                return BAD_PREPARED;
            }
            stream.update(
                std::string_view(buffer.data(), static_cast<std::size_t>(got)));
            left -= static_cast<std::uint64_t>(got);
        }
    }
    return hex_digest(stream.finish());
}

// The processes of a prepared commit: process names, each once, at most
// as many as a record holds.
// `scada-tagd` is always installed: a list of processes not installed
// that names it would make every result one with no report (the review of
// PR 258).
bool names_tagd(const std::vector<std::string>& not_installed) {
    return std::ranges::find(not_installed, "tagd") != not_installed.end();
}

bool valid_processes(const std::vector<std::string>& processes) {
    std::set<std::string> seen;
    return processes.size() <= confstore::MAX_RECORD_PROCESSES &&
           std::ranges::all_of(processes, [&seen](const std::string& process) {
               return confstore::is_process_name(process) &&
                      seen.insert(process).second;
           });
}

// The `started` entry and `apply.json` of a commit, from the version's
// `meta.json`, checked as the records check them, so that nothing the
// history would refuse is ever renamed into place.
struct CommitRecords {
    StartedEntry started;
    ApplyRecord apply;
};

Result<CommitRecords> commit_records(const confstore::Meta& meta,
                                     const PreparedCommit& request) {
    CommitRecords records;
    StartedEntry& started = records.started;
    started.version = meta.version;
    started.parent = meta.parent;
    started.author = meta.author;
    started.time_ms = meta.time_ms;
    started.comment = meta.comment;
    started.kind = request.kind;
    started.not_installed = request.not_installed;
    started.origin = request.origin;
    started.rollback_of = request.rollback_of;
    if (const Status status =
            confstore::set_warnings(started, request.warnings);
        !status.ok()) {
        return status;
    }
    if (const Result<std::string> line =
            confstore::write_history_entry(started);
        !line.ok()) {
        return line.status();
    }
    ApplyRecord& record = records.apply;
    record.version = meta.version;
    record.previous = meta.parent;
    record.kind = request.kind;
    record.not_installed = request.not_installed;
    record.state = ApplyState::STARTED;
    record.started_ms = meta.time_ms;
    if (const Result<std::string> text = confstore::write_apply_record(record);
        !text.ok()) {
        return text.status();
    }
    return records;
}

// The checks and the settling of `<n>.tmp`, open as `version` in
// `versions`, before step 2: the records to write after it.
Result<CommitRecords> check_before_rename(const Store& store, int versions,
                                          const PreparedCommit& request,
                                          const StoreOwner& owner,
                                          FileOps& ops) {
    if (request.version == 0 || !valid_processes(request.processes) ||
        names_tagd(request.not_installed)) {
        return BAD_REQUEST;
    }
    const Result<std::optional<ApplyRecord>> apply = read_apply(store);
    if (!apply.ok()) {
        return apply.status();
    }
    if (const std::optional<ApplyRecord>& found = apply.value();
        found.has_value() && !confstore::is_final(found.value().state)) {
        return APPLY_IN_PROGRESS;
    }
    const Result<std::optional<VersionNumber>> active = active_or_none(store);
    if (!active.ok()) {
        return active.status();
    }
    // `<n>.tmp` is the highest number anywhere, and nothing else is `<n>`.
    const Result<VersionNumber> next = next_version_number(store);
    if (!next.ok()) {
        return next.status();
    }
    const Result<std::vector<HistoryEntry>> history =
        detail::history_entries(store);
    if (!history.ok()) {
        return history.status();
    }
    struct stat info {};
    if (next.value() != request.version + 1 ||
        has_entry(history.value(), request.version, false) ||
        has_entry(history.value(), request.version, true) ||
        ::fstatat(versions, confstore::version_name(request.version).c_str(),
                  &info, AT_SYMLINK_NOFOLLOW) == 0 ||
        ::fstatat(versions, confstore::removing_name(request.version).c_str(),
                  &info, AT_SYMLINK_NOFOLLOW) == 0) {
        return NOT_NEXT;
    }
    Result<Fd> version =
        open_checked(versions, confstore::temporary_name(request.version), true,
                     owner.uid, info);
    if (!version.ok()) {
        return version.status();
    }
    PreparedCheck check{.owner = owner,
                        .ops = &ops,
                        .tree_files = {},
                        .tree_bytes = 0,
                        .meta_text = {}};
    if (const Status status =
            check_prepared(version.value().get(), request, check);
        !status.ok()) {
        return status;
    }
    const Result<confstore::Meta> meta = confstore::read_meta(check.meta_text);
    if (!meta.ok() || meta.value().version != request.version ||
        meta.value().parent != active.value()) {
        return BAD_PREPARED;
    }
    if (meta.value().comment.empty()) {
        return NO_COMMENT;
    }
    Result<Fd> tree =
        open_checked(version.value().get(), std::string(confstore::TREE_DIR),
                     true, owner.uid, info);
    if (!tree.ok()) {
        return tree.status();
    }
    const Result<std::string> config_id =
        tree_config_id(tree.value().get(), check.tree_files);
    if (!config_id.ok()) {
        return config_id.status();
    }
    if (config_id.value() != meta.value().config_id) {
        return NOT_VALIDATED;
    }
    Result<CommitRecords> records = commit_records(meta.value(), request);
    if (!records.ok()) {
        return records.status();
    }
    // `<n>.tmp` last, once all it holds is synced.
    if (const Status status = settle(check, version.value(), DIRECTORY_MODE);
        !status.ok()) {
        return status;
    }
    return records;
}

}  // namespace

std::string config_id_of(const std::vector<TreeFile>& tree) {
    std::vector<const TreeFile*> files;
    files.reserve(tree.size());
    for (const TreeFile& file : tree) {
        files.push_back(&file);
    }
    std::sort(files.begin(), files.end(),
              [](const TreeFile* left, const TreeFile* right) {
                  return left->path < right->path;
              });
    ConfigIdStream stream;
    for (const TreeFile* file : files) {
        stream.begin_file(file->path, file->bytes.size());
        stream.update(file->bytes);
    }
    return hex_digest(stream.finish());
}

Result<VersionNumber> next_version_number(const Store& store) {
    try {
        const Result<std::vector<HistoryEntry>> history =
            detail::history_entries(store);
        if (!history.ok()) {
            return history.status();
        }
        VersionNumber highest = 0;
        for (const HistoryEntry& entry : history.value()) {
            highest = std::max(highest, detail::entry_version(entry));
        }
        const Result<confstore::VersionListing> listing = store.list_versions();
        if (!listing.ok() && listing.status().code() != StatusCode::NOT_FOUND) {
            return listing.status();
        }
        if (listing.ok()) {
            for (const confstore::VersionEntry& entry :
                 listing.value().entries) {
                highest = std::max(highest, entry.number);
            }
        }
        if (highest >= confstore::MAX_VERSION) {
            return Status(StatusCode::OUT_OF_RANGE,
                          "the version numbers are used up");
        }
        return highest + 1;
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Status write_apply(const Store& store, const confstore::StoreLock& /*lock*/,
                   const ApplyRecord& record, const StoreOwner& owner,
                   FileOps& ops) {
    try {
        const Result<std::string> text = confstore::write_apply_record(record);
        if (!text.ok()) {
            return text.status();
        }
        const int root = store.descriptor();
        const std::string temporary(confstore::APPLY_TMP);
        bool removed = false;
        if (const Status status =
                remove_if_there(ops, root, temporary, removed);
            !status.ok()) {
            return status;
        }
        if (const Status status = detail::write_new_file(ops, root, temporary,
                                                         text.value(), owner);
            !status.ok()) {
            return status;
        }
        if (const int error =
                ops.rename(root, temporary, std::string(confstore::APPLY_FILE));
            error != 0) {
            return detail::status_of(error, "apply.json cannot be renamed");
        }
        return sync_directory(ops, root);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Status switch_active(const Store& store, const confstore::StoreLock& /*lock*/,
                     VersionNumber version, FileOps& ops) {
    try {
        bool renamed = false;
        return switch_link(store, version, ops, renamed);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<CommitOutcome> commit_prepared(const Store& store,
                                      const confstore::StoreLock& lock,
                                      const PreparedCommit& request,
                                      const StoreOwner& owner, FileOps& ops) {
    try {
        if (const Status status = check_lock(store, lock); !status.ok()) {
            return status;
        }
        Result<Fd> versions = detail::open_directory(
            ops, store.descriptor(), std::string(confstore::VERSIONS_DIR));
        if (!versions.ok()) {
            return versions.status().code() == StatusCode::NOT_FOUND
                       ? BAD_PREPARED
                       : versions.status();
        }
        const int versions_dir = versions.value().get();
        const std::string temporary =
            confstore::temporary_name(request.version);
        const std::string name = confstore::version_name(request.version);
        // Up to the rename, a failure removes `<n>.tmp`: it was the
        // caller's to hand over, and never becomes a version.
        const auto refuse = [&](const Status& status) {
            bool removed = false;
            static_cast<void>(
                remove_if_there(ops, versions_dir, temporary, removed));
            return status;
        };
        const Result<CommitRecords> records =
            check_before_rename(store, versions_dir, request, owner, ops);
        if (!records.ok()) {
            // A request outside its form may name a number that is not the
            // caller's `<n>.tmp` (another's, or none): it is left as it is,
            // and recovery removes a stale one.
            return records.status().code() == StatusCode::INVALID_ARGUMENT
                       ? records.status()
                       : refuse(records.status());
        }
        // Step 2.
        if (const int error = ops.rename(versions_dir, temporary, name);
            error != 0) {
            return refuse(
                detail::status_of(error, "a new version cannot be renamed"));
        }
        if (const Status status = sync_directory(ops, versions_dir);
            !status.ok()) {
            return status;
        }
        // The `started` entry, before the link moves (13.2).
        if (const Status status = append_history(
                store, lock, records.value().started, owner, ops);
            !status.ok()) {
            static_cast<void>(
                remove_version(store, lock, request.version, ops));
            return status;
        }
        // Step 3.
        if (const Status status =
                write_apply(store, lock, records.value().apply, owner, ops);
            !status.ok()) {
            return status;
        }
        bool renamed = false;
        if (const Status status =
                switch_link(store, request.version, ops, renamed);
            !status.ok()) {
            if (renamed) {
                return CommitOutcome{request.version, false};
            }
            return status;
        }
        return CommitOutcome{request.version, true};
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<CommitOutcome> commit(const Store& store,
                             const confstore::StoreLock& lock,
                             const CommitRequest& request,
                             const StoreOwner& owner, FileOps& ops) {
    try {
        if (!valid_request(request) || names_tagd(request.not_installed) ||
            request.config_id != config_id_of(request.tree)) {
            return BAD_REQUEST;
        }
        if (request.comment.empty()) {
            return NO_COMMENT;
        }
        // What an earlier command left is finished first, so that one
        // failed commit does not block every later one until a boot.
        if (const Result<RecoveryReport> recovered = recover_unguarded(
                store, lock, {request.time_ms, false}, owner, ops);
            !recovered.ok()) {
            return recovered.status();
        }
        const Result<std::optional<ApplyRecord>> apply = read_apply(store);
        if (!apply.ok()) {
            return apply.status();
        }
        if (const std::optional<ApplyRecord>& found = apply.value();
            found.has_value() && !confstore::is_final(found.value().state)) {
            return APPLY_IN_PROGRESS;
        }
        const Result<std::optional<VersionNumber>> active =
            active_or_none(store);
        if (!active.ok()) {
            return active.status();
        }
        const Result<VersionNumber> number = next_version_number(store);
        if (!number.ok()) {
            return number.status();
        }
        const VersionNumber version = number.value();

        confstore::Meta meta;
        meta.version = version;
        meta.parent = active.value();
        meta.author = request.author;
        meta.time_ms = request.time_ms;
        meta.comment = request.comment;
        meta.config_id = request.config_id;
        meta.config_hash = request.config_hash;
        meta.expanded_format = request.expanded_format;
        meta.checked = request.checked;
        const Result<std::string> meta_text = confstore::write_meta(meta);
        if (!meta_text.ok()) {
            return meta_text.status();
        }
        PreparedCommit prepared;
        prepared.version = version;
        for (const ExpandedFile& file : request.expanded) {
            prepared.processes.push_back(file.process);
        }
        prepared.kind = request.kind;
        prepared.not_installed = request.not_installed;
        prepared.warnings = request.warnings;
        prepared.origin = request.origin;
        prepared.rollback_of = request.rollback_of;
        // Checked before anything is written, so that a record the history
        // would refuse never leaves a version behind.
        if (const Result<CommitRecords> records =
                commit_records(meta, prepared);
            !records.ok()) {
            return records.status();
        }

        Result<Fd> versions = versions_directory(store, ops, owner);
        if (!versions.ok()) {
            return versions.status();
        }
        const int versions_dir = versions.value().get();
        const std::string temporary = confstore::temporary_name(version);
        // Step 1.
        if (const Status status =
                write_version(ops, versions_dir, temporary, request,
                              meta_text.value(), owner);
            !status.ok()) {
            bool removed = false;
            static_cast<void>(
                remove_if_there(ops, versions_dir, temporary, removed));
            return status;
        }
        return commit_prepared(store, lock, prepared, owner, ops);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<Fd> make_prepared(const Store& store, const confstore::StoreLock& lock,
                         VersionNumber version, const StoreOwner& owner,
                         FileOps& ops) {
    // 13.4 step 1: private while it is filled; `commit_prepared` settles it.
    constexpr mode_t PREPARING_MODE = 0700;
    try {
        if (const Status status = check_lock(store, lock); !status.ok()) {
            return status;
        }
        if (version == 0 || version > confstore::MAX_VERSION) {
            return BAD_REQUEST;
        }
        const Result<Fd> versions = versions_directory(store, ops, owner);
        if (!versions.ok()) {
            return versions.status();
        }
        const std::string name = confstore::temporary_name(version);
        if (const int error = ops.make_directory(versions.value().get(), name,
                                                 PREPARING_MODE);
            error != 0) {
            return error == EEXIST
                       ? Status(StatusCode::ALREADY_EXISTS,
                                "the version's .tmp directory is already there")
                       : detail::status_of(error,
                                           "the version's .tmp directory "
                                           "cannot be made");
        }
        return detail::open_directory(ops, versions.value().get(), name);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Status discard_prepared(const Store& store, const confstore::StoreLock& lock,
                        VersionNumber version, FileOps& ops) {
    try {
        if (const Status status = check_lock(store, lock); !status.ok()) {
            return status;
        }
        const Result<Fd> versions = detail::open_directory(
            ops, store.descriptor(), std::string(confstore::VERSIONS_DIR));
        if (!versions.ok()) {
            return versions.status();
        }
        const std::string name = confstore::temporary_name(version);
        struct stat there {};
        if (::fstatat(versions.value().get(), name.c_str(), &there,
                      AT_SYMLINK_NOFOLLOW) != 0) {
            return errno == ENOENT
                       ? Status()
                       : detail::status_of(errno,
                                           "the version's .tmp directory "
                                           "cannot be read");
        }
        if (!S_ISDIR(there.st_mode)) {
            // Anything else in its place is removed as a name.
            const int error = ops.remove(versions.value().get(), name, false);
            return error == 0 ? Status()
                              : detail::status_of(error,
                                                  "the version's .tmp entry "
                                                  "cannot be removed");
        }
        return detail::remove_tree(ops, versions.value().get(), name);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Status remove_version(const Store& store, const confstore::StoreLock& /*lock*/,
                      VersionNumber version, FileOps& ops) {
    try {
        const Result<Fd> versions = detail::open_directory(
            ops, store.descriptor(), std::string(confstore::VERSIONS_DIR));
        if (!versions.ok()) {
            return versions.status();
        }
        const int dir = versions.value().get();
        const std::string removing = confstore::removing_name(version);
        if (const int error =
                ops.rename(dir, confstore::version_name(version), removing);
            error != 0) {
            return detail::status_of(error,
                                     "a version cannot be renamed to "
                                     "its .del name");
        }
        if (const Status status = sync_directory(ops, dir); !status.ok()) {
            return status;
        }
        return detail::remove_tree(ops, dir, removing);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<std::vector<VersionNumber>> apply_retention(
    const Store& store, const confstore::StoreLock& lock, std::size_t keep,
    const std::string& current_config_hash, FileOps& ops) {
    try {
        if (const Status status = check_lock(store, lock); !status.ok()) {
            return status;
        }
        const Result<confstore::VersionListing> listing = store.list_versions();
        if (!listing.ok()) {
            return listing.status();
        }
        const Result<std::optional<VersionNumber>> active =
            active_or_none(store);
        if (!active.ok()) {
            return active.status();
        }
        const Result<std::set<VersionNumber>> always_kept =
            versions_always_kept(store, active.value());
        if (!always_kept.ok()) {
            return always_kept.status();
        }
        std::vector<VersionNumber> numbers;
        for (const confstore::VersionEntry& entry : listing.value().entries) {
            if (entry.kind == EntryKind::VERSION) {
                numbers.push_back(entry.number);
            }
        }
        std::sort(numbers.begin(), numbers.end(), std::greater<>());
        std::vector<VersionNumber> doomed;
        std::size_t kept = 0;
        bool current_kept = false;
        for (const VersionNumber number : numbers) {
            const Result<confstore::Version> version =
                store.open_version(number);
            if (!version.ok()) {
                continue;  // not understood: kept, not counted
            }
            const bool current =
                !current_kept &&
                version.value().meta.config_hash == current_config_hash;
            current_kept = current_kept || current;
            if (kept < keep) {
                ++kept;
            } else if (!always_kept.value().contains(number) && !current) {
                doomed.push_back(number);
            }
        }
        std::sort(doomed.begin(), doomed.end());
        for (const VersionNumber number : doomed) {
            if (const Status status = remove_version(store, lock, number, ops);
                !status.ok()) {
                return status;
            }
        }
        return doomed;
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

namespace {

constexpr Status NOT_STARTED{
    StatusCode::FAILED_PRECONDITION,
    "apply.json does not name a started apply of this version"};
constexpr Status NOT_A_RESULT{StatusCode::INVALID_ARGUMENT,
                              "an apply's result must be a result state"};

// `apply.json`, which must name `version` with state `started`.
Result<ApplyRecord> started_record(const Store& store, VersionNumber version) {
    Result<std::optional<ApplyRecord>> apply = read_apply(store);
    if (!apply.ok()) {
        return apply.status();
    }
    std::optional<ApplyRecord> record = std::move(apply).value();
    if (!record.has_value() || record->version != version ||
        record->state != ApplyState::STARTED) {
        return NOT_STARTED;
    }
    return std::move(*record);
}

}  // namespace

Status record_apply_result(const Store& store, const confstore::StoreLock& lock,
                           const ApplyRecord& record, const StoreOwner& owner,
                           FileOps& ops) {
    try {
        if (const Status status = check_lock(store, lock); !status.ok()) {
            return status;
        }
        if (!confstore::is_result(record.state) ||
            record.state == ApplyState::NOT_APPLIED ||
            record.revert_to.has_value()) {
            return NOT_A_RESULT;
        }
        Result<ApplyRecord> started = started_record(store, record.version);
        if (!started.ok()) {
            return started.status();
        }
        // What the commit wrote stays; the result, its time and the
        // reports are the caller's.
        ApplyRecord final_record = std::move(started).value();
        final_record.state = record.state;
        final_record.finished_ms =
            std::max(record.finished_ms.value_or(final_record.started_ms),
                     final_record.started_ms);
        final_record.after_restart = record.after_restart;
        final_record.reports = record.reports;
        if (const Result<std::string> text =
                confstore::write_apply_record(final_record);
            !text.ok()) {
            return text.status();
        }
        Result<std::vector<HistoryEntry>> history =
            detail::history_entries(store);
        if (!history.ok()) {
            return history.status();
        }
        ResultEntry result = new_result(
            final_record.version, final_record.state,
            {final_record.finished_ms.value_or(0), final_record.after_restart});
        result.reports = final_record.reports;
        if (const Status status =
                record_result(store, lock, history.value(), result, owner, ops);
            !status.ok()) {
            return status;
        }
        return write_apply(store, lock, final_record, owner, ops);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Status switch_back(const Store& store, const confstore::StoreLock& lock,
                   const ApplyRecord& record, const StoreOwner& owner,
                   FileOps& ops) {
    try {
        if (const Status status = check_lock(store, lock); !status.ok()) {
            return status;
        }
        Result<ApplyRecord> started = started_record(store, record.version);
        if (!started.ok()) {
            return started.status();
        }
        ApplyRecord reverting = std::move(started).value();
        if (!reverting.previous.has_value() ||
            !store.open_version(reverting.previous.value()).ok()) {
            return NO_SWITCH_BACK_TARGET;
        }
        reverting.state = ApplyState::REVERTING;
        reverting.revert_to = reverting.previous;
        reverting.reports = record.reports;
        // `reverting` reaches the disk before `active` moves back, as in
        // commit step 3 (13.5).
        if (const Status status =
                write_apply(store, lock, reverting, owner, ops);
            !status.ok()) {
            return status;
        }
        const Result<std::optional<VersionNumber>> active =
            active_or_none(store);
        if (!active.ok()) {
            return active.status();
        }
        Result<std::vector<HistoryEntry>> history =
            detail::history_entries(store);
        if (!history.ok()) {
            return history.status();
        }
        RecoveryReport report;
        return finish_switch_back(
            store, lock, &history.value(), reverting, active.value(),
            {std::max(record.finished_ms.value_or(reverting.started_ms),
                      reverting.started_ms),
             record.after_restart},
            owner, ops, report);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

namespace {

// What `apply.json` held before a switch back at boot, written back when
// its history entry cannot be (13.5: nothing moves). With no record before,
// `reverting_at_boot` stays, and the next holder of the lock finishes it,
// entry first.
Status restore_apply(const Store& store, const confstore::StoreLock& lock,
                     const std::optional<ApplyRecord>& before,
                     const StoreOwner& owner, FileOps& ops) {
    if (!before.has_value()) {
        return {};
    }
    return write_apply(store, lock, before.value(), owner, ops);
}

ApplyRecord reverting_at_boot(const std::optional<ApplyRecord>& before,
                              const BootSwitchRequest& request) {
    ApplyRecord record;
    if (before.has_value() && before.value().version == request.refused) {
        record.previous = before.value().previous;
        record.kind = before.value().kind;
        record.not_installed = before.value().not_installed;
        record.started_ms = before.value().started_ms;
    } else {
        record.kind = ApplyKind::RESTART;
        record.started_ms = request.now_ms;
    }
    record.version = request.refused;
    record.state = ApplyState::REVERTING_AT_BOOT;
    record.revert_to = request.target;
    record.boot_id = request.boot_id;
    record.after_restart = true;
    record.started_ms = std::min(record.started_ms, request.now_ms);
    return record;
}

Result<BootSwitchOutcome> switch_back_at_boot_unguarded(
    const Store& store, const confstore::StoreLock& lock,
    const BootSwitchRequest& request, const StoreOwner& owner, FileOps& ops) {
    if (const Status status = check_lock(store, lock); !status.ok()) {
        return status;
    }
    if (!confstore::is_boot_id(request.boot_id) ||
        request.target == request.refused || request.target == 0) {
        return BAD_BOOT_SWITCH;
    }
    const Result<std::optional<ApplyRecord>> before = read_apply(store);
    if (!before.ok()) {
        return before.status();
    }
    if (const std::optional<ApplyRecord>& found = before.value();
        found.has_value() && !confstore::is_final(found->state)) {
        return APPLY_IN_PROGRESS;
    }
    const Result<std::optional<VersionNumber>> active = active_or_none(store);
    if (!active.ok()) {
        return active.status();
    }
    if (active.value() != request.refused) {
        return NOT_THE_ACTIVE;
    }
    Result<std::vector<HistoryEntry>> history = detail::history_entries(store);
    if (!history.ok()) {
        return history.status();
    }
    // Every check comes before the first write (13.5, the 0.16 erratum):
    // once `reverting_at_boot` is on disk the decision is journalled and
    // steps 2 to 4 complete, as a finisher's do. Under the lock the target
    // cannot vanish, since retention runs under it too.
    BootSwitchOutcome outcome;
    if (has_switch_back_in_boot(history.value(), request.boot_id)) {
        outcome.already_done = true;
        return outcome;
    }
    if (!store.open_version(request.target).ok()) {
        outcome.no_target = true;
        return outcome;
    }
    if (request.before_first_write) {
        if (const Status check = request.before_first_write(); !check.ok()) {
            outcome.withheld = true;
            outcome.withheld_status = check;
            return outcome;
        }
    }
    // 1. `reverting_at_boot`, on disk before anything else.
    const ApplyRecord record = reverting_at_boot(before.value(), request);
    if (const Status status = write_apply(store, lock, record, owner, ops);
        !status.ok()) {
        return status;
    }
    // 2. The history entry; without it, nothing moves (13.5, the owner's
    // ruling of 2026-12-03).
    const SwitchBackEntry entry{.refused = request.refused,
                                .target = request.target,
                                .time_ms = request.now_ms,
                                .boot_id = request.boot_id,
                                .reason = std::string(BOOT_SWITCH_REASON)};
    if (const Status status = append_history(store, lock, entry, owner, ops);
        !status.ok()) {
        outcome.history_failed = true;
        outcome.history_status = status;
        if (const Status restored =
                restore_apply(store, lock, before.value(), owner, ops);
            !restored.ok()) {
            return restored;
        }
        return outcome;
    }
    history.value().emplace_back(entry);
    // 3. `active`, then 4. `switched_back`.
    RecoveryReport unused;
    if (const Status status = finish_boot_switch(
            store, lock, history.value(), record, active.value(),
            {request.now_ms, true}, owner, ops, unused);
        !status.ok()) {
        return status;
    }
    outcome.moved = true;
    return outcome;
}

}  // namespace

Result<BootSwitchOutcome> switch_back_at_boot(const Store& store,
                                              const confstore::StoreLock& lock,
                                              const BootSwitchRequest& request,
                                              const StoreOwner& owner,
                                              FileOps& ops) {
    try {
        return switch_back_at_boot_unguarded(store, lock, request, owner, ops);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<std::vector<HistoryEntry>> read_history_entries(const Store& store) {
    try {
        return detail::history_entries(store);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<bool> switched_back_in_boot(const Store& store,
                                   std::string_view boot_id) {
    try {
        const Result<std::vector<HistoryEntry>> history =
            detail::history_entries(store);
        if (!history.ok()) {
            return history.status();
        }
        return has_switch_back_in_boot(history.value(), boot_id);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<std::optional<VersionNumber>> last_good_version(
    const Store& store, VersionNumber other_than) {
    try {
        const Result<std::vector<HistoryEntry>> history =
            detail::history_entries(store);
        if (!history.ok()) {
            return history.status();
        }
        return switch_back_target(history.value(), other_than);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<RecoveryReport> recover(const Store& store,
                               const confstore::StoreLock& lock,
                               std::int64_t now_ms, const StoreOwner& owner,
                               bool after_boot, FileOps& ops) {
    try {
        return recover_unguarded(store, lock, {now_ms, after_boot}, owner, ops);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Status recover_into(const Store& store, const confstore::StoreLock& lock,
                    std::int64_t now_ms, const StoreOwner& owner,
                    bool after_boot, RecoveryReport& report, FileOps& ops) {
    try {
        return recover_into_unguarded(store, lock, {now_ms, after_boot}, owner,
                                      ops, report);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<std::vector<TreeFile>> read_tree(const Store& store,
                                        VersionNumber version) {
    try {
        const Result<confstore::Version> opened = store.open_version(version);
        if (!opened.ok()) {
            return opened.status();
        }
        const Result<Fd> tree =
            detail::open_directory(system_file_ops(), opened.value().dir.get(),
                                   std::string(confstore::TREE_DIR));
        if (!tree.ok()) {
            return tree.status();
        }
        std::vector<TreeFile> files;
        std::size_t total = 0;
        if (const Status status =
                read_tree_level(tree.value().get(), "", 1, files, total);
            !status.ok()) {
            return status;
        }
        std::sort(files.begin(), files.end(),
                  [](const TreeFile& left, const TreeFile& right) {
                      return left.path < right.path;
                  });
        return files;
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Status remove_root_entry(const Store& store, const confstore::StoreLock& lock,
                         const std::string& name, bool& removed, FileOps& ops) {
    removed = false;
    if (const Status status = check_lock(store, lock); !status.ok()) {
        return status;
    }
    if (name.empty() || name == "." || name == ".." ||
        name.find('/') != std::string::npos) {
        return {StatusCode::INVALID_ARGUMENT,
                "the name of a store entry is not a single name"};
    }
    return remove_if_there(ops, store.descriptor(), name, removed);
}

}  // namespace scada::confcommit
