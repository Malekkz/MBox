// The plan's refusals at validation and at start (#136 D-6, D-384): stage 7
// runs the Modbus check mode (`run_check`, CS 13.1), the driver's start
// runs the compile on the same file, and both must give the same
// diagnostics, a plan that one request cannot read (CF-650) above all. The
// ruling's parity condition (§3): the same random devices through both
// sides, side_effect and exclusive ranges and quality companions included.

#include "compile_fixture.h"
#include "modbus_fixture.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/check.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/drv_modbus/process.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/test/temp_directory.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::drv_modbus::test {
namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t SEED = 0x0de6'3840'0384;
#ifdef SCADA_TEST_SANITIZER
constexpr int CASES = 40;
#else
constexpr int CASES = 200;
#endif
constexpr std::uint32_t LAST_REGISTER = 400;
constexpr int MOST_POINTS = 6;
constexpr std::size_t CONFIG_ID_LENGTH = 64;
constexpr std::uint32_t LONGEST_RANGE = 200;
constexpr mode_t OWNER_READ = 0400;
constexpr mode_t OWNER_READ_WRITE = 0600;

// The expanded file of `yaml` for the Modbus driver, as stage 7 writes it:
// its `config_hash` null (13.1).
std::string expanded_text(std::string_view yaml) {
    std::optional<conf::ExpandedConfig> file = driver::test::expanded_of(yaml);
    if (!file) {
        return {};
    }
    file->process = "drv-modbus";
    file->config_id = std::string(CONFIG_ID_LENGTH, 'c');
    file->config_hash.reset();
    file->process_settings.generation_change_limit = "5s";
    file->process_settings.control_attach_grace = "60s";
    EXPECT_TRUE(
        conf::resolve_process_settings(file->process_settings, file->process));
    const Result<std::string> text = conf::write_expanded_config(*file);
    EXPECT_TRUE(text.ok()) << text.status().message();
    return text.ok() ? text.value() : std::string();
}

// The whole of `path`; empty when it cannot be read.
std::string whole(const fs::path& path) {
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    if (error) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream file(path, std::ios::binary);
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    return file.gcount() == static_cast<std::streamsize>(text.size())
               ? text
               : std::string();
}

// A point `name` on holding register `address`.
std::string point_at(std::string_view name, std::uint32_t address) {
    return "        - { name: " + std::string(name) +
           ", address: { table: holding, register: " + std::to_string(address) +
           " } }\n";
}

// One diagnostic as `code|file|line|column|message`.
using Lines = std::vector<std::string>;

// What the start's compile refuses with, each error once.
Lines start_errors(std::string_view yaml) {
    const std::optional<conf::ExpandedConfig> file =
        driver::test::expanded_of(yaml);
    if (!file) {
        ADD_FAILURE() << "no fixture";
        return {};
    }
    const ModbusProtocol protocol;
    conf::Diagnostics diagnostics;
    driver::CompiledConfig config;
    (void)driver::compile_config(driver::CompileSource{.file = &*file},
                                 protocol, config, diagnostics);
    conf::Report report;
    diagnostics.move_into(report);
    Lines out;
    for (const conf::Diagnostic& error : report.errors) {
        out.push_back(conf::code_text(error) + "|" + error.location.file + "|" +
                      std::to_string(error.location.line) + "|" +
                      std::to_string(error.location.column) + "|" +
                      error.message);
    }
    std::ranges::sort(out);
    return out;
}

// What the check mode writes as errors (CS 13.1: tab-separated lines of
// `code file line column message`; notes and warnings left out).
Lines check_errors(std::string_view text, const fs::path& dir, int number) {
    const fs::path input_path = dir / ("in" + std::to_string(number));
    const fs::path out = dir / ("out" + std::to_string(number));
    const fs::path err = dir / ("err" + std::to_string(number));
    std::ofstream(input_path, std::ios::binary) << text;
    ::chmod(input_path.c_str(), OWNER_READ);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open has no other form
    const int input = ::open(input_path.c_str(), O_RDONLY | O_CLOEXEC);
    const int output =
        ::open(out.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, OWNER_READ_WRITE);
    const int error =
        ::open(err.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, OWNER_READ_WRITE);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    const std::vector<std::string_view> arguments{"--check"};
    const int status =
        driver::run_check(arguments, ModbusProtocol(), &modbus_process,
                          {.input = input, .output = output, .error = error});
    ::close(input);
    ::close(output);
    ::close(error);
    EXPECT_NE(status, driver::CHECK_NOT_RUN) << whole(err);
    Lines lines;
    std::istringstream stream(whole(out));
    for (std::string line; std::getline(stream, line);) {
        if (!line.starts_with("CF-")) {
            continue;
        }
        std::string joined;
        std::istringstream fields(line);
        for (std::string field; std::getline(fields, field, '\t');) {
            joined += joined.empty() ? field : "|" + field;
        }
        lines.push_back(joined);
    }
    std::ranges::sort(lines);
    return lines;
}

// A random device: points on holding registers, some with a quality
// companion, and up to two side_effect or exclusive ranges, half of them
// placed over a point.
std::string random_device(std::mt19937_64& random) {
    std::uniform_int_distribution<std::uint32_t> address(0, LAST_REGISTER);
    std::uniform_int_distribution<std::uint32_t> length(0, LONGEST_RANGE);
    std::uniform_int_distribution<int> count(1, MOST_POINTS);
    std::uniform_int_distribution<int> coin(0, 1);
    const int points = count(random);
    std::vector<std::uint32_t> addresses;
    std::string text;
    for (int index = 0; index < points; ++index) {
        addresses.push_back(address(random));
        text += "        - { name: p" + std::to_string(index) +
                ", address: { table: holding, register: " +
                std::to_string(addresses.back()) + " }";
        if (index > 0 && coin(random) == 1) {
            text += ", quality_from: [ { point: p" +
                    std::to_string(random() % static_cast<unsigned>(index)) +
                    ", map: { 0: good, default: bad } } ]";
        }
        text += " }\n";
    }
    std::string ranges;
    const int range_count = static_cast<int>(random() % 3);
    for (int index = 0; index < range_count; ++index) {
        std::uint32_t first = address(random);
        std::uint32_t last = first + length(random);
        if (coin(random) == 1) {
            // Over two points (or one twice): from the lower to the higher.
            const std::uint32_t one = addresses[random() % addresses.size()];
            const std::uint32_t other = addresses[random() % addresses.size()];
            first = std::min(one, other);
            last = std::max(one, other);
        }
        ranges += std::string(ranges.empty() ? "" : ", ") + "{ kind: " +
                  (coin(random) == 1 ? "side_effect" : "exclusive") +
                  ", table: holding, first: " + std::to_string(first) +
                  ", last: " + std::to_string(last) + " }";
    }
    const std::string keys =
        ranges.empty() ? std::string()
                       : "        read: { ranges: [ " + ranges + " ] }\n";
    return one_device(text, keys);
}

TEST(PlanRefusalParity, ValidationAndTheStartGiveTheSameErrors) {
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-drv-modbus-parity-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const std::filesystem::path directory = temp.value().path();
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): a fixed seed, so that the test is deterministic
    std::mt19937_64 random(SEED);
    int refused_by_plan = 0;
    int accepted = 0;
    for (int number = 0; number < CASES; ++number) {
        const std::string yaml = random_device(random);
        const Lines start = start_errors(yaml);
        const Lines check =
            check_errors(expanded_text(yaml), directory, number);
        EXPECT_EQ(check, start) << yaml;
        accepted += start.empty() ? 1 : 0;
        refused_by_plan +=
            std::ranges::any_of(start,
                                [](const std::string& line) {
                                    return line.starts_with("CF-650|") &&
                                           line.find("cannot be planned") !=
                                               std::string::npos;
                                })
                ? 1
                : 0;
    }
    std::cout << "accepted " << accepted << ", refused by the plan "
              << refused_by_plan << " of " << CASES << "\n";
    // Both outcomes are reached, a refusal of the plan above all.
    EXPECT_GT(accepted, CASES / 10);
    EXPECT_GT(refused_by_plan, CASES / 20);
}

TEST(PlanRefusalParity, FixedCases) {
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-drv-modbus-parity-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const std::filesystem::path directory = temp.value().path();
    const std::vector<std::pair<std::string, std::string>> cases{
        // A side_effect range over 0 and 199: one request cannot read it.
        {"side_effect span",
         one_device(point_at("p", 0) + point_at("q", 199),
                    "        read: { ranges: [ { kind: side_effect, table: "
                    "holding, first: 0, last: 199 } ] }\n")},
        // A value and its companion in two side_effect ranges.
        {"two side effects",
         one_device(point_at("s", 300) +
                        "        - { name: p, address: { table: holding, "
                        "register: 1 }, quality_from: [ { point: s, map: { "
                        "0: good, default: bad } } ] }\n",
                    "        read: { ranges: [ { kind: side_effect, table: "
                    "holding, first: 0, last: 1 }, { kind: side_effect, "
                    "table: holding, first: 300, last: 300 } ] }\n")},
        // A point in a no_read range: the planner's guard, CF-641.
        {"no_read",
         one_device(point_at("p", 5),
                    "        read: { ranges: [ { kind: no_read, table: "
                    "holding, first: 5, last: 5 } ] }\n")},
    };
    int number = 0;
    for (const auto& [what, yaml] : cases) {
        const Lines start = start_errors(yaml);
        ASSERT_EQ(start.size(), 1U) << what;
        EXPECT_EQ(check_errors(expanded_text(yaml), directory, number++), start)
            << what;
        EXPECT_TRUE(start.front().starts_with(what == "no_read" ? "CF-641|"
                                                                : "CF-650|"))
            << what << ": " << start.front();
    }
}

}  // namespace
}  // namespace scada::drv_modbus::test
