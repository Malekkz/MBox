// The limits of the validation child (configuration schemas 13.1; the
// review of 102c-5, Q4; decision D-205): the largest trees of 1.3 validated
// by a real child under `validation_child_limits()`, with the child's peak
// data, its CPU time, the wall time and root's own peak recorded, and root's
// and the child's memory counted together against the gate. Not in a
// sanitizer build: a data limit is set. Invented names only.

#include "expand_cases.h"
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

TEST(ValidationChildMemory, TheMostTags) {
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
TEST(ValidationChildMemory, OneDeviceMoreIsRefusedWithinTheLimits) {
    const Measured got =
        measure(most_tags(MOST_DEVICES + 1), validation_child_limits());
    record(got, MOST_DEVICES + 1);
    EXPECT_FALSE(got.accepted);
    EXPECT_EQ(got.first_error,
              "the expanded tree exceeds its limit of 4000000 nodes");
}

}  // namespace
}  // namespace scada::conf
