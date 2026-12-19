// Unit tests for the command line of scadactl.

#include "scada/ctl/arguments.h"

#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::ctl {
namespace {

// The arguments `args` give, or default arguments with a failed
// expectation if they are refused.
Arguments parse_ok(std::vector<std::string_view> args) {
    std::string detail;
    std::optional<Arguments> result = parse_arguments(args, detail);
    if (!result.has_value()) {
        ADD_FAILURE() << "refused: " << detail;
        return Arguments{};
    }
    return std::move(*result);
}

// True if `args` are refused with a reason, which goes to `detail_out`.
bool refused(std::vector<std::string_view> args,
             std::string* detail_out = nullptr) {
    std::string detail;
    const std::optional<Arguments> result = parse_arguments(args, detail);
    if (detail_out != nullptr) {
        *detail_out = detail;
    }
    if (!result.has_value()) {
        EXPECT_FALSE(detail.empty());
        return true;
    }
    return false;
}

TEST(Arguments, Help) {
    const Arguments args = parse_ok({"--help"});
    EXPECT_EQ(args.command, Command::HELP);
    // --help wins over anything else, even arguments that are not valid.
    EXPECT_EQ(parse_ok({"tag", "get", "--help"}).command, Command::HELP);
}

TEST(Arguments, Status) {
    const Arguments args = parse_ok({"status"});
    EXPECT_EQ(args.command, Command::STATUS);
    EXPECT_FALSE(args.json);
    EXPECT_TRUE(args.base_dir.empty());
    EXPECT_FALSE(args.tagd_uid.has_value());
    EXPECT_TRUE(refused({"status", "extra"}));
}

TEST(Arguments, TagList) {
    const Arguments all = parse_ok({"tag", "list"});
    EXPECT_EQ(all.command, Command::TAG_LIST);
    EXPECT_TRUE(all.pattern.matches("anything.at.all"));

    const Arguments some = parse_ok({"tag", "list", "plant.*"});
    EXPECT_TRUE(some.pattern.matches("plant.pump1"));
    EXPECT_FALSE(some.pattern.matches("other"));

    EXPECT_TRUE(refused({"tag", "list", "a", "b"}));
    EXPECT_TRUE(refused({"tag", "list", "UPPER"}));
}

TEST(Arguments, TagGet) {
    const Arguments args = parse_ok({"tag", "get", "plant.pump1.speed"});
    EXPECT_EQ(args.command, Command::TAG_GET);
    EXPECT_EQ(args.name, "plant.pump1.speed");
    EXPECT_TRUE(refused({"tag", "get"}));
    EXPECT_TRUE(refused({"tag", "get", "a", "b"}));
    EXPECT_TRUE(refused({"tag", "get", "plant.*"}));
    EXPECT_TRUE(refused({"tag", "get", std::string_view("a\0b", 3)}));
    const std::string long_name(SCADA_TAG_NAME_MAX + 1, 'a');
    EXPECT_TRUE(refused({"tag", "get", long_name}));
}

TEST(Arguments, TagNameThatLooksLikeAnOptionAfterDoubleDash) {
    const Arguments args = parse_ok({"tag", "get", "--", "--odd"});
    EXPECT_EQ(args.name, "--odd");
}

TEST(Arguments, TagWatch) {
    const Arguments args = parse_ok({"tag", "watch", "plant.*"});
    EXPECT_EQ(args.command, Command::TAG_WATCH);
    EXPECT_FALSE(args.count.has_value());
    EXPECT_TRUE(refused({"tag", "watch"}));
    EXPECT_TRUE(refused({"tag", "watch", "a", "b"}));

    const Arguments counted = parse_ok({"tag", "watch", "*", "--count", "5"});
    EXPECT_EQ(counted.count, std::optional<std::uint64_t>{5});
    EXPECT_TRUE(refused({"tag", "watch", "*", "--count", "0"}));
    EXPECT_TRUE(refused({"tag", "watch", "*", "--count", "-1"}));
    EXPECT_TRUE(refused({"tag", "watch", "*", "--count", "5x"}));
    EXPECT_TRUE(refused({"tag", "watch", "*", "--count", "+5"}));
    EXPECT_TRUE(
        refused({"tag", "watch", "*", "--count", "18446744073709551616"}));
    EXPECT_TRUE(refused({"tag", "watch", "*", "--count"}));
    EXPECT_TRUE(refused({"tag", "watch", "*", "--count", "1", "--count", "2"}));
}

TEST(Arguments, CountOnlyWithWatch) {
    EXPECT_TRUE(refused({"tag", "list", "--count", "1"}));
    EXPECT_TRUE(refused({"status", "--count", "1"}));
}

TEST(Arguments, GlobalOptionsAnywhere) {
    const Arguments args = parse_ok({"--json", "tag", "get", "a", "--base-dir",
                                     "/tmp/x", "--tagd-uid", "1000"});
    EXPECT_TRUE(args.json);
    EXPECT_EQ(args.base_dir, "/tmp/x");
    EXPECT_EQ(args.tagd_uid, std::optional<std::uint32_t>{1000});
    EXPECT_TRUE(refused({"--json", "--json", "status"}));
    EXPECT_TRUE(refused({"--base-dir", "a", "--base-dir", "b", "status"}));
    EXPECT_TRUE(refused({"--base-dir", "", "status"}));
    EXPECT_TRUE(refused({"--base-dir"}));
    EXPECT_TRUE(refused({"--tagd-uid", "4294967295", "status"}));
    EXPECT_TRUE(refused({"--tagd-uid", "x", "status"}));
    EXPECT_TRUE(refused({"--tagd-uid", "1", "--tagd-uid", "1", "status"}));
    const Arguments root = parse_ok({"--tagd-uid", "0", "status"});
    EXPECT_EQ(root.tagd_uid, std::optional<std::uint32_t>{0});
}

TEST(Arguments, UnknownWordsAndOptions) {
    EXPECT_TRUE(refused({}));
    EXPECT_TRUE(refused({"stat"}));
    EXPECT_TRUE(refused({"tag"}));
    EXPECT_TRUE(refused({"tag", "set", "a"}));
    EXPECT_TRUE(refused({"--verbose", "status"}));
    // Write commands do not exist (reference 11.6: read-only).
    EXPECT_TRUE(refused({"tag", "write", "a", "1"}));
}

TEST(Arguments, DetailDoesNotEchoControlCharacters) {
    std::string detail;
    EXPECT_TRUE(refused({"\x1b[2J"}, &detail));
    EXPECT_EQ(detail.find('\x1b'), std::string::npos);
    EXPECT_NE(detail.find("\\x1b"), std::string::npos);
}

// The config commands (D-208): their operands, --json, and none of the tag
// database's options.
TEST(Arguments, ConfigCommands) {
    const Arguments stage = parse_ok({"config", "stage", "/home/op/tree"});
    EXPECT_EQ(stage.command, Command::CONFIG_STAGE);
    EXPECT_EQ(stage.config_source, "/home/op/tree");
    const Arguments validate = parse_ok({"--json", "config", "validate"});
    EXPECT_EQ(validate.command, Command::CONFIG_VALIDATE);
    EXPECT_TRUE(validate.json);
    EXPECT_TRUE(refused({"config"}));
    EXPECT_TRUE(refused({"config", "stage"}));
    EXPECT_TRUE(refused({"config", "stage", ""}));
    EXPECT_TRUE(refused({"config", "stage", "a", "b"}));
    EXPECT_TRUE(refused({"config", "validate", "extra"}));
    EXPECT_TRUE(refused({"config", "commit", "extra"}));
    EXPECT_TRUE(refused({"config", "validate", "--base-dir", "/x"}));
    EXPECT_TRUE(refused({"config", "validate", "--tagd-uid", "5"}));
    EXPECT_TRUE(refused({"config", "validate", "--count", "1"}));
}

// `config commit` (D-210): --confirm and --comment, each once, for it only;
// the comment is taken as given, also when it starts with dashes.
TEST(Arguments, ConfigCommit) {
    const Arguments bare = parse_ok({"config", "commit"});
    EXPECT_EQ(bare.command, Command::CONFIG_COMMIT);
    EXPECT_FALSE(bare.confirm);
    EXPECT_FALSE(bare.comment.has_value());
    const Arguments full = parse_ok({"--json", "config", "commit", "--confirm",
                                     "--comment", "--ana: pump limits"});
    EXPECT_TRUE(full.json);
    EXPECT_TRUE(full.confirm);
    EXPECT_EQ(full.comment, "--ana: pump limits");
    EXPECT_TRUE(refused({"config", "commit", "--comment"}));
    EXPECT_TRUE(refused({"config", "commit", "--comment", ""}));
    EXPECT_TRUE(refused({"config", "commit", "--confirm", "--confirm"}));
    EXPECT_TRUE(
        refused({"config", "commit", "--comment", "a", "--comment", "b"}));
    EXPECT_TRUE(refused({"config", "validate", "--confirm"}));
    EXPECT_TRUE(refused({"status", "--comment", "a"}));
    EXPECT_TRUE(refused({"config", "commit", "--base-dir", "/x"}));
}

// `config rollback` (D-225): at most one version, 1 or more; --confirm
// and --comment as for commit.
TEST(Arguments, ConfigRollback) {
    const Arguments bare = parse_ok({"config", "rollback"});
    EXPECT_EQ(bare.command, Command::CONFIG_ROLLBACK);
    EXPECT_FALSE(bare.version.has_value());
    EXPECT_FALSE(bare.confirm);
    const Arguments full = parse_ok({"--json", "config", "rollback", "12",
                                     "--confirm", "--comment", "ana: back"});
    EXPECT_EQ(full.version, 12U);
    EXPECT_TRUE(full.json);
    EXPECT_TRUE(full.confirm);
    EXPECT_EQ(full.comment, "ana: back");
    EXPECT_EQ(parse_ok({"config", "rollback", "18446744073709551615"}).version,
              UINT64_MAX);
    EXPECT_TRUE(refused({"config", "rollback", "0"}));
    EXPECT_TRUE(refused({"config", "rollback", "-1"}));
    EXPECT_TRUE(refused({"config", "rollback", "1x"}));
    EXPECT_TRUE(refused({"config", "rollback", "18446744073709551616"}));
    EXPECT_TRUE(refused({"config", "rollback", "1", "2"}));
    EXPECT_TRUE(refused({"config", "rollback", "--limit", "1"}));
    EXPECT_TRUE(refused({"config", "rollback", "--count", "1"}));
}

// `config history` (D-225): no operand; --limit, once, 1 to 2^32 - 1, for
// it only.
TEST(Arguments, ConfigHistory) {
    const Arguments bare = parse_ok({"config", "history"});
    EXPECT_EQ(bare.command, Command::CONFIG_HISTORY);
    EXPECT_FALSE(bare.limit.has_value());
    const Arguments limited =
        parse_ok({"config", "history", "--limit", "20", "--json"});
    EXPECT_EQ(limited.limit, 20U);
    EXPECT_TRUE(limited.json);
    EXPECT_EQ(parse_ok({"config", "history", "--limit", "4294967295"}).limit,
              4294967295U);
    EXPECT_TRUE(refused({"config", "history", "--limit", "0"}));
    EXPECT_TRUE(refused({"config", "history", "--limit", "4294967296"}));
    EXPECT_TRUE(refused({"config", "history", "--limit"}));
    EXPECT_TRUE(refused({"config", "history", "--limit", "1", "--limit", "2"}));
    EXPECT_TRUE(refused({"config", "history", "3"}));
    EXPECT_TRUE(refused({"config", "history", "--confirm"}));
    EXPECT_TRUE(refused({"config", "history", "--comment", "a"}));
    EXPECT_TRUE(refused({"config", "commit", "--limit", "1"}));
    EXPECT_TRUE(refused({"tag", "list", "--limit", "1"}));
}

// `config diff` (D-299): no operand or two versions of 1 or more, never
// one; --files for it only.
TEST(Arguments, ConfigDiff) {
    const Arguments bare = parse_ok({"config", "diff"});
    EXPECT_EQ(bare.command, Command::CONFIG_DIFF);
    EXPECT_FALSE(bare.old_version.has_value());
    EXPECT_FALSE(bare.new_version.has_value());
    EXPECT_FALSE(bare.files_only);
    const Arguments two =
        parse_ok({"--json", "config", "diff", "12", "14", "--files"});
    EXPECT_EQ(two.old_version, 12U);
    EXPECT_EQ(two.new_version, 14U);
    EXPECT_TRUE(two.json);
    EXPECT_TRUE(two.files_only);
    EXPECT_EQ(
        parse_ok({"config", "diff", "18446744073709551615", "1"}).old_version,
        UINT64_MAX);
    EXPECT_TRUE(refused({"config", "diff", "12"}));
    EXPECT_TRUE(refused({"config", "diff", "1", "2", "3"}));
    EXPECT_TRUE(refused({"config", "diff", "0", "2"}));
    EXPECT_TRUE(refused({"config", "diff", "2", "0"}));
    EXPECT_TRUE(refused({"config", "diff", "1x", "2"}));
    EXPECT_TRUE(refused({"config", "diff", "1", "18446744073709551616"}));
    EXPECT_TRUE(refused({"config", "diff", "--files", "--files"}));
    EXPECT_TRUE(refused({"config", "diff", "--limit", "1"}));
    EXPECT_TRUE(refused({"config", "diff", "--confirm"}));
    EXPECT_TRUE(refused({"config", "diff", "--base-dir", "/tmp"}));
    EXPECT_TRUE(refused({"config", "history", "--files"}));
    EXPECT_TRUE(refused({"tag", "list", "--files"}));
}

TEST(Arguments, UsageNamesEveryCommandAndOption) {
    for (const std::string_view word :
         {"status",        "tag list",        "tag get",
          "tag watch",     "config stage",    "config validate",
          "config commit", "config rollback", "config history",
          "config diff",   "--files",         "--limit",
          "--confirm",     "--comment",       "--json",
          "--count",       "--base-dir",      "--tagd-uid",
          "--help",        "Exit codes",      "unaudited",
          "group scada"}) {
        EXPECT_NE(USAGE.find(word), std::string_view::npos) << word;
    }
}

}  // namespace
}  // namespace scada::ctl
