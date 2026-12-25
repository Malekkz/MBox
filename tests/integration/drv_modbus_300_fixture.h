#ifndef SCADA_TESTS_INTEGRATION_DRV_MODBUS_300_FIXTURE_H
#define SCADA_TESTS_INTEGRATION_DRV_MODBUS_300_FIXTURE_H

// The fixture of the 300-device test of phase 2 (issue #108, slice 108-a;
// decision D-338; configuration schemas 14): the tree of
// scada/test/modbus_300_tree.h, committed as an operator commits it, run
// by the real scada-drv-modbus and scada-tagd against one scada-modbus-sim
// that serves every channel.

#include "confctl_fixture.h"
#include "drv_modbus_fixture.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"

#include "scada/common/result.h"
#include "scada/conf/config_id.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tag_set_names.h"
#include "scada/conf/validate.h"
#include "scada/confchild/child.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/commands.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/child_process.h"
#include "scada/test/modbus_300_tree.h"
#include "scada/test/skip.h"
#include "tagd_fixture.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::modbus_300 {

namespace fs = std::filesystem;

// The path in the environment variable `name`, or an empty one.
inline fs::path path_from_environment(const char* name) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv(name);
    return path == nullptr ? fs::path() : fs::path(path);
}

// The users that run scada-tagd and the driver, and the database's group,
// as in the other root tests (D-164, D-271); none needs to exist in the
// user database. The committed tag set names them (configuration schemas
// 12.2), scada-tagd refuses to run as any other user than its own, and
// validation wants each service user's uid its own and none 0 (CF-1005):
// so the two run as two users, which only root can start (D-338).
inline constexpr uid_t TAGD_UID = 65534;
inline constexpr uid_t DRIVER_UID = 65533;
inline constexpr gid_t DB_GID = 65534;

// The service users of the unit: the test unit's (uid 900 and up), with
// scada-tagd and scada-drv-modbus at the uids they run as.
inline std::map<std::string, std::uint32_t, std::less<>> run_users() {
    std::map<std::string, std::uint32_t, std::less<>> users =
        conf::unit_users();
    users["scada-tagd"] = TAGD_UID;
    users["scada-drv-modbus"] = DRIVER_UID;
    return users;
}

// Whether this build makes the version in-process (a sanitizer build; the
// build gives SCADA_300_SANITIZER_BUILD).
inline constexpr bool IN_PROCESS_VERSION = SCADA_300_SANITIZER_BUILD != 0;

// Commits a tree into a store of its own as `scadactl config commit` does
// (the operator's path: stage, validate with the real children, stage 7
// the real driver's check, write the version and switch `active`). No
// process runs yet, so the observation of the apply is the confctl tests'
// fake one; the version's files are the real ones.
class TreeCommitter {
public:
    // Store, tree and executables under `base`, which must exist.
    explicit TreeCommitter(fs::path base) : base_(std::move(base)) {}
    TreeCommitter(const TreeCommitter&) = delete;
    TreeCommitter(TreeCommitter&&) = delete;
    TreeCommitter& operator=(const TreeCommitter&) = delete;
    TreeCommitter& operator=(TreeCommitter&&) = delete;
    ~TreeCommitter() = default;

    // Commits `files`; the result says why not.
    ::testing::AssertionResult commit(const TreeFiles& files) {
        if (const ::testing::AssertionResult ready = prepare(); !ready) {
            return ready;
        }
        fs::remove_all(source());
        for (const auto& [path, text] : files) {
            const fs::path full = source() / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << text;
        }
        std::ostringstream err;
        out_.str({});
        if (confctl::run_config(
                request_of(confctl::ConfigCommand::STAGE, source().string()),
                context_, out_, err) != confctl::EXIT_OK) {
            return ::testing::AssertionFailure()
                   << "not staged: " << out_.str() << err.str();
        }
        const int code =
            confctl::run_config(request_of(confctl::ConfigCommand::COMMIT, {}),
                                context_, out_, err);
        if (!fs::exists(store() / "active")) {
            return ::testing::AssertionFailure()
                   << "not committed (" << code << "): " << out_.str()
                   << err.str();
        }
        return ::testing::AssertionSuccess();
    }

    // The version of `files` in the sanitizer builds, where the commit's
    // real children cannot run (D-337, #523): stages 1 to 6 in this process
    // (`validate_and_expand`, the library the validation child runs), the
    // files of the version made by the calls the child makes
    // (`tag_set_file`, `write_tag_set_names`, the expanded files' text), and
    // written by confcommit's own commit, which ends in the same
    // `commit_prepared` as the operator's path: the layout is the writer's,
    // never this fixture's. Stage 7, the driver's check, is not run (D-338).
    ::testing::AssertionResult commit_in_process(const TreeFiles& files) {
        fs::create_directories(store());
        fs::remove_all(source());
        std::vector<confcommit::TreeFile> tree;
        tree.reserve(files.size());
        for (const auto& [path, text] : files) {
            const fs::path full = source() / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << text;
            tree.push_back(confcommit::TreeFile{.path = path, .bytes = text});
        }
        const Result<conf::Validation> validated =
            conf::validate_and_expand(source(), conf::Users::on_unit(lookup_));
        if (!validated.ok()) {
            return ::testing::AssertionFailure() << "not validated";
        }
        const conf::Validation& validation = validated.value();
        const std::optional<conf::BuiltTagSet>& built = validation.tag_set;
        const std::optional<Sha256Digest>& config_id = validation.config_id;
        if (validation.report.error_count != 0 || !built.has_value() ||
            !built->config_hash.has_value() || !config_id.has_value()) {
            return ::testing::AssertionFailure() << "refused";
        }
        const std::string config_id_text = conf::hex_text(*config_id);
        std::string detail;
        const Result<std::string> tag_set = conf::tag_set_file(*built, detail);
        const std::string config_hash = conf::hex_text(*built->config_hash);
        const Result<std::string> names =
            conf::write_tag_set_names(conf::TagSetNames{
                .config_hash = config_hash, .names = built->names});
        if (!tag_set.ok() || !names.ok()) {
            return ::testing::AssertionFailure()
                   << "no tag set files: " << detail;
        }
        std::vector<confcommit::ExpandedFile> expanded;
        expanded.reserve(validation.expanded_files.size());
        for (const conf::ExpandedFile& file : validation.expanded_files) {
            expanded.push_back(confcommit::ExpandedFile{.process = file.process,
                                                        .bytes = file.text});
        }
        const confcommit::CommitRequest request{
            .tree = std::move(tree),
            .tag_set = tag_set.value(),
            .tag_set_names = names.value(),
            .expanded = std::move(expanded),
            .author = confstore::Author{.uid = 0, .name = "root"},
            .time_ms = confctl::test_support::NOW_MS,
            .comment = "108-a",
            .config_id = config_id_text,
            .config_hash = config_hash,
            .expanded_format = std::string(conf::EXPANDED_FORMAT_VERSION),
            .checked = {},
            .kind = confstore::ApplyKind::RELOAD,
            .not_installed = {},
            .warnings = {},
            .origin = confstore::Origin::COMMIT,
            .rollback_of = std::nullopt};
        const Result<confstore::Store> opened =
            confstore::Store::open(store().string());
        if (!opened.ok()) {
            return ::testing::AssertionFailure() << "no store";
        }
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            opened.value(), "scada-drv-modbus-300-integration-test");
        if (!lock.ok()) {
            return ::testing::AssertionFailure() << "no store lock";
        }
        const Result<confcommit::CommitOutcome> committed = confcommit::commit(
            opened.value(), lock.value(), request,
            confcommit::StoreOwner{.uid = ::geteuid(), .gid = DB_GID});
        if (!committed.ok()) {
            return ::testing::AssertionFailure()
                   << "not committed: " << committed.status().message();
        }
        return ::testing::AssertionSuccess();
    }

    // The version of `files` by the path of this build: the operator's
    // (`commit`) where its children run, else `commit_in_process`.
    ::testing::AssertionResult commit_version(const TreeFiles& files) {
        return IN_PROCESS_VERSION ? commit_in_process(files) : commit(files);
    }

    [[nodiscard]] fs::path store() const { return base_ / "store"; }
    [[nodiscard]] std::string output() const { return out_.str(); }

private:
    [[nodiscard]] fs::path source() const { return base_ / "tree"; }

    ::testing::AssertionResult prepare() {
        if (prepared_) {
            return ::testing::AssertionSuccess();
        }
        fs::create_directories(store());
        // The check user reaches the executables, as it does the install
        // tree; copies, since it may not enter the build tree.
        fs::permissions(base_, fs::perms::owner_all | fs::perms::group_read |
                                   fs::perms::group_exec |
                                   fs::perms::others_read |
                                   fs::perms::others_exec);
        fs::create_directories(base_ / "bin");
        fs::copy_file(path_from_environment("SCADA_CONF_EXECUTABLE"),
                      base_ / "bin" / "scada-conf",
                      fs::copy_options::overwrite_existing);
        fs::copy_file(path_from_environment("SCADA_DRV_MODBUS_EXECUTABLE"),
                      base_ / "bin" / "scada-drv-modbus",
                      fs::copy_options::overwrite_existing);
        const Result<std::string> lock = confchild::test_build_lock_file();
        if (!lock.ok()) {
            return ::testing::AssertionFailure() << "no host lock";
        }
        context_.credentials = confctl::Credentials{
            .real_uid = 0, .effective_uid = 0, .secure = false};
        context_.store_root = store();
        context_.validation_executable = base_ / "bin" / "scada-conf";
        context_.driver_dir = base_ / "bin";
        context_.host_lock = lock.value();
        context_.host_lock_wait = confchild::DEFAULT_LOCK_WAIT;
        context_.store_lock_wait = std::chrono::milliseconds(0);
        // The store in the database's group, as a unit's is in `scada`, so
        // that the driver reads its version.
        context_.owner =
            confcommit::StoreOwner{.uid = ::geteuid(), .gid = DB_GID};
        context_.staging_group =
            ::geteuid() == 0 ? conf::NOBODY_GID : ::getegid();
        context_.temporary_parent = base_;
        context_.allow_test_build = true;
        context_.now_ms = [] { return confctl::test_support::NOW_MS; };
        context_.reports = &reports_;
        context_.observer_clock = &observer_clock_;
        context_.refused.path = (base_ / "refused.json").string();
        context_.refused.tagd_uid = ::geteuid();
        context_.prompter = &prompter_;
        context_.author_name = "root";
        context_.users = &lookup_;
        context_.check_users = &directory_;
        prepared_ = true;
        return ::testing::AssertionSuccess();
    }

    static confctl::ConfigRequest request_of(confctl::ConfigCommand command,
                                             std::string source) {
        const bool commit = command == confctl::ConfigCommand::COMMIT;
        return confctl::ConfigRequest{
            .command = command,
            .source = std::move(source),
            .json = false,
            .confirm = commit,
            .comment =
                commit ? std::optional<std::string>("108-a") : std::nullopt,
            .version = {},
            .limit = {},
            .old_version = {},
            .new_version = {},
            .files_only = false};
    }

    fs::path base_;
    bool prepared_ = false;
    confctl::test_support::FakeReports reports_;
    confctl::test_support::FakeObserverClock observer_clock_;
    confctl::test_support::FakePrompter prompter_;
    conf::FixedUidLookup lookup_{run_users()};
    conf::NobodyDirectory directory_;
    confctl::Context context_;
    std::ostringstream out_;
};

// Where the simulator serves a channel: a TCP port on the loopback, or a
// pty.
struct Endpoint {
    std::uint16_t port = 0;
    std::string device;
};

// Copies a Document node for node in the same order (depth first, as
// the loader built it), so that every node keeps its id, position and
// type, with the text of each scalar in `replace` changed.
class DocumentCopier {
public:
    DocumentCopier(const conf::Document& document,
                   const std::map<conf::NodeId, std::string>& replace)
        : document_(document), replace_(replace) {}

    Result<conf::Document> copy() {
        for (const std::string& file : document_.files()) {
            if (const Result<conf::FileIndex> added = builder_.add_file(file);
                !added.ok()) {
                return added.status();
            }
        }
        if (const Status status = node(document_.root()); !status.ok()) {
            return status;
        }
        return builder_.finish();
    }

private:
    // NOLINTNEXTLINE(misc-no-recursion): bounded by the depth of a validated tree, 12 levels (D-192)
    Status node(conf::NodeId node_id) {
        switch (document_.kind(node_id)) {
            case conf::NodeKind::SCALAR:
                return scalar(node_id);
            case conf::NodeKind::MAP:
                return map(node_id);
            case conf::NodeKind::SEQUENCE:
                return sequence(node_id);
        }
        return {StatusCode::INTERNAL, "a node of no kind"};
    }

    Status scalar(conf::NodeId node_id) {
        const auto found = replace_.find(node_id);
        const bool replaced = found != replace_.end();
        return builder_
            .scalar(replaced ? std::string_view(found->second)
                             : document_.text(node_id),
                    document_.style(node_id), document_.position(node_id),
                    !replaced && document_.verbatim(node_id))
            .status();
    }

    // NOLINTNEXTLINE(misc-no-recursion): bounded by the depth of a validated tree, 12 levels (D-192)
    Status map(conf::NodeId node_id) {
        if (const Result<conf::NodeId> begun =
                builder_.begin_map(document_.position(node_id));
            !begun.ok()) {
            return begun.status();
        }
        for (const conf::Entry& entry : document_.entries(node_id)) {
            if (const Result<conf::NodeId> key = builder_.key(
                    document_.text(entry.key), document_.style(entry.key),
                    document_.position(entry.key));
                !key.ok()) {
                return key.status();
            }
            if (const Status status = node(entry.value); !status.ok()) {
                return status;
            }
        }
        return builder_.end_map();
    }

    // NOLINTNEXTLINE(misc-no-recursion): bounded by the depth of a validated tree, 12 levels (D-192)
    Status sequence(conf::NodeId node_id) {
        if (const Result<conf::NodeId> begun =
                builder_.begin_sequence(document_.position(node_id));
            !begun.ok()) {
            return begun.status();
        }
        for (const conf::NodeId item : document_.items(node_id)) {
            if (const Status status = node(item); !status.ok()) {
                return status;
            }
        }
        return builder_.end_sequence();
    }

    const conf::Document& document_;
    const std::map<conf::NodeId, std::string>& replace_;
    conf::DocumentBuilder builder_{conf::DocumentBuilder::ValidatedSource()};
};

// The endpoint scalars of the channels of `config` (`host` and `port` of a
// TCP channel, `device` of a serial one), with the text each gets from
// `endpoints` by channel name; nothing, and why in `why`, for a channel
// `endpoints` lacks or a channel without its endpoint keys.
inline std::optional<std::map<conf::NodeId, std::string>> endpoint_nodes(
    const conf::ExpandedConfig& config,
    const std::map<std::string, Endpoint>& endpoints, std::string& why) {
    const conf::Document& document = config.tree.document;
    const std::optional<conf::NodeId> channels =
        document.find(document.root(), "channels");
    if (!channels) {
        why = "no channels";
        return std::nullopt;
    }
    std::map<conf::NodeId, std::string> replace;
    for (const conf::NodeId item : document.items(*channels)) {
        const std::optional<conf::NodeId> keys = document.find(item, "channel");
        if (!keys.has_value()) {
            why = "a channel with no keys";
            return std::nullopt;
        }
        const std::optional<conf::NodeId> name = document.find(*keys, "name");
        if (!name.has_value()) {
            why = "a channel with no name";
            return std::nullopt;
        }
        const std::string channel(document.text(*name));
        const auto endpoint = endpoints.find(channel);
        if (endpoint == endpoints.end()) {
            why = "no endpoint for " + channel;
            return std::nullopt;
        }
        if (const std::optional<conf::NodeId> device =
                document.find(*keys, "device")) {
            replace.emplace(*device, endpoint->second.device);
            continue;
        }
        const std::optional<conf::NodeId> host = document.find(*keys, "host");
        const std::optional<conf::NodeId> port = document.find(*keys, "port");
        if (!host || !port) {
            why = channel + " has no host or port";
            return std::nullopt;
        }
        replace.emplace(*host, "127.0.0.1");
        replace.emplace(*port, std::to_string(endpoint->second.port));
    }
    return replace;
}

inline bool same_position(conf::SourcePosition one, conf::SourcePosition two) {
    return one.file == two.file && one.line == two.line &&
           one.column == two.column;
}

// The whole text of the file at `path`. Read through rdbuf: the release
// build refuses std::istreambuf_iterator under -Werror=null-dereference
// (a GCC 13 false positive, as in commit_fixture.h).
inline std::string file_text(const fs::path& path) {
    const std::ifstream input(path, std::ios::binary);
    std::ostringstream text;
    text << input.rdbuf();
    return std::move(text).str();
}

// Rewrites the endpoints of the committed expanded file of drv-modbus in
// version directory `version` (D-338): the validated tree names
// documentation addresses, which validation requires (CF-622), and the run
// needs the simulator's. The library's own load and write do it; then the
// file read back must equal the committed one in every node but the
// endpoints, and in everything outside the nodes.
inline ::testing::AssertionResult rewrite_endpoints(
    const fs::path& version, const std::map<std::string, Endpoint>& endpoints) {
    const fs::path file = version / "expanded" / "drv-modbus.json";
    const std::string text = file_text(file);
    const Result<conf::ExpandedConfig> loaded =
        conf::load_expanded_config(text, "drv-modbus");
    if (!loaded.ok()) {
        return ::testing::AssertionFailure()
               << "the committed file does not load: "
               << loaded.status().message();
    }
    const conf::ExpandedConfig& original = loaded.value();
    std::string why;
    const std::optional<std::map<conf::NodeId, std::string>> replace =
        endpoint_nodes(original, endpoints, why);
    if (!replace) {
        return ::testing::AssertionFailure() << why;
    }
    Result<conf::Document> document =
        DocumentCopier(original.tree.document, *replace).copy();
    if (!document.ok()) {
        return ::testing::AssertionFailure()
               << "not copied: " << document.status().message();
    }
    conf::ExpandedConfig rewritten = original;
    rewritten.tree.document = std::move(document).value();
    const Result<std::string> written = conf::write_expanded_config(rewritten);
    if (!written.ok()) {
        return ::testing::AssertionFailure()
               << "not written: " << written.status().message();
    }

    // What the driver will read, against what was committed.
    Result<conf::ExpandedConfig> reread =
        conf::load_expanded_config(written.value(), "drv-modbus");
    if (!reread.ok()) {
        return ::testing::AssertionFailure()
               << "the rewritten file does not load";
    }
    const conf::Document& before = original.tree.document;
    const conf::Document& after = reread.value().tree.document;
    if (after.size() != before.size()) {
        return ::testing::AssertionFailure()
               << after.size() << " nodes, " << before.size() << " committed";
    }
    std::size_t changed = 0;
    for (conf::NodeId node = 0; node < before.size(); ++node) {
        const auto found = (*replace).find(node);
        const bool endpoint = found != (*replace).end();
        if (after.kind(node) != before.kind(node) ||
            !same_position(after.position(node), before.position(node)) ||
            after.entry_count(node) != before.entry_count(node) ||
            reread.value().tree.types.of(node) !=
                original.tree.types.of(node) ||
            reread.value().tree.instance_of[node] !=
                original.tree.instance_of[node] ||
            after.text(node) != (endpoint ? std::string_view(found->second)
                                          : before.text(node))) {
            return ::testing::AssertionFailure()
                   << "node " << node << " differs: \"" << after.text(node)
                   << "\" against \"" << before.text(node) << "\"";
        }
        if (endpoint && found->second != before.text(node)) {
            ++changed;
        }
    }
    // Everything outside the nodes: the reread file with the committed tree
    // writes the committed file's text.
    conf::ExpandedConfig outside = std::move(reread).value();
    outside.tree = original.tree;
    const Result<std::string> again = conf::write_expanded_config(outside);
    const Result<std::string> committed = conf::write_expanded_config(original);
    if (!again.ok() || !committed.ok() || again.value() != committed.value()) {
        return ::testing::AssertionFailure()
               << "the file differs outside the endpoints";
    }
    if (changed != (*replace).size()) {
        return ::testing::AssertionFailure()
               << changed << " of " << (*replace).size()
               << " endpoint values changed";
    }

    // In place, with the file's own mode; its directory is made writable
    // for the rename only.
    const fs::perms file_mode = fs::status(file).permissions();
    const fs::perms dir_mode = fs::status(file.parent_path()).permissions();
    fs::permissions(file.parent_path(), dir_mode | fs::perms::owner_write);
    const fs::path temporary = file.parent_path() / "drv-modbus.json.new";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out << written.value();
        if (!out.flush()) {
            return ::testing::AssertionFailure()
                   << "cannot write " << temporary;
        }
    }
    fs::permissions(temporary, file_mode);
    fs::rename(temporary, file);
    fs::permissions(file.parent_path(), dir_mode);
    return ::testing::AssertionSuccess()
           << changed << " endpoint values rewritten";
}

// The channel names of the tree, in its order: gateways, meters, lines.
inline std::vector<std::string> channel_names() {
    std::vector<std::string> names;
    const auto two_digits = [](std::size_t number) {
        const std::string text = std::to_string(number);
        return text.size() < 2 ? "0" + text : text;
    };
    for (std::size_t gateway = 1; gateway <= MODBUS_300_GATEWAYS; ++gateway) {
        names.push_back("gw" + two_digits(gateway));
    }
    for (std::size_t meter = 1; meter <= MODBUS_300_METERS; ++meter) {
        names.push_back("m" + two_digits(meter));
    }
    for (std::size_t line = 1; line <= MODBUS_300_LINES; ++line) {
        names.push_back("line" + std::to_string(line));
    }
    return names;
}

// The units behind channel `channel`.
inline std::size_t units_of(std::string_view channel) {
    if (channel.starts_with("gw")) {
        return MODBUS_300_UNITS_PER_GATEWAY;
    }
    return channel.starts_with("line") ? MODBUS_300_SENSORS_PER_LINE : 1;
}

// The device of unit `unit` of channel `channel`, as the tree names it.
inline std::string device_name(std::string_view channel, std::size_t unit) {
    const std::string number = std::to_string(unit);
    const std::string two = number.size() < 2 ? "0" + number : number;
    if (channel.starts_with("gw")) {
        return std::string(channel) + ".inv" + two;
    }
    if (channel.starts_with("line")) {
        return std::string(channel) + ".s" + two;
    }
    return std::string(channel) + ".meter";
}

// Whether unit `unit` of channel `channel` is one of the dead: every unit
// of the dead-unit gateway, and the silent unit.
inline bool is_dead(std::string_view channel, std::size_t unit) {
    return channel == MODBUS_300_DEAD_GATEWAY ||
           (channel == MODBUS_300_SILENT_GATEWAY &&
            unit == MODBUS_300_SILENT_UNIT);
}

// The simulator's map: every unit of every channel answers 0 for any
// register (`gap zero`); the dead-unit gateway answers 0x0B after
// MODBUS_300_DEAD_ANSWER for each of its units, and the silent unit
// answers nothing (the committee's ruling Q1).
inline std::string sim_map() {
    std::string map;
    for (const std::string& channel : channel_names()) {
        for (std::size_t unit = 1; unit <= units_of(channel); ++unit) {
            const std::string device = channel + " " + std::to_string(unit);
            map += "device " + device + " gap zero\n";
            if (channel == MODBUS_300_DEAD_GATEWAY) {
                map += "fault " + device + " exception 11 late " +
                       std::to_string(MODBUS_300_DEAD_ANSWER.count()) + "\n";
            } else if (is_dead(channel, unit)) {
                map += "fault " + device + " silent\n";
            }
        }
    }
    return map;
}

// Creates `dir` if needed with the owner and mode the platform gives
// scada-tagd's base and retain directories.
inline ::testing::AssertionResult make_tagd_directory(const fs::path& dir) {
    constexpr mode_t TAGD_DIRECTORY_MODE = 02750;
    std::error_code ignored;
    fs::create_directories(dir, ignored);
    if (::chown(dir.c_str(), TAGD_UID, DB_GID) != 0 ||
        ::chmod(dir.c_str(), TAGD_DIRECTORY_MODE) != 0) {
        return ::testing::AssertionFailure() << "cannot set up " << dir;
    }
    return ::testing::AssertionSuccess();
}

// The 300-device system: the tree committed, the simulator serving every
// channel, scada-tagd on the version's tag set as TAGD_UID and
// scada-drv-modbus on the version as DRIVER_UID. A root test (label
// `root`): only root starts the two as their users (D-338).
// One `request` line of the simulator: `request TIME NAME CLIENT UNIT
// FUNCTION ADDRESS ...`, TIME its CLOCK_MONOTONIC arrival in ns.
struct Request {
    std::int64_t time_ns = 0;
    std::string listener;
    int unit = 0;
    int function = 0;
    int address = 0;
};

inline std::vector<Request> requests_in(std::string_view out) {
    std::vector<Request> found;
    std::istringstream lines{std::string(out)};
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        Request request;
        int client = 0;
        if (words >> kind >> request.time_ns >> request.listener >> client >>
                request.unit >> request.function >> request.address &&
            kind == "request") {
            found.push_back(std::move(request));
        }
    }
    return found;
}

// The number of lines of kind `kind` the simulator wrote for listener
// `listener`: `accepted NAME CLIENT` or `closed TIME NAME CLIENT WHY`.
inline std::size_t connection_lines(std::string_view out, std::string_view kind,
                                    std::string_view listener) {
    std::size_t count = 0;
    std::istringstream lines{std::string(out)};
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string word;
        std::string name;
        if (!(words >> word) || word != kind) {
            continue;
        }
        if (kind == "closed") {
            std::int64_t time_ns = 0;
            words >> time_ns;
        }
        if (words >> name && name == listener) {
            ++count;
        }
    }
    return count;
}

class Modbus300 : public driver_it::ModbusProcess {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U)
            << "this test starts scada-tagd and the driver as their users "
               "and must run as root: sudo ctest --preset root";
        ModbusProcess::SetUp();
        if (HasFatalFailure()) {
            return;
        }
        constexpr mode_t TRAVERSABLE = 0711;
        ASSERT_EQ(::chmod(temp_dir().c_str(), TRAVERSABLE), 0);
        ASSERT_TRUE(make_tagd_directory(base()));
        ASSERT_TRUE(make_tagd_directory(
            fs::path(tagd::retain_dir_for(base().string()))));
        // The users may not reach the build tree: copies of the
        // executables, in a directory of the test.
        const fs::path bin = temp_dir() / "bin";
        fs::create_directory(bin);
        constexpr mode_t RUNNABLE = 0755;
        ASSERT_EQ(::chmod(bin.c_str(), RUNNABLE), 0);
        std::optional<std::vector<std::string>> tagd_command =
            tagd::with_copies_in(
                bin, tagd::command_from("SCADA_TAGD_AS_USER_COMMAND", {}));
        std::optional<std::vector<std::string>> as_user = tagd::with_copies_in(
            bin, tagd::command_from("SCADA_TEST_AS_USER_COMMAND", {}));
        std::optional<std::vector<std::string>> driver = tagd::with_copies_in(
            bin, tagd::command_from("SCADA_DRV_MODBUS_COMMAND", {}));
        if (!tagd_command.has_value() || !as_user.has_value() ||
            !driver.has_value()) {
            FAIL() << "cannot copy the executables to " << bin;
        }
        run_tagd_as(TAGD_UID, std::move(*tagd_command));
        run_driver_as(DRIVER_UID, DB_GID, std::move(*as_user),
                      std::move(*driver));
    }

    void TearDown() override {
        if (driver_ != nullptr) {
            static_cast<void>(driver_->send_signal(SIGTERM));
        }
        ModbusProcess::TearDown();
    }

    // Starts everything; the result says what did not start.
    ::testing::AssertionResult start_system() {
        if (const ::testing::AssertionResult sim = start_sim(); !sim) {
            return sim;
        }
        committer_ = std::make_unique<TreeCommitter>(temp_dir() / "commit");
        fs::create_directories(temp_dir() / "commit");
        if (const ::testing::AssertionResult committed =
                committer_->commit_version(
                    modbus_300_tree(documentation_endpoints()));
            !committed) {
            return committed;
        }
        const fs::path version = committer_->store() / "versions" / "1";
        if (const ::testing::AssertionResult rewritten =
                rewrite_endpoints(version, endpoints_);
            !rewritten) {
            return rewritten;
        }
        std::vector<std::string> owners;
        for (const std::string& channel : channel_names()) {
            owners.push_back("drv-modbus." + channel);
        }
        start_tagd_on(version / "tag-set.json", std::move(owners));
        if (::testing::Test::HasFatalFailure()) {
            return ::testing::AssertionFailure() << "no scada-tagd";
        }
        std::optional<ChildProcess> driver =
            start_driver({"--store", committer_->store().string()});
        if (!driver.has_value()) {
            return ::testing::AssertionFailure() << "no driver";
        }
        driver_ = std::make_unique<ChildProcess>(std::move(*driver));
        observe();
        return ::testing::AssertionSuccess();
    }

    // Reads what the simulator and the driver wrote, so that neither waits
    // on a full pipe; call at least once a second.
    void drain() {
        if (sim_ != nullptr) {
            static_cast<void>(sim_->out());
            static_cast<void>(sim_->err());
        }
        if (driver_ != nullptr) {
            static_cast<void>(driver_->out());
            static_cast<void>(driver_->err());
        }
    }

    [[nodiscard]] ChildProcess& sim_process() { return *sim_; }
    [[nodiscard]] ChildProcess& driver_process() { return *driver_; }
    [[nodiscard]] const std::map<std::string, Endpoint>& endpoints() const {
        return endpoints_;
    }

private:
    ::testing::AssertionResult start_sim() {
        const fs::path map = temp_dir() / "sim-300.txt";
        std::ofstream(map, std::ios::binary) << sim_map();
        // The control socket: the demotion test makes units die and come
        // back through it (D-339).
        std::vector<std::string> args = control_arguments();
        if (args.empty()) {
            return ::testing::AssertionFailure() << "no control socket";
        }
        for (const std::string& channel : channel_names()) {
            args.insert(
                args.end(),
                {channel.starts_with("line") ? "--pty" : "--listen", channel});
        }
        args.insert(args.end(), {"--map", map.string(), "--pty-owner",
                                 std::to_string(DRIVER_UID)});
        std::optional<ChildProcess> sim = ChildProcess::start(
            tagd::command_from("SCADA_MODBUS_SIM_COMMAND", args),
            {.working_directory = temp_dir().string()});
        if (!sim.has_value()) {
            return ::testing::AssertionFailure() << "no simulator";
        }
        ChildProcess& child = *sim;
        if (!child.wait_for_output(
                [](std::string_view out) {
                    return out.find("ready\n") != std::string_view::npos;
                },
                tagd::WAIT_LIMIT)) {
            return ::testing::AssertionFailure()
                   << "the simulator is not ready: " << child.err();
        }
        std::istringstream out(child.out());
        std::string line;
        while (std::getline(out, line) && line != "ready") {
            std::istringstream words(line);
            std::string kind;
            std::string name;
            if (!(words >> kind >> name)) {
                continue;
            }
            if (kind == "listening") {
                words >> endpoints_[name].port;
            } else if (kind == "pty") {
                words >> endpoints_[name].device;
            }
        }
        sim_ = std::make_unique<ChildProcess>(std::move(child));
        if (endpoints_.size() != channel_names().size()) {
            return ::testing::AssertionFailure()
                   << endpoints_.size() << " endpoints reported";
        }
        return ::testing::AssertionSuccess();
    }

    std::unique_ptr<ChildProcess> sim_;
    std::map<std::string, Endpoint> endpoints_;
    std::unique_ptr<TreeCommitter> committer_;
    std::unique_ptr<ChildProcess> driver_;
};

}  // namespace scada::test::modbus_300

#endif
