#ifndef SCADA_CONFCOMMIT_TESTS_POWER_CUT_SUPPORT_H
#define SCADA_CONFCOMMIT_TESTS_POWER_CUT_SUPPORT_H

// Shared by the power-cut tests: a store opened as one process sees it,
// version 1 committed and applied, a commit of version 2 stopped after a
// number of calls, and what the next start must find (configuration
// schemas 13.4, 13.5, conformance test 16; decision D-196).
//
// What this models: the process ends after any call, and the file system
// keeps every call made before it. It does not model a cache that loses
// data written but not synced; the order of the syncs that protects against
// that is checked by `CommitTest.StepsComeInTheOrderOf13_4` and
// `ReconcileTest`.

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confcommit::power_cut {

using test_support::COMMIT_MS;
using test_support::CrashingOps;
using test_support::HASH_A;
using test_support::HASH_B;
using test_support::sample_request;
namespace fs = std::filesystem;
using std::chrono::milliseconds;

inline constexpr std::int64_t NOW_MS = COMMIT_MS + 60'000;

inline StoreOwner owner() {
    return {::geteuid(), ::getegid()};
}

// A store in a temporary directory, opened with its lock, as one process
// sees it.
class OpenStore {
public:
    OpenStore(const fs::path& root, const char* command) {
        Result<confstore::Store> store = confstore::Store::open(root.string());
        if (!store.ok()) {
            return;
        }
        store_.emplace(std::move(store).value());
        Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store_.value(), command, milliseconds(0));
        if (lock.ok()) {
            lock_.emplace(std::move(lock).value());
        }
    }

    [[nodiscard]] bool ok() const {
        return store_.has_value() && lock_.has_value();
    }
    [[nodiscard]] const confstore::Store& store() const {
        if (!store_.has_value()) {
            std::abort();
        }
        return store_.value();
    }
    [[nodiscard]] const confstore::StoreLock& lock() const {
        if (!lock_.has_value()) {
            std::abort();
        }
        return lock_.value();
    }

private:
    std::optional<confstore::Store> store_;
    std::optional<confstore::StoreLock> lock_;
};

// Version 1 committed and applied.
inline void prepare(const confstore::Store& store,
                    const confstore::StoreLock& lock) {
    ASSERT_TRUE(commit(store, lock, sample_request(HASH_A), owner()).ok());
    confstore::ApplyRecord record;
    record.version = 1;
    record.state = confstore::ApplyState::APPLIED;
    record.started_ms = COMMIT_MS;
    record.finished_ms = COMMIT_MS + 1;
    ASSERT_TRUE(write_apply(store, lock, record, owner()).ok());
    confstore::ResultEntry result;
    result.version = 1;
    result.time_ms = COMMIT_MS + 1;
    result.result = confstore::ApplyState::APPLIED;
    ASSERT_TRUE(append_history(store, lock, result, owner()).ok());
}

// The entries of both history files, `history.1` first.
inline std::vector<confstore::HistoryEntry> history_of(
    const confstore::Store& store) {
    std::vector<confstore::HistoryEntry> entries;
    for (const char* name : {"history.1", "history"}) {
        const Result<std::string> text = confstore::read_file_at(
            store.descriptor(), name, confstore::MAX_HISTORY_BYTES);
        if (!text.ok()) {
            continue;
        }
        const Result<confstore::History> history =
            confstore::read_history(text.value());
        EXPECT_TRUE(history.ok());
        if (history.ok()) {
            entries.insert(entries.end(), history.value().entries.begin(),
                           history.value().entries.end());
        }
    }
    return entries;
}

// Fills the history to just under its bound, so that the next line
// rotates it: long `started` lines of version 1, whose warnings make few
// lines to parse, then results of version 1 up to the bound.
inline void fill_history(const fs::path& root) {
    confstore::StartedEntry started;
    started.version = 1;
    started.time_ms = COMMIT_MS;
    started.author = {0, "root"};
    ASSERT_TRUE(
        confstore::set_warnings(
            started, std::vector<std::string>(
                         confstore::MAX_WARNINGS,
                         std::string(confstore::MAX_WARNING_BYTES, 'w')))
            .ok());
    confstore::ResultEntry result;
    result.version = 1;
    result.time_ms = COMMIT_MS + 1;
    result.result = confstore::ApplyState::APPLIED;
    std::string full = test_support::file_text(root / "history");
    for (const confstore::HistoryEntry& entry :
         {confstore::HistoryEntry(started), confstore::HistoryEntry(result)}) {
        const Result<std::string> line = confstore::write_history_entry(entry);
        ASSERT_TRUE(line.ok());
        while (full.size() + line.value().size() <=
               confstore::MAX_HISTORY_BYTES) {
            full += line.value();
        }
    }
    std::ofstream(root / "history", std::ios::binary | std::ios::trunc) << full;
}

inline confstore::ApplyRecord apply_of(const confstore::Store& store) {
    const Result<std::string> text = confstore::read_file_at(
        store.descriptor(), "apply.json", confstore::MAX_APPLY_BYTES);
    EXPECT_TRUE(text.ok());
    if (!text.ok()) {
        return {};
    }
    const Result<confstore::ApplyRecord> record =
        confstore::read_apply_record(text.value());
    EXPECT_TRUE(record.ok());
    return record.ok() ? record.value() : confstore::ApplyRecord{};
}

template <typename Entry>
inline std::size_t count_of(const std::vector<confstore::HistoryEntry>& entries,
                            VersionNumber version) {
    return static_cast<std::size_t>(
        std::ranges::count_if(entries, [version](const auto& entry) {
            const auto* found = std::get_if<Entry>(&entry);
            return found != nullptr && found->version == version;
        }));
}

inline std::vector<std::string> names_in(const fs::path& dir) {
    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator(dir)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

// Past the rename of `active`: the new version is active, and its apply
// waits for `--observe` (13.5).
inline void expect_new_active(const confstore::Store& store,
                              const fs::path& root) {
    EXPECT_EQ(names_in(root / "versions"),
              (std::vector<std::string>{"1", "2"}));
    const confstore::ApplyRecord apply = apply_of(store);
    EXPECT_EQ(apply.version, 2U);
    EXPECT_EQ(apply.state, confstore::ApplyState::STARTED);
    EXPECT_EQ(count_of<confstore::StartedEntry>(history_of(store), 2), 1U);
}

// Before it: the old version alone, and version 2 recorded `not applied`
// exactly when its `started` entry was written.
inline void expect_old_active(const confstore::Store& store,
                              const fs::path& root) {
    EXPECT_EQ(names_in(root / "versions"), std::vector<std::string>{"1"});
    const std::vector<confstore::HistoryEntry> history = history_of(store);
    EXPECT_EQ(count_of<confstore::ResultEntry>(history, 2),
              count_of<confstore::StartedEntry>(history, 2));
    const confstore::ApplyRecord apply = apply_of(store);
    EXPECT_EQ(apply.state, apply.version == 2
                               ? confstore::ApplyState::NOT_APPLIED
                               : confstore::ApplyState::APPLIED);
}

// After a commit of version 2 that was stopped and recovered: `active`
// names a whole version, the old or the new one, and nothing is left over.
// Returns the version active.
inline VersionNumber expect_whole(const confstore::Store& store,
                                  const fs::path& root) {
    EXPECT_FALSE(fs::exists(root / "apply.json.tmp"));
    EXPECT_FALSE(fs::exists(root / "active.tmp"));
    const Result<confstore::Version> active = store.open_active();
    EXPECT_TRUE(active.ok());
    const VersionNumber number = active.ok() ? active.value().number : 0;
    if (number == 2) {
        expect_new_active(store, root);
    } else {
        EXPECT_EQ(number, 1U);
        expect_old_active(store, root);
    }
    return number;
}

// In one process: version 1 committed and applied, the history filled if
// `full`, then the commit of version 2 stopped after `steps` calls.
inline void stop_commit(const fs::path& root, std::size_t steps, bool full) {
    const OpenStore before(root, "before");
    ASSERT_TRUE(before.ok());
    prepare(before.store(), before.lock());
    if (full) {
        fill_history(root);
    }
    CrashingOps ops(steps);
    static_cast<void>(commit(before.store(), before.lock(),
                             sample_request(HASH_B), owner(), ops));
}

// The commit of version 2 stopped after `steps` calls, then a recovery.
inline void expect_whole_after_cut(std::size_t steps, bool full) {
    SCOPED_TRACE("stopped after " + std::to_string(steps) + " steps" +
                 (full ? ", the history full" : ""));
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-cut-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path root = temp.value().path();
    stop_commit(root, steps, full);
    const OpenStore next(root, "--recover");
    ASSERT_TRUE(next.ok());
    ASSERT_TRUE(recover(next.store(), next.lock(), NOW_MS, owner()).ok());
    // The store takes the next commit, once an apply that `active` reached
    // has its result (`--observe`, 13.5); the sweep without a full history
    // checks that, at a quarter of the cost.
    const VersionNumber active = expect_whole(next.store(), root);
    if (full) {
        return;
    }
    const Result<CommitOutcome> committed =
        commit(next.store(), next.lock(), sample_request(HASH_B), owner());
    if (active == 2) {
        EXPECT_EQ(committed.status().code(), StatusCode::FAILED_PRECONDITION);
    } else {
        EXPECT_TRUE(committed.ok());
    }
}

// The cuts to try in a commit of version 2, as numbers of calls made:
// every one; or, with a full history, the four states a rotation can leave
// on disk (before the rename, after it, the new file made, the line written).
// A cut after a sync, owner or mode call leaves the same files as the cut
// before it, and each of these cuts reads 4 MiB several times.
inline std::vector<std::size_t> commit_cuts(bool full) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-count-");
    if (!temp.has_value()) {
        return {};
    }
    const OpenStore opened(temp.value().path(), "count");
    if (!opened.ok()) {
        return {};
    }
    prepare(opened.store(), opened.lock());
    if (full) {
        fill_history(temp.value().path());
    }
    CrashingOps ops;
    if (!commit(opened.store(), opened.lock(), sample_request(HASH_B), owner(),
                ops)
             .ok()) {
        return {};
    }
    std::vector<std::size_t> cuts;
    if (!full) {
        for (std::size_t steps = 0; steps <= ops.steps(); ++steps) {
            cuts.push_back(steps);
        }
        return cuts;
    }
    const std::vector<std::string>& calls = ops.calls();
    const auto rotated = std::ranges::find(calls, "rename history history.1");
    const auto opened_file =
        std::ranges::find(rotated, calls.end(), "open_append history");
    const auto written = std::ranges::find(opened_file, calls.end(), "write");
    EXPECT_NE(written, calls.end()) << "the history was not rotated";
    if (written == calls.end()) {
        return {};
    }
    for (const auto call :
         {rotated, rotated + 1, opened_file + 1, written + 1}) {
        cuts.push_back(static_cast<std::size_t>(call - calls.begin()));
    }
    return cuts;
}

}  // namespace scada::confcommit::power_cut

#endif  // SCADA_CONFCOMMIT_TESTS_POWER_CUT_SUPPORT_H
