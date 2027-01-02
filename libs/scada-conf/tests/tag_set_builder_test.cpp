// Stage 6, slice 101a of #101: the processes, owners and queues of
// configuration schemas contract 12.2 and 12.3 and the tags of 12.4, and
// the errors of 10.10. Invented examples only.

#include "tag_set_builder.h"
#include "expand_cases.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "tag_set_cases.h"
#include "uid_lookup.h"

#include <pwd.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

constexpr std::string_view AREAS = "areas:\n  ps1: { description: Station }\n";

// A meter on Modbus: a read value, a retained coil an output drives, and a
// status word whose bits are tags, one retained.
constexpr std::string_view METER =
    "template: meter_t\nprotocol: modbus\nbit_order: lsb0\npoints:\n"
    "  - { name: flow, address: { table: holding, register: 1, type: uint16 "
    "} }\n"
    "  - { name: run_cmd, address: { table: coil, register: 2 }, access: rw, "
    "storage: volatile, retain: true }\n"
    "  - name: status\n"
    "    address: { table: holding, register: 3, type: uint16 }\n"
    "    tag: false\n"
    "    bits: { 0: run, 1: { name: trip, retain: true } }\n";

constexpr std::string_view IO_TEMPLATE =
    "template: io_t\nprotocol: io\npoints:\n"
    "  - { name: lamp, address: { line: 1, direction: output, at_start: "
    "safe }, access: rw, storage: volatile }\n";

constexpr std::string_view IO_CHANNEL =
    "channel: { name: local, backend: gpio, chip: gpiochip0 }\n"
    "devices:\n  - { name: ps1.io, template: io_t }\n";

// A manual, an internal and a virtual tag, and a second internal tag that
// the program writes without naming a task.
constexpr std::string_view TAGS =
    "tags:\n"
    "  - { name: ps1.sp, type: manual, value_type: float64, area: ps1 }\n"
    "  - { name: ps1.count, type: internal, value_type: int64, task: normal, "
    "retain: true, retain_now: true }\n"
    "  - { name: ps1.written, type: internal, value_type: bool }\n"
    "  - { name: ps1.double_flow, type: virtual, expr: \"ps1.m1.flow * 2\" "
    "}\n";

constexpr std::string_view OUTPUTS =
    "outputs:\n"
    "  - { name: ps1.pump, area: ps1, kind: single, target: ps1.m1.run_cmd, "
    "no_feedback: true, interlocks: [], safe_state: off }\n";

constexpr std::string_view TASKS =
    "tasks:\n"
    "  normal: { period: 100ms, programs: [ps1_pump] }\n"
    "  slow: { period: 1s }\n";

constexpr std::string_view PROGRAM =
    "program: ps1_pump\n"
    "blocks:\n"
    "  - id: run\n"
    "    type: digital_output\n"
    "    in: { value: true }\n"
    "    out: { done: ps1.written }\n"
    "    output: ps1.pump\n";

Files base_tree() {
    return {{"areas.yaml", std::string(AREAS)},
            {"templates/meter_t.yaml", std::string(METER)},
            {"templates/io_t.yaml", std::string(IO_TEMPLATE)},
            {"drivers/modbus/line1.yaml",
             channel("  - { name: ps1.m1, template: meter_t, unit_id: 1 }\n")},
            {"drivers/io/local.yaml", std::string(IO_CHANNEL)},
            {"tags/site.yaml", std::string(TAGS)},
            {"outputs/ps1.yaml", std::string(OUTPUTS)},
            {"control/tasks.yaml", std::string(TASKS)},
            {"control/ps1_pump.yaml", std::string(PROGRAM)}};
}

// The built tag set of `files` on the unit of `unit_users`; its lines, or
// the errors that refused it.
Lines built_lines(const Files& files) {
    const FixedUidLookup lookup(unit_users());
    const Result<Validation> validation =
        validated_with(files, Users::on_unit(lookup));
    EXPECT_TRUE(validation.ok());
    if (!validation.ok()) {
        return {"not validated"};
    }
    if (!validation.value().report.errors.empty()) {
        return error_lines(validation.value());
    }
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    if (!built) {
        return {"no tag set"};
    }
    return tag_set_lines(built->tag_set);
}

// True if `lines` has `count` lines that start with `prefix`, each a tag of
// owner `owner`.
bool all_owned_by(const Lines& lines, std::string_view prefix,
                  std::size_t count, std::string_view owner) {
    const Lines found = starting_with(lines, prefix);
    EXPECT_EQ(found.size(), count) << prefix;
    const std::string owned = " " + std::string(owner) + " ";
    return found.size() == count &&
           std::ranges::all_of(found, [&owned](const std::string& line) {
               return line.find(owned) != std::string::npos;
           });
}

// The errors of `files` on the unit of `users`.
Lines errors_on(const Files& files,
                const std::map<std::string, std::uint32_t, std::less<>>& users =
                    unit_users(),
                const StageSixHooks& hooks = {}) {
    const FixedUidLookup lookup(users);
    const Result<Validation> validation =
        validated_with(files, Users::on_unit(lookup), hooks);
    EXPECT_TRUE(validation.ok());
    if (!validation.ok()) {
        return {"not validated"};
    }
    EXPECT_FALSE(validation.value().tag_set.has_value());
    return error_lines(validation.value());
}

// The hash of the tag set of `files` on the unit of `users`.
std::optional<scada::tag::ConfigHash> hash_of(
    const Files& files,
    const std::map<std::string, std::uint32_t, std::less<>>& users =
        unit_users()) {
    const FixedUidLookup lookup(users);
    const Result<Validation> validation =
        validated_with(files, Users::on_unit(lookup));
    EXPECT_TRUE(validation.ok());
    if (!validation.ok()) {
        return std::nullopt;
    }
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    return built ? built->config_hash : std::nullopt;
}

// Sections 12.2 to 12.4 on one tree: every process of the table, the owner
// of each process and of each writing thread, the queues, and
// the tags of the tree with their owners, types and flags. An internal tag
// that names no task has the task of the program that writes it.
TEST(TagSetBuilder, TheTablesOfTheContract) {
    const Lines lines = built_lines(base_tree());
    Lines own;
    for (const std::string& line : lines) {
        if (!line.starts_with("tag sys.")) {
            own.push_back(line);
        }
    }
    EXPECT_EQ(
        own,
        (Lines{"heartbeat_check_ms 250",
               "owner alarm of alarm ring 1024",
               "owner api of api ring 1024",
               "owner audit of audit ring 1024",
               "owner cmd of cmd ring 1024",
               "owner control of control ring 1024",
               "owner control.normal of control ring 1024",
               "owner drv-modbus of drv-modbus ring 1024",
               "owner drv-modbus.line1 of drv-modbus ring 1024",
               "owner hist of hist ring 1024",
               "owner io of io ring 1024",
               "owner io.scan of io ring 1024",
               "owner tagd of tagd ring 1024",
               "process alarm uid 903 timeout 3000",
               "process api uid 905 timeout 3000",
               "process audit uid 906 timeout 3000",
               "process cmd uid 902 timeout 3000",
               "process control uid 901 timeout 500 realtime",
               "process drv-modbus uid 908 timeout 3000",
               "process hist uid 904 timeout 3000",
               "process io uid 907 timeout 500 realtime",
               "process tagd uid 900 timeout 3000",
               "queue cmd.io.cmd cmd -> io 1024",
               "queue cmd.modbus.cmd cmd -> drv-modbus 1024",
               "queue cmd.modbus.normal control -> drv-modbus 1024",
               "queue events.alarm alarm -> audit 1024",
               "queue events.cmd cmd -> audit 1024",
               "queue events.control.normal control -> audit 1024",
               "queue result.io.cmd io -> cmd 1024",
               "queue result.modbus.cmd drv-modbus -> cmd 1024",
               "queue result.modbus.normal drv-modbus -> control 1024",
               "tag ps1.count control.normal int64 retain retain_now",
               "tag ps1.double_flow control.normal int64",
               "tag ps1.io.lamp io.scan bool",
               "tag ps1.m1.flow drv-modbus.line1 int64",
               "tag ps1.m1.run drv-modbus.line1 bool",
               "tag ps1.m1.run_cmd drv-modbus.line1 bool retain writable",
               "tag ps1.m1.trip drv-modbus.line1 bool retain",
               "tag ps1.pump.failsafe drv-modbus.line1 int64 retain retain_now",
               "tag ps1.pump.mode cmd int64 retain retain_now",
               "tag ps1.pump.req_auto control.normal bool",
               "tag ps1.pump.req_manual cmd bool retain",
               "tag ps1.pump.status cmd int64",
               "tag ps1.sp cmd float64 retain",
               "tag ps1.written control.normal bool"}));
}

// 12.5 on the same tree: the area's authority, the apply report of every
// process and the driver signals of each driver process, and the tags of
// each device and channel, owned by its channel's thread.
TEST(TagSetBuilder, TheGeneratedTagsOfTheTables) {
    const Lines lines = built_lines(base_tree());
    EXPECT_EQ(starting_with(lines, "tag sys.area."),
              Lines{"tag sys.area.ps1.authority cmd int64 retain retain_now"});
    EXPECT_EQ(
        starting_with(lines, "tag sys.proc.tagd."),
        (Lines{"tag sys.proc.tagd.config_id tagd uint64",
               "tag sys.proc.tagd.config_state tagd int64",
               "tag sys.proc.tagd.foreign_layout_processes tagd uint64",
               "tag sys.proc.tagd.regions_refused tagd uint64",
               "tag sys.proc.tagd.retain.alarm.failing tagd bool",
               "tag sys.proc.tagd.retain.alarm.write_failures tagd uint64",
               "tag sys.proc.tagd.retain.api.failing tagd bool",
               "tag sys.proc.tagd.retain.api.write_failures tagd uint64",
               "tag sys.proc.tagd.retain.audit.failing tagd bool",
               "tag sys.proc.tagd.retain.audit.write_failures tagd uint64",
               "tag sys.proc.tagd.retain.cmd.failing tagd bool",
               "tag sys.proc.tagd.retain.cmd.write_failures tagd uint64",
               "tag sys.proc.tagd.retain.control.failing tagd bool",
               "tag sys.proc.tagd.retain.control.write_failures tagd uint64",
               "tag sys.proc.tagd.retain.drv-modbus.failing tagd bool",
               "tag sys.proc.tagd.retain.drv-modbus.write_failures tagd uint64",
               "tag sys.proc.tagd.retain.hist.failing tagd bool",
               "tag sys.proc.tagd.retain.hist.write_failures tagd uint64",
               "tag sys.proc.tagd.retain.io.failing tagd bool",
               "tag sys.proc.tagd.retain.io.write_failures tagd uint64",
               "tag sys.proc.tagd.retain.tagd.failing tagd bool",
               "tag sys.proc.tagd.retain.tagd.write_failures tagd uint64"}));
    const std::string driver = "tag sys.proc.drv-modbus.";
    EXPECT_EQ(starting_with(lines, driver),
              (Lines{driver + "answers_dropped drv-modbus uint64",
                     driver + "config_id drv-modbus uint64",
                     driver + "config_state drv-modbus int64",
                     driver + "log_dropped drv-modbus uint64",
                     driver + "realtime drv-modbus bool",
                     driver + "regions_refused drv-modbus uint64",
                     driver + "safe_unjournalled drv-modbus uint64",
                     driver + "stale_outcomes drv-modbus uint64"}));
    // Nine processes of three signals each (`config_id`, `config_state`,
    // `regions_refused`), five more of each driver process, tagd's
    // `foreign_layout_processes` (D-304), and tagd's two retain tags of
    // each process (D-402).
    EXPECT_EQ(starting_with(lines, "tag sys.proc.").size(),
              (9U * 3U) + (2U * 5U) + 1U + (9U * 2U));
    EXPECT_TRUE(
        all_owned_by(lines, "tag sys.dev.ps1.m1.", 17U, "drv-modbus.line1"));
    EXPECT_TRUE(
        all_owned_by(lines, "tag sys.drv.line1.", 8U, "drv-modbus.line1"));
    EXPECT_TRUE(all_owned_by(lines, "tag sys.dev.ps1.io.", 17U, "io.scan"));
    EXPECT_TRUE(all_owned_by(lines, "tag sys.drv.local.", 8U, "io.scan"));
}

// The state tags of an alarm, on a tag or of an expression, are the
// alarm service's and retained (12.5).
TEST(TagSetBuilder, AlarmStateTags) {
    Files files = base_tree();
    files["alarms/site.yaml"] =
        "alarms:\n"
        "  - { tag: ps1.m1.flow, type: high, limit: 40, priority: high, "
        "area: ps1, id: hi }\n"
        "  - { name: ps1.both, type: expression, expr: \"ps1.m1.run AND "
        "ps1.m1.trip\", priority: high, area: ps1, id: e1 }\n";
    const Lines lines = built_lines(files);
    EXPECT_EQ(starting_with(lines, "tag ps1.both."),
              (Lines{"tag ps1.both.alarm.e1 alarm int64 retain",
                     "tag ps1.both.alarm.e1.shelved_until alarm int64 "
                     "retain"}));
    EXPECT_EQ(starting_with(lines, "tag ps1.m1.flow."),
              (Lines{"tag ps1.m1.flow.alarm.hi alarm int64 retain",
                     "tag ps1.m1.flow.alarm.hi.shelved_until alarm int64 "
                     "retain"}));
}

// The review of #208 (M1): a tag's family comes from where stage 5 made
// it, not from its name. An output `ps1.lx.alarm` and an expression alarm
// `ps1.lx` of id `device_selected` or `refresh` give a state tag whose name
// ends like an output's tag; it is still an alarm state.
TEST(TagSetBuilder, AnAlarmStateNamedLikeAnOutputsTag) {
    for (const std::string_view alarm_id : {"device_selected", "refresh"}) {
        Files files = base_tree();
        files["outputs/ps1.yaml"] =
            std::string(OUTPUTS) +
            "  - { name: ps1.lx.alarm, area: ps1, kind: single, target: "
            "ps1.io.lamp, no_feedback: true, interlocks: [], safe_state: off "
            "}\n";
        files["alarms/site.yaml"] =
            "alarms:\n"
            "  - { name: ps1.lx, type: expression, expr: \"ps1.m1.run\", "
            "priority: high, area: ps1, id: " +
            std::string(alarm_id) + " }\n";
        const Lines lines = built_lines(files);
        const std::string state = "tag ps1.lx.alarm." + std::string(alarm_id);
        EXPECT_EQ(starting_with(lines, state),
                  (Lines{state + " alarm int64 retain",
                         state + ".shelved_until alarm int64 retain"}))
            << alarm_id;
    }
}

// An interlock is a BOOL of its task's thread (12.5), `normal` when it
// names none.
TEST(TagSetBuilder, InterlockTags) {
    Files files = base_tree();
    files["outputs/ps1.yaml"] =
        std::string(OUTPUTS) +
        "interlocks:\n"
        "  - { name: ps1.permit, condition: NOT ps1.m1.trip, message: "
        "\"tripped\" }\n"
        "  - { name: ps1.permit_slow, condition: ps1.m1.run, message: "
        "\"stopped\", task: slow }\n";
    const Lines lines = built_lines(files);
    EXPECT_EQ(starting_with(lines, "tag ps1.permit"),
              (Lines{"tag ps1.permit control.normal bool",
                     "tag ps1.permit_slow control.slow bool"}));
    EXPECT_EQ(starting_with(lines, "owner control.slow"),
              Lines{"owner control.slow of control ring 1024"});
}

// An output's `req_auto` is in its task: given, else the task of the
// program that drives it, else `normal`; its `refresh` and `failsafe` are
// the target's channel's (12.5).
TEST(TagSetBuilder, TheOwnersOfAnOutputsTags) {
    Files files = base_tree();
    files["outputs/ps1.yaml"] =
        std::string(OUTPUTS) +
        "  - { name: ps1.lamp, area: ps1, kind: single, target: ps1.io.lamp, "
        "no_feedback: true, interlocks: [], safe_state: off, task: slow }\n";
    const Lines lines = built_lines(files);
    EXPECT_EQ(starting_with(lines, "tag ps1.lamp."),
              (Lines{"tag ps1.lamp.failsafe io.scan int64 retain retain_now",
                     "tag ps1.lamp.mode cmd int64 retain retain_now",
                     "tag ps1.lamp.req_auto control.slow bool",
                     "tag ps1.lamp.req_manual cmd bool retain",
                     "tag ps1.lamp.status cmd int64"}));
    EXPECT_EQ(starting_with(lines, "tag ps1.pump.req_auto"),
              Lines{"tag ps1.pump.req_auto control.normal bool"});
}

// `<output>.failsafe` carries the fail-safe latch (D-401): retained at once
// when the control-loss action is safe or release, whatever `latch_after`
// says, so that turning the latch on or off leaves the tag set as it is;
// not retained when control loss holds and another key makes the tag.
TEST(TagSetBuilder, TheFailsafeTagIsRetainedByItsControlLossAction) {
    Files files = base_tree();
    const std::string pump =
        "  - { name: ps1.pump, area: ps1, kind: single, target: "
        "ps1.m1.run_cmd, no_feedback: true, interlocks: [], safe_state: off";
    files["outputs/ps1.yaml"] =
        "outputs:\n" + pump +
        ", on_shutdown: safe, on_control_loss: { action: hold } }\n";
    EXPECT_EQ(starting_with(built_lines(files), "tag ps1.pump.failsafe"),
              Lines{"tag ps1.pump.failsafe drv-modbus.line1 int64"});
    files["outputs/ps1.yaml"] =
        "outputs:\n" + pump +
        ", on_control_loss: { action: safe, after: 0s, latch_after: 0 } }\n";
    EXPECT_EQ(
        starting_with(built_lines(files), "tag ps1.pump.failsafe"),
        Lines{
            "tag ps1.pump.failsafe drv-modbus.line1 int64 retain retain_now"});
}

// The review of #208 (S3): a refreshed setpoint's `.refresh`, and its
// device's `refresh_failures`, are of the target's channel owner, with no
// flag (12.5).
TEST(TagSetBuilder, TheTagsOfARefreshedSetpoint) {
    Files files = base_tree();
    files["templates/meter_t.yaml"] =
        std::string(METER) +
        "  - { name: sp, access: rw, storage: volatile, address: { table: "
        "holding, register: 4, type: uint16 } }\n";
    files["outputs/ps1.yaml"] =
        std::string(OUTPUTS) +
        "  - { name: ps1.spo, area: ps1, kind: setpoint, target: ps1.m1.sp, "
        "no_feedback: true, interlocks: [], safe_state: { value: 0 }, "
        "refresh: 10s }\n";
    const Lines lines = built_lines(files);
    EXPECT_EQ(starting_with(lines, "tag ps1.spo.refresh"),
              Lines{"tag ps1.spo.refresh drv-modbus.line1 int64"});
    EXPECT_EQ(starting_with(lines, "tag sys.dev.ps1.m1.refresh_failures"),
              Lines{"tag sys.dev.ps1.m1.refresh_failures drv-modbus.line1 "
                    "uint64"});
    // Without `refresh`, neither tag.
    EXPECT_TRUE(
        starting_with(built_lines(base_tree()), "tag sys.dev.ps1.m1.refresh")
            .empty());
}

// The tree of base_tree() with the program that drives ps1.pump in the
// task `driver`, and ps1.pump's `task` written as `task` unless empty.
Files driven_from(std::string_view driver, std::string_view task) {
    Files files = base_tree();
    files["control/tasks.yaml"] =
        driver == "slow" ? "tasks:\n"
                           "  normal: { period: 100ms }\n"
                           "  slow: { period: 1s, programs: [ps1_pump] }\n"
                         : std::string(TASKS);
    std::string output =
        "outputs:\n"
        "  - { name: ps1.pump, area: ps1, kind: single, target: "
        "ps1.m1.run_cmd, no_feedback: true, interlocks: [], safe_state: off";
    if (!task.empty()) {
        output += ", task: " + std::string(task);
    }
    files["outputs/ps1.yaml"] = output + " }\n";
    return files;
}

// Control schema 9.2: an output is driven only from the task that owns
// its AUTO request. A written `task` other than the driving program's is
// CF-917 of stage 5 at that `task`, in either order (c64, D-373; stage 6's
// CF-1011 stays behind it as a guard, which no tree reaches); when the two
// agree, or only one is given, that task owns `req_auto`.
TEST(TagSetBuilder, AnOutputsTaskAndTheTaskThatDrivesIt) {
    EXPECT_EQ(built_lines(driven_from("normal", "slow")),
              Lines{"outputs/ps1.yaml:2:130: error CF-917: output "
                    "\"ps1.pump\" has the task \"slow\" but is driven from "
                    "the task \"normal\""});
    EXPECT_EQ(built_lines(driven_from("slow", "normal")),
              Lines{"outputs/ps1.yaml:2:130: error CF-917: output "
                    "\"ps1.pump\" has the task \"normal\" but is driven from "
                    "the task \"slow\""});
    const Lines agree = built_lines(driven_from("slow", "slow"));
    EXPECT_EQ(starting_with(agree, "tag ps1.pump.req_auto"),
              Lines{"tag ps1.pump.req_auto control.slow bool"});
    const Lines driver_only = built_lines(driven_from("slow", ""));
    EXPECT_EQ(starting_with(driver_only, "tag ps1.pump.req_auto"),
              Lines{"tag ps1.pump.req_auto control.slow bool"});
    // Only the written task: TheOwnersOfAnOutputsTags, ps1.lamp.
}

// CF-917 only where its cause is: a written task that does not exist is
// CF-310 alone; a program in no task (CF-901) drives from no task; an
// output no program drives has no driving task; and one output driven by
// two programs is reported once, for the first.
TEST(TagSetBuilder, CF917OnlyWhereItsCauseIs) {
    EXPECT_EQ(built_lines(driven_from("normal", "fast")),
              Lines{"outputs/ps1.yaml:2:130: error CF-310: task \"fast\" "
                    "does not exist"});
    Files unlisted = driven_from("normal", "slow");
    unlisted["control/tasks.yaml"] =
        "tasks:\n  normal: { period: 100ms }\n  slow: { period: 1s }\n";
    EXPECT_EQ(built_lines(unlisted),
              Lines{"control/ps1_pump.yaml:1:10: error CF-901: program "
                    "\"ps1_pump\" must be in exactly one task"});
    Files undriven = driven_from("normal", "slow");
    undriven.erase("control/ps1_pump.yaml");
    undriven["control/tasks.yaml"] =
        "tasks:\n  normal: { period: 100ms }\n  slow: { period: 1s }\n";
    EXPECT_EQ(starting_with(built_lines(undriven), "tag ps1.pump.req_auto"),
              Lines{"tag ps1.pump.req_auto control.slow bool"});
    Files twice = driven_from("normal", "slow");
    twice["control/tasks.yaml"] =
        "tasks:\n  normal: { period: 100ms, programs: [ps1_pump] }\n"
        "  slow: { period: 1s }\n"
        "  fast: { period: 10ms, programs: [ps1_pump2] }\n";
    std::string second(PROGRAM);
    for (const std::string_view name : {"ps1_pump", "ps1.written"}) {
        second.insert(second.find(name) + name.size(), "2");
    }
    twice["control/ps1_pump2.yaml"] = second;
    twice["tags/site.yaml"] +=
        "  - { name: ps1.written2, type: internal, value_type: bool }\n";
    EXPECT_EQ(built_lines(twice),
              Lines{"outputs/ps1.yaml:2:130: error CF-917: output "
                    "\"ps1.pump\" has the task \"slow\" but is driven from "
                    "the task \"normal\""});
}

// The review of PR 597: which driver and which definition CF-917 judges.
// The first program that drives an output counts, even when it agrees (a
// second driver is CF-916's, phase 6); an output given twice is judged by
// its first definition's `task`; a program in two tasks drives from none.
TEST(TagSetBuilder, CF917JudgesTheFirstDriverAndDefinition) {
    // The agreeing driver first, then one of another task: no CF-917.
    Files agree_first = driven_from("slow", "slow");
    agree_first["control/tasks.yaml"] =
        "tasks:\n  normal: { period: 100ms, programs: [ps1_pump2] }\n"
        "  slow: { period: 1s, programs: [ps1_pump] }\n";
    std::string second(PROGRAM);
    for (const std::string_view name : {"ps1_pump", "ps1.written"}) {
        second.insert(second.find(name) + name.size(), "2");
    }
    agree_first["control/ps1_pump2.yaml"] = second;
    agree_first["tags/site.yaml"] +=
        "  - { name: ps1.written2, type: internal, value_type: bool }\n";
    EXPECT_EQ(starting_with(built_lines(agree_first), "tag ps1.pump.req_auto"),
              Lines{"tag ps1.pump.req_auto control.slow bool"});
    // One output in two files, `slow` first: judged against `slow`.
    Files twice = driven_from("normal", "slow");
    twice["outputs/ps2.yaml"] =
        "outputs:\n  - { name: ps1.pump, area: ps1, kind: single, target: "
        "ps1.m1.run_cmd, no_feedback: true, interlocks: [], safe_state: off, "
        "task: normal }\n";
    const Lines lines = built_lines(twice);
    EXPECT_EQ(starting_with(lines, "outputs/ps1.yaml"),
              Lines{"outputs/ps1.yaml:2:130: error CF-917: output "
                    "\"ps1.pump\" has the task \"slow\" but is driven from "
                    "the task \"normal\""});
    // The second definition is CF-302 alone (an output given twice; its
    // first generated tag names it, OutputRules).
    EXPECT_EQ(starting_with(lines, "outputs/ps2.yaml"),
              Lines{"outputs/ps2.yaml:2:13: error CF-302: tag "
                    "\"ps1.pump.mode\" is defined twice; first at "
                    "outputs/ps1.yaml:2"});
    // A program in two tasks: CF-901 alone.
    Files two_tasks = driven_from("normal", "slow");
    two_tasks["control/tasks.yaml"] =
        "tasks:\n  normal: { period: 100ms, programs: [ps1_pump] }\n"
        "  slow: { period: 1s }\n"
        "  fast: { period: 10ms, programs: [ps1_pump] }\n";
    EXPECT_EQ(built_lines(two_tasks),
              Lines{"control/ps1_pump.yaml:1:10: error CF-901: program "
                    "\"ps1_pump\" must be in exactly one task"});
}

// The smallest tree: the processes always there, their owners, the two
// event queues and no tag. No `io` or driver process without a channel.
TEST(TagSetBuilder, ATreeWithoutChannels) {
    const Lines lines = built_lines({});
    EXPECT_EQ(starting_with(lines, "process "),
              (Lines{"process alarm uid 903 timeout 3000",
                     "process api uid 905 timeout 3000",
                     "process audit uid 906 timeout 3000",
                     "process cmd uid 902 timeout 3000",
                     "process control uid 901 timeout 500 realtime",
                     "process hist uid 904 timeout 3000",
                     "process tagd uid 900 timeout 3000"}));
    EXPECT_EQ(starting_with(lines, "queue "),
              (Lines{"queue events.alarm alarm -> audit 1024",
                     "queue events.cmd cmd -> audit 1024"}));
    // The apply report and `regions_refused` of every process (12.5),
    // tagd's `foreign_layout_processes` (D-304) and its two retain tags of
    // each process (D-402), and no other tag.
    EXPECT_EQ(starting_with(lines, "tag ").size(), (7U * 3U) + 1U + (7U * 2U));
    EXPECT_EQ(starting_with(lines, "tag sys.proc.").size(),
              (7U * 3U) + 1U + (7U * 2U));
    EXPECT_EQ(starting_with(lines, "owner ").size(), 7U);
}

// Every process has an owner of its own name, `tagd` included
// (configuration schemas 0.8, 12.3); one function answers it.
TEST(TagSetBuilder, EveryProcessHasAnOwner) {
    for (const std::string_view process :
         {"tagd", "control", "cmd", "alarm", "hist", "api", "audit", "io",
          "drv-modbus"}) {
        EXPECT_TRUE(has_process_owner(process)) << process;
    }
    EXPECT_EQ(starting_with(built_lines({}), "owner tagd"),
              Lines{"owner tagd of tagd ring 1024"});
}

// The phase-5 event queues of the drivers are not built (ruling Q3), not
// even for an output that goes safe on a stop.
TEST(TagSetBuilder, NoEventQueueOfADriver) {
    Files files = base_tree();
    files["outputs/ps1.yaml"] =
        "outputs:\n"
        "  - { name: ps1.pump, area: ps1, kind: single, target: "
        "ps1.m1.run_cmd, no_feedback: true, interlocks: [], safe_state: off, "
        "on_shutdown: safe }\n"
        "  - { name: ps1.lamp, area: ps1, kind: single, target: ps1.io.lamp, "
        "no_feedback: true, interlocks: [], safe_state: off }\n";
    const Lines lines = built_lines(files);
    ASSERT_FALSE(starting_with(lines, "queue ").empty()) << lines.front();
    EXPECT_TRUE(starting_with(lines, "queue events.drv-").empty());
    EXPECT_TRUE(starting_with(lines, "queue events.io").empty());
    EXPECT_EQ(starting_with(lines, "queue events."),
              (Lines{"queue events.alarm alarm -> audit 1024",
                     "queue events.cmd cmd -> audit 1024",
                     "queue events.control.normal control -> audit 1024"}));
}

// The data plane settings of section 3 reach the tag set.
TEST(TagSetBuilder, TheDataPlaneSettings) {
    Files files = base_tree();
    files["system.yaml"] = std::string(SYSTEM) +
                           "data_plane:\n"
                           "  heartbeat_check_ms: 100\n"
                           "  event_queue_capacity: 64\n"
                           "  command_queue_capacity: 4096\n"
                           "  processes:\n"
                           "    control: { heartbeat_timeout_ms: 800 }\n"
                           "    cmd: { heartbeat_timeout_ms: 1500 }\n"
                           "    drv-x: { heartbeat_timeout_ms: 1500 }\n";
    const Lines lines = built_lines(files);
    EXPECT_EQ(starting_with(lines, "heartbeat"),
              Lines{"heartbeat_check_ms 100"});
    EXPECT_EQ(starting_with(lines, "process c"),
              (Lines{"process cmd uid 902 timeout 1500",
                     "process control uid 901 timeout 800 realtime"}));
    EXPECT_EQ(starting_with(lines, "queue events.cmd"),
              Lines{"queue events.cmd cmd -> audit 64"});
    EXPECT_EQ(starting_with(lines, "queue result.io"),
              Lines{"queue result.io.cmd io -> cmd 4096"});
}

// CW-1017 (#136 c61.5, D-392): a `data_plane.processes` entry for a
// process the tree does not have has no effect, and is named at its key:
// a driver of a protocol no channel uses, a misspelt one among them
// (`drv-modbu`). A name that is no process at all is CF-212 at stage 3.
// The base tree's processes (control, and drv-modbus for its channel) take
// theirs without one.
TEST(TagSetBuilder, AProcessEntryForNoProcessIsWarned) {
    Files files = base_tree();
    files["system.yaml"] = std::string(SYSTEM) +
                           "data_plane:\n"
                           "  processes:\n"
                           "    control: { heartbeat_timeout_ms: 800 }\n"
                           "    drv-modbus: { heartbeat_timeout_ms: 1500 }\n"
                           "    drv-modbu: { heartbeat_timeout_ms: 800 }\n"
                           "    drv-x: { heartbeat_timeout_ms: 1500 }\n";
    const FixedUidLookup lookup(unit_users());
    const Result<Validation> validation =
        validated_with(files, Users::on_unit(lookup));
    ASSERT_TRUE(validation.ok());
    for (const Diagnostic& error : validation.value().report.errors) {
        ADD_FAILURE() << format(error);
    }
    Lines warned;
    for (const Diagnostic& warning : validation.value().report.warnings) {
        if (code_text(warning) == "CW-1017") {
            warned.push_back(format(warning));
        }
    }
    EXPECT_EQ(warned, (Lines{"system.yaml:7:5: warning CW-1017: "
                             "data_plane.processes.drv-modbu names no "
                             "process "
                             "of the tree",
                             "system.yaml:8:5: warning CW-1017: "
                             "data_plane.processes.drv-x names no process "
                             "of the tree"}));
}

// The uids of `set`, each checked to be a usable placeholder: not 0 and
// not the "no user" value.
std::set<std::uint32_t> placeholder_uids(const scada::tag::TagSet& set) {
    std::set<std::uint32_t> uids;
    for (const scada::tag::ProcessDefinition& process : set.processes) {
        EXPECT_NE(process.uid, 0U) << process.name;
        EXPECT_LE(process.uid, scada::tag::MAX_UID) << process.name;
        uids.insert(process.uid);
    }
    return uids;
}

// Offline (12.2): no lookup, no hash, and placeholder uids that are
// distinct, never 0 and never the "no user" value.
TEST(TagSetBuilder, OfflineThereIsNoHash) {
    const Result<Validation> validation =
        validated_with(base_tree(), Users::offline());
    ASSERT_TRUE(validation.ok());
    ASSERT_TRUE(validation.value().report.errors.empty());
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    ASSERT_TRUE(built.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    EXPECT_FALSE(built->config_hash.has_value());
    EXPECT_EQ(placeholder_uids(built->tag_set).size(),
              built->tag_set.processes.size());
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// On a unit, the hash is the library's, of the tag set built.
TEST(TagSetBuilder, OnAUnitTheHashIsTheLibrarys) {
    const FixedUidLookup lookup(unit_users());
    const Result<Validation> validation =
        validated_with(base_tree(), Users::on_unit(lookup));
    ASSERT_TRUE(validation.ok());
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    ASSERT_TRUE(built.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    ASSERT_TRUE(built->config_hash.has_value());
    std::string detail;
    const Result<scada::tag::ConfigHash> hash =
        scada::tag::config_hash(built->tag_set, detail);
    ASSERT_TRUE(hash.ok()) << detail;
    EXPECT_EQ(*built->config_hash, hash.value());
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// Conformance test 13: the order of files and entries, and the names of
// files where names allow, do not change the hash; nor does an alarm
// limit, a poll period, a scale or a logging setting. One more tag does,
// and so does another uid.
TEST(TagSetBuilder, WhatChangesTheHash) {
    const std::optional<scada::tag::ConfigHash> base = hash_of(base_tree());
    ASSERT_TRUE(base.has_value());

    Files moved = base_tree();
    moved.erase("tags/site.yaml");
    moved.erase("outputs/ps1.yaml");
    moved["tags/a_first.yaml"] =
        "tags:\n"
        "  - { name: ps1.double_flow, expr: \"ps1.m1.flow * 2\", type: virtual "
        "}\n"
        "  - { value_type: bool, name: ps1.written, type: internal }\n";
    moved["tags/z_last.yaml"] =
        "tags:\n"
        "  - { task: normal, name: ps1.count, type: internal, value_type: "
        "int64, retain_now: true, retain: true }\n"
        "  - { area: ps1, name: ps1.sp, type: manual, value_type: float64 }\n";
    moved["outputs/station.yaml"] = std::string(OUTPUTS);
    EXPECT_EQ(hash_of(moved), base);

    Files tuned = base_tree();
    tuned["logging.yaml"] =
        "policies:\n"
        "  process_default: { mode: on_change, deadband: 0.5%, max_interval: "
        "5m, raw_retention: 90d }\n";
    tuned["templates/meter_t.yaml"] =
        "template: meter_t\nprotocol: modbus\nbit_order: lsb0\npoints:\n"
        "  - { name: flow, address: { table: holding, register: 1, type: "
        "uint16 }, scale: { gain: 2, offset: 0 }, poll_group: slow, logging: "
        "{ policy: process_default, interval: 5s }, alarms: [{ type: high, "
        "limit: 40, priority: high, area: ps1 }] }\n"
        "  - { name: run_cmd, address: { table: coil, register: 2 }, access: "
        "rw, storage: volatile, retain: true }\n"
        "  - name: status\n"
        "    address: { table: holding, register: 3, type: uint16 }\n"
        "    tag: false\n"
        "    bits: { 0: run, 1: { name: trip, retain: true } }\n";
    const std::optional<scada::tag::ConfigHash> tuned_hash = hash_of(tuned);
    ASSERT_TRUE(tuned_hash.has_value());
    Files tuned_again = tuned;
    tuned_again["templates/meter_t.yaml"] =
        "template: meter_t\nprotocol: modbus\nbit_order: lsb0\npoints:\n"
        "  - { name: flow, address: { table: holding, register: 1, type: "
        "uint16 }, scale: { gain: 3, offset: 1 }, poll_group: fast, logging: "
        "{ policy: process_default, interval: 1s }, alarms: [{ type: high, "
        "limit: 45, priority: high, area: ps1 }] }\n"
        "  - { name: run_cmd, address: { table: coil, register: 2 }, access: "
        "rw, storage: volatile, retain: true }\n"
        "  - name: status\n"
        "    address: { table: holding, register: 3, type: uint16 }\n"
        "    tag: false\n"
        "    bits: { 0: run, 1: { name: trip, retain: true } }\n";
    EXPECT_EQ(hash_of(tuned_again), tuned_hash);

    Files more = base_tree();
    more["tags/more.yaml"] =
        "tags:\n  - { name: ps1.extra, type: manual, value_type: bool, area: "
        "ps1 }\n";
    const std::optional<scada::tag::ConfigHash> more_hash = hash_of(more);
    ASSERT_TRUE(more_hash.has_value());
    EXPECT_NE(more_hash, base);

    constexpr std::uint32_t OTHER_UID = 990;
    auto users = unit_users();
    users["scada-hist"] = OTHER_UID;
    const std::optional<scada::tag::ConfigHash> other_unit =
        hash_of(base_tree(), users);
    ASSERT_TRUE(other_unit.has_value());
    EXPECT_NE(other_unit, base);
}

// The review of #207 (note): the order of tasks in control/tasks.yaml and
// of devices in a channel does not change the hash. (The order of
// channels is that of their files, whose names are the channels'.)
TEST(TagSetBuilder, TheOrderOfTasksAndDevices) {
    const auto tree = [](bool reversed) {
        const std::string first =
            "  - { name: ps1.m1, template: meter_t, unit_id: 1 }\n";
        const std::string second =
            "  - { name: ps1.m2, template: meter_t, unit_id: 2 }\n";
        const std::string normal = "  normal: { period: 100ms }\n";
        const std::string slow = "  slow: { period: 1s }\n";
        return Files{
            {"templates/meter_t.yaml", std::string(METER)},
            {"drivers/modbus/line1.yaml",
             channel(reversed ? second + first : first + second)},
            {"control/tasks.yaml",
             "tasks:\n" + (reversed ? slow + normal : normal + slow)},
            {"tags/site.yaml",
             "tags:\n"
             "  - { name: v.a, type: internal, value_type: bool, task: normal "
             "}\n"
             "  - { name: v.b, type: internal, value_type: bool, task: slow "
             "}\n"}};
    };
    const std::optional<scada::tag::ConfigHash> written = hash_of(tree(false));
    ASSERT_TRUE(written.has_value());
    EXPECT_EQ(hash_of(tree(true)), written);
}

// The tree of `base_tree` with `file` replaced by `content`.
Files with_file(const std::string& file, const std::string& content) {
    Files files = base_tree();
    files[file] = content;
    return files;
}

// Acceptance 2 of #101 and 12.7: each part of 12.1 a commit can change
// changes the hash.
TEST(TagSetBuilder, EverySettingOf12_7ChangesTheHash) {
    const std::optional<scada::tag::ConfigHash> base = hash_of(base_tree());
    ASSERT_TRUE(base.has_value());
    const std::string head =
        "tags:\n"
        "  - { name: ps1.sp, type: manual, value_type: float64, area: ps1 }\n"
        "  - { name: ps1.written, type: internal, value_type: bool }\n"
        "  - { name: ps1.double_flow, type: virtual, expr: \"ps1.m1.flow * 2\" "
        "}\n"
        "  - { name: ps1.count, type: internal, ";
    const std::string system = std::string(SYSTEM) + "data_plane: ";
    // What changes, and the tree with that change.
    const std::vector<std::pair<std::string, Files>> changes = {
        {"a type", with_file("tags/site.yaml",
                             head + "value_type: uint64, task: normal, "
                                    "retain: true, retain_now: true }\n")},
        {"retain", with_file("tags/site.yaml",
                             head + "value_type: int64, task: normal }\n")},
        {"retain_now",
         with_file("tags/site.yaml",
                   head + "value_type: int64, task: normal, retain: true }\n")},
        {"a task", with_file("tags/site.yaml",
                             head + "value_type: int64, task: slow, retain: "
                                    "true, retain_now: true }\n")},
        {"heartbeat_check_ms",
         with_file("system.yaml", system + "{ heartbeat_check_ms: 200 }\n")},
        {"a heartbeat timeout",
         with_file("system.yaml", system +
                                      "{ processes: { hist: { "
                                      "heartbeat_timeout_ms: 4000 } } }\n")},
        {"a capacity",
         with_file("system.yaml", system + "{ event_queue_capacity: 2048 }\n")},
        {"an alarm",
         with_file("alarms/site.yaml",
                   "alarms:\n  - { tag: ps1.m1.flow, type: high, limit: 40, "
                   "priority: high, area: ps1, id: hi }\n")},
        {"an output",
         with_file("outputs/ps1.yaml",
                   std::string(OUTPUTS) +
                       "  - { name: ps1.lamp, area: ps1, kind: single, "
                       "target: ps1.io.lamp, no_feedback: true, interlocks: "
                       "[], safe_state: off }\n")}};
    for (const auto& [what, files] : changes) {
        const std::optional<scada::tag::ConfigHash> hash = hash_of(files);
        EXPECT_TRUE(hash.has_value() && hash != base) << what;
    }
}

// A Modbus channel `name` on its own serial line, with `devices`.
std::string modbus_channel(std::string_view name, std::string_view line,
                           std::string_view devices) {
    return "channel:\n  name: " + std::string(name) +
           "\n  type: rtu\n  device: /dev/serial/by-path/platform-serial" +
           std::string(line) +
           "\n  baud: 9600\ndevices:" + std::string(devices);
}

// 12.7: a device moved to another channel has another owner. Both trees
// have both channels; only the device's channel changes (the review of
// #208, S4).
TEST(TagSetBuilder, ADeviceMovedChangesTheHash) {
    const std::string device =
        "\n  - { name: ps1.m1, template: meter_t, unit_id: 1 }\n";
    Files before = base_tree();
    before["drivers/modbus/line1.yaml"] = modbus_channel("line1", "1", device);
    before["drivers/modbus/line2.yaml"] = modbus_channel("line2", "2", " []\n");
    Files moved = before;
    moved["drivers/modbus/line1.yaml"] = modbus_channel("line1", "1", " []\n");
    moved["drivers/modbus/line2.yaml"] = modbus_channel("line2", "2", device);
    const std::optional<scada::tag::ConfigHash> before_hash = hash_of(before);
    const std::optional<scada::tag::ConfigHash> moved_hash = hash_of(moved);
    ASSERT_TRUE(before_hash.has_value() && moved_hash.has_value());
    EXPECT_NE(moved_hash, before_hash);
}

// The tree of base_tree() with an output ps1.lamp on the io channel, its
// `task` written as `task` unless empty, and with `interlock_task` the task
// of an interlock ps1.permit unless empty.
Files with_lamp(std::string_view task, std::string_view interlock_task = "") {
    std::string outputs =
        std::string(OUTPUTS) +
        "  - { name: ps1.lamp, area: ps1, kind: single, target: ps1.io.lamp, "
        "no_feedback: true, interlocks: [], safe_state: off";
    if (!task.empty()) {
        outputs += ", task: " + std::string(task);
    }
    outputs +=
        " }\ninterlocks:\n  - { name: ps1.permit, condition: NOT "
        "ps1.m1.trip, message: \"tripped\"";
    if (!interlock_task.empty()) {
        outputs += ", task: " + std::string(interlock_task);
    }
    return with_file("outputs/ps1.yaml", outputs + " }\n");
}

// `text` with its first `from` replaced by `replacement`; a failed expectation
// if it has none.
std::string replaced(std::string text, std::string_view from,
                     std::string_view replacement) {
    const std::size_t found = text.find(from);
    EXPECT_NE(found, std::string::npos) << from;
    return found == std::string::npos
               ? text
               : text.replace(found, from.size(), replacement);
}

// The lines of `before` and `after` that differ, each with its tree.
Lines differing(const Lines& before, const Lines& after) {
    Lines only;
    std::ranges::set_difference(before, after, std::back_inserter(only));
    for (std::string& line : only) {
        line.insert(0, "before: ");
    }
    Lines added;
    std::ranges::set_difference(after, before, std::back_inserter(added));
    for (const std::string& line : added) {
        only.push_back("after: " + line);
    }
    return only;
}

// The review of #208 (S4): more of 12.7, each against a tree that differs
// in that change only. A queue on its own: a second program that drives
// ps1.lamp, already in the tree, adds the io queues of `normal` and no tag.
TEST(TagSetBuilder, MoreSettingsOf12_7ChangeTheHash) {
    const std::string renamed =
        replaced(std::string(TAGS), "ps1.sp,", "ps1.sp2,");
    std::string removed(TAGS);
    const std::size_t sp_line = removed.find("  - { name: ps1.sp,");
    removed.erase(sp_line, removed.find('\n', sp_line) + 1 - sp_line);
    Files driven = with_lamp("");
    driven["control/tasks.yaml"] =
        "tasks:\n"
        "  normal: { period: 100ms, programs: [ps1_pump, ps1_lamp] }\n"
        "  slow: { period: 1s }\n";
    driven["control/ps1_lamp.yaml"] =
        "program: ps1_lamp\nblocks:\n  - id: run\n    type: digital_output\n"
        "    in: { value: true }\n    output: ps1.lamp\n";
    const std::vector<std::tuple<std::string, Files, Files>> changes = {
        {"a renamed tag", base_tree(), with_file("tags/site.yaml", renamed)},
        {"a removed tag", base_tree(), with_file("tags/site.yaml", removed)},
        {"a new area", base_tree(),
         with_file("areas.yaml",
                   std::string(AREAS) + "  ps2: { description: Other }\n")},
        {"a channel's ring", base_tree(),
         with_file("drivers/modbus/line1.yaml",
                   "channel:\n  name: line1\n  type: rtu\n"
                   "  device: /dev/serial/by-path/platform-serial1\n"
                   "  baud: 9600\n  change_ring_capacity: 8192\n"
                   "devices:\n  - { name: ps1.m1, template: meter_t, "
                   "unit_id: 1 }\n")},
        {"a queue on its own", with_lamp(""), driven},
        {"an output's task", with_lamp(""), with_lamp("slow")},
        {"an interlock's task", with_lamp(""), with_lamp("", "slow")}};
    for (const auto& [what, before, after] : changes) {
        const std::optional<scada::tag::ConfigHash> before_hash =
            hash_of(before);
        const std::optional<scada::tag::ConfigHash> after_hash = hash_of(after);
        EXPECT_TRUE(before_hash.has_value() && after_hash.has_value() &&
                    before_hash != after_hash)
            << what;
    }
    EXPECT_EQ(differing(built_lines(with_lamp("")), built_lines(driven)),
              (Lines{"after: queue cmd.io.normal control -> io 1024",
                     "after: queue result.io.normal io -> control 1024"}));
}

// The review of #208 (S5): an output that no program drives and that
// names no task has its `req_auto` in `normal`; without a task `normal`
// that is CF-1011, at the output's name (until a stage-5 code, #136).
TEST(TagSetBuilder, AnUndrivenOutputWithoutATaskNormal) {
    Files files = base_tree();
    files["outputs/ps1.yaml"] =
        std::string(OUTPUTS) +
        "  - { name: ps1.lamp, area: ps1, kind: single, target: ps1.io.lamp, "
        "no_feedback: true, interlocks: [], safe_state: off }\n";
    files["control/tasks.yaml"] =
        "tasks:\n  fast: { period: 100ms, programs: [ps1_pump] }\n";
    files["tags/site.yaml"] = replaced(
        replaced(replaced(std::string(TAGS), "task: normal", "task: fast"),
                 "value_type: bool }", "value_type: bool, task: fast }"),
        "* 2\" }", "* 2\", task: fast }");
    // CF-310 of stage 5 at the output's name (c61.3, D-374); stage 6's
    // CF-1011 stays behind it as a guard, which no tree reaches.
    EXPECT_EQ(built_lines(files),
              Lines{"outputs/ps1.yaml:3:13: error CF-310: task \"normal\" "
                    "does not exist"});
}

// The review of PR 599: in a tasks file without `normal`, an internal tag
// without `task` that a program of another task writes takes that task,
// and no CF-310: the tree is valid.
TEST(TagSetBuilder, AProgramsWriteGivesAnInternalTagItsTask) {
    Files files = base_tree();
    files["control/tasks.yaml"] =
        "tasks:\n  fast: { period: 100ms, programs: [ps1_pump] }\n";
    files["tags/site.yaml"] =
        replaced(replaced(std::string(TAGS), "task: normal", "task: fast"),
                 "* 2\" }", "* 2\", task: fast }");
    files["outputs/ps1.yaml"] =
        replaced(std::string(OUTPUTS), " }\n", ", task: fast }\n");
    const Lines lines = built_lines(files);
    EXPECT_EQ(starting_with(lines, "tag ps1.written "),
              Lines{"tag ps1.written control.fast bool"});
    EXPECT_TRUE(starting_with(lines, "outputs/").empty() &&
                starting_with(lines, "tags/").empty())
        << lines.front();
}

// c61.3 (D-374): what names no task and that no program gives one falls to
// `normal`, which this tasks file does not define: CF-310 at stage 5 for an
// internal tag no program writes and an output no program drives. A
// program's write or drive gives its own task, and a tasks file with
// `normal`, or none at all, has it.
TEST(TagSetBuilder, ADefaultTaskNormalThatDoesNotExist) {
    Files files = base_tree();
    files["control/tasks.yaml"] =
        "tasks:\n  fast: { period: 100ms, programs: [ps1_pump] }\n";
    files["tags/site.yaml"] =
        replaced(replaced(std::string(TAGS), "task: normal", "task: fast"),
                 "* 2\" }", "* 2\", task: fast }");
    files["tags/site.yaml"] +=
        "  - { name: ps1.idle, type: internal, value_type: bool }\n";
    // ps1.written is written by ps1_pump and ps1.pump driven by it: both
    // take the task fast. ps1.idle is written by nothing.
    EXPECT_EQ(built_lines(files),
              Lines{"tags/site.yaml:6:13: error CF-310: task \"normal\" does "
                    "not exist"});
    // Without the program, ps1.written and ps1.pump have no task either.
    Files unwritten = files;
    unwritten.erase("control/ps1_pump.yaml");
    unwritten["control/tasks.yaml"] = "tasks:\n  fast: { period: 100ms }\n";
    EXPECT_EQ(built_lines(unwritten),
              (Lines{"outputs/ps1.yaml:2:13: error CF-310: task \"normal\" "
                     "does not exist",
                     "tags/site.yaml:4:13: error CF-310: task \"normal\" "
                     "does not exist",
                     "tags/site.yaml:6:13: error CF-310: task \"normal\" "
                     "does not exist"}));
    // A tree without control/tasks.yaml has the default tasks, normal too.
    Files defaults = unwritten;
    defaults.erase("control/tasks.yaml");
    defaults["tags/site.yaml"] =
        std::string(TAGS) +
        "  - { name: ps1.idle, type: internal, value_type: bool }\n";
    EXPECT_EQ(starting_with(built_lines(defaults), "tag ps1.idle "),
              Lines{"tag ps1.idle control.normal bool"});
}

// 101c: the hash scada-conf stores is the one scada-tagd computes from the
// file it reads: built, written, parsed back, hashed (D-164).
TEST(TagSetFile, TheHashOfTheFileIsTheStoredOne) {
    const FixedUidLookup lookup(unit_users());
    const Result<Validation> validation =
        validated_with(base_tree(), Users::on_unit(lookup));
    ASSERT_TRUE(validation.ok());
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    ASSERT_TRUE(built.has_value());
    std::string detail;
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    const Result<std::string> file = tag_set_file(*built, detail);
    ASSERT_TRUE(file.ok()) << detail;
    const Result<scada::tag::TagSet> parsed =
        scada::tag::parse_tag_set_json(file.value(), detail);
    ASSERT_TRUE(parsed.ok()) << detail;
    const Result<scada::tag::ConfigHash> hash =
        scada::tag::config_hash(parsed.value(), detail);
    ASSERT_TRUE(hash.ok()) << detail;
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    EXPECT_EQ(std::optional<scada::tag::ConfigHash>(hash.value()),
              built->config_hash);
}

// A tag set built offline has placeholder uids and no hash: it is never
// written for the data plane.
TEST(TagSetFile, AnOfflineTagSetIsNotWritten) {
    const Result<Validation> validation =
        validated_with(base_tree(), Users::offline());
    ASSERT_TRUE(validation.ok());
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    ASSERT_TRUE(built.has_value());
    std::string detail;
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    const Result<std::string> file = tag_set_file(*built, detail);
    ASSERT_FALSE(file.ok());
    EXPECT_EQ(file.status().code(), StatusCode::FAILED_PRECONDITION);
}

// Stage 6 refuses a tag set whose file the parser would not read (320 MiB),
// with CF-1011 at system.yaml. No valid tag set is that large (D-164), so
// the check is a guard, and a test hook lowers the limit.
TEST(TagSetFile, AFileOverTheLimitIsCF1011) {
    constexpr std::uint64_t SMALL = 1000;
    StageSixHooks hooks;
    hooks.file_limit = SMALL;
    const Lines errors = errors_on(base_tree(), unit_users(), hooks);
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_TRUE(errors.front().starts_with(
        "system.yaml:1:1: error CF-1011: tag set: its file would be "))
        << errors.front();
    EXPECT_TRUE(errors.front().ends_with(" bytes, the limit is 1000"))
        << errors.front();
}

// A meter template of `points` read points, for the ring sizes.
std::string meter_of(std::size_t points) {
    std::string text = "template: meter_n\nprotocol: modbus\npoints:\n";
    for (std::size_t i = 0; i < points; ++i) {
        text +=
            "  - { name: p" + std::to_string(i) +
            ", address: { table: holding, register: " + std::to_string(i + 1) +
            ", type: uint16 } }\n";
    }
    return text;
}

// The tags of one device and its channel besides its points (12.5): 17 of
// the device, 5 of the channel and one per poll group of the 3 defaults.
constexpr std::size_t FAMILY_TAGS = 17 + 5 + 3;

// Conformance test 13 and 12.3: a channel of 100 tags has a ring of 1,024
// entries, one of 1,000 tags 4,096, one of 1,025 tags 8,192; a channel's
// own capacity is used as given. A channel's tags are its points' and its
// device's and its own (12.5).
TEST(TagSetBuilder, RingSizes) {
    const auto ring_of = [](std::size_t tags, std::string_view extra) {
        const Lines lines = built_lines(
            {{"templates/meter_n.yaml", meter_of(tags - FAMILY_TAGS)},
             {"drivers/modbus/line1.yaml",
              "channel:\n  name: line1\n  type: rtu\n"
              "  device: /dev/serial/by-path/platform-serial1\n  baud: 9600\n" +
                  std::string(extra) +
                  "devices:\n  - { name: ps1.m1, template: meter_n, unit_id: "
                  "1 }\n"}});
        return starting_with(lines, "owner drv-modbus.line1");
    };
    EXPECT_EQ(ring_of(100, ""),
              Lines{"owner drv-modbus.line1 of drv-modbus ring 1024"});
    EXPECT_EQ(ring_of(1000, ""),
              Lines{"owner drv-modbus.line1 of drv-modbus ring 4096"});
    EXPECT_EQ(ring_of(1024, ""),
              Lines{"owner drv-modbus.line1 of drv-modbus ring 4096"});
    EXPECT_EQ(ring_of(1025, ""),
              Lines{"owner drv-modbus.line1 of drv-modbus ring 8192"});
    EXPECT_EQ(ring_of(100, "  change_ring_capacity: 8192\n"),
              Lines{"owner drv-modbus.line1 of drv-modbus ring 8192"});
}

// CF-1003: a channel's own capacity below twice its tags, at the key: 600
// points and 25 tags of the device and the channel.
TEST(TagSetBuilder, ARingBelowTwiceTheTagsIsCF1003) {
    EXPECT_EQ(
        errors_on({{"templates/meter_n.yaml", meter_of(600)},
                   {"drivers/modbus/line1.yaml",
                    "channel:\n  name: line1\n  type: rtu\n"
                    "  device: /dev/serial/by-path/platform-serial1\n"
                    "  baud: 9600\n  change_ring_capacity: 1024\n"
                    "devices:\n  - { name: ps1.m1, template: meter_n, "
                    "unit_id: 1 }\n"}}),
        Lines{"drivers/modbus/line1.yaml:6:25: error CF-1003: owner "
              "drv-modbus.line1: a ring of 1024 entries is less than twice "
              "its 625 tags"});
}

// CF-1002: more devices than `limits.max_devices`, more channels than
// `limits.max_channels`, at the limit.
TEST(TagSetBuilder, TheDeviceAndChannelLimitsAreCF1002) {
    Files files = base_tree();
    files["system.yaml"] =
        std::string(SYSTEM) + "limits:\n  max_devices: 1\n  max_channels: 1\n";
    EXPECT_EQ(errors_on(files),
              (Lines{"system.yaml:4:16: error CF-1002: 2 devices, the limit "
                     "is 1",
                     "system.yaml:5:17: error CF-1002: 2 channels, the limit "
                     "is 1"}));
    files["system.yaml"] =
        std::string(SYSTEM) + "limits:\n  max_devices: 2\n  max_channels: 2\n";
    EXPECT_FALSE(starting_with(built_lines(files), "tag ").empty());
}

// CF-1005 (12.2): a user the unit does not have, uid 0, and two processes
// with one uid; at the process's settings in system.yaml, else at the file.
TEST(TagSetBuilder, ServiceUsersAreCF1005) {
    auto users = unit_users();
    users.erase("scada-hist");
    users["scada-api"] = 0;
    users["scada-audit"] = users.at("scada-cmd");
    Files files;
    files["system.yaml"] = std::string(SYSTEM) +
                           "data_plane:\n  processes:\n"
                           "    hist: { heartbeat_timeout_ms: 2000 }\n";
    EXPECT_EQ(errors_on(files, users),
              (Lines{"system.yaml:1:1: error CF-1005: process api: the user "
                     "scada-api has uid 0",
                     "system.yaml:1:1: error CF-1005: process cmd: the user "
                     "scada-cmd has uid 902, as the user scada-audit has",
                     "system.yaml:5:11: error CF-1005: process hist: the user "
                     "scada-hist does not exist"}));
}

// A lookup that fails says nothing about the tree: the validation fails.
TEST(TagSetBuilder, AFailedLookupFailsTheValidation) {
    class Failing final : public UidLookup {
    public:
        [[nodiscard]] Result<std::optional<std::uint32_t>> uid_of(
            std::string_view /*user*/) const override {
            return Status(StatusCode::IO_ERROR,
                          "cannot read the user database");
        }
    };
    const Failing lookup;
    const Result<Validation> validation =
        validated_with({}, Users::on_unit(lookup));
    ASSERT_FALSE(validation.ok());
    EXPECT_EQ(validation.status().code(), StatusCode::IO_ERROR);
}

// CF-1006 (conformance test 14): two channels, or two tasks, given one
// short name by a test hook.
TEST(TagSetBuilder, TwoEqualShortNamesAreCF1006) {
    Files files = base_tree();
    files["drivers/modbus/line2.yaml"] =
        "channel:\n  name: line2\n  type: rtu\n"
        "  device: /dev/serial/by-path/platform-serial2\n  baud: 9600\n"
        "devices:\n  - { name: ps1.m2, template: meter_t, unit_id: 1 }\n";
    const StageSixHooks same{
        .channel = [](std::string_view) { return std::string("same-0000"); },
        .task = [](std::string_view) { return std::string("same-0000"); }};
    EXPECT_EQ(errors_on(files, unit_users(), same),
              (Lines{"control/tasks.yaml:3:3: error CF-1006: tasks normal and "
                     "slow have the same short name same-0000; rename one",
                     "drivers/modbus/line2.yaml:2:9: error CF-1006: channels "
                     "line1 and line2 have the same short name same-0000; "
                     "rename one"}));
}

// CF-1010: a retain_now tag with `heartbeat_check_ms` above 400.
TEST(TagSetBuilder, RetainNowNeedsAQuickCheckCF1010) {
    Files files = base_tree();
    files["system.yaml"] =
        std::string(SYSTEM) + "data_plane:\n  heartbeat_check_ms: 401\n";
    EXPECT_EQ(errors_on(files),
              Lines{"system.yaml:4:23: error CF-1010: heartbeat_check_ms must "
                    "be at most 400 in a tag set with a retain_now tag"});
    files["system.yaml"] =
        std::string(SYSTEM) + "data_plane:\n  heartbeat_check_ms: 400\n";
    EXPECT_EQ(starting_with(built_lines(files), "heartbeat"),
              Lines{"heartbeat_check_ms 400"});
}

// CF-1014: a task named `cmd`.
TEST(TagSetBuilder, ATaskNamedCmdIsCF1014) {
    Files files = base_tree();
    files["control/tasks.yaml"] =
        "tasks:\n"
        "  normal: { period: 100ms, programs: [ps1_pump] }\n"
        "  cmd: { period: 1s }\n";
    EXPECT_EQ(errors_on(files),
              Lines{"control/tasks.yaml:3:3: error CF-1014: task name cmd is "
                    "reserved"});
}

// A task that control/tasks.yaml does not define never gets an owner: stage
// 5 refuses a virtual tag's default `normal` (CF-310), and an internal tag
// that names no task and that no program writes, whose task is then
// `normal` (CF-310 since D-374; CF-1011 at stage 6 before, D-161).
TEST(TagSetBuilder, TheDefaultTaskMustExist) {
    Files files = base_tree();
    files["control/tasks.yaml"] =
        "tasks:\n  main: { period: 100ms, programs: [ps1_pump] }\n";
    files["tags/site.yaml"] =
        "tags:\n"
        "  - { name: ps1.written, type: internal, value_type: bool }\n"
        "  - { name: ps1.double_flow, type: virtual, expr: \"ps1.m1.flow * "
        "2\" }\n";
    EXPECT_EQ(errors_on(files),
              Lines{"tags/site.yaml:3:13: error CF-310: task \"normal\" does "
                    "not exist"});
    files["tags/site.yaml"] =
        "tags:\n"
        "  - { name: ps1.written, type: internal, value_type: bool }\n"
        "  - { name: ps1.free, type: internal, value_type: bool }\n";
    EXPECT_EQ(errors_on(files),
              Lines{"tags/site.yaml:3:13: error CF-310: task \"normal\" does "
                    "not exist"});
    // Written by the program of `main`, ps1.written is in `main`.
    files["tags/site.yaml"] =
        "tags:\n  - { name: ps1.written, type: internal, value_type: bool }\n";
    EXPECT_EQ(starting_with(built_lines(files), "tag ps1.written"),
              Lines{"tag ps1.written control.main bool"});
}

// M2 of the review of #207: `io.scan` owns every `scada-io` channel, and
// takes the largest ring any of them gives, in either order.
TEST(TagSetBuilder, TheRingOfTheIoScanIsTheLargest) {
    const auto io_ring = [](std::string_view first, std::string_view second) {
        Files files{{"templates/io_t.yaml", std::string(IO_TEMPLATE)}};
        files["drivers/io/local_a.yaml"] =
            "channel: { name: local_a, backend: gpio, chip: gpiochip0, "
            "change_ring_capacity: " +
            std::string(first) +
            " }\ndevices:\n  - { name: ps1.ioa, template: io_t }\n";
        files["drivers/io/local_b.yaml"] =
            "channel: { name: local_b, backend: gpio, chip: gpiochip1, "
            "change_ring_capacity: " +
            std::string(second) +
            " }\ndevices:\n  - { name: ps1.iob, template: io_t }\n";
        return starting_with(built_lines(files), "owner io.scan");
    };
    EXPECT_EQ(io_ring("2048", "4096"), Lines{"owner io.scan of io ring 4096"});
    EXPECT_EQ(io_ring("4096", "2048"), Lines{"owner io.scan of io ring 4096"});
}

// M3 of the review of #207: an owner of no channel (a task's here) is
// refused at system.yaml, never at no place.
TEST(TagSetBuilder, AnOwnerOfNoChannelIsRefusedAtSystemYaml) {
    constexpr std::size_t TASK_BYTES = 24;  // "control." and 24: 32 bytes
    const StageSixHooks long_task{
        .channel = {}, .task = [](std::string_view name) {
            return name == "normal" ? std::string(TASK_BYTES, 't')
                                    : std::string(name);
        }};
    const Lines errors = errors_on(base_tree(), unit_users(), long_task);
    const std::string owner = "control." + std::string(TASK_BYTES, 't');
    EXPECT_EQ(std::ranges::count(errors,
                                 "system.yaml:1:1: error CF-1004: "
                                 "name " +
                                     owner + " is longer than 31 bytes"),
              1);
    for (const std::string& line : errors) {
        EXPECT_TRUE(line.starts_with("system.yaml:")) << line;
    }
}

// S5 of the review of #207: a uid above `MAX_UID` is CF-1005 with its
// reason, not a refusal of the library.
TEST(TagSetBuilder, AUidAboveTheLargestIsCF1005) {
    auto users = unit_users();
    users["scada-api"] = scada::tag::MAX_UID + 1;
    EXPECT_EQ(errors_on({}, users),
              Lines{"system.yaml:1:1: error CF-1005: process api: the user "
                    "scada-api has uid 4294967295"});
}

// S6: a manual tag's RETAIN_NOW is in the hash and brings CF-1010.
TEST(TagSetBuilder, AManualTagsRetainNow) {
    const auto tree = [](std::string_view retain_now, std::string_view check) {
        Files files = base_tree();
        files["tags/site.yaml"] =
            "tags:\n"
            "  - { name: ps1.sp, type: manual, value_type: float64, area: "
            "ps1" +
            std::string(retain_now) +
            " }\n"
            "  - { name: ps1.written, type: internal, value_type: bool }\n";
        files["system.yaml"] = std::string(SYSTEM) + std::string(check);
        return files;
    };
    const std::optional<scada::tag::ConfigHash> plain = hash_of(tree("", ""));
    const std::optional<scada::tag::ConfigHash> now =
        hash_of(tree(", retain_now: true", ""));
    ASSERT_TRUE(plain.has_value());
    ASSERT_TRUE(now.has_value());
    EXPECT_NE(plain, now);
    EXPECT_EQ(starting_with(built_lines(tree(", retain_now: true", "")),
                            "tag ps1.sp"),
              Lines{"tag ps1.sp cmd float64 retain retain_now"});
    EXPECT_EQ(errors_on(tree(", retain_now: true",
                             "data_plane: { heartbeat_check_ms: 401 }\n")),
              Lines{"system.yaml:3:35: error CF-1010: heartbeat_check_ms must "
                    "be at most 400 in a tag set with a retain_now tag"});
    // A manual tag has an area, whose authority tag is RETAIN_NOW (12.5):
    // a tree with one is held to 400 ms whatever the manual tag says.
    EXPECT_EQ(errors_on(tree("", "data_plane: { heartbeat_check_ms: 401 }\n")),
              Lines{"system.yaml:3:35: error CF-1010: heartbeat_check_ms must "
                    "be at most 400 in a tag set with a retain_now tag"});
}

// S7, S8: a channel without a device has no point, so no command queue of
// its protocol; it still has its own tags (12.5), so its owner. An owner
// without tags is not made: the task `slow` of the base tree has none.
TEST(TagSetBuilder, AChannelWithoutDevices) {
    const Lines lines = built_lines(
        {{"drivers/modbus/line1.yaml",
          "channel:\n  name: line1\n  type: rtu\n"
          "  device: /dev/serial/by-path/platform-serial1\n  baud: 9600\n"
          "devices: []\n"}});
    EXPECT_EQ(starting_with(lines, "owner drv-modbus"),
              (Lines{"owner drv-modbus of drv-modbus ring 1024",
                     "owner drv-modbus.line1 of drv-modbus ring 1024"}));
    EXPECT_EQ(starting_with(lines, "tag sys.drv.line1.").size(), 8U);
    EXPECT_TRUE(starting_with(lines, "queue cmd.").empty());
    EXPECT_TRUE(starting_with(lines, "queue result.").empty());
    const Lines base = built_lines(base_tree());
    EXPECT_FALSE(starting_with(base, "queue cmd.modbus.cmd").empty());
    EXPECT_TRUE(starting_with(base, "owner control.slow").empty());
}

// S9: each value type reaches the tag set as its tag type.
TEST(TagSetBuilder, EveryValueType) {
    Files files = base_tree();
    files["tags/types.yaml"] =
        "tags:\n"
        "  - { name: t.b, type: manual, value_type: bool, area: ps1 }\n"
        "  - { name: t.i, type: manual, value_type: int64, area: ps1 }\n"
        "  - { name: t.u, type: manual, value_type: uint64, area: ps1 }\n"
        "  - { name: t.f, type: manual, value_type: float64, area: ps1 }\n"
        "  - { name: t.s, type: manual, value_type: string, area: ps1, "
        "retain: false }\n";
    EXPECT_EQ(starting_with(built_lines(files), "tag t."),
              (Lines{"tag t.b cmd bool retain", "tag t.f cmd float64 retain",
                     "tag t.i cmd int64 retain", "tag t.s cmd string",
                     "tag t.u cmd uint64 retain"}));
}

// A manual tag that gives no `retain` is retained unless it is a STRING
// tag, by the same rule as the check of 5.2 (c35.25 of #591, D-377): the
// STRING tag passes validation and reaches the tag set without RETAIN.
TEST(TagSetBuilder, AManualStringTagIsNotRetainedByDefault) {
    Files files = base_tree();
    files["tags/types.yaml"] =
        "tags:\n"
        "  - { name: t.s, type: manual, value_type: string, area: ps1 }\n"
        "  - { name: t.i, type: manual, value_type: int64, area: ps1 }\n"
        "  - { name: t.n, type: manual, value_type: int64, area: ps1, "
        "retain: false }\n";
    EXPECT_EQ(starting_with(built_lines(files), "tag t."),
              (Lines{"tag t.i cmd int64 retain", "tag t.n cmd int64",
                     "tag t.s cmd string"}));
}

// A tree of `tasks` tasks whose programs each drive an output on Modbus.
Files driving_tasks(std::size_t tasks) {
    std::string meter = "template: meter_c\nprotocol: modbus\npoints:\n";
    std::string outputs = "outputs:\n";
    std::string list = "tasks:\n";
    Files files{{"areas.yaml", std::string(AREAS)}};
    for (std::size_t i = 0; i < tasks; ++i) {
        const std::string number = std::to_string(i);
        meter.append("  - { name: c")
            .append(number)
            .append(", address: { table: coil, register: ")
            .append(std::to_string(i + 1))
            .append(" }, access: rw, storage: volatile }\n");
        outputs.append("  - { name: ps1.o")
            .append(number)
            .append(", area: ps1, kind: single, target: ps1.m1.c")
            .append(number)
            .append(", no_feedback: true, interlocks: [], safe_state: off }\n");
        list.append("  t")
            .append(number)
            .append(": { period: 100ms, programs: [p")
            .append(number)
            .append("] }\n");
        std::string program = "program: p";
        program.append(number)
            .append(
                "\nblocks:\n  - { id: run, type: digital_output, in: { "
                "value: true }, output: ps1.o")
            .append(number)
            .append(" }\n");
        files["control/p" + number + ".yaml"] = std::move(program);
    }
    files["templates/meter_c.yaml"] = meter;
    files["outputs/ps1.yaml"] = outputs;
    files["control/tasks.yaml"] = list;
    files["drivers/modbus/line1.yaml"] =
        channel("  - { name: ps1.m1, template: meter_c, unit_id: 1 }\n");
    return files;
}

// CF-1009: a driver consumes `cmd.<protocol>.cmd` and one command queue per
// task that drives one of its outputs; 126 fit one wait set, 127 do not.
TEST(TagSetBuilder, ADriverOfMoreThan126CommandQueuesIsCF1009) {
    EXPECT_EQ(
        starting_with(built_lines(driving_tasks(125)), "queue cmd.").size(),
        126U);
    EXPECT_EQ(errors_on(driving_tasks(126)),
              Lines{"drivers/modbus/line1.yaml:2:9: error CF-1009: driver "
                    "drv-modbus consumes 127 command queues, the limit is "
                    "126"});
}

// CF-1007 (101d, D-165): each driving task adds `events.control.<T>`,
// `cmd.modbus.<T>` and `result.modbus.<T>` to the four queues of every tree
// with a Modbus point, so 1,364 tasks are 4,096 queues and 1,365 are 4,099.
// CF-1009 caps a driver at 126 command queues, so a tree that passes it has
// at most 756 queues on the two protocols: CF-1007 never comes alone.
TEST(TagSetBuilder, MoreThan4096QueuesIsCF1007) {
    constexpr std::size_t AT_THE_LIMIT = 1364;
    const auto has_cf1007 = [](const Lines& errors) {
        return std::ranges::any_of(errors, [](const std::string& error) {
            return error.find("CF-1007") != std::string::npos;
        });
    };
    EXPECT_FALSE(has_cf1007(errors_on(driving_tasks(AT_THE_LIMIT))));
    EXPECT_EQ(errors_on(driving_tasks(AT_THE_LIMIT + 1)),
              (Lines{"drivers/modbus/line1.yaml:2:9: error CF-1009: driver "
                     "drv-modbus consumes 1366 command queues, the limit is "
                     "126",
                     "system.yaml:1:1: error CF-1007: 4099 queues, the limit "
                     "is 4096",
                     "system.yaml:1:1: error CF-1008: 1374 owners, the limit "
                     "is 1023"}));
}

// A tree of `tasks` tasks, each the owner of one internal tag.
Files owning_tasks(std::size_t tasks) {
    std::string list = "tasks:\n";
    std::string tags = "tags:\n";
    for (std::size_t i = 0; i < tasks; ++i) {
        const std::string number = std::to_string(i);
        list.append("  t").append(number).append(": { period: 1s }\n");
        tags.append("  - { name: v.i")
            .append(number)
            .append(", type: internal, value_type: bool, task: t")
            .append(number)
            .append(" }\n");
    }
    return {{"control/tasks.yaml", list}, {"tags/site.yaml", tags}};
}

// CF-1008: seven process owners and 1,016 task owners are 1,023 owners;
// one task more is refused, at system.yaml.
TEST(TagSetBuilder, MoreThan1023OwnersIsCF1008) {
    EXPECT_EQ(starting_with(built_lines(owning_tasks(1016)), "owner ").size(),
              1023U);
    EXPECT_EQ(errors_on(owning_tasks(1017)),
              Lines{"system.yaml:1:1: error CF-1008: 1024 owners, the limit "
                    "is 1023"});
}

// CF-1004: an owner or queue name over 31 bytes, which C() and T() never
// make; a test hook makes them. `cmd.modbus.` and 20 bytes is 31, allowed.
TEST(TagSetBuilder, ANameOver31BytesIsCF1004) {
    // 11 + 21 bytes of an owner; 11 + 20 of a command queue, the limit.
    constexpr std::size_t CHANNEL_BYTES = 21;
    constexpr std::size_t TASK_BYTES = 20;
    const StageSixHooks long_names{
        .channel =
            [](std::string_view) { return std::string(CHANNEL_BYTES, 'c'); },
        .task =
            [](std::string_view name) {
                return name == "normal" ? std::string(TASK_BYTES, 't')
                                        : std::string(name);
            }};
    EXPECT_EQ(
        errors_on(base_tree(), unit_users(), long_names),
        (Lines{"drivers/modbus/line1.yaml:2:9: error CF-1004: name "
               "drv-modbus.ccccccccccccccccccccc is longer than 31 bytes",
               "system.yaml:1:1: error CF-1004: name "
               "events.control.tttttttttttttttttttt is longer than 31 bytes",
               "system.yaml:1:1: error CF-1004: name "
               "result.modbus.tttttttttttttttttttt is longer than 31 bytes"}));
}

// A Modbus TCP channel `name` of one meter `device`, at `host`.
std::string tcp_channel(std::string_view name, std::string_view device,
                        std::string_view host) {
    return "channel: { name: " + std::string(name) +
           ", type: tcp, host: " + std::string(host) +
           " }\ndevices:\n  - { name: " + std::string(device) +
           ", template: meter_t, unit_id: 1 }\n";
}

// Two channels and two tasks, one name of each kept whole and one
// shortened, for conformance test 14.
Files named_tree() {
    return {{"templates/meter_t.yaml", std::string(METER)},
            {"drivers/modbus/line1.yaml",
             tcp_channel("line1", "a.m1", "192.0.2.1")},
            {"drivers/modbus/field_inverters_north.yaml",
             tcp_channel("field_inverters_north", "a.m2", "192.0.2.2")},
            {"control/tasks.yaml",
             "tasks:\n  normal: { period: 100ms }\n"
             "  pressure_control: { period: 1s }\n"},
            {"tags/site.yaml",
             "tags:\n"
             "  - { name: v.a, type: internal, value_type: bool, task: normal "
             "}\n"
             "  - { name: v.b, type: internal, value_type: bool, task: "
             "pressure_control }\n"}};
}

// The owner and queue names of a tree's tag set.
std::set<std::string> owner_and_queue_names(const Files& files) {
    std::set<std::string> names;
    for (const std::string& line : built_lines(files)) {
        if (line.starts_with("owner ") || line.starts_with("queue ")) {
            const std::size_t start = line.find(' ') + 1;
            names.insert(line.substr(start, line.find(' ', start) - start));
        }
    }
    return names;
}

// Conformance test 14: C() and T() of a short and a long name, and a name
// that depends on its own channel or task only: adding, removing, renaming
// or reordering one leaves every other owner and queue name as it was.
TEST(TagSetBuilder, AShortNameDependsOnItsOwnNameOnly) {
    const std::set<std::string> base = owner_and_queue_names(named_tree());
    EXPECT_TRUE(base.contains("drv-modbus.line1"));
    EXPECT_TRUE(base.contains("drv-modbus.field_-f68d1b62"));
    EXPECT_TRUE(base.contains("control.normal"));
    EXPECT_TRUE(base.contains("control.pre-5ec5849d"));

    Files added = named_tree();
    added["drivers/modbus/field_inverters_south.yaml"] =
        tcp_channel("field_inverters_south", "a.m3", "192.0.2.3");
    std::set<std::string> grown = owner_and_queue_names(added);
    EXPECT_TRUE(grown.erase("drv-modbus.field_-f0b48fe9") == 1);
    EXPECT_EQ(grown, base);

    Files removed = named_tree();
    removed.erase("drivers/modbus/line1.yaml");
    std::set<std::string> smaller = base;
    smaller.erase("drv-modbus.line1");
    EXPECT_EQ(owner_and_queue_names(removed), smaller);

    Files renamed = named_tree();
    renamed.erase("drivers/modbus/line1.yaml");
    renamed["drivers/modbus/line9.yaml"] =
        tcp_channel("line9", "a.m1", "192.0.2.1");
    renamed["control/tasks.yaml"] =
        "tasks:\n  pressure_control: { period: 1s }\n"
        "  main: { period: 100ms }\n";
    renamed["tags/site.yaml"] =
        "tags:\n"
        "  - { name: v.b, type: internal, value_type: bool, task: "
        "pressure_control }\n"
        "  - { name: v.a, type: internal, value_type: bool, task: main }\n";
    std::set<std::string> expected = base;
    expected.erase("drv-modbus.line1");
    expected.erase("control.normal");
    expected.insert("drv-modbus.line9");
    expected.insert("control.main");
    EXPECT_EQ(owner_and_queue_names(renamed), expected);
}

// Acceptance 1 of #101: the hash of one tree on the unit of `unit_users`,
// pinned. The tree has a channel name that S() shortens, both REALTIME
// processes (`control` and `io`, 500 ms), a channel's own ring capacity, and
// tags of every kind of 12.4 and of 12.5 (an output's, an area's, the
// processes', devices' and channels'). CI runs it on x86-64 and ARM64.
// Slice 101b added the generated tags of 12.5, which changed the value of
// slice 101a; `regions_refused` (D-271) changed it again,
// `sys.proc.tagd.foreign_layout_processes` (D-304) once more, the retain
// tags `sys.proc.tagd.retain.<process>.*` (D-402) again, and the retained
// `<output>.failsafe` of the fail-safe latch (D-401) again.
TEST(TagSetBuilder, ThePinnedHash) {
    Files files = base_tree();
    files["drivers/modbus/field_inverters_north.yaml"] =
        "channel: { name: field_inverters_north, type: tcp, host: "
        "192.0.2.10, change_ring_capacity: 2048 }\n"
        "devices:\n  - { name: ps2.m1, template: meter_t, unit_id: 1 }\n";
    const Lines lines = built_lines(files);
    EXPECT_EQ(starting_with(lines, "owner drv-modbus.field_"),
              Lines{"owner drv-modbus.field_-f68d1b62 of drv-modbus ring "
                    "2048"});
    const std::optional<scada::tag::ConfigHash> hash = hash_of(files);
    ASSERT_TRUE(hash.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    EXPECT_EQ(
        hex_of(*hash),
        "8d1696dfb0781480b568985ce1d5ba832773b7f3ab137faa60af3fcfabee7ec7");
}

// The map of generated names of `files` on the unit, and whether it lists
// exactly the owners and queues.
std::pair<Lines, bool> name_lines(const Files& files) {
    const FixedUidLookup lookup(unit_users());
    const Result<Validation> validation =
        validated_with(files, Users::on_unit(lookup));
    if (!validation.ok()) {
        return {{"not validated"}, false};
    }
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    if (!built) {
        return {{"no tag set"}, false};
    }
    return {name_map_lines(*built), lists_every_generated_name(*built)};
}

// Conformance test 14: the map of generated names lists every owner and
// queue name, each with the process, channel, task or scan it stands for.
TEST(TagSetBuilder, TheMapOfGeneratedNames) {
    const auto [names, every_name] = name_lines(named_tree());
    EXPECT_TRUE(every_name);
    EXPECT_EQ(starting_with(names, "control"),
              (Lines{"control process control", "control.normal task normal",
                     "control.pre-5ec5849d task pressure_control"}));
    EXPECT_EQ(starting_with(names, "drv-modbus"),
              (Lines{"drv-modbus process drv-modbus",
                     "drv-modbus.field_-f68d1b62 channel "
                     "field_inverters_north on modbus",
                     "drv-modbus.line1 channel line1 on modbus"}));
    EXPECT_EQ(starting_with(names, "cmd.modbus.cmd"),
              Lines{"cmd.modbus.cmd process cmd on modbus"});
    EXPECT_EQ(starting_with(names, "events."),
              (Lines{"events.alarm process alarm", "events.cmd process cmd"}));
}

// The map of a task's queues and of the `scada-io` scan.
TEST(TagSetBuilder, TheMapNamesTasksAndTheScan) {
    const auto [names, every_name] = name_lines(base_tree());
    EXPECT_TRUE(every_name);
    EXPECT_EQ(starting_with(names, "io"),
              (Lines{"io process io", "io.scan scan io"}));
    EXPECT_EQ(starting_with(names, "cmd.modbus.normal"),
              Lines{"cmd.modbus.normal task normal on modbus"});
    EXPECT_EQ(starting_with(names, "events.control."),
              Lines{"events.control.normal task normal"});
    EXPECT_EQ(starting_with(names, "result.io."),
              Lines{"result.io.cmd process cmd on io"});
}

// The errors of `getpwnam_r` (D-161).
TEST(UidLookup, TheErrorsOfTheUserDatabase) {
    const std::array<std::pair<int, LookupAnswer>, 10> answers = {{
        {ENOENT, LookupAnswer::NO_SUCH_USER},
        {ESRCH, LookupAnswer::NO_SUCH_USER},
        {EBADF, LookupAnswer::NO_SUCH_USER},
        {EPERM, LookupAnswer::NO_SUCH_USER},
        {ERANGE, LookupAnswer::GROW},
        {EIO, LookupAnswer::FAILED},
        {EMFILE, LookupAnswer::FAILED},
        {ENFILE, LookupAnswer::FAILED},
        {ENOMEM, LookupAnswer::FAILED},
        {EINTR, LookupAnswer::FAILED},
    }};
    for (const auto& [error, answer] : answers) {
        EXPECT_EQ(lookup_answer(error), answer) << error;
    }
    const std::array<std::pair<int, StatusCode>, 4> failures = {{
        {ENOMEM, StatusCode::RESOURCE_EXHAUSTED},
        {EMFILE, StatusCode::RESOURCE_EXHAUSTED},
        {ENFILE, StatusCode::RESOURCE_EXHAUSTED},
        {EIO, StatusCode::IO_ERROR},
    }};
    for (const auto& [error, code] : failures) {
        EXPECT_EQ(lookup_failure(error).code(), code) << error;
    }
}

// A user database for the tests of the lookup (M1 of the review of #207):
// it answers `answers` in turn, then the entry of `uid`, or no entry when
// `none`; and keeps the buffer sizes it is given.
struct FakeDatabase {
    std::vector<int> answers;
    long size = -1;
    bool none = false;
    std::uint32_t uid = FAKE_UID;
    std::vector<std::size_t> sizes;
    std::size_t next = 0;

    static constexpr std::uint32_t FAKE_UID = 1234;
};

// The calls of `fake`.
[[nodiscard]] UserDatabase database_of(FakeDatabase& fake) {
    return UserDatabase{
        .get_by_name =
            [&fake](const char* /*name*/, passwd* entry, char* /*buffer*/,
                    std::size_t buffer_size, passwd** found) {
                fake.sizes.push_back(buffer_size);
                if (fake.next < fake.answers.size()) {
                    return fake.answers.at(fake.next++);
                }
                if (fake.none) {
                    *found = nullptr;
                    return 0;
                }
                entry->pw_uid = fake.uid;
                *found = entry;
                return 0;
            },
        .buffer_size = [&fake] { return fake.size; }};
}

// Without a size from the C library the buffer is 16 KiB; a size is used,
// up to 1 MiB.
TEST(UidLookup, TheFirstBuffer) {
    constexpr long GIVEN = 4096;
    constexpr long HUGE_SIZE = 4L * 1024 * 1024;
    for (const auto& [size, first] :
         std::array<std::pair<long, std::size_t>, 4>{
             {{-1, DEFAULT_BUFFER_BYTES},
              {0, DEFAULT_BUFFER_BYTES},
              {GIVEN, std::size_t{GIVEN}},
              {HUGE_SIZE, MAX_BUFFER_BYTES}}}) {
        FakeDatabase fake;
        fake.size = size;
        const Result<std::optional<std::uint32_t>> uid =
            look_up_uid(database_of(fake), "scada-cmd");
        ASSERT_TRUE(uid.ok());
        EXPECT_EQ(uid.value(),
                  std::optional<std::uint32_t>(FakeDatabase::FAKE_UID));
        EXPECT_EQ(fake.sizes, std::vector<std::size_t>{first}) << size;
    }
}

// ERANGE doubles the buffer and asks again.
TEST(UidLookup, ERangeGrowsTheBuffer) {
    FakeDatabase fake;
    fake.answers = {ERANGE, ERANGE};
    const Result<std::optional<std::uint32_t>> uid =
        look_up_uid(database_of(fake), "scada-cmd");
    ASSERT_TRUE(uid.ok());
    EXPECT_EQ(uid.value(),
              std::optional<std::uint32_t>(FakeDatabase::FAKE_UID));
    EXPECT_EQ(fake.sizes, (std::vector<std::size_t>{DEFAULT_BUFFER_BYTES,
                                                    2 * DEFAULT_BUFFER_BYTES,
                                                    4 * DEFAULT_BUFFER_BYTES}));
}

// The buffer never passes 1 MiB, from a size that is no power of two too;
// an entry that does not fit 1 MiB fails the lookup.
TEST(UidLookup, TheBufferStopsAt1MiB) {
    constexpr long ODD_SIZE = 1000;
    constexpr std::size_t ENOUGH = 64;
    FakeDatabase fake;
    fake.size = ODD_SIZE;
    fake.answers.assign(ENOUGH, ERANGE);
    const Result<std::optional<std::uint32_t>> uid =
        look_up_uid(database_of(fake), "scada-cmd");
    ASSERT_FALSE(uid.ok());
    EXPECT_EQ(uid.status().code(), StatusCode::RESOURCE_EXHAUSTED);
    ASSERT_FALSE(fake.sizes.empty());
    EXPECT_EQ(fake.sizes.back(), MAX_BUFFER_BYTES);
    EXPECT_EQ(std::ranges::count(fake.sizes, MAX_BUFFER_BYTES), 1);
    EXPECT_LE(std::ranges::max(fake.sizes), MAX_BUFFER_BYTES);
    // 1,000 bytes doubled ten times, then the cap.
    EXPECT_EQ(fake.sizes.size(), 12U);
}

// EIO, EMFILE, ENFILE and ENOMEM fail the lookup.
TEST(UidLookup, TheErrorsThatFailTheLookup) {
    for (const auto& [error, code] : std::array<std::pair<int, StatusCode>, 4>{
             {{EIO, StatusCode::IO_ERROR},
              {EMFILE, StatusCode::RESOURCE_EXHAUSTED},
              {ENFILE, StatusCode::RESOURCE_EXHAUSTED},
              {ENOMEM, StatusCode::RESOURCE_EXHAUSTED}}}) {
        FakeDatabase fake;
        fake.answers = {error};
        const Result<std::optional<std::uint32_t>> uid =
            look_up_uid(database_of(fake), "scada-cmd");
        ASSERT_FALSE(uid.ok()) << error;
        EXPECT_EQ(uid.status().code(), code) << error;
    }
}

// No entry, ENOENT, ESRCH, EBADF and EPERM are no such user (CF-1005).
TEST(UidLookup, TheAnswersOfNoSuchUser) {
    for (const int error : {ENOENT, ESRCH, EBADF, EPERM}) {
        FakeDatabase fake;
        fake.answers = {error};
        const Result<std::optional<std::uint32_t>> uid =
            look_up_uid(database_of(fake), "scada-cmd");
        ASSERT_TRUE(uid.ok()) << error;
        EXPECT_FALSE(uid.value().has_value()) << error;
    }
    FakeDatabase none;
    none.none = true;
    const Result<std::optional<std::uint32_t>> uid =
        look_up_uid(database_of(none), "scada-cmd");
    ASSERT_TRUE(uid.ok());
    EXPECT_FALSE(uid.value().has_value());
}

// The users of `unit_users`, through `look_up_uid`, but for `user`, whose
// lookup answers `error`.
class AnsweringLookup final : public UidLookup {
public:
    AnsweringLookup(std::string user, int error)
        : user_(std::move(user)), error_(error) {}

    [[nodiscard]] Result<std::optional<std::uint32_t>> uid_of(
        std::string_view user) const override {
        const auto users = unit_users();
        FakeDatabase fake;
        if (user == user_) {
            fake.answers = {error_};
        } else if (const auto found = users.find(user); found != users.end()) {
            fake.uid = found->second;
        } else {
            fake.none = true;
        }
        return look_up_uid(database_of(fake), user);
    }

private:
    std::string user_;
    int error_;
};

// Through validation: EIO fails it; ENOENT is CF-1005.
TEST(UidLookup, ThroughValidation) {
    const AnsweringLookup failing("scada-hist", EIO);
    const Result<Validation> failed =
        validated_with({}, Users::on_unit(failing));
    ASSERT_FALSE(failed.ok());
    EXPECT_EQ(failed.status().code(), StatusCode::IO_ERROR);
    const AnsweringLookup missing("scada-hist", ENOENT);
    const Result<Validation> refused =
        validated_with({}, Users::on_unit(missing));
    ASSERT_TRUE(refused.ok());
    EXPECT_EQ(error_lines(refused.value()),
              Lines{"system.yaml:1:1: error CF-1005: process hist: the user "
                    "scada-hist does not exist"});
}

// The users of this machine: root is uid 0 on every Linux system, and a
// name outside the grammar of user names is no user.
TEST(UidLookup, TheUsersOfThisMachine) {
    const SystemUidLookup lookup;
    const Result<std::optional<std::uint32_t>> root = lookup.uid_of("root");
    ASSERT_TRUE(root.ok());
    EXPECT_EQ(root.value(), std::optional<std::uint32_t>(0));
    const Result<std::optional<std::uint32_t>> none =
        lookup.uid_of("scada-no-such-user-0");
    ASSERT_TRUE(none.ok());
    EXPECT_FALSE(none.value().has_value());
}

}  // namespace
}  // namespace scada::conf
