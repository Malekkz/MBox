// Commit, the switch of `active`, retention and recovery (configuration
// schemas 13.2, 13.4, 13.5; decision D-196).

#include "scada/confcommit/writer.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "tree_io.h"

#include <fcntl.h>
#include <sys/stat.h>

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
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confcommit {

namespace {

using confstore::ApplyRecord;
using confstore::ApplyState;
using confstore::EntryKind;
using confstore::HistoryEntry;
using confstore::ResultEntry;
using confstore::StartedEntry;
using confstore::Store;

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
         {confstore::APPLY_TMP, confstore::ACTIVE_TMP,
          confstore::STAGING_TMP}) {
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

Result<RecoveryReport> recover_unguarded(const Store& store,
                                         const confstore::StoreLock& lock,
                                         const Stamp& stamp,
                                         const StoreOwner& owner,
                                         FileOps& ops) {
    if (const Status status = check_lock(store, lock); !status.ok()) {
        return status;
    }
    RecoveryReport report;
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
            return report;  // nothing was ever committed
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
// the last good one and, while an apply is unfinished, its version and the
// one before it, which a switch back may need (13.5). Read before anything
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
    for (const std::optional<VersionNumber> number :
         {active, last_good(history.value())}) {
        if (number.has_value()) {
            kept.insert(number.value());
        }
    }
    if (const std::optional<ApplyRecord>& found = apply.value();
        found.has_value() && !confstore::is_result(found.value().state)) {
        kept.insert(found.value().version);
        if (found.value().previous.has_value()) {
            kept.insert(found.value().previous.value());
        }
    }
    return kept;
}

}  // namespace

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

Result<CommitOutcome> commit(const Store& store,
                             const confstore::StoreLock& lock,
                             const CommitRequest& request,
                             const StoreOwner& owner, FileOps& ops) {
    try {
        if (!valid_request(request)) {
            return BAD_REQUEST;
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
            found.has_value() && !confstore::is_result(found.value().state)) {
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

        StartedEntry started;
        started.version = version;
        started.parent = active.value();
        started.author = request.author;
        started.time_ms = request.time_ms;
        started.comment = request.comment;
        started.kind = request.kind;
        started.not_installed = request.not_installed;
        started.origin = request.origin;
        started.rollback_of = request.rollback_of;
        if (const Status status =
                confstore::set_warnings(started, request.warnings);
            !status.ok()) {
            return status;
        }
        // Checked before anything is written, so that a record the history
        // would refuse never leaves a version behind.
        if (const Result<std::string> line =
                confstore::write_history_entry(started);
            !line.ok()) {
            return line.status();
        }

        ApplyRecord record;
        record.version = version;
        record.previous = active.value();
        record.kind = request.kind;
        record.not_installed = request.not_installed;
        record.state = ApplyState::STARTED;
        record.started_ms = request.time_ms;
        if (const Result<std::string> text =
                confstore::write_apply_record(record);
            !text.ok()) {
            return text.status();
        }

        Result<Fd> versions = versions_directory(store, ops, owner);
        if (!versions.ok()) {
            return versions.status();
        }
        const int versions_dir = versions.value().get();
        const std::string temporary = confstore::temporary_name(version);
        const std::string name = confstore::version_name(version);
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
        // Step 2.
        if (const int error = ops.rename(versions_dir, temporary, name);
            error != 0) {
            return detail::status_of(error, "a new version cannot be renamed");
        }
        if (const Status status = sync_directory(ops, versions_dir);
            !status.ok()) {
            return status;
        }
        // The `started` entry, before the link moves (13.2).
        if (const Status status =
                append_history(store, lock, started, owner, ops);
            !status.ok()) {
            static_cast<void>(remove_version(store, lock, version, ops));
            return status;
        }
        // Step 3.
        if (const Status status = write_apply(store, lock, record, owner, ops);
            !status.ok()) {
            return status;
        }
        bool renamed = false;
        if (const Status status = switch_link(store, version, ops, renamed);
            !status.ok()) {
            if (renamed) {
                return CommitOutcome{version, false};
            }
            return status;
        }
        return CommitOutcome{version, true};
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
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the name of a store entry is not a single name");
    }
    return remove_if_there(ops, store.descriptor(), name, removed);
}

}  // namespace scada::confcommit
