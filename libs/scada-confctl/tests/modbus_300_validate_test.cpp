// Phase 2 acceptance, "invalid configuration is rejected with file and
// line" (reference 18.2; issue #108, slice 108-d; decision D-337), on the
// tree of the 300-device test (configuration schemas section 14): `scadactl
// config validate` and `config commit` with real children, `scada-conf
// --validate-child` and the real Modbus driver's check in stage 7. Each
// fault is put on a line of its own in a different file of the tree; the
// test finds that line in the changed file, so the expected line is never
// written down by hand, and requires the refusal to name exactly that file,
// that line and the code. Not in a sanitizer build, as the validation
// tests it sits beside. Invented names and addresses only.

#include "confctl_fixture.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"

#include "scada/common/result.h"
#include "scada/conf/tag_set.h"
#include "scada/confchild/child.h"
#include "scada/confctl/commands.h"
#include "scada/test/modbus_300_tree.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
namespace fs = std::filesystem;

fs::path from_environment(const char* name) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv(name);
    return path == nullptr ? fs::path() : fs::path(path);
}

// One diagnostic as configuration schemas 1.4 prints it: `file:line:column:
// error CODE: message`; only the first three are compared.
using Located = std::tuple<std::string, std::size_t, std::string>;

// The diagnostics of `output` whose severity is `mark` (": error " or
// ": warning "), each as (file, line, code).
std::set<Located> diagnostics_of(const std::string& output,
                                 std::string_view mark_text) {
    std::set<Located> found;
    std::istringstream lines(output);
    std::string line;
    const std::string marker(mark_text);
    while (std::getline(lines, line)) {
        const std::size_t mark = line.find(marker);
        if (mark == std::string::npos) {
            continue;
        }
        // file:line:column before the mark.
        const std::string where = line.substr(0, mark);
        const std::size_t column_colon = where.rfind(':');
        const std::size_t line_colon =
            column_colon == std::string::npos || column_colon == 0
                ? std::string::npos
                : where.rfind(':', column_colon - 1);
        if (line_colon == std::string::npos) {
            found.emplace(where, 0, "unlocated");
            continue;
        }
        const std::string code_and_message = line.substr(mark + marker.size());
        const std::string code =
            code_and_message.substr(0, code_and_message.find(':'));
        found.emplace(where.substr(0, line_colon),
                      std::stoul(where.substr(line_colon + 1,
                                              column_colon - line_colon - 1)),
                      code);
    }
    return found;
}

// One error line of the output, in its order: (file, line, column, code),
// the order configuration schemas 1.4 sorts the report in.
using Placed = std::tuple<std::string, std::size_t, std::size_t, std::string>;

// The error lines of `output` in the order they are printed.
std::vector<Placed> errors_in_order(const std::string& output) {
    std::vector<Placed> found;
    std::istringstream lines(output);
    std::string line;
    constexpr std::string_view MARK = ": error ";
    while (std::getline(lines, line)) {
        const std::size_t mark = line.find(MARK);
        if (mark == std::string::npos) {
            continue;
        }
        const std::string where = line.substr(0, mark);
        const std::size_t column_colon = where.rfind(':');
        const std::size_t line_colon =
            column_colon == std::string::npos || column_colon == 0
                ? std::string::npos
                : where.rfind(':', column_colon - 1);
        if (line_colon == std::string::npos) {
            found.emplace_back(where, 0, 0, "unlocated");
            continue;
        }
        const std::string rest = line.substr(mark + MARK.size());
        found.emplace_back(where.substr(0, line_colon),
                           std::stoul(where.substr(
                               line_colon + 1, column_colon - line_colon - 1)),
                           std::stoul(where.substr(column_colon + 1)),
                           rest.substr(0, rest.find(':')));
    }
    return found;
}

// Whether `output` prints `count` errors, in the report's order: path,
// line, column, code (configuration schemas 1.4).
::testing::AssertionResult in_report_order(const std::string& output,
                                           std::size_t count) {
    const std::vector<Placed> printed = errors_in_order(output);
    if (printed.size() != count) {
        return ::testing::AssertionFailure()
               << printed.size() << " errors, not " << count << ": " << output;
    }
    if (!std::is_sorted(printed.begin(), printed.end())) {
        return ::testing::AssertionFailure() << "out of order: " << output;
    }
    return ::testing::AssertionSuccess();
}

std::set<Located> errors_of(const std::string& output) {
    return diagnostics_of(output, ": error ");
}

std::set<Located> warnings_of(const std::string& output) {
    return diagnostics_of(output, ": warning ");
}

// A fault: in `file`, `before` becomes `after`; the refusal must give
// `code` on the line where `after` starts.
struct Fault {
    std::string name;
    std::string file;
    std::string before;
    std::string after;
    std::string code;
    // The stage of configuration schemas 1.4 the code belongs to.
    int stage = 0;
};

// The stages of configuration schemas 1.4 the faults below belong to.
constexpr int SCHEMA_STAGE = 3;
constexpr int RULES_STAGE = 5;

// One fault per kind of rule, each in a file of its own: the schema (a
// value of the wrong type), a protocol rule of a channel (a loopback host,
// Annex A.1), the address rules (two devices on one unit id whose registers
// meet, Annex A.3), and a key no schema has, on a serial line.
std::vector<Fault> faults() {
    return {
        Fault{
            .name = "wrong type",
            .file = "drivers/modbus/gw03.yaml",
            .before = "unit_id: 7, min_request_interval: 100ms, timeout: 200ms",
            .after = "unit_id: 7, min_request_interval: 100ms, timeout: fast",
            .code = "CF-206",
            .stage = SCHEMA_STAGE},
        Fault{.name = "loopback host",
              .file = "drivers/modbus/m42.yaml",
              .before = "host: 198.51.100.52",
              .after = "host: 127.0.0.1",
              .code = "CF-622",
              .stage = RULES_STAGE},
        Fault{.name = "shared unit id",
              .file = "drivers/modbus/gw05.yaml",
              .before = "unit_id: 12,",
              .after = "unit_id: 11,",
              .code = "CF-601",
              .stage = RULES_STAGE},
        Fault{.name = "unknown key",
              .file = "drivers/modbus/line2.yaml",
              .before = "  parity: none\n",
              .after = "  parity: none\n  stopbits: 1\n",
              .code = "CF-201",
              .stage = SCHEMA_STAGE},
    };
}

// The 1-based number of the first line on which `before` and `after`
// differ.
std::size_t first_changed_line(std::string_view before,
                               std::string_view after) {
    std::size_t line = 1;
    for (std::size_t at = 0; at < before.size() && at < after.size(); ++at) {
        if (before[at] != after[at]) {
            return line;
        }
        if (before[at] == '\n') {
            ++line;
        }
    }
    return line;
}

// The 1-based line of `text` on which byte `offset` is.
std::size_t line_at(std::string_view text, std::size_t offset) {
    std::size_t line = 1;
    for (std::size_t at = 0; at < offset && at < text.size(); ++at) {
        if (text[at] == '\n') {
            ++line;
        }
    }
    return line;
}

// The tree with `fault` applied; where its error must be is added to
// `expected`.
test::TreeFiles with_fault(const test::TreeFiles& tree, const Fault& fault,
                           std::set<Located>& expected) {
    test::TreeFiles changed = tree;
    std::string& text = changed.at(fault.file);
    const std::string original = text;
    const std::size_t where = text.find(fault.before);
    EXPECT_NE(where, std::string::npos) << fault.name;
    if (where != std::string::npos) {
        text.replace(where, fault.before.size(), fault.after);
        expected.emplace(fault.file, first_changed_line(original, text),
                         fault.code);
    }
    return changed;
}

class Modbus300Validate : public ConfctlFixture {
protected:
    void SetUp() override {
        ConfctlFixture::SetUp();
        const fs::path base = store().parent_path();
        // The check user reaches the executables, as it does the install
        // tree; copies, since it may not enter the build tree.
        fs::permissions(base, fs::perms::owner_all | fs::perms::group_read |
                                  fs::perms::group_exec |
                                  fs::perms::others_read |
                                  fs::perms::others_exec);
        fs::create_directories(base / "bin");
        fs::copy_file(from_environment("SCADA_CONF_EXECUTABLE"),
                      base / "bin" / "scada-conf");
        // The real driver: its check mode is stage 7 for `modbus`.
        fs::copy_file(from_environment("SCADA_DRV_MODBUS_EXECUTABLE"),
                      base / "bin" / "scada-drv-modbus");
        context().validation_executable = base / "bin" / "scada-conf";
        context().driver_dir = base / "bin";
        const Result<std::string> lock = confchild::test_build_lock_file();
        ASSERT_TRUE(lock.ok());
        context().host_lock = lock.value();
        context().host_lock_wait = confchild::DEFAULT_LOCK_WAIT;
        context().users = &lookup_;
        context().check_users = &directory_;
        if (::geteuid() == 0) {
            context().staging_group = conf::NOBODY_GID;
        }
    }

    // Runs `command` on staged `files`: its exit code; its output in
    // `out()`.
    int stage_and_run(const test::TreeFiles& files, ConfigCommand command) {
        write_source(
            std::map<std::string, std::string>(files.begin(), files.end()));
        std::ostringstream staged;
        std::ostringstream staged_err;
        EXPECT_EQ(
            run_config(request_of(ConfigCommand::STAGE, source().string()),
                       context(), staged, staged_err),
            EXIT_OK)
            << staged.str() << staged_err.str();
        out_.str({});
        err_.str({});
        return run_config(request_of(command, {}), context(), out_, err_);
    }

    [[nodiscard]] std::string out() const { return out_.str(); }
    [[nodiscard]] std::string err() const { return err_.str(); }

    // The versions in the store.
    [[nodiscard]] std::set<std::string> versions() const {
        std::set<std::string> names;
        if (fs::exists(store() / "versions")) {
            for (const fs::directory_entry& entry :
                 fs::directory_iterator(store() / "versions")) {
                names.insert(entry.path().filename().string());
            }
        }
        return names;
    }

    // What the store holds besides `lock`, `staging/` and an empty
    // `check/`.
    [[nodiscard]] std::set<std::string> written() const {
        std::set<std::string> left;
        for (const fs::directory_entry& entry :
             fs::directory_iterator(store())) {
            const std::string name = entry.path().filename().string();
            if (name == "lock" || name == "staging" ||
                (name == "check" && fs::is_empty(entry.path()))) {
                continue;
            }
            left.insert(name);
        }
        return left;
    }

private:
    static ConfigRequest request_of(ConfigCommand command, std::string source) {
        const bool commit = command == ConfigCommand::COMMIT;
        return ConfigRequest{
            .command = command,
            .source = std::move(source),
            .json = false,
            .confirm = commit,
            .comment =
                commit ? std::optional<std::string>("108-d") : std::nullopt,
            .version = {},
            .limit = {},
            .old_version = {},
            .new_version = {},
            .files_only = false};
    }

    conf::FixedUidLookup lookup_{conf::unit_users()};
    conf::NobodyDirectory directory_;
    std::ostringstream out_;
    std::ostringstream err_;
};

const test::TreeFiles& tree() {
    static const test::TreeFiles TREE =
        test::modbus_300_tree(test::documentation_endpoints());
    return TREE;
}

// The faults of `stage`, applied together to `tree`; where their errors
// must be is added to `expected`.
test::TreeFiles with_faults_of_stage(int stage, test::TreeFiles tree,
                                     std::set<Located>& expected) {
    for (const Fault& fault : faults()) {
        if (fault.stage == stage) {
            tree = with_fault(tree, fault, expected);
        }
    }
    return tree;
}

// The number of Modbus channel files in `files`.
std::size_t channels_of(const test::TreeFiles& files) {
    std::size_t channels = 0;
    for (const auto& entry : files) {
        if (entry.first.starts_with("drivers/modbus/")) {
            ++channels;
        }
    }
    return channels;
}

// The number of times `needle` occurs in `text`.
std::size_t occurrences(const std::string& text, const std::string& needle) {
    std::size_t count = 0;
    for (std::size_t found = text.find(needle); found != std::string::npos;
         found = text.find(needle, found + 1)) {
        ++count;
    }
    return count;
}

// The number of devices of the Modbus channel files in `files`: each is
// one line naming its template.
std::size_t devices_of(const test::TreeFiles& files) {
    std::size_t devices = 0;
    for (const auto& [path, text] : files) {
        if (path.starts_with("drivers/modbus/")) {
            devices += occurrences(text, ", template: ");
        }
    }
    return devices;
}

// Each line of a Modbus channel file of `files` that holds `needle`, as
// (file, line, `code`).
std::set<Located> lines_with(const test::TreeFiles& files,
                             const std::string& needle,
                             const std::string& code) {
    std::set<Located> found;
    for (const auto& [path, file] : files) {
        if (!path.starts_with("drivers/modbus/")) {
            continue;
        }
        std::size_t line = 1;
        std::istringstream lines(file);
        std::string text_line;
        while (std::getline(lines, text_line)) {
            if (text_line.find(needle) != std::string::npos) {
                found.emplace(path, line, code);
            }
            ++line;
        }
    }
    return found;
}

// The tree has the composition of configuration schemas 14: 300 devices
// on 92 channels; and it is accepted, through the driver's check.
TEST_F(Modbus300Validate, TheTreeIsAccepted) {
    const test::TreeFiles& files = tree();
    const std::size_t channels = channels_of(files);
    const std::size_t devices = devices_of(files);
    EXPECT_EQ(channels, test::MODBUS_300_GATEWAYS + test::MODBUS_300_METERS +
                            test::MODBUS_300_LINES);
    EXPECT_EQ(devices, test::MODBUS_300_DEVICES);
    EXPECT_EQ(devices, 300U);
    ASSERT_EQ(stage_and_run(files, ConfigCommand::VALIDATE), EXIT_OK)
        << out() << err();
    EXPECT_NE(out().find("accepted: config_id "), std::string::npos) << out();
    EXPECT_TRUE(errors_of(out()).empty()) << out();
    // Configuration schemas 14: CW-606 on the paced gateway alone, from the
    // Modbus check mode at stage 7 (D-122, D-341). Its channel lists its own
    // `poll_groups`, so the warning is at the group's entry, `normal:`, its
    // place read from the gateway's text (8:5 in today's tree; #546). No
    // serial line gives CW-608, and no other channel CW-606.
    const std::string paced_file = "drivers/modbus/" +
                                   std::string(test::MODBUS_300_PACED_GATEWAY) +
                                   ".yaml";
    const std::string& paced_text = files.at(paced_file);
    const std::size_t entry =
        paced_text.find("normal:", paced_text.find("poll_groups:"));
    ASSERT_NE(entry, std::string::npos) << paced_text;
    const std::size_t line = line_at(paced_text, entry);
    const std::size_t column = entry - paced_text.rfind('\n', entry);
    const std::set<Located> expected_warnings{{paced_file, line, "CW-606"}};
    EXPECT_EQ(warnings_of(out()), expected_warnings) << out();
    EXPECT_NE(out().find(paced_file + ":" + std::to_string(line) + ":" +
                         std::to_string(column) + ": warning CW-606: channel " +
                         std::string(test::MODBUS_300_PACED_GATEWAY) +
                         ": poll group normal needs about 2s per cycle at "
                         "the configured pacing, its period is 1s\n"),
              std::string::npos)
        << out();
    EXPECT_EQ(out().find("CW-608"), std::string::npos) << out();
    EXPECT_TRUE(written().empty());
}

// Each fault alone: refused, with exactly its file, line and code.
TEST_F(Modbus300Validate, EachFaultIsRefusedWithItsFileAndLine) {
    for (const Fault& fault : faults()) {
        SCOPED_TRACE(fault.name);
        std::set<Located> expected;
        const test::TreeFiles changed = with_fault(tree(), fault, expected);
        ASSERT_EQ(stage_and_run(changed, ConfigCommand::VALIDATE), EXIT_FAILED)
            << out() << err();
        EXPECT_EQ(errors_of(out()), expected) << out();
        EXPECT_NE(out().find("refused: 1 errors"), std::string::npos) << out();
        EXPECT_TRUE(written().empty());
    }
}

// The faults of one stage, in different files, are all reported in one
// validation.
TEST_F(Modbus300Validate, TheFaultsOfOneStageAreReportedTogether) {
    for (const int stage : {SCHEMA_STAGE, RULES_STAGE}) {
        SCOPED_TRACE(stage);
        std::set<Located> expected;
        const test::TreeFiles changed =
            with_faults_of_stage(stage, tree(), expected);
        ASSERT_EQ(expected.size(), 2U);
        ASSERT_EQ(stage_and_run(changed, ConfigCommand::VALIDATE), EXIT_FAILED)
            << out() << err();
        EXPECT_EQ(errors_of(out()), expected) << out();
        EXPECT_TRUE(in_report_order(out(), expected.size()));
    }
}

// With faults of stages 3 and 5, only stage 3's are reported: a stage runs
// only when the stages before it found no error (configuration schemas
// 1.4). A commit of that tree is refused with the same errors and makes no
// version.
TEST_F(Modbus300Validate, AnEarlierStageIsReportedAloneAndNothingIsCommitted) {
    std::set<Located> expected;
    std::set<Located> later;
    const test::TreeFiles changed = with_faults_of_stage(
        RULES_STAGE, with_faults_of_stage(SCHEMA_STAGE, tree(), expected),
        later);
    ASSERT_EQ(stage_and_run(changed, ConfigCommand::VALIDATE), EXIT_FAILED)
        << out() << err();
    EXPECT_EQ(errors_of(out()), expected) << out();
    EXPECT_TRUE(written().empty());

    ASSERT_EQ(stage_and_run(changed, ConfigCommand::COMMIT), EXIT_FAILED)
        << out() << err();
    EXPECT_EQ(errors_of(out()), expected) << out();
    EXPECT_NE(out().find("nothing was committed"), std::string::npos) << out();
    EXPECT_TRUE(versions().empty());
}

// A fault in a template: in `file`, `before` becomes `after`; every
// instance of `name` is refused with `code` on its own line, with the
// template's file and line after it (configuration schemas 1.4): the line
// of `node` in the changed file, or the first changed line if `node` is
// empty.
struct TemplateFault {
    std::string name;
    std::string file;
    std::string before;
    std::string after;
    std::string node;
    std::string code;
    std::size_t instances = 0;
};

class Modbus300TemplateFault : public Modbus300Validate {
protected:
    void expect_at_each_instance(const TemplateFault& fault) {
        test::TreeFiles changed = tree();
        std::string& text = changed.at(fault.file);
        const std::string original = text;
        const std::size_t where = text.find(fault.before);
        ASSERT_NE(where, std::string::npos) << fault.name;
        text.replace(where, fault.before.size(), fault.after);
        const std::size_t template_line =
            fault.node.empty() ? first_changed_line(original, text)
                               : line_at(text, text.find(fault.node));

        // Each instance's line, in each channel file.
        const std::set<Located> expected =
            lines_with(changed, "template: " + fault.name + ",", fault.code);
        ASSERT_EQ(expected.size(), fault.instances);
        ASSERT_EQ(stage_and_run(changed, ConfigCommand::VALIDATE), EXIT_FAILED)
            << out() << err();
        EXPECT_EQ(errors_of(out()), expected) << out();
        const std::string note = "\n  from template " + fault.file + ":" +
                                 std::to_string(template_line) + ":";
        EXPECT_EQ(occurrences(out(), note), fault.instances) << out();
        EXPECT_NE(out().find("refused: " + std::to_string(fault.instances) +
                             " errors"),
                  std::string::npos)
            << out();
    }
};

// Stage 4: a tag name one byte over the limit of 127 (tag database
// contract 14) in the inverter template is CF-402 at each of its 200
// instances. `gwNN.invMM.` is 11 bytes.
TEST_F(Modbus300TemplateFault, ATagNameTooLongIsReportedAtEachInstance) {
    // 11 + 117 = 128 bytes.
    constexpr std::size_t POINT_NAME_BYTES = 117;
    expect_at_each_instance(TemplateFault{
        .name = "inverter",
        .file = "templates/inverter.yaml",
        .before = "{ name: temp,",
        .after = "{ name: " + std::string(POINT_NAME_BYTES, 't') + ",",
        .node = {},
        .code = "CF-402",
        .instances =
            test::MODBUS_300_GATEWAYS * test::MODBUS_300_UNITS_PER_GATEWAY});
}

// Stage 7, the real driver's check: an atomic range of 131 registers in
// the sensor template cannot be read in one request (Annex A.6), CF-650 at
// each of its 20 instances.
TEST_F(Modbus300TemplateFault, AnUnreadableRangeIsReportedAtEachInstance) {
    expect_at_each_instance(TemplateFault{
        .name = "sensor",
        .file = "templates/sensor.yaml",
        .before = "points:\n",
        .after = "read:\n  ranges:\n    - { table: input, first: 100, last: "
                 "230, kind: atomic }\npoints:\n",
        .node = "- { table: input, first: 100",
        .code = "CF-650",
        .instances =
            test::MODBUS_300_LINES * test::MODBUS_300_SENSORS_PER_LINE});
}

}  // namespace
}  // namespace scada::confctl
