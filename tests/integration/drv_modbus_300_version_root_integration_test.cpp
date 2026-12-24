// The version the 300-device test makes in-process in the sanitizer builds
// is the operator's (PR 538's review): the same tree committed through
// `scadactl config commit`, with the real validation children and stage 7,
// and through `TreeCommitter::commit_in_process` gives the same version
// directory, file for file, byte for byte and mode for mode. Two
// differences are the in-process path's by design (D-338): it runs no stage
// 7, so `meta.json` names no checked builds, and it writes no `validator`
// (D-271). Author, time and comment are the same on both paths. Not built
// in the sanitizer builds, where the operator's path cannot run (D-337,
// #523). Root, as the 300-device test: the tree names its service users.

#include "drv_modbus_300_fixture.h"

#include "scada/common/result.h"
#include "scada/confstore/records.h"
#include "scada/test/modbus_300_tree.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <map>
#include <string>
#include <utility>

namespace scada::test::modbus_300 {
namespace {

// The files of the version directory `version`, by path relative to it,
// with their modes; directories too, with an empty text.
struct Entry {
    fs::perms mode = fs::perms::none;
    bool directory = false;
    std::string text;
};

std::map<std::string, Entry> entries_of(const fs::path& version) {
    std::map<std::string, Entry> entries;
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(version)) {
        const fs::file_status status = entry.symlink_status();
        Entry read{.mode = status.permissions(),
                   .directory = fs::is_directory(status),
                   .text = {}};
        if (!read.directory) {
            read.text = file_text(entry.path());
        }
        entries.emplace(fs::relative(entry.path(), version).string(),
                        std::move(read));
    }
    return entries;
}

// Whether `made` holds exactly the entries of `expected`, each with the
// same kind, mode and bytes.
::testing::AssertionResult same_entries(
    const std::map<std::string, Entry>& expected,
    const std::map<std::string, Entry>& made) {
    for (const auto& [path, entry] : expected) {
        const auto found = made.find(path);
        if (found == made.end()) {
            return ::testing::AssertionFailure()
                   << path << " is not in the in-process version";
        }
        if (found->second.directory != entry.directory ||
            found->second.mode != entry.mode ||
            found->second.text != entry.text) {
            return ::testing::AssertionFailure() << path << " differs";
        }
    }
    for (const auto& [path, entry] : made) {
        if (!expected.contains(path)) {
            return ::testing::AssertionFailure()
                   << path << " is only in the in-process version";
        }
    }
    return ::testing::AssertionSuccess();
}

// Whether the two `meta.json` texts record the same version once the
// operator's checked builds, which only stage 7 gives, are taken out; and
// whether the operator's has any.
::testing::AssertionResult same_meta(const Entry& expected, const Entry& made) {
    const Result<confstore::Meta> operator_meta =
        confstore::read_meta(expected.text);
    const Result<confstore::Meta> made_meta = confstore::read_meta(made.text);
    if (!operator_meta.ok() || !made_meta.ok()) {
        return ::testing::AssertionFailure() << "a meta.json does not read";
    }
    if (operator_meta.value().checked.empty()) {
        return ::testing::AssertionFailure()
               << "the operator's version names no checked build";
    }
    confstore::Meta without_checks = operator_meta.value();
    without_checks.checked.clear();
    if (!(made_meta.value() == without_checks) || made.mode != expected.mode) {
        return ::testing::AssertionFailure() << "meta.json differs";
    }
    return ::testing::AssertionSuccess();
}

TEST_F(Modbus300, TheInProcessVersionIsTheOperators) {
    const TreeFiles tree = modbus_300_tree(documentation_endpoints());
    const fs::path operator_base = temp_dir() / "operator";
    const fs::path in_process_base = temp_dir() / "in-process";
    fs::create_directories(operator_base);
    fs::create_directories(in_process_base);
    TreeCommitter operator_path(operator_base);
    TreeCommitter in_process(in_process_base);
    ASSERT_TRUE(operator_path.commit(tree));
    ASSERT_TRUE(in_process.commit_in_process(tree));

    std::map<std::string, Entry> expected =
        entries_of(operator_path.store() / "versions" / "1");
    std::map<std::string, Entry> made =
        entries_of(in_process.store() / "versions" / "1");
    const auto expected_meta = expected.find("meta.json");
    const auto made_meta = made.find("meta.json");
    ASSERT_NE(expected_meta, expected.end());
    ASSERT_NE(made_meta, made.end());
    EXPECT_TRUE(same_meta(expected_meta->second, made_meta->second));
    expected.erase(expected_meta);
    made.erase(made_meta);
    // The operator's path records its validator (D-271).
    EXPECT_EQ(expected.erase("validator"), 1U);
    EXPECT_TRUE(same_entries(expected, made));
}

}  // namespace
}  // namespace scada::test::modbus_300
