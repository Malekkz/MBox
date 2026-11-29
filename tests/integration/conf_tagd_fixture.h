#ifndef SCADA_TESTS_INTEGRATION_CONF_TAGD_FIXTURE_H
#define SCADA_TESTS_INTEGRATION_CONF_TAGD_FIXTURE_H

// What the tests of conformance test 20 from configuration share (issue
// #101, decision D-164): three trees, built to tag sets by the real
// validation of libscada-conf and written by `tag_set_file`, the file
// scada-tagd reads.
//
// - Tree A: one Modbus meter with a scaled point, its poll group, its
//   logging and a high alarm, and one manual tag.
// - Tree A2: A with another period of the channel's poll group `slow`,
//   alarm limit, scale and logging interval, and the point in another poll
//   group. None of them is part of the tag set (contract 12.7), so the tag
//   set and its hash are A's.
// - Tree B: A with one more manual tag, which changes the tag set.
//
// Invented names, users and uids only.

#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/tag/types.h"
#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"
#include "tagd_fixture.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::test::conf_tagd {

// The process the client stands for: it owns no tag, so it only attaches
// and writes its heartbeat, as scada-tag-test-peer does.
inline constexpr std::string_view CLIENT = "hist";

// The uid of the first service user of the unit the trees are built for.
inline constexpr std::uint32_t FIRST_UNIT_UID = 900;

// The service users `scada-<process>` of a unit, with uids from
// FIRST_UNIT_UID in the order of contract 12.2, and `tagd` and CLIENT
// given `tagd_uid` and `client_uid` when set.
inline std::map<std::string, std::uint32_t, std::less<>> unit_users(
    std::optional<std::uint32_t> tagd_uid = std::nullopt,
    std::optional<std::uint32_t> client_uid = std::nullopt) {
    std::map<std::string, std::uint32_t, std::less<>> users;
    std::uint32_t uid = FIRST_UNIT_UID;
    for (const std::string_view process :
         {"tagd", "control", "cmd", "alarm", "hist", "api", "audit", "io",
          "drv-modbus"}) {
        users.emplace("scada-" + std::string(process), uid++);
    }
    if (tagd_uid) {
        users["scada-tagd"] = *tagd_uid;
    }
    if (client_uid) {
        users["scada-" + std::string(CLIENT)] = *client_uid;
    }
    return users;
}

enum class Tree : std::uint8_t { A, A2, B };

using Files = std::map<std::string, std::string>;

// The meter template of a tree: A's settings, or A2's.
inline std::string meter(bool tuned) {
    const std::string flow =
        tuned ? "scale: { gain: 3, offset: 1 }, poll_group: fast, logging: { "
                "policy: process_default, interval: 1s }, alarms: [{ type: "
                "high, limit: 45, priority: high, area: ps1 }]"
              : "scale: { gain: 2, offset: 0 }, poll_group: slow, logging: { "
                "policy: process_default, interval: 5s }, alarms: [{ type: "
                "high, limit: 40, priority: high, area: ps1 }]";
    return "template: meter_t\nprotocol: modbus\npoints:\n"
           "  - { name: flow, address: { table: holding, register: 1, type: "
           "uint16 }, " +
           flow + " }\n";
}

inline Files files_of(Tree tree) {
    std::string tags =
        "tags:\n"
        "  - { name: ps1.sp, type: manual, value_type: float64, area: ps1 }\n";
    if (tree == Tree::B) {
        tags +=
            "  - { name: ps1.extra, type: manual, value_type: bool, area: ps1 "
            "}\n";
    }
    return {
        {"system.yaml",
         "unit: { id: site-0042, name: Test unit }\n"
         "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"logging.yaml",
         "policies:\n"
         "  process_default: { mode: on_change, deadband: 0.5%, max_interval: "
         "5m, raw_retention: 90d }\n"},
        {"templates/meter_t.yaml", meter(tree == Tree::A2)},
        {"drivers/modbus/line1.yaml",
         "channel:\n  name: line1\n  type: rtu\n"
         "  device: /dev/serial/by-path/platform-serial1\n  baud: 9600\n"
         "  poll_groups:\n"
         "    fast: { period: 200ms, priority: 1 }\n"
         "    slow: { period: " +
             std::string(tree == Tree::A2 ? "20s" : "10s") +
             ", priority: 3 }\n"
             "devices:\n  - { name: ps1.m1, template: meter_t, unit_id: 1 "
             "}\n"},
        {"tags/site.yaml", tags},
    };
}

// The tag set of `tree`, validated for the unit whose users are `users`.
// An empty tag set, with a failed expectation, if the tree does not
// validate.
inline scada::conf::BuiltTagSet built_tag_set(
    Tree tree, const std::map<std::string, std::uint32_t, std::less<>>& users) {
    std::optional<TempDirectory> temp =
        TempDirectory::create("scada-conf-tagd-tree-");
    if (!temp) {
        ADD_FAILURE() << "no temporary directory";
        return {};
    }
    for (const auto& [path, content] : files_of(tree)) {
        const std::filesystem::path full = temp->path() / path;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
        if (!out.good()) {
            ADD_FAILURE() << "cannot write " << full;
            return {};
        }
    }
    const scada::conf::FixedUidLookup lookup(users);
    const Result<scada::conf::Validation> validation =
        scada::conf::validate_and_expand(temp->path(),
                                         scada::conf::Users::on_unit(lookup));
    if (!validation.ok()) {
        ADD_FAILURE() << "not validated: " << validation.status().message();
        return {};
    }
    for (const scada::conf::Diagnostic& error :
         validation.value().report.errors) {
        ADD_FAILURE() << scada::conf::format(error);
    }
    const std::optional<scada::conf::BuiltTagSet>& built =
        validation.value().tag_set;
    if (!built.has_value()) {
        ADD_FAILURE() << "no tag set";
        return {};
    }
    return *built;
}

// The text `tag_set_file` writes for `built`, or empty with a failed
// expectation.
inline std::string file_text(const scada::conf::BuiltTagSet& built) {
    std::string detail;
    const Result<std::string> text = scada::conf::tag_set_file(built, detail);
    EXPECT_TRUE(text.ok()) << detail;
    return text.ok() ? text.value() : std::string();
}

// The hash scada-tagd computes from the file `text`: the parse of the
// file, then `config_hash`. All zero, with a failed expectation, if either
// fails.
inline scada::tag::ConfigHash hash_of_file(std::string_view text) {
    std::string detail;
    const Result<scada::tag::TagSet> parsed =
        scada::tag::parse_tag_set_json(text, detail);
    if (!parsed.ok()) {
        ADD_FAILURE() << "the file does not parse: " << detail;
        return {};
    }
    const Result<scada::tag::ConfigHash> hash =
        scada::tag::config_hash(parsed.value(), detail);
    if (!hash.ok()) {
        ADD_FAILURE() << "no hash: " << detail;
        return {};
    }
    return hash.value();
}

// The one place the unprivileged test changes a built tag set (D-164): the
// uids of `tagd` and CLIENT become `uid`, so that the real scada-tagd and
// the client, which both run as the user of the test, pass the check of
// attach (tag database contract 3.1). The builder refuses one uid for two
// processes (CF-1005); the tag database does not. Nothing else changes.
inline void run_tagd_and_client_as(scada::conf::BuiltTagSet& built,
                                   std::uint32_t uid) {
    for (scada::tag::ProcessDefinition& process : built.tag_set.processes) {
        if (process.name == "tagd" || process.name == CLIENT) {
            process.uid = uid;
        }
    }
}

// Writes `text` to `path`, readable by every user.
inline void write_file(const std::filesystem::path& path,
                       std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    ASSERT_TRUE(out.good()) << path;
    std::filesystem::permissions(path, std::filesystem::perms::owner_read |
                                           std::filesystem::perms::owner_write |
                                           std::filesystem::perms::group_read |
                                           std::filesystem::perms::others_read);
}

// The heartbeat timeout of CLIENT in `built`, in ms.
inline std::uint32_t client_timeout_ms(const scada::conf::BuiltTagSet& built) {
    for (const scada::tag::ProcessDefinition& process :
         built.tag_set.processes) {
        if (process.name == CLIENT) {
            return process.heartbeat_timeout_ms;
        }
    }
    ADD_FAILURE() << "no process " << CLIENT;
    return 0;
}

// What the first run on a tag set leaves for the restart: the client,
// still attached, and the inodes of the header and of its region.
struct FirstRun {
    std::optional<ChildProcess> client;
    ino_t header = 0;
    ino_t region = 0;
};

// The steps of conformance test 20 on tag sets built from trees. A test
// gives the base directory, the file, and how scada-tagd and the client
// are started.
class RestartFromConfiguration : public ::testing::Test {
protected:
    // The base directory of the tag database and the tag-set file.
    [[nodiscard]] virtual std::filesystem::path base() const = 0;
    [[nodiscard]] virtual std::filesystem::path tag_set_path() const = 0;
    // scada-tagd, ready; nothing, with a failed expectation, if not.
    [[nodiscard]] virtual std::optional<tagd::RunningTagd> tagd(
        std::chrono::milliseconds watchdog) const = 0;
    // The arguments that start the client attached as CLIENT.
    [[nodiscard]] virtual std::vector<std::string> client_command() const = 0;

    [[nodiscard]] std::filesystem::path generation(int number) const {
        return base() / ("gen-" + std::to_string(number));
    }

    [[nodiscard]] std::filesystem::path client_region() const {
        return generation(1) / ("proc." + std::string(CLIENT));
    }

    [[nodiscard]] std::string current_target() const {
        std::error_code error;
        return std::filesystem::read_symlink(base() / "current", error)
            .string();
    }

    void write(const scada::conf::BuiltTagSet& built) const {
        write_file(tag_set_path(), file_text(built));
    }

    // The client, attached; nothing, with a failed expectation, if it did
    // not attach.
    [[nodiscard]] std::optional<ChildProcess> attached_client() const {
        std::optional<ChildProcess> client =
            ChildProcess::start(client_command());
        if (!client.has_value()) {
            ADD_FAILURE() << "could not start the client";
            return std::nullopt;
        }
        if (!client->wait_for_output(tagd::attached, tagd::WAIT_LIMIT)) {
            ADD_FAILURE() << "the client did not attach: " << client->err();
            return std::nullopt;
        }
        return client;
    }

    // scada-tagd on `built` with the client attached and seen up by a
    // check, then scada-tagd stopped; the client keeps running.
    [[nodiscard]] FirstRun first_run(
        const scada::conf::BuiltTagSet& built) const {
        write(built);
        std::optional<tagd::RunningTagd> first = tagd(tagd::QUIET_WATCHDOG);
        std::optional<ChildProcess> client = attached_client();
        if (!first.has_value() || !client.has_value()) {
            return {};
        }
        EXPECT_TRUE(tagd::logs(*first, R"(generation created GENERATION="1")"));
        // The review of #212 (M2): the client is up before the first stop,
        // so a restart that marked it down would have to log it.
        EXPECT_TRUE(tagd::logs(*first, client_log("process up")));
        FirstRun run{.client = std::move(client),
                     .header = inode_of(generation(1) / "header"),
                     .region = inode_of(client_region())};
        EXPECT_NE(run.header, 0U);
        EXPECT_NE(run.region, 0U);
        tagd::stop(*first);
        return run;
    }

    // scada-tagd restarted on `next` reuses the generation of `run`, and
    // the client, up before the restart, is neither reported down nor up
    // again in a run longer than its heartbeat timeout.
    void restart_reuses(const scada::conf::BuiltTagSet& next,
                        const FirstRun& run) const {
        write(next);
        std::optional<tagd::RunningTagd> second = tagd(FAST_WATCHDOG);
        if (!second.has_value()) {
            return;
        }
        EXPECT_TRUE(tagd::logs(*second, R"(generation reused GENERATION="1")"));
        EXPECT_EQ(current_target(), "gen-1");
        EXPECT_EQ(inode_of(generation(1) / "header"), run.header);
        EXPECT_EQ(inode_of(client_region()), run.region);
        // Had the restart disturbed the client, the liveness check, run
        // for longer than its heartbeat timeout, would report it down.
        const std::uint32_t feeds =
            (client_timeout_ms(next) / FEED_PERIOD_MS) + EXTRA_FEEDS;
        EXPECT_TRUE(tagd::feeds_watchdog(*second, static_cast<int>(feeds)));
        tagd::stop(*second);
        EXPECT_TRUE(logged_no_change(*second));
    }

    // scada-tagd restarted on `next`, a changed tag set, creates the next
    // generation.
    void restart_creates(const scada::conf::BuiltTagSet& next) const {
        write(next);
        std::optional<tagd::RunningTagd> second = tagd(tagd::QUIET_WATCHDOG);
        if (!second.has_value()) {
            return;
        }
        EXPECT_TRUE(
            tagd::logs(*second, R"(generation created GENERATION="2")"));
        EXPECT_EQ(current_target(), "gen-2");
        tagd::stop(*second);
    }

private:
    // The watchdog interval of the restarted scada-tagd: it feeds four
    // times in one, every FEED_PERIOD_MS.
    static constexpr std::chrono::milliseconds FAST_WATCHDOG{200};
    static constexpr std::uint32_t FEED_PERIOD_MS = 50;
    // Feeds beyond the heartbeat timeout of the client.
    static constexpr std::uint32_t EXTRA_FEEDS = 10;

    // True if `tagd` logged the client neither up nor down.
    static ::testing::AssertionResult logged_no_change(
        tagd::RunningTagd& tagd) {
        for (const std::string_view change : {"process down", "process up"}) {
            if (tagd.child.err().find(client_log(change)) !=
                std::string::npos) {
                return ::testing::AssertionFailure()
                       << "'" << client_log(change) << "' in the log:\n"
                       << tagd.child.err();
            }
        }
        return ::testing::AssertionSuccess();
    }

    // `change` ("process up" or "process down") of the client, as
    // scada-tagd logs it.
    static std::string client_log(std::string_view change) {
        return std::string(change) + R"( PROCESS=")" + std::string(CLIENT) +
               "\"";
    }

    static ino_t inode_of(const std::filesystem::path& path) {
        struct stat info {};
        return ::lstat(path.c_str(), &info) == 0 ? info.st_ino : 0;
    }
};

}  // namespace scada::test::conf_tagd

#endif  // SCADA_TESTS_INTEGRATION_CONF_TAGD_FIXTURE_H
