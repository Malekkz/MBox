#ifndef SCADA_CONFCTL_TESTS_DIFF_FIXTURE_H
#define SCADA_CONFCTL_TESTS_DIFF_FIXTURE_H

// Shared by the tests of `scadactl config diff` (D-299): a real store under
// its lock, versions committed into it, staging/ written directly, and the
// command run on them.

#include "confctl_fixture.h"

#include "scada/common/result.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/commands.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace scada::confctl::test_support {

using Files = std::map<std::string, std::string>;

inline constexpr std::uint32_t TAGD_UID = 900;
constexpr std::size_t MIB = std::size_t{1024} * 1024;

inline std::string tag_set_text() {
    scada::tag::TagSet set;
    set.processes = {{.name = "tagd", .uid = TAGD_UID}};
    std::string detail;
    const Result<std::string> text =
        scada::tag::write_tag_set_json(set, detail);
    EXPECT_TRUE(text.ok()) << detail;
    return text.ok() ? text.value() : std::string();
}

inline std::vector<confcommit::TreeFile> tree_files(const Files& files) {
    std::vector<confcommit::TreeFile> tree;
    for (const auto& [path, bytes] : files) {
        tree.push_back({path, bytes});
    }
    return tree;
}

// `config diff 1 2`.
inline ConfigRequest diff_request(bool json) {
    return ConfigRequest{.command = ConfigCommand::DIFF,
                         .source = {},
                         .json = json,
                         .confirm = false,
                         .comment = {},
                         .version = {},
                         .limit = {},
                         .old_version = 1,
                         .new_version = 2,
                         .files_only = false};
}

class DiffCommand : public ConfctlFixture {
public:
    // Public, for the helpers that set a case up outside a test body.
    // Commits `files` as the next version and records it applied.
    void commit(const Files& files) {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        confcommit::CommitRequest request;
        request.tree = tree_files(files);
        request.tag_set = tag_set_text();
        request.tag_set_names = "{}";
        request.author = {0, "root"};
        request.time_ms = NOW_MS;
        request.comment = "a version";
        request.config_id = confcommit::config_id_of(request.tree);
        request.config_hash = std::string(confstore::DIGEST_TEXT_BYTES, 'a');
        request.expanded_format = "1";
        confcommit::FileOps& ops = confcommit::system_file_ops();
        const Result<confcommit::CommitOutcome> committed = confcommit::commit(
            store.value(), lock.value(), request, context().owner, ops);
        ASSERT_TRUE(committed.ok()) << committed.status().message();
        const Result<std::string> apply =
            confstore::read_file_at(store.value().descriptor(), "apply.json",
                                    confstore::MAX_APPLY_BYTES);
        ASSERT_TRUE(apply.ok());
        Result<confstore::ApplyRecord> record =
            confstore::read_apply_record(apply.value());
        ASSERT_TRUE(record.ok());
        confstore::ApplyRecord done = std::move(record).value();
        done.state = confstore::ApplyState::APPLIED;
        done.finished_ms = done.started_ms + 1;
        ASSERT_TRUE(confcommit::record_apply_result(store.value(), lock.value(),
                                                    done, context().owner, ops)
                        .ok());
    }

    // Writes `files` as staging/, replacing what was staged.
    void stage(const Files& files) {
        fs::remove_all(staging());
        fs::create_directory(staging());
        for (const auto& [path, bytes] : files) {
            const fs::path full = staging() / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << bytes;
        }
    }

    int run(bool json = false, std::optional<std::uint64_t> old_version = {},
            std::optional<std::uint64_t> new_version = {},
            bool files_only = false) {
        out_.str({});
        err_.str({});
        return run_on(out_, json, old_version, new_version, files_only);
    }

    int run_on(std::ostream& out, bool json,
               std::optional<std::uint64_t> old_version,
               std::optional<std::uint64_t> new_version, bool files_only) {
        return run_config(ConfigRequest{.command = ConfigCommand::DIFF,
                                        .source = {},
                                        .json = json,
                                        .confirm = false,
                                        .comment = {},
                                        .version = {},
                                        .limit = {},
                                        .old_version = old_version,
                                        .new_version = new_version,
                                        .files_only = files_only},
                          context(), out, err_);
    }

    [[nodiscard]] std::string out() const { return out_.str(); }
    // For helpers outside the test body.
    [[nodiscard]] fs::path store_path() const { return store(); }
    [[nodiscard]] Context& test_context() { return context(); }
    [[nodiscard]] std::string err() const { return err_.str(); }

    // Every name in the store and the bytes of each regular file, but the
    // lock, which the first command creates.
    [[nodiscard]] Files snapshot() const {
        Files files;
        for (const fs::directory_entry& entry :
             fs::recursive_directory_iterator(store())) {
            const std::string name =
                fs::relative(entry.path(), store()).string();
            if (name == "lock") {
                continue;
            }
            std::string text;
            if (entry.is_symlink()) {
                text = "-> " + fs::read_symlink(entry.path()).string();
            } else if (entry.is_regular_file()) {
                const std::ifstream file(entry.path(), std::ios::binary);
                std::ostringstream bytes;
                bytes << file.rdbuf();
                text = bytes.str();
            }
            files.emplace(name, text);
        }
        return files;
    }

    // The directory of version `number`'s tree, made writable for a test
    // that damages it.
    fs::path writable_tree(confstore::VersionNumber number) {
        const fs::path version = store() / "versions" / std::to_string(number);
        const fs::path tree = version / "tree";
        fs::permissions(version, fs::perms::owner_all, fs::perm_options::add);
        fs::permissions(tree, fs::perms::owner_all, fs::perm_options::add);
        return tree;
    }

private:
    std::ostringstream out_;
    std::ostringstream err_;
};

}  // namespace scada::confctl::test_support

#endif  // SCADA_CONFCTL_TESTS_DIFF_FIXTURE_H
