#ifndef SCADA_CONFCOMMIT_TESTS_COMMIT_FIXTURE_H
#define SCADA_CONFCOMMIT_TESTS_COMMIT_FIXTURE_H

// Shared by the tests of the writer: a store in a temporary directory, the
// lock, a request, and file operations that stop after a number of steps
// as a power cut or a kill would.

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confcommit::test_support {

namespace fs = std::filesystem;

inline constexpr std::string_view HASH_A =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
inline constexpr std::string_view HASH_B =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
inline constexpr std::int64_t COMMIT_MS = 1'764'460'800'000;

// The bytes of the file at `path`, read in one sized read (the release
// build refuses std::istreambuf_iterator under -Werror=null-dereference).
inline std::string file_text(const fs::path& path) {
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    EXPECT_FALSE(error) << path;
    if (error) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream file(path, std::ios::binary);
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    EXPECT_TRUE(file.good()) << path;
    return text;
}

// A request with a small tree, a nested file and two expanded files.
inline CommitRequest sample_request(std::string_view config_hash = HASH_A,
                                    std::string_view comment = "a change") {
    CommitRequest request;
    request.tree = {{"system.yaml", "unit_id: line-1\n"},
                    {"drivers/modbus/line1.yaml", "name: line1\n"},
                    {"tags/site.yaml", "tags: []\n"}};
    request.tag_set = "{\"tag set\": \"text\"}\n";
    request.tag_set_names = "{\"names\": \"text\"}\n";
    request.expanded = {{"drv-modbus", "{\"expanded\": \"modbus\"}\n"},
                        {"io", "{\"expanded\": \"io\"}\n"}};
    request.author = {0, "root"};
    request.time_ms = COMMIT_MS;
    request.comment = std::string(comment);
    request.config_id = config_id_of(request.tree);
    request.config_hash = std::string(config_hash);
    request.expanded_format = "1";
    request.checked = {{"modbus", "build-1"}};
    request.not_installed = {"hist"};
    request.warnings = {"CW-721 at outputs/a.yaml:3:5: hold written"};
    return request;
}

// Writes `versions/<version>.tmp` as a validation and the command that
// commits leave it for `commit_prepared` (D-210): the streamed files 0600
// and their directories 0700, the caller's and no group given, then
// `tree/` and `meta.json` naming `parent`. Returns the directory.
inline fs::path write_prepared(
    const fs::path& versions, VersionNumber version,
    std::optional<VersionNumber> parent,
    const CommitRequest& request = sample_request()) {
    const fs::path dir = versions / confstore::temporary_name(version);
    const auto private_dir = [](const fs::path& path) {
        fs::create_directories(path);
        fs::permissions(path, fs::perms::owner_all);
    };
    const auto private_file = [](const fs::path& path,
                                 const std::string& text) {
        std::ofstream(path, std::ios::binary) << text;
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
    };
    private_dir(dir);
    private_file(dir / "tag-set.json", request.tag_set);
    private_file(dir / "tag-set-names.json", request.tag_set_names);
    if (!request.expanded.empty()) {
        private_dir(dir / "expanded");
        for (const ExpandedFile& file : request.expanded) {
            private_file(dir / "expanded" / (file.process + ".json"),
                         file.bytes);
        }
    }
    for (const TreeFile& file : request.tree) {
        const fs::path path = dir / "tree" / file.path;
        private_dir(path.parent_path());
        private_file(path, file.bytes);
    }
    confstore::Meta meta;
    meta.version = version;
    meta.parent = parent;
    meta.author = request.author;
    meta.time_ms = request.time_ms;
    meta.comment = request.comment;
    meta.config_id = request.config_id;
    meta.config_hash = request.config_hash;
    meta.expanded_format = request.expanded_format;
    meta.checked = request.checked;
    const Result<std::string> text = confstore::write_meta(meta);
    EXPECT_TRUE(text.ok());
    private_file(dir / "meta.json", text.ok() ? text.value() : std::string());
    return dir;
}

// The prepared commit of `request` as version `version`.
inline PreparedCommit prepared_of(
    VersionNumber version, const CommitRequest& request = sample_request()) {
    PreparedCommit prepared;
    prepared.version = version;
    for (const ExpandedFile& file : request.expanded) {
        prepared.processes.push_back(file.process);
    }
    prepared.kind = request.kind;
    prepared.not_installed = request.not_installed;
    prepared.warnings = request.warnings;
    return prepared;
}

// The soft limit of open descriptors lowered to `limit` while this lives,
// below the usual 1,024, so that code holding a descriptor per file fails
// (the review of PR 257).
class LowFileLimit {
public:
    static constexpr rlim_t DEFAULT_LIMIT = 64;
    explicit LowFileLimit(rlim_t limit = DEFAULT_LIMIT) {
        EXPECT_EQ(::getrlimit(RLIMIT_NOFILE, &saved_), 0);
        rlimit lowered = saved_;
        lowered.rlim_cur = std::min(limit, saved_.rlim_max);
        EXPECT_EQ(::setrlimit(RLIMIT_NOFILE, &lowered), 0);
    }
    ~LowFileLimit() { static_cast<void>(::setrlimit(RLIMIT_NOFILE, &saved_)); }
    LowFileLimit(const LowFileLimit&) = delete;
    LowFileLimit& operator=(const LowFileLimit&) = delete;
    LowFileLimit(LowFileLimit&&) = delete;
    LowFileLimit& operator=(LowFileLimit&&) = delete;

private:
    rlimit saved_{};
};

// File operations that pass every call to the system until `crash_after`
// calls were made; every later call fails with EIO and changes nothing:
// the process is gone. The calls made are recorded by name.
class CrashingOps final : public FileOps {
public:
    explicit CrashingOps(std::optional<std::size_t> crash_after = std::nullopt)
        : crash_after_(crash_after) {}

    // The first call whose record starts with `prefix` fails with EIO, and
    // changes nothing; the calls after it go on.
    void fail_once(std::string prefix) { fail_prefix_ = std::move(prefix); }

    // The call just after the first one recorded as `call` fails once, as
    // `fail_once` does.
    void fail_next_after(std::string call) { fail_after_ = std::move(call); }

    // The history rotates past `bytes` instead of 4 MiB.
    void rotate_history_at(std::size_t bytes) noexcept {
        rotation_bytes_ = bytes;
    }
    [[nodiscard]] std::size_t history_rotation_bytes() const noexcept override {
        return rotation_bytes_.value_or(FileOps::history_rotation_bytes());
    }

    [[nodiscard]] const std::vector<std::string>& calls() const noexcept {
        return calls_;
    }
    [[nodiscard]] std::size_t steps() const noexcept { return calls_.size(); }

    int make_directory(int dir, const std::string& name,
                       mode_t mode) noexcept override {
        return step("make_directory " + name)
                   ? system().make_directory(dir, name, mode)
                   : EIO;
    }
    int open_directory(int dir, const std::string& name,
                       Fd& out) noexcept override {
        // Opening changes nothing on disk: not a step.
        return dead() ? EIO : system().open_directory(dir, name, out);
    }
    int create_file(int dir, const std::string& name, mode_t mode,
                    Fd& out) noexcept override {
        return step("create " + name)
                   ? system().create_file(dir, name, mode, out)
                   : EIO;
    }
    int open_append(int dir, const std::string& name, bool create, mode_t mode,
                    Fd& out) noexcept override {
        return step("open_append " + name)
                   ? system().open_append(dir, name, create, mode, out)
                   : EIO;
    }
    int write_all(int file, std::span<const char> bytes) noexcept override {
        return step("write") ? system().write_all(file, bytes) : EIO;
    }
    int sync(int file) noexcept override {
        return step("sync " + name_of(file)) ? system().sync(file) : EIO;
    }
    int truncate(int file, off_t size) noexcept override {
        return step("truncate") ? system().truncate(file, size) : EIO;
    }
    int set_owner(int file, uid_t uid, gid_t gid) noexcept override {
        return step("set_owner") ? system().set_owner(file, uid, gid) : EIO;
    }
    int set_mode(int file, mode_t mode) noexcept override {
        return step("set_mode") ? system().set_mode(file, mode) : EIO;
    }
    int rename(int dir, const std::string& from,
               const std::string& target) noexcept override {
        return step("rename " + from + " " + target)
                   ? system().rename(dir, from, target)
                   : EIO;
    }
    int exchange(int dir, const std::string& first,
                 const std::string& second) noexcept override {
        return step("exchange " + first + " " + second)
                   ? system().exchange(dir, first, second)
                   : EIO;
    }
    int make_link(const std::string& target, int dir,
                  const std::string& name) noexcept override {
        return step("make_link " + name) ? system().make_link(target, dir, name)
                                         : EIO;
    }
    int remove(int dir, const std::string& name,
               bool directory) noexcept override {
        return step("remove " + name) ? system().remove(dir, name, directory)
                                      : EIO;
    }

private:
    static FileOps& system() noexcept { return system_file_ops(); }

    [[nodiscard]] bool dead() const noexcept {
        return crash_after_.has_value() && calls_.size() >= *crash_after_;
    }

    // The path a descriptor is open on, for the record of a sync.
    static std::string name_of(int file) {
        std::error_code error;
        const fs::path target =
            fs::read_symlink("/proc/self/fd/" + std::to_string(file), error);
        return error ? std::string("?") : target.filename().string();
    }

    bool step(std::string call) noexcept {
        if (dead()) {
            return false;
        }
        if (!fail_prefix_.empty() && call.starts_with(fail_prefix_)) {
            fail_prefix_.clear();
            return false;
        }
        if (fail_next_) {
            fail_next_ = false;
            return false;
        }
        try {
            if (!fail_after_.empty() && call == fail_after_) {
                fail_after_.clear();
                fail_next_ = true;
            }
            calls_.push_back(std::move(call));
        } catch (...) {
            return false;
        }
        return true;
    }

    std::optional<std::size_t> crash_after_;
    std::string fail_prefix_;
    std::string fail_after_;
    bool fail_next_ = false;
    std::optional<std::size_t> rotation_bytes_;
    std::vector<std::string> calls_;
};

// The place of `call` in `calls`, from `from` on; the test fails if it is
// not there.
inline std::ptrdiff_t place_of(const std::vector<std::string>& calls,
                               const std::string& call,
                               std::ptrdiff_t from = 0) {
    const auto found = std::find(calls.begin() + from, calls.end(), call);
    EXPECT_NE(found, calls.end()) << call;
    return found - calls.begin();
}

// True if `call` comes somewhere in calls[from, upto).
inline bool between(const std::vector<std::string>& calls, std::ptrdiff_t from,
                    std::ptrdiff_t upto, const std::string& call) {
    return std::find(calls.begin() + from, calls.begin() + upto, call) !=
           calls.begin() + upto;
}

// The result entries of `version` in `entries`.
inline std::vector<confstore::ResultEntry> results_of(
    const std::vector<confstore::HistoryEntry>& entries,
    VersionNumber version) {
    std::vector<confstore::ResultEntry> found;
    for (const confstore::HistoryEntry& entry : entries) {
        const auto* result = std::get_if<confstore::ResultEntry>(&entry);
        if (result != nullptr && result->version == version) {
            found.push_back(*result);
        }
    }
    return found;
}

// A store in a temporary directory, opened, with its lock taken.
class StoreFixture : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-confcommit-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        root_ = temp.value().path();
        temp_.emplace(std::move(temp).value());
        reopen();
    }

    // Opens the store again and takes its lock, as a new process would.
    void reopen() {
        lock_.reset();
        store_.reset();
        Result<confstore::Store> store = confstore::Store::open(root_.string());
        ASSERT_TRUE(store.ok());
        store_.emplace(std::move(store).value());
        Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store_.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        lock_.emplace(std::move(lock).value());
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
    [[nodiscard]] const fs::path& root() const { return root_; }
    [[nodiscard]] fs::path versions() const { return root_ / "versions"; }
    [[nodiscard]] static StoreOwner owner() {
        return {::geteuid(), ::getegid()};
    }

    // Commits `request` with the system's calls; the test fails if it
    // cannot.
    VersionNumber commit_ok(const CommitRequest& request) {
        const Result<CommitOutcome> outcome =
            commit(store(), lock(), request, owner());
        EXPECT_TRUE(outcome.ok()) << to_string(outcome.status().code());
        if (!outcome.ok()) {
            return 0;
        }
        EXPECT_TRUE(outcome.value().durable);
        return outcome.value().version;
    }

    // Records `version`'s apply as `applied`, as the observer would.
    void mark_applied(VersionNumber version) {
        confstore::ApplyRecord record;
        record.version = version;
        if (version > 1) {
            record.previous = version - 1;
        }
        record.state = confstore::ApplyState::APPLIED;
        record.started_ms = COMMIT_MS;
        record.finished_ms = COMMIT_MS + 1;
        ASSERT_TRUE(write_apply(store(), lock(), record, owner()).ok());
        confstore::ResultEntry result;
        result.version = version;
        result.time_ms = COMMIT_MS + 1;
        result.result = confstore::ApplyState::APPLIED;
        ASSERT_TRUE(append_history(store(), lock(), result, owner()).ok());
    }

    // The history's entries.
    [[nodiscard]] std::vector<confstore::HistoryEntry> history() const {
        const Result<std::string> text = confstore::read_file_at(
            store().descriptor(), "history", confstore::MAX_HISTORY_BYTES);
        if (!text.ok()) {
            return {};
        }
        Result<confstore::History> read = confstore::read_history(text.value());
        EXPECT_TRUE(read.ok());
        return read.ok() ? std::move(read).value().entries
                         : std::vector<confstore::HistoryEntry>{};
    }

    // The apply record; the test fails if there is none or it is refused.
    [[nodiscard]] confstore::ApplyRecord apply() const {
        const Result<std::string> text = confstore::read_file_at(
            store().descriptor(), "apply.json", confstore::MAX_APPLY_BYTES);
        EXPECT_TRUE(text.ok());
        if (!text.ok()) {
            return {};
        }
        Result<confstore::ApplyRecord> read =
            confstore::read_apply_record(text.value());
        EXPECT_TRUE(read.ok());
        return read.ok() ? std::move(read).value() : confstore::ApplyRecord{};
    }

    // The names in `versions/`, sorted.
    [[nodiscard]] std::vector<std::string> version_names() const {
        std::vector<std::string> names;
        std::error_code error;
        for (const fs::directory_entry& entry :
             fs::directory_iterator(versions(), error)) {
            names.push_back(entry.path().filename().string());
        }
        std::sort(names.begin(), names.end());
        return names;
    }

private:
    std::optional<test::TempDirectory> temp_;
    fs::path root_;
    std::optional<confstore::Store> store_;
    std::optional<confstore::StoreLock> lock_;
};

}  // namespace scada::confcommit::test_support

#endif  // SCADA_CONFCOMMIT_TESTS_COMMIT_FIXTURE_H
