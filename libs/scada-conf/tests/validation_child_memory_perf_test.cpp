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
#include "scada/conf/tag_set.h"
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

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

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

// The most text: the systems reviewer's tree of PR 250 (D-114's measure).
// One device of `points` points, each with 36 invalid values and a `high`
// alarm whose `suppress_when` is an expression of about 4,044 bytes.
Files most_text(std::size_t points) {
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
    return {
        {"system.yaml",
         std::string(SYSTEM) + "limits: { max_tags: 1000000 }\n"},
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"templates/meter_a.yaml",
         "template: meter_a\nprotocol: modbus\nrepeat:\n"
         "  - for: { n: \"1.." +
             std::to_string(points) +
             "\" }\n"
             "    points:\n"
             "      - { name: \"a{n}\", invalid_values: " +
             values +
             ", address: { table: holding, register: \"n - 1\", type: "
             "uint16 }, alarms: [ { type: high, limit: 5, suppress_when: \"" +
             expression + "\", priority: high, area: ps1 } ] }\n"},
        {"drivers/modbus/line1.yaml",
         channel("  - { name: ps1.m1, template: meter_a, unit_id: 1 }\n")},
    };
}

void write_tree(const fs::path& root, const Files& files) {
    for (const auto& [path, content] : files) {
        const fs::path full = root / path;
        fs::create_directories(full.parent_path());
        std::ofstream(full, std::ios::binary) << content;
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

// Runs the child on `files` with `limits`, as root's side runs it.
Measured measure(const Files& files, const confchild::ChildLimits& limits) {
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
    write_tree(base / "staging", files);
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

// G1 (D-114): a `when` of 4,096 bytes of additions over 65,536 values, in
// 30 instances: the expression budget runs out (CF-113).
TEST(ValidationChildExpressionBudget, IsWithinTheLimits) {
    constexpr std::size_t VALUES = 65536;
    constexpr std::size_t INSTANCES = 30;
    constexpr std::size_t WHEN_BYTES = 4096;
    constexpr std::string_view TERM = " + 1";
    constexpr std::string_view END = " > 0";
    std::string when = "n";
    while (when.size() + TERM.size() + END.size() <= WHEN_BYTES) {
        when += TERM;
    }
    when += END;
    const std::string meter =
        "template: meter_a\nprotocol: modbus\nrepeat:\n  - for: { n: \"1.." +
        std::to_string(VALUES) + "\" }\n    when: \"" + when +
        "\"\n    points:\n      - { name: \"p{n}\", address: { table: "
        "holding, register: 1, type: uint16 } }\n";
    const Measured got = measure(with_system({{"templates/meter_a.yaml", meter},
                                              {"drivers/modbus/line1.yaml",
                                               meter_instances(INSTANCES)}}),
                                 limits_from_environment());
    record(got, INSTANCES);
    expect_within_limits(got);
}

// The work of written points (D-114): 61 instances of a template of 65,536
// written points that each keep one (`only`), just under the budget.
TEST(ValidationChildWrittenPoints, IsWithinTheLimits) {
    constexpr std::size_t POINTS = 65536;
    constexpr std::size_t INSTANCES = 61;
    std::string meter = "template: meter_a\nprotocol: modbus\npoints:\n";
    for (std::size_t point = 0; point < POINTS; ++point) {
        meter +=
            "  - { name: p" + std::to_string(point) +
            ", address: { table: holding, register: " + std::to_string(point) +
            ", type: uint16 } }\n";
    }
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
TEST(ValidationChildRunTimePatterns, IsWithinTheLimits) {
    constexpr std::size_t TAGS = 45000;
    constexpr std::size_t PATTERNS = 2350;
    std::string internal = "tags:\n";
    for (std::size_t i = 0; i < TAGS; ++i) {
        internal += "  - { name: r.i" + std::to_string(i) +
                    ", type: internal, value_type: int64 }\n";
    }
    std::string virtuals = "tags:\n";
    for (std::size_t i = 1; i <= PATTERNS; ++i) {
        virtuals += "  - { name: u.j" + std::to_string(i) +
                    R"x(, type: virtual, expr: "count_good(\"r.i)x" +
                    std::string(i, '*') + R"x(\")" })x" + "\n";
    }
    const Measured got = measure(
        with_system({{"tags/r.yaml", internal}, {"tags/u.yaml", virtuals}}),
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

}  // namespace
}  // namespace scada::conf
