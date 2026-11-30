// The history file: appending, rotating, and the questions recovery asks
// of it (configuration schemas 13.2; decisions D-194, D-196).

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "tree_io.h"

#include <sys/types.h>

#include <algorithm>
#include <cstddef>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confcommit {

namespace {

using confstore::History;
using confstore::HistoryEntry;
using confstore::ResultEntry;
using confstore::StartedEntry;
using confstore::Store;

constexpr Status NO_MEMORY{StatusCode::RESOURCE_EXHAUSTED,
                           "no memory to write the history"};

// The bytes of `name` in the store's root; empty if it does not exist.
Result<std::string> read_or_empty(const Store& store, std::string_view name) {
    Result<std::string> text = confstore::read_file_at(
        store.descriptor(), std::string(name), confstore::MAX_HISTORY_BYTES);
    if (!text.ok() && text.status().code() == StatusCode::NOT_FOUND) {
        return std::string();
    }
    return text;
}

// Where an append starts: after the last line feed, and before a last line
// that holds a NUL byte (D-194).
std::size_t append_point(std::string_view text) noexcept {
    const std::size_t last_feed = text.rfind('\n');
    if (last_feed == std::string_view::npos) {
        return 0;
    }
    const std::size_t previous = text.substr(0, last_feed).rfind('\n');
    const std::size_t start =
        previous == std::string_view::npos ? 0 : previous + 1;
    if (text.substr(start, last_feed + 1 - start).find('\0') !=
        std::string_view::npos) {
        return start;
    }
    return last_feed + 1;
}

// The entries of both history files, `history.1` first.
Result<std::vector<HistoryEntry>> read_both(const Store& store) {
    std::vector<HistoryEntry> entries;
    for (const std::string_view name :
         {confstore::HISTORY_OLD, confstore::HISTORY_FILE}) {
        const Result<std::string> text = read_or_empty(store, name);
        if (!text.ok()) {
            return text.status();
        }
        Result<History> history = confstore::read_history(text.value());
        if (!history.ok()) {
            return history.status();
        }
        for (HistoryEntry& entry : history.value().entries) {
            entries.push_back(std::move(entry));
        }
    }
    return entries;
}

VersionNumber version_of(const HistoryEntry& entry) noexcept {
    if (const auto* started = std::get_if<StartedEntry>(&entry)) {
        return started->version;
    }
    if (const auto* result = std::get_if<ResultEntry>(&entry)) {
        return result->version;
    }
    return 0;
}

// Renames `history` over `history.1` and `fsync`s the root (13.2).
Status rotate(const Store& store, FileOps& ops) {
    if (const int error =
            ops.rename(store.descriptor(), std::string(confstore::HISTORY_FILE),
                       std::string(confstore::HISTORY_OLD));
        error != 0) {
        return detail::status_of(error, "the history cannot be rotated");
    }
    if (const int error = ops.sync(store.descriptor()); error != 0) {
        return detail::status_of(error, "the store cannot be synced");
    }
    return {};
}

}  // namespace

namespace detail {

// For the writer's own use: every entry of both files.
Result<std::vector<HistoryEntry>> history_entries(const Store& store) {
    try {
        return read_both(store);
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

VersionNumber entry_version(const HistoryEntry& entry) noexcept {
    return version_of(entry);
}

}  // namespace detail

Status append_history(const Store& store, const confstore::StoreLock& /*lock*/,
                      const HistoryEntry& entry, const StoreOwner& owner,
                      FileOps& ops) {
    try {
        const Result<std::string> line = confstore::write_history_entry(entry);
        if (!line.ok()) {
            return line.status();
        }
        const Result<std::string> text =
            read_or_empty(store, confstore::HISTORY_FILE);
        if (!text.ok()) {
            return text.status();
        }
        std::size_t keep = append_point(text.value());
        const std::size_t bound = std::min(ops.history_rotation_bytes(),
                                           confstore::MAX_HISTORY_BYTES);
        if (keep + line.value().size() > bound) {
            if (const Status status = rotate(store, ops); !status.ok()) {
                return status;
            }
            keep = 0;
        }
        Fd file;
        // A new or newly rotated file: its name must reach the disk too.
        const bool created = text.value().empty() || keep == 0;
        if (const int error = ops.open_append(
                store.descriptor(), std::string(confstore::HISTORY_FILE), true,
                FILE_MODE, file);
            error != 0) {
            return detail::status_of(error, "the history cannot be opened");
        }
        if (const int error = ops.set_owner(file.get(), owner.uid, owner.gid);
            error != 0) {
            return detail::status_of(error,
                                     "the history cannot be given its "
                                     "owner");
        }
        if (const int error = ops.set_mode(file.get(), FILE_MODE); error != 0) {
            return detail::status_of(error,
                                     "the history cannot be given its "
                                     "mode");
        }
        if (keep != text.value().size()) {
            // A torn tail: never a reported entry (13.2).
            if (const int error =
                    ops.truncate(file.get(), static_cast<off_t>(keep));
                error != 0) {
                return detail::status_of(error,
                                         "the history cannot be truncated");
            }
        }
        if (const int error = ops.write_all(file.get(), line.value());
            error != 0) {
            return detail::status_of(error, "the history cannot be written");
        }
        if (const int error = ops.sync(file.get()); error != 0) {
            return detail::status_of(error, "the history cannot be synced");
        }
        if (created) {
            if (const int error = ops.sync(store.descriptor()); error != 0) {
                return detail::status_of(error, "the store cannot be synced");
            }
        }
        return {};
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<bool> has_result(const Store& store, VersionNumber version) {
    const Result<std::vector<HistoryEntry>> entries =
        detail::history_entries(store);
    if (!entries.ok()) {
        return entries.status();
    }
    return std::ranges::any_of(entries.value(), [version](const auto& entry) {
        const auto* result = std::get_if<ResultEntry>(&entry);
        return result != nullptr && result->version == version;
    });
}

}  // namespace scada::confcommit
