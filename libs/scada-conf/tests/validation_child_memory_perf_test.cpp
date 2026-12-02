// The limits of the validation child (configuration schemas 13.1; the
// review of 102c-5, Q4; decision D-205): the largest trees of 1.3 validated
// by a real child under `validation_child_limits()`, with the child's peak
// data, its CPU time, the wall time and root's own peak recorded, and root's
// and the child's memory counted together against the gate. Not in a
// sanitizer build: a data limit is set. Invented names only.

#include "applies_to_tree.h"
#include "expand_cases.h"
#include "health_patterns_tree.h"
#include "peak_memory.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expression.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tree.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"
#include "scada/test/temp_directory.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"
#include "validation_child_internal.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

fs::path executable() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv("SCADA_CONF_EXECUTABLE");
    return path == nullptr ? fs::path() : fs::path(path);
}

std::size_t devices_from_environment(std::size_t fallback) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* text = std::getenv("SCADA_VALIDATION_DEVICES");
    return text == nullptr ? fallback : std::stoul(text);
}

// The most tags: `devices` devices of one template of 65,536 points (CF-414),
// with max_tags 1,000,000 (4.1).
Files most_tags(std::size_t devices) {
    std::string list;
    for (std::size_t i = 1; i <= devices; ++i) {
        list += "  - { name: ps1.m" + std::to_string(i) +
                ", template: meter_a, unit_id: " + std::to_string(i) + " }\n";
    }
    return {
        {"system.yaml",
         std::string(SYSTEM) + "limits: { max_tags: 1000000 }\n"},
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"templates/meter_a.yaml",
         "template: meter_a\nprotocol: modbus\n"
         "repeat:\n"
         "  - for: { n: \"1..32768\" }\n"
         "    points:\n"
         "      - { name: \"a{n}\", address: { table: holding, "
         "register: \"n - 1\", type: uint16 } }\n"
         "      - { name: \"b{n}\", address: { table: holding, "
         "register: \"n + 32767\", type: uint16 } }\n"},
        {"drivers/modbus/line1.yaml", channel(list)},
    };
}

// The systems reviewer's template of PR 250 (D-114's measure): `points`
// points, each with 36 invalid values and a `high` alarm whose
// `suppress_when` is an expression of about 4,044 bytes.
std::string text_meter(std::size_t points) {
    constexpr int FIRST_VALUE = 1000;
    constexpr int VALUES = 36;
    constexpr std::size_t EXPRESSION_BYTES = 4040;
    std::string values = "[";
    for (int i = 0; i < VALUES; ++i) {
        values += (i == 0 ? "" : ", ") + std::to_string(FIRST_VALUE + i);
    }
    values += "]";
    std::string expression;
    while (expression.size() < EXPRESSION_BYTES) {
        expression +=
            (expression.empty() ? "" : " OR ") + std::string("(1 > 0)");
    }
    return "template: meter_a\nprotocol: modbus\nrepeat:\n"
           "  - for: { n: \"1.." +
           std::to_string(points) +
           "\" }\n"
           "    points:\n"
           "      - { name: \"a{n}\", invalid_values: " +
           values +
           ", address: { table: holding, register: \"n - 1\", type: "
           "uint16 }, alarms: [ { type: high, limit: 5, suppress_when: \"" +
           expression + "\", priority: high, area: ps1 } ] }\n";
}

// The most text: one device of text_meter(`points`).
Files most_text(std::size_t points) {
    return {
        {"system.yaml",
         std::string(SYSTEM) + "limits: { max_tags: 1000000 }\n"},
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"templates/meter_a.yaml", text_meter(points)},
        {"drivers/modbus/line1.yaml",
         channel("  - { name: ps1.m1, template: meter_a, unit_id: 1 }\n")},
    };
}

void write_file(const fs::path& full, std::string_view content) {
    fs::create_directories(full.parent_path());
    std::ofstream(full, std::ios::binary) << content;
}

void write_tree(const fs::path& root, const Files& files) {
    for (const auto& [path, content] : files) {
        write_file(root / path, content);
    }
}

// Files of virtual tags, each just under MAX_FILE_BYTES, of expressions
// just under MAX_EXPRESSION_BYTES, until `staging` holds just under
// MAX_TREE_BYTES (1.3): the most text a tree carries. Written one file at
// a time, so that root's peak does not hold the tree.
void write_virtual_text(const fs::path& staging) {
    constexpr std::string_view TERM = " OR (1 > 0)";
    std::string expression = "(1 > 0)";
    while (expression.size() + TERM.size() <= MAX_EXPRESSION_BYTES) {
        expression += TERM;
    }
    std::uintmax_t used = 0;
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(staging)) {
        if (entry.is_regular_file()) {
            used += entry.file_size();
        }
    }
    constexpr std::string_view HEAD = "tags:\n";
    for (std::size_t file = 0; used + HEAD.size() < MAX_TREE_BYTES; ++file) {
        const std::uintmax_t room =
            std::min<std::uintmax_t>(MAX_FILE_BYTES, MAX_TREE_BYTES - used);
        std::string text(HEAD);
        for (std::size_t tag = 0;; ++tag) {
            const std::string line = "  - { name: v" + std::to_string(file) +
                                     ".t" + std::to_string(tag) +
                                     ", type: virtual, expr: \"" + expression +
                                     "\" }\n";
            if (text.size() + line.size() > room) {
                break;
            }
            text += line;
        }
        if (text.size() == HEAD.size()) {
            break;
        }
        write_file(staging / "tags" / ("v" + std::to_string(file) + ".yaml"),
                   text);
        used += text.size();
    }
}

struct Measured {
    bool accepted = false;
    std::string first_error;
    std::chrono::milliseconds wall{0};
    std::chrono::microseconds child_cpu{0};
    std::int64_t child_peak_kib = -1;
    std::int64_t root_peak_kib = -1;
};

// Writes a tree into the staging directory it is given.
using TreeWriter = std::function<void(const fs::path&)>;

// Runs the child on the tree `write` writes, with `limits`, as root's side
// runs it.
Measured measure(const TreeWriter& write,
                 const confchild::ChildLimits& limits) {
    Measured out;
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-conf-validation-perf-");
    if (!temp) {
        ADD_FAILURE() << "no temporary directory";
        return out;
    }
    const fs::path base = temp->path();
    fs::permissions(base, fs::perms::owner_all | fs::perms::group_read |
                              fs::perms::group_exec | fs::perms::others_read |
                              fs::perms::others_exec);
    fs::create_directories(base / "bin");
    fs::copy_file(executable(), base / "bin" / "scada-conf");
    write(base / "staging");
    const fs::path version = base / "1.tmp";
    fs::create_directory(version);
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd out_dir(::open(version.c_str(), FLAGS));
    const Result<std::string> lock_file = confchild::test_build_lock_file();
    EXPECT_TRUE(lock_file.ok());
    Result<confchild::HostLock> lock = confchild::take_host_lock(
        lock_file.value(), confchild::DEFAULT_LOCK_WAIT);
    EXPECT_TRUE(lock.ok());
    const FixedUidLookup lookup(unit_users());
    const NobodyDirectory directory;
    ChildValidationSetup setup;
    setup.executable = base / "bin" / "scada-conf";
    setup.staging = base / "staging";
    setup.out_dir = out_dir.get();
    setup.users = &lookup;
    setup.held_lock = &lock.value();
    setup.check_users = &directory;
    setup.allow_test_build = true;
    setup.limits = limits;
    const auto start = std::chrono::steady_clock::now();
    const Result<ChildValidation> result = validate_in_child_with(
        setup, [&out](const confchild::ChildSpec& spec,
                      const confchild::ChildTarget& target) {
            Result<confchild::ChildOutcome> outcome =
                confchild::run_child(spec, target);
            if (outcome.ok()) {
                out.child_cpu = outcome.value().cpu_time;
            }
            return outcome;
        });
    out.wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    rusage children{};
    ::getrusage(RUSAGE_CHILDREN, &children);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): glibc declares the field in a union of the C ABI
    out.child_peak_kib = children.ru_maxrss;
    out.root_peak_kib = peak_kib();
    EXPECT_TRUE(result.ok()) << result.status().message();
    if (result.ok()) {
        out.accepted = result.value().accepted;
        if (!result.value().report.errors.empty()) {
            out.first_error = result.value().report.errors.front().message;
        }
    }
    return out;
}

Measured measure(const Files& files, const confchild::ChildLimits& limits) {
    return measure(
        [&files](const fs::path& staging) { write_tree(staging, files); },
        limits);
}

// A data limit in MiB for a measurement by hand; the build's otherwise.
confchild::ChildLimits limits_from_environment() {
    confchild::ChildLimits limits = validation_child_limits();
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* text = std::getenv("SCADA_VALIDATION_DATA_MIB");
    if (text != nullptr) {
        constexpr unsigned MIB_SHIFT = 20;
        limits.data_bytes = std::uint64_t{std::stoul(text)} << MIB_SHIFT;
    }
    return limits;
}

// The largest tree of this shape that validates: a sixth device passes the
// 4,000,000 nodes of the expanded tree (1.3).
constexpr std::size_t MOST_DEVICES = 5;

constexpr std::int64_t US_PER_MS = 1000;

void record(const Measured& got, std::size_t devices) {
    ::testing::Test::RecordProperty("devices", std::to_string(devices));
    ::testing::Test::RecordProperty("wall_ms",
                                    std::to_string(got.wall.count()));
    ::testing::Test::RecordProperty(
        "child_cpu_ms", std::to_string(got.child_cpu.count() / US_PER_MS));
    ::testing::Test::RecordProperty("child_peak_rss_kib",
                                    std::to_string(got.child_peak_kib));
    ::testing::Test::RecordProperty("root_peak_rss_kib",
                                    std::to_string(got.root_peak_kib));
    std::cout << "devices " << devices << " accepted " << got.accepted
              << " wall_ms " << got.wall.count() << " child_cpu_ms "
              << got.child_cpu.count() / US_PER_MS << " child_peak_rss_kib "
              << got.child_peak_kib << " root_peak_rss_kib "
              << got.root_peak_kib << " error " << got.first_error << '\n';
}

// The gate (Q4): root's and the child's peaks together, x86-64's 738 MiB
// and room; CPU and wall clock within half and a quarter of the limits,
// the margins D-205 proposes.
constexpr std::int64_t MAX_TOGETHER_KIB = std::int64_t{1024} * 1024;

TEST(ValidationChildMostTags, IsAccepted) {
    const std::size_t devices = devices_from_environment(MOST_DEVICES);
    const confchild::ChildLimits limits = limits_from_environment();
    const Measured got = measure(most_tags(devices), limits);
    record(got, devices);
    EXPECT_TRUE(got.accepted) << got.first_error;
    EXPECT_LE(got.child_peak_kib + got.root_peak_kib, MAX_TOGETHER_KIB);
    EXPECT_LE(got.child_cpu, std::chrono::seconds(limits.cpu_seconds) / 2);
    EXPECT_LE(got.wall, limits.wall / 4);
}

// One device more passes the 4,000,000 nodes of the expanded tree: refused
// with CF-113 within the limits, not killed (CF-1012).
TEST(ValidationChildOneDeviceMore, IsRefusedWithinTheLimits) {
    const Measured got =
        measure(most_tags(MOST_DEVICES + 1), validation_child_limits());
    record(got, MOST_DEVICES + 1);
    EXPECT_FALSE(got.accepted);
    EXPECT_EQ(got.first_error,
              "the expanded tree exceeds its limit of 4000000 nodes");
}

// The most text: the expanded file passes its 64 MiB and is CF-1016,
// within the limits (the review of PR 250, item 5).
TEST(ValidationChildMostText, IsRefusedWithinTheLimits) {
    constexpr std::size_t POINTS = 62000;
    const Measured got = measure(most_text(POINTS), limits_from_environment());
    record(got, POINTS);
    EXPECT_FALSE(got.accepted);
    EXPECT_EQ(got.first_error,
              "process drv-modbus: the expanded configuration has more than "
              "67108864 bytes, the limit is 67108864");
    EXPECT_LE(got.child_peak_kib + got.root_peak_kib, MAX_TOGETHER_KIB);
}

// --- The budgets of the stages, each at its edge (D-114, D-116, D-117,
// D-120, D-204; the review of PR 250, item 5). Each is the worst tree of its
// budget that the decisions measured; one tree that met every budget at once
// is not measured (D-205).

// A result within the limits: the child ended as it should, its verdict
// given, never CF-1012; root's and the child's peaks within the gate.
void expect_within_limits(const Measured& got) {
    EXPECT_FALSE(got.first_error.starts_with("validation could not run"))
        << got.first_error;
    EXPECT_LE(got.child_peak_kib + got.root_peak_kib, MAX_TOGETHER_KIB);
}

// An accepted tree within the margins of the gate (the systems re-check of
// PR 250's delta, item 2): the child's CPU at most half its limit and the
// wall time at most a quarter of its limit, as for the most tags.
void expect_accepted_within_margins(const Measured& got,
                                    const confchild::ChildLimits& limits) {
    EXPECT_TRUE(got.accepted) << got.first_error;
    expect_within_limits(got);
    EXPECT_LE(got.child_cpu, std::chrono::seconds(limits.cpu_seconds) / 2);
    EXPECT_LE(got.wall, limits.wall / 4);
}

// `count` instances of meter_a, each with `more` after its unit id.
std::string meter_instances(std::size_t count, std::string_view more = {}) {
    std::string devices;
    for (std::size_t unit = 1; unit <= count; ++unit) {
        devices += "  - { name: ps1.m" + std::to_string(unit) +
                   ", template: meter_a, unit_id: " + std::to_string(unit) +
                   std::string(more) + " }\n";
    }
    return channel(devices);
}

Files with_system(Files files) {
    files.emplace("system.yaml",
                  std::string(SYSTEM) + "limits: { max_tags: 1000000 }\n");
    files.emplace("areas.yaml", "areas:\n  ps1: { description: Station }\n");
    return files;
}

// G1's template (D-114): a repeat over `values` values with a `when` of
// additions just under 4,096 bytes; true for every value with `keeps_all`,
// else for n = 1 only.
std::string g1_meter(std::string_view name, std::size_t values,
                     bool keeps_all) {
    constexpr std::string_view TERM = " + 1";
    constexpr std::size_t END_BYTES = 8;  // " < " and the sum
    std::string when = "n";
    std::size_t terms = 0;
    while (when.size() + TERM.size() + END_BYTES <= MAX_EXPRESSION_BYTES) {
        when += TERM;
        ++terms;
    }
    when += keeps_all ? std::string(" > 0") : " < " + std::to_string(terms + 2);
    return "template: " + std::string(name) +
           "\nprotocol: modbus\nrepeat:\n  - for: { n: \"1.." +
           std::to_string(values) + "\" }\n    when: \"" + when +
           "\"\n    points:\n      - { name: \"p{n}\", address: { table: "
           "holding, register: 1, type: uint16 } }\n";
}

// G1 (D-114): a `when` of 4,096 bytes of additions over 65,536 values, in
// 30 instances: the expression budget runs out (CF-113).
TEST(ValidationChildExpressionBudget, IsWithinTheLimits) {
    constexpr std::size_t VALUES = 65536;
    constexpr std::size_t INSTANCES = 30;
    const std::string meter = g1_meter("meter_a", VALUES, true);
    const Measured got = measure(with_system({{"templates/meter_a.yaml", meter},
                                              {"drivers/modbus/line1.yaml",
                                               meter_instances(INSTANCES)}}),
                                 limits_from_environment());
    record(got, INSTANCES);
    expect_within_limits(got);
}

// A template of 65,536 written points, `p0` and on.
std::string written_meter(std::string_view name) {
    constexpr std::size_t POINTS = 65536;
    std::string meter =
        "template: " + std::string(name) + "\nprotocol: modbus\npoints:\n";
    for (std::size_t point = 0; point < POINTS; ++point) {
        meter +=
            "  - { name: p" + std::to_string(point) +
            ", address: { table: holding, register: " + std::to_string(point) +
            ", type: uint16 } }\n";
    }
    return meter;
}

// The work of written points (D-114): 61 instances of a template of 65,536
// written points that each keep one (`only`), just under the budget.
TEST(ValidationChildWrittenPoints, IsWithinTheLimits) {
    constexpr std::size_t INSTANCES = 61;
    const std::string meter = written_meter("meter_a");
    const Measured got =
        measure(with_system({{"templates/meter_a.yaml", meter},
                             {"drivers/modbus/line1.yaml",
                              meter_instances(INSTANCES, ", only: [p0]")}}),
                limits_from_environment());
    record(got, INSTANCES);
    expect_within_limits(got);
}

// The run-time patterns (D-117): 45,000 tags and 2,350 patterns that each
// match every one of them, 9.93e9 of the 1e10 units.
// The run-time patterns' tags: `tags` internal tags `r.i0` and on, and
// `patterns` virtual tags, the i-th reading `r.i` and i `*`.
Files run_time_pattern_tags(std::size_t tags, std::size_t patterns) {
    std::string internal = "tags:\n";
    for (std::size_t i = 0; i < tags; ++i) {
        internal += "  - { name: r.i" + std::to_string(i) +
                    ", type: internal, value_type: int64 }\n";
    }
    std::string virtuals = "tags:\n";
    for (std::size_t i = 1; i <= patterns; ++i) {
        virtuals += "  - { name: u.j" + std::to_string(i) +
                    R"x(, type: virtual, expr: "count_good(\"r.i)x" +
                    std::string(i, '*') + R"x(\")" })x" + "\n";
    }
    return {{"tags/r.yaml", internal}, {"tags/u.yaml", virtuals}};
}

TEST(ValidationChildRunTimePatterns, IsWithinTheLimits) {
    constexpr std::size_t TAGS = 45000;
    constexpr std::size_t PATTERNS = 2350;
    const Measured got =
        measure(with_system(run_time_pattern_tags(TAGS, PATTERNS)),
                limits_from_environment());
    record(got, PATTERNS);
    expect_within_limits(got);
}

// The `applies_to` patterns of CF-311 (D-116): the budget runs out.
TEST(ValidationChildAppliesToPatterns, IsWithinTheLimits) {
    constexpr std::size_t POINTS = 20000;
    constexpr std::size_t RULES = 1000;
    const Measured got = measure(
        with_system(
            {{"templates/meter_a.yaml", applies_to_meter(POINTS, RULES)},
             {"drivers/modbus/line1.yaml", one_device()}}),
        limits_from_environment());
    record(got, RULES);
    expect_within_limits(got);
}

// The health rules' patterns (D-120, D-204): the budget runs out.
TEST(ValidationChildHealthPatterns, IsWithinTheLimits) {
    constexpr std::size_t POINTS = 20000;
    constexpr std::size_t RULES = 1000;
    const Measured got = measure(
        with_system(
            {{"templates/meter_a.yaml", health_patterns_meter(POINTS, RULES)},
             {"drivers/modbus/line1.yaml", one_device()}}),
        limits_from_environment());
    record(got, RULES);
    expect_within_limits(got);
}

// --- The most text, and every budget at once (the delta review of PR
// 250, items 2 and 3) -------------------------------------------------------

// The most text a tree that is accepted carries: the most of the reviewer's
// points that drv-modbus's 64 MiB file holds (13,365 is CF-1016), and the
// rest of the 256 MiB of the tree in virtual tags of expressions just under
// 4,096 bytes, each file just under 8 MiB. Each virtual tag's expression is
// parsed when it is needed and not held for the whole graph (D-205).
TEST(ValidationChildMostAcceptedText, IsAccepted) {
    constexpr std::size_t POINTS = 13340;
    const Files files = most_text(POINTS);
    const confchild::ChildLimits limits = limits_from_environment();
    const Measured got = measure(
        [&files](const fs::path& staging) {
            write_tree(staging, files);
            write_virtual_text(staging);
        },
        limits);
    record(got, POINTS);
    expect_accepted_within_margins(got, limits);
}

// The worst shape of every budget in one accepted tree, each just under its
// edge given the others (found by trial; D-205):
// - 12,200 of the reviewer's points: 12,300 pass drv-modbus's 64 MiB with
//   the other devices' points;
// - G1 in one instance over 60,000 values, kept for n = 1 only: 2,047
//   nodes a value, 122.8 million of the 128 million evaluated nodes;
// - 58 instances of 65,536 written points: 59 pass the 4,000,000 points
//   and repeat values made;
// - 29 health rules' patterns over 20,000 points: 30 pass the 1e9 units;
// - 625 run-time patterns over 45,000 internal tags: 628 pass the 1e10
//   units with the other tags of the tree;
// - virtual tags of long expressions in the rest of the 256 MiB.
// The `applies_to` patterns' worst shape cannot be in it: its patterns match
// nothing, CF-311. Nor can the most tags: its 5 devices take most of the
// 4,000,000 nodes of the expanded tree.
TEST(ValidationChildEveryBudget, IsAccepted) {
    constexpr std::size_t TEXT_POINTS = 12200;
    constexpr std::size_t G1_VALUES = 60000;
    constexpr std::size_t WRITTEN = 58;
    constexpr std::size_t HEALTH_POINTS = 20000;
    constexpr std::size_t HEALTH_RULES = 29;
    constexpr std::size_t TAGS = 45000;
    constexpr std::size_t PATTERNS = 625;
    std::string health =
        health_patterns_meter(HEALTH_POINTS, HEALTH_RULES, false);
    constexpr std::string_view NAME = "template: meter_a";
    health.replace(0, NAME.size(), "template: meter_h");
    std::size_t unit = 1;
    std::string devices;
    const auto device = [&devices, &unit](std::string_view name,
                                          std::string_view meter,
                                          std::string_view more) {
        devices += "  - { name: " + std::string(name) +
                   ", template: " + std::string(meter) +
                   ", unit_id: " + std::to_string(unit++) + std::string(more) +
                   " }\n";
    };
    device("ps1.m1", "meter_a", "");
    device("ps1.g1", "meter_g", "");
    for (std::size_t i = 1; i <= WRITTEN; ++i) {
        device("ps1.w" + std::to_string(i), "meter_w", ", only: [p0]");
    }
    device("ps1.h1", "meter_h", "");
    Files files = with_system(run_time_pattern_tags(TAGS, PATTERNS));
    files.emplace("templates/meter_a.yaml", text_meter(TEXT_POINTS));
    files.emplace("templates/meter_g.yaml",
                  g1_meter("meter_g", G1_VALUES, false));
    files.emplace("templates/meter_w.yaml", written_meter("meter_w"));
    files.emplace("templates/meter_h.yaml", std::move(health));
    files.emplace("drivers/modbus/line1.yaml", channel(devices));
    // Three runs: the CPU limit is set from the slowest on ARM64, as one
    // run's time varies by about 1.3x (the systems re-check, item 1).
    constexpr int RUNS = 3;
    const confchild::ChildLimits limits = limits_from_environment();
    std::chrono::microseconds slowest{0};
    for (int run = 0; run < RUNS; ++run) {
        const Measured got = measure(
            [&files](const fs::path& staging) {
                write_tree(staging, files);
                write_virtual_text(staging);
            },
            limits);
        record(got, WRITTEN);
        expect_accepted_within_margins(got, limits);
        slowest = std::max(slowest, got.child_cpu);
    }
    ::testing::Test::RecordProperty(
        "slowest_child_cpu_ms", std::to_string(slowest.count() / US_PER_MS));
    std::cout << "slowest_child_cpu_ms " << slowest.count() / US_PER_MS << '\n';
}

}  // namespace
}  // namespace scada::conf
