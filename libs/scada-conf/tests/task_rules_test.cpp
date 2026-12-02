// Stage 5: the control tasks (configuration schemas contract 9.1 and 10.9;
// decision D-125; slice 7e-2 of #100).

#include "expand_cases.h"

#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/validate.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

// NOLINTBEGIN(bugprone-suspicious-missing-comma): long messages

// The errors of the tree of `files`.
Lines errors_of(const Files& files) {
    Lines found;
    for (const std::string& line : expand(files)) {
        if (line.find(": error ") != std::string::npos) {
            found.push_back(line);
        }
    }
    return found;
}

std::string program(std::string_view name, std::string_view more = {}) {
    return "program: " + std::string(name) + "\n" + std::string(more) +
           "blocks: []\n";
}

// CF-901 and CF-902: each program is in exactly one task, and a program's
// own `task` agrees with it.
TEST(TaskRules, ProgramsAndTheirTasks) {
    EXPECT_EQ(errors_of({{"control/tasks.yaml",
                          "tasks:\n"
                          "  fast: { period: 10ms, programs: [a, b] }\n"
                          "  normal: { period: 100ms, programs: [b, c] }\n"},
                         {"control/a.yaml", program("a", "task: fast\n")},
                         {"control/b.yaml", program("b")},
                         {"control/c.yaml", program("c", "task: fast\n")},
                         {"control/d.yaml", program("d")}}),
              (Lines{"control/b.yaml:1:10: error CF-901: program \"b\" must be "
                     "in exactly one task",
                     "control/c.yaml:2:7: error CF-902: program \"c\": task "
                     "\"fast\" disagrees with tasks.yaml (\"normal\")",
                     "control/d.yaml:1:10: error CF-901: program \"d\" must be "
                     "in exactly one task"}));
}

// A program named twice in one task's list is CF-303, a program name used
// twice, and is in one task for CF-901 (the review of #189).
TEST(TaskRules, AProgramListedTwiceInOneTask) {
    EXPECT_EQ(errors_of({{"control/tasks.yaml",
                          "tasks:\n"
                          "  fast: { period: 10ms, programs: [a, a] }\n"},
                         {"control/a.yaml", program("a")}}),
              Lines{"control/tasks.yaml:2:39: error CF-303: program \"a\" is "
                    "defined twice; first at control/tasks.yaml:2"});
}

// Without control/tasks.yaml no task lists a program.
TEST(TaskRules, TheDefaultTasksListNoProgram) {
    EXPECT_EQ(errors_of({{"control/a.yaml", program("a")}}),
              Lines{"control/a.yaml:1:10: error CF-901: program \"a\" must be "
                    "in exactly one task"});
}

// CF-906: a task's priority, given or the default 50, is below the I/O
// scan's (default 95).
TEST(TaskRules, PrioritiesBelowTheScan) {
    EXPECT_EQ(errors_of({{"control/tasks.yaml",
                          "tasks:\n"
                          "  fast: { period: 10ms, priority: 90 }\n"
                          "  normal: { period: 100ms }\n"}}),
              Lines{});
    EXPECT_EQ(errors_of({{"system.yaml", std::string(SYSTEM) +
                                             "realtime: { io_priority: 50 }\n"},
                         {"control/tasks.yaml",
                          "tasks:\n"
                          "  fast: { period: 10ms, priority: 49 }\n"
                          "  normal: { period: 100ms }\n"
                          "  slow: { period: 1s, priority: 60 }\n"}}),
              (Lines{"control/tasks.yaml:3:3: error CF-906: task \"normal\": "
                     "priority 50 must be below 50",
                     "control/tasks.yaml:4:33: error CF-906: task \"slow\": "
                     "priority 60 must be below 50"}));
    EXPECT_EQ(
        errors_of({{"system.yaml",
                    std::string(SYSTEM) + "realtime: { io_priority: 50 }\n"}}),
        (Lines{"system.yaml:3:26: error CF-906: task \"fast\": priority "
               "50 must be below 50",
               "system.yaml:3:26: error CF-906: task \"normal\": priority "
               "50 must be below 50",
               "system.yaml:3:26: error CF-906: task \"slow\": priority "
               "50 must be below 50"}));
}

// A Modbus meter whose `flow` is polled every 1 s (normal) and `fast_flow`
// every 200 ms, an `io` input, and the tasks: `fast` is rt_required.
constexpr std::string_view METER =
    "template: meter_a\nprotocol: modbus\npoints:\n"
    "  - { name: flow, address: { table: holding, register: 1, type: uint16 "
    "} }\n"
    "  - { name: fast_flow, poll_group: fast, address: { table: holding, "
    "register: 2, type: uint16 } }\n"
    "  - { name: run, address: { table: coil, register: 3 } }\n"
    "  - { name: cmd, access: wo, storage: volatile, address: { table: "
    "holding, register: 4, type: uint16 } }\n";
constexpr std::string_view IO_TEMPLATE =
    "template: io_a\nprotocol: io\npoints:\n"
    "  - { name: button, address: { line: 3, direction: input } }\n";
constexpr std::string_view TASKS =
    "tasks:\n"
    "  fast: { period: 10ms, rt_required: true, programs: [p_fast] }\n"
    "  normal: { period: 100ms, programs: [p_normal] }\n"
    "  slow: { period: 1s, programs: [p_slow] }\n";

// The tree of the meter at ps1.m1, the input at ps1.io, the tasks, the
// three programs (given or empty) and `files`.
Files inputs_tree(Files files) {
    files.try_emplace("templates/meter_a.yaml", std::string(METER));
    files.try_emplace("templates/io_a.yaml", std::string(IO_TEMPLATE));
    files.try_emplace("drivers/modbus/line1.yaml", one_device());
    files.try_emplace(
        "drivers/io/local.yaml",
        "channel: { name: local, backend: gpio, chip: gpiochip0 }\n"
        "devices:\n  - { name: ps1.io, template: io_a }\n");
    files.try_emplace("control/tasks.yaml", std::string(TASKS));
    for (const std::string_view name : {"p_fast", "p_normal", "p_slow"}) {
        files.try_emplace("control/" + std::string(name) + ".yaml",
                          program(name));
    }
    return files;
}

constexpr std::uint16_t CW_SLOWER_INPUT = 903;

// The CW-903 warnings of the tree, which has no error.
Lines warnings_of(const Files& files) {
    const Result<Validation> validation = validated(inputs_tree(files));
    EXPECT_TRUE(validation.ok());
    if (!validation.ok()) {
        return {"not validated"};
    }
    for (const Diagnostic& error : validation.value().report.errors) {
        ADD_FAILURE() << format(error);
    }
    Lines found;
    for (const Diagnostic& warning : validation.value().report.warnings) {
        if (warning.code == CW_SLOWER_INPUT) {
            found.push_back(format(warning));
        }
    }
    return found;
}

std::string tags(std::string_view lines) {
    return "tags:\n" + std::string(lines);
}

// A program of one block reading `inputs` and writing `out`.
std::string block_program(std::string_view name, std::string_view inputs,
                          std::string_view out = "{}") {
    return "program: " + std::string(name) +
           "\nblocks:\n  - { id: b1, type: move, in: " + std::string(inputs) +
           ", out: " + std::string(out) + " }\n";
}

// CW-903: the slowest input of each program and interlock, against its
// task's period; a virtual tag gives none (the lead's ruling R1 on #189). A
// tag of a tag file, a write-only point and an `io` line have no poll
// period.
TEST(TaskRules, InputsPolledMoreSlowlyThanTheTask) {
    EXPECT_EQ(
        warnings_of(
            {{"tags/site.yaml",
              tags("  - { name: v.a, type: virtual, expr: \"ps1.m1.flow + "
                   "ps1.m1.fast_flow\" }\n")},
             {"outputs/ps1.yaml",
              "interlocks:\n"
              "  - { name: il.a, condition: \"ps1.m1.flow + ps1.m1.fast_flow > "
              "1\", message: m }\n"
              "  - { name: il.b, task: slow, condition: \"ps1.m1.flow > 1\", "
              "message: m }\n"
              "  - { name: il.c, condition: \"ps1.m1.fast_flow > 1\", message: "
              "m }\n"
              "  - { name: il.d, condition: \"sum(\\\"ps1.m1.*flow\\\") > "
              "1\", message: m }\n"
              "  - { name: il.e, condition: \"ps1.m1.cmd > 1\", message: m }\n"
              "  - { name: il.f, condition: \"v.a > 1\", message: m }\n"},
             {"control/p_slow.yaml",
              block_program("p_slow", "{ x: ps1.m1.fast_flow }")},
             // An io line is read every scan cycle: no poll period.
             {"control/p_fast.yaml",
              block_program("p_fast", "{ x: ps1.io.button }")},
             {"control/p_normal.yaml",
              block_program("p_normal",
                            "{ x: { tag: ps1.m1.flow, max_age: 2s }, y: "
                            "b1.q, z: 3 }")}}),
        (Lines{"control/p_normal.yaml:3:43: warning CW-903: task \"normal\" "
               "runs every 100ms but reads \"ps1.m1.flow\", polled every 1s",
               "outputs/ps1.yaml:2:30: warning CW-903: task \"normal\" runs "
               "every 100ms but reads \"ps1.m1.flow\", polled every 1s",
               "outputs/ps1.yaml:4:30: warning CW-903: task \"normal\" runs "
               "every 100ms but reads \"ps1.m1.fast_flow\", polled every "
               "200ms",
               "outputs/ps1.yaml:5:30: warning CW-903: task \"normal\" runs "
               "every 100ms but reads \"ps1.m1.flow\", polled every 1s"}));
}

// CF-904 (ruling T2): an rt_required task reads no tag a protocol driver
// owns, directly or through virtual tags of any task; `io` points, tags of
// tag files and interlocks are allowed.
TEST(TaskRules, AnRtRequiredTaskReadsNoDriverTag) {
    EXPECT_EQ(
        errors_of(inputs_tree(
            {{"tags/site.yaml",
              tags("  - { name: v.io, type: virtual, task: fast, expr: "
                   "\"ps1.io.button\" }\n"
                   "  - { name: v.m, type: virtual, task: fast, expr: "
                   "\"ps1.m1.run\" }\n"
                   "  - { name: v.slow, type: virtual, task: slow, expr: "
                   "\"ps1.m1.flow + 1\" }\n"
                   "  - { name: v.mid, type: virtual, task: slow, expr: "
                   "\"v.slow * 2\" }\n"
                   "  - { name: v.through, type: virtual, task: fast, expr: "
                   "\"v.mid > 3\" }\n"
                   "  - { name: v.dev, type: virtual, task: fast, expr: "
                   "\"sys.dev.ps1.m1.state\" }\n"
                   "  - { name: w.x, type: internal, value_type: int64 }\n"
                   "  - { name: v.own, type: virtual, task: fast, expr: "
                   "\"w.x + 1\" }\n"
                   "  - { name: v.pat, type: virtual, task: fast, expr: "
                   "\"sum(\\\"v.sl*\\\") > 1\" }\n"
                   "  - { name: b1.v, type: virtual, task: slow, expr: "
                   "\"ps1.m1.flow * 3\" }\n"
                   "  - { name: v.il, type: virtual, task: fast, expr: "
                   "\"il.c\" }\n")},
             {"outputs/ps1.yaml",
              "interlocks:\n"
              "  - { name: il.a, task: fast, condition: \"v.io AND "
              "ps1.m1.run\", message: m }\n"
              "  - { name: il.b, task: fast, condition: \"v.io\", message: m "
              "}\n"
              // An interlock is allowed: what its condition reads is not
              // followed (ruling T2).
              "  - { name: il.c, task: slow, condition: \"ps1.m1.flow > 1\", "
              "message: m }\n"},
             {"control/p_fast.yaml",
              block_program("p_fast", "{ x: ps1.m1.fast_flow, y: il.b }")},
             // A program reads a virtual tag; `b1.v` is the pin of block b1,
             // not the tag.
             {"control/p_fast2.yaml", block_program("p_fast2", "{ x: v.mid }")},
             {"control/p_fast3.yaml", block_program("p_fast3", "{ y: b1.v }")},
             {"control/tasks.yaml",
              "tasks:\n"
              "  fast: { period: 10ms, rt_required: true, programs: [p_fast, "
              "p_fast2, p_fast3] }\n"
              "  normal: { period: 100ms, programs: [p_normal] }\n"
              "  slow: { period: 1s, programs: [p_slow] }\n"}})),
        (Lines{"control/p_fast.yaml:3:36: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.fast_flow\" from drv-modbus",
               "control/p_fast2.yaml:3:36: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.flow\" from drv-modbus",
               "outputs/ps1.yaml:2:42: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.run\" from drv-modbus",
               "tags/site.yaml:3:51: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.run\" from drv-modbus",
               "tags/site.yaml:6:57: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.flow\" from drv-modbus",
               "tags/site.yaml:7:53: error CF-904: task \"fast\" is "
               "rt_required and reads \"sys.dev.ps1.m1.state\" from "
               "drv-modbus",
               "tags/site.yaml:10:53: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.flow\" from drv-modbus"}));
}

// What CF-904 names and follows (the review of #189): a channel's system
// tag; a tag read as `.quality` or `.age`; the first driver-owned input, not
// the last; through virtual tags, the first in the order they are defined,
// whatever order they are read in; and nothing through a cycle, which is
// CF-525's.
TEST(TaskRules, WhatCf904NamesAndFollows) {
    EXPECT_EQ(
        errors_of(inputs_tree(
            {{"tags/site.yaml",
              tags("  - { name: v.drv, type: virtual, task: fast, expr: "
                   "\"sys.drv.line1.state > 0\" }\n"
                   "  - { name: v.q, type: virtual, task: fast, expr: "
                   "\"ps1.m1.run.quality\" }\n"
                   "  - { name: v.age, type: virtual, task: fast, expr: "
                   "\"ps1.m1.flow.age\" }\n"
                   "  - { name: v.first, type: virtual, task: fast, expr: "
                   "\"ps1.m1.fast_flow + ps1.m1.flow\" }\n"
                   "  - { name: v.l1, type: virtual, task: slow, expr: "
                   "\"ps1.m1.flow + 1\" }\n"
                   "  - { name: v.l2, type: virtual, task: slow, expr: "
                   "\"ps1.m1.fast_flow + 1\" }\n"
                   "  - { name: v.order, type: virtual, task: fast, expr: "
                   "\"v.l2 + v.l1\" }\n"
                   "  - { name: v.x, type: virtual, task: slow, expr: \"v.y + "
                   "ps1.m1.flow\" }\n"
                   "  - { name: v.y, type: virtual, task: slow, expr: \"v.x + "
                   "1\" }\n"
                   "  - { name: v.cyc, type: virtual, task: fast, expr: \"v.x "
                   "+ 1\" }\n")}})),
        (Lines{"tags/site.yaml:2:53: error CF-904: task \"fast\" is "
               "rt_required and reads \"sys.drv.line1.state\" from drv-modbus",
               "tags/site.yaml:3:51: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.run\" from drv-modbus",
               "tags/site.yaml:4:53: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.flow\" from drv-modbus",
               "tags/site.yaml:5:55: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.fast_flow\" from drv-modbus",
               "tags/site.yaml:8:55: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.flow\" from drv-modbus",
               "tags/site.yaml:9:13: error CF-525: virtual tags form a cycle: "
               "v.x, v.y"}));
}

// N2 of the delta check of #189. A pattern reaches what the first virtual
// tag it matches reaches, in name order (`v.a` before `v.b`, though `v.b`
// is defined first), not the last; `v.0` reaches none. An interlock
// reaches nothing for what reads it (`il.b`). A tag that reads itself (CF-525)
// is not followed, though it reads a driver tag of its own, by a virtual tag or
// an interlock; nor is a pattern in a cycle (`c.?`, which `c.a` reads), though
// `c.b` matches it.
TEST(TaskRules, APatternAndATagThatReadsItself) {
    EXPECT_EQ(
        errors_of(inputs_tree(
            {{"tags/site.yaml",
              tags("  - { name: v.0, type: virtual, task: slow, expr: "
                   "\"1\" }\n"
                   "  - { name: v.b, type: virtual, task: slow, expr: "
                   "\"ps1.m1.flow + 1\" }\n"
                   "  - { name: v.a, type: virtual, task: slow, expr: "
                   "\"ps1.m1.fast_flow + 1\" }\n"
                   "  - { name: w.pat, type: virtual, task: fast, expr: "
                   "\"sum(\\\"v.?\\\")\" }\n"
                   "  - { name: w.self, type: virtual, task: slow, expr: "
                   "\"w.self + ps1.m1.flow\" }\n"
                   "  - { name: w.reader, type: virtual, task: fast, expr: "
                   "\"w.self + 1\" }\n"
                   "  - { name: w.loop, type: virtual, task: fast, expr: "
                   "\"w.loop + v.b\" }\n"
                   "  - { name: c.a, type: virtual, task: slow, expr: "
                   "\"sum(\\\"c.?\\\")\" }\n"
                   "  - { name: c.b, type: virtual, task: slow, expr: "
                   "\"ps1.m1.fast_flow + 1\" }\n"
                   "  - { name: w.cyc, type: virtual, task: fast, expr: "
                   "\"sum(\\\"c.?\\\")\" }\n")},
             {"outputs/ps1.yaml",
              "interlocks:\n"
              "  - { name: il.self, task: fast, condition: \"w.self > 1\", "
              "message: m }\n"
              "  - { name: il.a, task: slow, condition: \"ps1.m1.flow > 1\", "
              "message: m }\n"
              "  - { name: il.b, task: fast, condition: \"il.a\", message: m "
              "}\n"}})),
        (Lines{"tags/site.yaml:5:53: error CF-904: task \"fast\" is "
               "rt_required and reads \"ps1.m1.fast_flow\" from drv-modbus",
               "tags/site.yaml:6:13: error CF-525: virtual tags form a cycle: "
               "w.self",
               "tags/site.yaml:8:13: error CF-525: virtual tags form a cycle: "
               "w.loop",
               "tags/site.yaml:9:13: error CF-525: virtual tags form a cycle: "
               "c.a"}));
}

// Past the pattern budget (CF-113) the inputs are not whole: no CW-903 and
// no CF-904 is told from them (the review of #189). The tree of the
// budget's tests: a pattern and a tag of an rt_required task, both reading
// Modbus points.
Files budget_tree() {
    return inputs_tree(
        {{"tags/site.yaml",
          tags("  - { name: v.pat, type: virtual, task: fast, expr: "
               "\"sum(\\\"ps1.m1.*flow\\\")\" }\n"
               "  - { name: v.m, type: virtual, task: fast, expr: "
               "\"ps1.m1.run\" }\n")}});
}

// True if `lines` start with CF-113 and hold no CF-904 or CW-903.
bool only_the_budget(const Lines& lines) {
    return !lines.empty() &&
           lines.front().find("CF-113") != std::string::npos &&
           std::ranges::none_of(lines, [](const std::string& line) {
               return line.find("CF-904") != std::string::npos ||
                      line.find("CW-903") != std::string::npos;
           });
}

// The budget runs out at once, while the expressions are typed.
TEST(TaskRules, NothingPastThePatternBudget) {
    ExpandLimits limits;
    limits.run_time_pattern_work = 1;
    const Expanded expanded = expand_limited(budget_tree(), limits);
    EXPECT_EQ(expanded.error_count, 1U);
    EXPECT_TRUE(only_the_budget(expanded.lines));
}

// The budget runs out in the export of the inputs, after the types: with no
// summary kept, the export walks the pattern again, and one unit short of
// the whole run it stops there.
TEST(TaskRules, NothingPastTheBudgetOfTheExport) {
    ExpandLimits none;
    none.kept_run_time = 0;
    const std::uint64_t whole =
        expand_limited(budget_tree(), none).run_time.pattern_work;
    ExpandLimits short_of = none;
    short_of.run_time_pattern_work = whole - 1;
    EXPECT_TRUE(only_the_budget(expand_limited(budget_tree(), short_of).lines));
}

// CF-905 (ruling T3): an internal tag is written by one task, its own when
// it names one; an `out` to a tag that is not internal is phase 6's.
TEST(TaskRules, AnInternalTagHasOneWritingTask) {
    EXPECT_EQ(
        errors_of(inputs_tree(
            {{"tags/site.yaml",
              tags("  - { name: w.x, type: internal, value_type: int64 }\n"
                   "  - { name: w.y, type: internal, value_type: int64, "
                   "task: slow }\n"
                   "  - { name: w.z, type: internal, value_type: int64 }\n"
                   "  - { name: w.m, type: manual, value_type: int64, area: "
                   "ps1 }\n")},
             {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
             {"control/p_normal.yaml",
              block_program("p_normal", "{}",
                            "{ q: w.x, r: w.y, s: w.z, t: w.m }")},
             {"control/p_slow.yaml",
              block_program("p_slow", "{}", "{ q: w.x, r: w.y, t: w.m }")},
             {"control/p_slow2.yaml",
              "program: p_slow2\ntask: slow\nblocks:\n  - { id: b1, type: "
              "move, in: {}, out: { s: ps1.m1.flow } }\n"}})),
        (Lines{"control/p_normal.yaml:3:53: error CF-905: tag \"w.y\" is "
               "written by \"normal\" and \"slow\"",
               "control/p_slow.yaml:3:45: error CF-905: tag \"w.x\" is "
               "written by \"normal\" and \"slow\"",
               "control/p_slow2.yaml:1:10: error CF-901: program \"p_slow2\" "
               "must be in exactly one task"}));
}

// --- Stage 5 parses each expression of the graph again (D-205) ------------

// One random vertex: a virtual tag or an interlock, its task, its text, and
// what the model says of it.
struct Vertex {
    std::string name;
    bool is_virtual = true;
    bool is_bool = false;
    std::string task;
    std::string expr;
    // Its first driver-owned input in the expression's order, and the
    // virtual tags it reads.
    std::string own_driver_tag;
    std::vector<std::size_t> reads;
    // Its slowest direct input and that input's poll text.
    std::string slowest;
    std::string slowest_poll;
};

// A random tree of virtual tags and interlocks over the meter's points
// (fixed seed): numeric and bool virtual tags, each reading points, `w.x`,
// literals and earlier virtual tags, then interlocks reading them.
class RandomGraph {
public:
    explicit RandomGraph(std::uint32_t seed) : random_(seed) {}

    void make(std::size_t virtuals, std::size_t interlocks) {
        for (std::size_t i = 0; i < virtuals; ++i) {
            Vertex vertex;
            vertex.name = numbered("v.t", i);
            vertex.task = pick(2) == 0 ? "fast" : "slow";
            vertex.is_bool = pick(2) == 0;
            vertex.expr = vertex.is_bool ? bool_expr(vertex) : numeric(vertex);
            vertices_.push_back(std::move(vertex));
        }
        for (std::size_t i = 0; i < interlocks; ++i) {
            Vertex vertex;
            vertex.name = numbered("il.t", i);
            vertex.is_virtual = false;
            vertex.is_bool = true;
            vertex.task = pick(2) == 0 ? "fast" : "normal";
            vertex.expr = bool_expr(vertex);
            vertices_.push_back(std::move(vertex));
        }
    }

    [[nodiscard]] Files files() const {
        std::string tags_file =
            "tags:\n  - { name: w.x, type: internal, value_type: int64 }\n";
        std::string interlocks = "interlocks:\n";
        for (const Vertex& vertex : vertices_) {
            if (vertex.is_virtual) {
                tags_file +=
                    "  - { name: " + vertex.name +
                    ", type: virtual, task: " + vertex.task +
                    ", value_type: " + (vertex.is_bool ? "bool" : "int64") +
                    ", expr: \"" + vertex.expr + "\" }\n";
            } else {
                interlocks += "  - { name: " + vertex.name +
                              ", task: " + vertex.task + ", condition: \"" +
                              vertex.expr + "\", message: m }\n";
            }
        }
        return {{"tags/site.yaml", tags_file},
                {"outputs/ps1.yaml", interlocks}};
    }

    // What the model expects, without columns, of the tree as it is
    // (`errors`): CF-904 for each vertex of the rt_required task `fast`
    // that reaches a driver-owned tag. Of the tree whose `fast` is not
    // rt_required (warnings, as the tree then has no error): CW-903 for
    // each interlock whose slowest input is polled more slowly than its task
    // runs; a virtual tag gives none (R1 of #189).
    [[nodiscard]] Lines expected(bool errors) const {
        Lines lines;
        std::size_t tag_line = 2;  // after `tags:` and w.x
        std::size_t interlock_line = 1;
        const std::vector<std::string> reaches = reached();
        for (std::size_t index = 0; index < vertices_.size(); ++index) {
            const Vertex& vertex = vertices_[index];
            const std::string place =
                vertex.is_virtual
                    ? "tags/site.yaml:" + std::to_string(++tag_line)
                    : "outputs/ps1.yaml:" + std::to_string(++interlock_line);
            // Every point read is polled more slowly than both tasks of an
            // interlock run (10 ms and 100 ms).
            if (!errors && !vertex.is_virtual && !vertex.slowest.empty()) {
                lines.push_back(place + ": warning CW-903: task \"" +
                                vertex.task + "\" runs every " +
                                (vertex.task == "fast" ? "10ms" : "100ms") +
                                " but reads \"" + vertex.slowest +
                                "\", polled every " + vertex.slowest_poll);
            }
            if (errors && vertex.task == "fast" && !reaches[index].empty()) {
                std::string line = place;
                line +=
                    R"(: error CF-904: task "fast" is rt_required and reads ")";
                line += reaches[index];
                line += "\" from drv-modbus";
                lines.push_back(std::move(line));
            }
        }
        std::ranges::sort(lines);
        return lines;
    }

private:
    static constexpr std::string_view FLOW = "ps1.m1.flow";
    static constexpr std::string_view FAST_FLOW = "ps1.m1.fast_flow";

    static std::string numbered(std::string_view stem, std::size_t index) {
        constexpr std::size_t TEN = 10;
        return std::string(stem) + (index < TEN ? "0" : "") +
               std::to_string(index);
    }

    std::size_t pick(std::size_t count) {
        return std::uniform_int_distribution<std::size_t>(0,
                                                          count - 1)(random_);
    }

    // An earlier virtual tag of the kind asked, if there is one.
    std::optional<std::size_t> earlier(bool is_bool) {
        std::vector<std::size_t> found;
        for (std::size_t i = 0; i < vertices_.size(); ++i) {
            if (vertices_[i].is_virtual && vertices_[i].is_bool == is_bool) {
                found.push_back(i);
            }
        }
        if (found.empty()) {
            return std::nullopt;
        }
        return found[pick(found.size())];
    }

    static void read_point(Vertex& vertex, std::string_view point,
                           std::string_view poll, unsigned poll_ms,
                           unsigned& slowest_ms) {
        if (vertex.own_driver_tag.empty()) {
            vertex.own_driver_tag = point;
        }
        if (poll_ms > slowest_ms) {
            slowest_ms = poll_ms;
            vertex.slowest = point;
            vertex.slowest_poll = poll;
        }
    }

    std::string numeric_term(Vertex& vertex, unsigned& slowest_ms) {
        constexpr std::size_t KINDS = 5;
        constexpr unsigned FLOW_MS = 1000;
        constexpr unsigned FAST_FLOW_MS = 200;
        constexpr std::size_t LITERALS = 100;
        switch (pick(KINDS)) {
            case 0:
                read_point(vertex, FLOW, "1s", FLOW_MS, slowest_ms);
                return std::string(FLOW);
            case 1:
                read_point(vertex, FAST_FLOW, "200ms", FAST_FLOW_MS,
                           slowest_ms);
                return std::string(FAST_FLOW);
            case 2:
                return "w.x";
            case 3:
                if (const std::optional<std::size_t> tag = earlier(false)) {
                    vertex.reads.push_back(*tag);
                    return vertices_[*tag].name;
                }
                [[fallthrough]];
            default:
                return std::to_string(pick(LITERALS));
        }
    }

    std::string numeric_with(Vertex& vertex, unsigned& slowest_ms) {
        constexpr std::size_t MOST_TERMS = 4;
        std::string text = numeric_term(vertex, slowest_ms);
        const std::size_t more = pick(MOST_TERMS);
        for (std::size_t i = 0; i < more; ++i) {
            text += (pick(2) == 0 ? " + " : " * ") +
                    numeric_term(vertex, slowest_ms);
        }
        return text;
    }

    std::string numeric(Vertex& vertex) {
        unsigned slowest_ms = 0;
        return numeric_with(vertex, slowest_ms);
    }

    std::string bool_expr(Vertex& vertex) {
        constexpr std::size_t LIMITS = 50;
        unsigned slowest_ms = 0;
        std::string text = "(" + numeric_with(vertex, slowest_ms) + ") > " +
                           std::to_string(pick(LIMITS));
        if (pick(2) == 0) {
            if (const std::optional<std::size_t> tag = earlier(true)) {
                vertex.reads.push_back(*tag);
                text += " AND " + vertices_[*tag].name;
            }
        }
        if (pick(2) == 0) {
            text += " OR ps1.io.button";  // io: no driver, no poll period
        }
        return text;
    }

    // Ruling T2: each vertex's own first driver-owned input, else what the
    // first virtual tag it reads, in the order they are defined, reaches. A
    // vertex reads only earlier ones, so one pass in order finds them all.
    [[nodiscard]] std::vector<std::string> reached() const {
        std::vector<std::string> found(vertices_.size());
        for (std::size_t index = 0; index < vertices_.size(); ++index) {
            const Vertex& vertex = vertices_[index];
            found[index] = vertex.own_driver_tag;
            std::vector<std::size_t> reads = vertex.reads;
            std::ranges::sort(reads);
            for (const std::size_t read : reads) {
                if (!found[index].empty()) {
                    break;
                }
                found[index] = found[read];
            }
        }
        return found;
    }

    std::mt19937 random_;
    std::vector<Vertex> vertices_;
};

// The diagnostics of `files` in the inputs tree, without their columns:
// the model does not place within a line.
Lines without_columns(const Files& files) {
    const Result<Validation> validation = validated(inputs_tree(files));
    EXPECT_TRUE(validation.ok());
    if (!validation.ok()) {
        return {"not validated"};
    }
    Lines found;
    const auto add = [&found](const Diagnostic& diagnostic) {
        std::string line = format(diagnostic);
        const std::size_t file_end = line.find(':');
        const std::size_t line_end = line.find(':', file_end + 1);
        const std::size_t column_end = line.find(':', line_end + 1);
        found.push_back(line.erase(line_end, column_end - line_end));
    };
    for (const Diagnostic& error : validation.value().report.errors) {
        add(error);
    }
    for (const Diagnostic& warning : validation.value().report.warnings) {
        add(warning);
    }
    std::ranges::sort(found);
    return found;
}

// Each expression of the graph is parsed for its inputs and again for its
// type and export (D-205). Over a random set with a fixed seed, the CF-904
// and CW-903 of the tree are those of the model, and every derived type
// agrees with the one given (no CF-527), so a second parse that diverged
// from the first would show.
TEST(TaskRules, ExpressionsParsedTwiceAgreeOnARandomGraph) {
    constexpr std::uint32_t SEED = 20261201;
    constexpr std::size_t VIRTUALS = 80;
    constexpr std::size_t INTERLOCKS = 40;
    RandomGraph graph(SEED);
    graph.make(VIRTUALS, INTERLOCKS);
    const Lines errors = graph.expected(true);
    EXPECT_FALSE(errors.empty());
    EXPECT_EQ(without_columns(graph.files()), errors);
    Files not_rt = graph.files();
    not_rt.emplace("control/tasks.yaml",
                   "tasks:\n"
                   "  fast: { period: 10ms, programs: [p_fast] }\n"
                   "  normal: { period: 100ms, programs: [p_normal] }\n"
                   "  slow: { period: 1s, programs: [p_slow] }\n");
    const Lines warnings = graph.expected(false);
    EXPECT_FALSE(warnings.empty());
    EXPECT_EQ(without_columns(not_rt), warnings);
}

// NOLINTEND(bugprone-suspicious-missing-comma)

}  // namespace
}  // namespace scada::conf
