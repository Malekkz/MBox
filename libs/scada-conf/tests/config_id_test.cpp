// `config_id`, the identity of a tree that does not depend on the unit
// (configuration schemas contract 12.8; decision D-193): conformance test
// 15. Invented names only.

#include "scada/conf/config_id.h"
#include "expand_cases.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tree.h"
#include "scada/conf/validate.h"
#include "scada/test/temp_directory.h"
#include "tag_set_cases.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::conf {
namespace {

// A small tree, valid offline and on the test unit, beside the system.yaml
// of the test cases.
Files small_tree() {
    return {{"areas.yaml", "areas:\n  ps1: { description: Station }\n"}};
}

// --- Conformance test 15: config_id -----------------------------------------

TEST(ConfigId, TheEncodingOf12_8) {
    Tree tree;
    EXPECT_EQ(
        hex_text(config_id(tree)),
        "35b7f9621679fedafbc3f13a5e02042526e910335de1bab9354aa2c89886ee89");
    // In path order, whatever order the tree holds them in.
    tree.files.push_back(
        TreeFile{.path = "system.yaml", .path_class = {}, .content = "a\n"});
    tree.files.push_back(
        TreeFile{.path = "alarms.yaml", .path_class = {}, .content = "x"});
    EXPECT_EQ(
        hex_text(config_id(tree)),
        "9ee58f3777145710db9cb0ea48e883121179e5f9e82442201580cacfebbe3193");
}

// The files in byte order of their paths: `.` (0x2E) before `/` (0x2F)
// before `_` (0x5F), whatever order the tree holds them in (computed
// independently).
TEST(ConfigId, PathsInByteOrder) {
    Tree tree;
    for (const auto& [path, content] :
         {std::pair{"x_y.yaml", "3"}, std::pair{"x/y.yaml", "2"},
          std::pair{"x.yaml", "1"}}) {
        tree.files.push_back(
            TreeFile{.path = path, .path_class = {}, .content = content});
    }
    EXPECT_EQ(
        hex_text(config_id(tree)),
        "c4295cb632956ce29c7b03a1ab4d49dc4d4eff4d11b9b01027537b05da68d2b5");
}

// A file renamed, its bytes the same, gives another id.
TEST(ConfigId, ARenamedFileChangesIt) {
    const auto id_of = [](std::string path) {
        Tree tree;
        tree.files.push_back(TreeFile{
            .path = std::move(path), .path_class = {}, .content = "x"});
        return hex_text(config_id(tree));
    };
    EXPECT_EQ(
        id_of("areas.yaml"),
        "e56a5531ffaceb63c719c8ae3219c266c8052010e0449c8b215d771e114cce23");
    EXPECT_EQ(
        id_of("enums.yaml"),
        "008d83e8517ac7b254943696c9a9f3bfd4ece20b7d4fd700af9617fc1727dff5");
}

// A tree of `files` and the test system.yaml in a temporary directory.
class TreeOnDisk {
public:
    explicit TreeOnDisk(const Files& files)
        : temp_(test::TempDirectory::create("scada-conf-config-id-")) {
        Files all = files;
        all.try_emplace("system.yaml", SYSTEM);
        for (const auto& [path, content] : all) {
            write(path, content);
        }
    }

    void write(const std::string& path, const std::string& content) const {
        if (!temp_) {
            return;
        }
        const fs::path full = temp_->path() / path;
        fs::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
    }

    // `config_id` and `config_hash` (hex) of the tree on `users`; empty
    // texts if it did not validate.
    [[nodiscard]] std::pair<std::string, std::string> ids(
        const Users& users) const {
        if (!temp_) {
            return {};
        }
        const Result<Validation> validation =
            validate_and_expand(temp_->path(), users);
        if (!validation.ok()) {
            return {};
        }
        const Validation& done = validation.value();
        const std::optional<Sha256Digest>& tree_id = done.config_id;
        if (!tree_id.has_value()) {
            return {};
        }
        std::string hash;
        if (done.tag_set.has_value() &&
            done.tag_set.value().config_hash.has_value()) {
            hash = hex_text(done.tag_set.value().config_hash.value());
        }
        return {hex_text(tree_id.value()), hash};
    }

private:
    std::optional<test::TempDirectory> temp_;
};

// The test unit's users with every uid moved by `by`.
std::map<std::string, std::uint32_t, std::less<>> moved_users(
    std::uint32_t offset) {
    auto users = unit_users();
    for (auto& [user, uid] : users) {
        uid += offset;
    }
    return users;
}

TEST(ConfigId, TheSameTreeOnTwoUnitsHasOneIdAndTwoHashes) {
    constexpr std::uint32_t ANOTHER_UNIT = 100;
    const TreeOnDisk tree(small_tree());
    const FixedUidLookup first(unit_users());
    const FixedUidLookup second(moved_users(ANOTHER_UNIT));
    const auto [first_id, first_hash] = tree.ids(Users::on_unit(first));
    const auto [second_id, second_hash] = tree.ids(Users::on_unit(second));
    ASSERT_FALSE(first_id.empty() || first_hash.empty() || second_hash.empty());
    EXPECT_EQ(first_id, second_id);
    EXPECT_NE(first_hash, second_hash);
}

TEST(ConfigId, AnyByteChangesIt) {
    const TreeOnDisk tree(small_tree());
    const std::string before = tree.ids(Users::offline()).first;
    tree.write("areas.yaml",
               "# a comment\nareas:\n  ps1: { description: Station }\n");
    const std::string comment = tree.ids(Users::offline()).first;
    tree.write("areas.yaml",
               "# a comment\r\nareas:\r\n  ps1: { description: Station }\r\n");
    const std::string crlf = tree.ids(Users::offline()).first;
    ASSERT_FALSE(before.empty() || comment.empty() || crlf.empty());
    EXPECT_NE(comment, before);
    EXPECT_NE(crlf, comment);
    // And back: the same tree, the same id.
    tree.write("areas.yaml", "areas:\n  ps1: { description: Station }\n");
    EXPECT_EQ(tree.ids(Users::offline()).first, before);
}

}  // namespace
}  // namespace scada::conf
