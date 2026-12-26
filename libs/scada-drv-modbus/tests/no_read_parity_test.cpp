// Validation against the framework's planner on the same random Modbus
// devices (c43.2, D-374): a `no_read` range is never read (configuration
// schemas A.4). Stage 5 of `scada-conf` refuses a point or an identity
// check that reads one as CF-610; the framework's compile, with the Modbus
// protocol, refuses it when it plans the device (CF-641, at stage 7 or at
// start). Each device is written twice, as a tree for validation and as
// the expanded file the compile reads, and both must give the same answer:
// accepted by both, or refused by both for a read of a `no_read` range.
// A fixed seed and small devices: deterministic, and quick.

#include "modbus_fixture.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace scada::drv_modbus {
namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t SEED = 0x0de4'3200'0374;
// The sanitizers make each case several times slower.
#if defined(SCADA_TEST_SANITIZER)
constexpr int CASES = 60;
#else
constexpr int CASES = 400;
#endif
constexpr std::size_t MAX_POINTS = 5;
constexpr std::size_t MAX_RANGES = 2;
constexpr std::size_t MAX_SPAN = 3;
// Points sit three registers apart, so that none overlaps another; the
// ranges and the identity check fall anywhere in that space.
constexpr std::uint32_t POINT_STRIDE = 3;
constexpr std::uint32_t SPACE = (MAX_POINTS * POINT_STRIDE) + 2;
constexpr unsigned PERCENT = 100;
constexpr unsigned WRITE_ONLY_PERCENT = 25;
constexpr unsigned WIDE_PERCENT = 30;
constexpr unsigned IDENTITY_PERCENT = 35;
constexpr unsigned AIMED_PERCENT = 50;

constexpr std::array<std::string_view, 4> TABLES{"coil", "discrete", "input",
                                                 "holding"};

struct Point {
    std::string_view table;
    std::uint32_t reg = 0;
    bool wide = false;        // uint32: two registers
    bool write_only = false;  // holding and coil only
};

struct Range {
    std::string_view table;
    std::uint32_t first = 0;
    std::uint32_t last = 0;
};

struct Device {
    std::vector<Point> points;
    std::vector<Range> ranges;
    std::optional<Range> identity;  // one register of `table`
};

class Random {
public:
    explicit Random(std::uint64_t seed) : engine_(seed) {}
    // 0 to `count` - 1; the modulo of the engine's output, so the same on
    // every standard library.
    std::size_t below(std::size_t count) {
        return static_cast<std::size_t>(engine_() % count);
    }
    bool percent(unsigned chance) { return below(PERCENT) < chance; }

private:
    std::mt19937_64 engine_;
};

bool is_register(std::string_view table) {
    return table == "input" || table == "holding";
}

Device random_device(Random& random) {
    Device device;
    const std::size_t points = 1 + random.below(MAX_POINTS);
    for (std::size_t place = 0; place < points; ++place) {
        Point point;
        point.table = TABLES.at(random.below(TABLES.size()));
        point.reg = 1 + (static_cast<std::uint32_t>(place) * POINT_STRIDE);
        point.wide = is_register(point.table) && random.percent(WIDE_PERCENT);
        point.write_only =
            (point.table == "holding" || point.table == "coil") &&
            random.percent(WRITE_ONLY_PERCENT);
        device.points.push_back(point);
    }
    const std::size_t ranges = 1 + random.below(MAX_RANGES);
    for (std::size_t number = 0; number < ranges; ++number) {
        Range range;
        range.table = TABLES.at(random.below(TABLES.size()));
        range.first = 1 + static_cast<std::uint32_t>(random.below(SPACE));
        // Half the ranges start at a point's register, in its table, so
        // that the reads and the writes of points meet them often.
        if (random.percent(AIMED_PERCENT)) {
            const Point& aimed = device.points.at(random.below(points));
            range.table = aimed.table;
            range.first = aimed.reg + (aimed.wide ? 1U : 0U);
        }
        range.last =
            range.first + static_cast<std::uint32_t>(random.below(MAX_SPAN));
        device.ranges.push_back(range);
    }
    if (random.percent(IDENTITY_PERCENT)) {
        const std::uint32_t reg =
            1 + static_cast<std::uint32_t>(random.below(SPACE));
        device.identity =
            Range{.table = random.percent(PERCENT / 2) ? "input" : "holding",
                  .first = reg,
                  .last = reg};
    }
    return device;
}

std::string point_line(const Point& point, std::size_t place,
                       std::string_view indent) {
    std::string line =
        std::string(indent) + "- { name: p" + std::to_string(place) + ", ";
    if (point.write_only) {
        line += "access: wo, storage: volatile, ";
    }
    line += "address: { table: " + std::string(point.table) +
            ", register: " + std::to_string(point.reg);
    if (is_register(point.table)) {
        line += point.wide ? ", type: uint32" : ", type: uint16";
    }
    return line + " } }\n";
}

// The device keys `read` and `identify`, as flow maps on one line each.
std::string device_keys(const Device& device, std::string_view indent) {
    std::string text = std::string(indent) + "read: { ranges: [ ";
    for (std::size_t number = 0; number < device.ranges.size(); ++number) {
        const Range& range = device.ranges[number];
        text += number == 0 ? "" : ", ";
        text += "{ kind: no_read, table: " + std::string(range.table) +
                ", first: " + std::to_string(range.first) +
                ", last: " + std::to_string(range.last) + " }";
    }
    text += " ] }\n";
    if (device.identity) {
        text += std::string(indent) + "identify: [ { address: { table: " +
                std::string(device.identity->table) +
                ", register: " + std::to_string(device.identity->first) +
                " }, equals: 1 } ]\n";
    }
    return text;
}

// The device as validation reads it: a channel with the device inline.
std::map<std::string, std::string> source_of(const Device& device) {
    std::string channel =
        "channel:\n"
        "  name: c1\n"
        "  type: tcp\n"
        "  host: 192.0.2.1\n"
        "devices:\n"
        "  - name: ps1.d1\n"
        "    unit_id: 1\n";
    channel += device_keys(device, "    ");
    channel += "    points:\n";
    for (std::size_t place = 0; place < device.points.size(); ++place) {
        channel += point_line(device.points[place], place, "      ");
    }
    return {{"system.yaml",
             "unit: { id: site-0042, name: Test unit }\n"
             "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
            {"drivers/modbus/c1.yaml", channel}};
}

// The device as the compile reads it, expanded. The planner's side
// compiles this file, written by the test, and not the one scada-conf
// writes: a refused tree gives no expanded file. On an accepted tree both
// are compiled, and must give the same device (`shape_of`).
std::string expanded_of(const Device& device) {
    std::string points;
    for (std::size_t place = 0; place < device.points.size(); ++place) {
        points += point_line(device.points[place], place, "          ");
    }
    return test::one_device(points, device_keys(device, "        "));
}

// What one side said: accepted, refused for a read of a `no_read` range,
// or refused for something else, which the generator must not make.
struct Answer {
    bool accepted = false;
    bool no_read = false;
    // A stage-5 refusal that names an identity check.
    bool by_identity = false;
    std::vector<std::string> other;
    // Of an accepted device: what its compile planned (`shape_of`).
    std::string shape;
};

// The compiled devices as text: each point's name, the device's read
// ranges and its identity checks. The device's name differs (the fixture
// names it `d1`), and the compile step does not plan; the planner's own
// refusals are the answer compared above.
std::string shape_of(const driver::CompiledConfig& config) {
    std::string text;
    for (const driver::CompiledChannel& channel : config.channels) {
        for (const driver::CompiledDevice& device : channel.devices) {
            text += "device:";
            for (const driver::CompiledPoint& point : device.points) {
                text += " " + point.name;
            }
            for (const driver::ReadRange& range : device.read_rules.ranges) {
                text += " range " +
                        std::to_string(static_cast<unsigned>(range.kind)) +
                        "/" + std::to_string(range.space) + "/" +
                        std::to_string(range.first) + "-" +
                        std::to_string(range.last);
            }
            text += " identify " + std::to_string(device.identify.size());
            text += "\n";
        }
    }
    return text;
}

// The shape of scada-conf's own expanded file of the Modbus driver, or
// nothing, with a failure added, when it cannot be had.
std::string shape_of_written(const conf::Validation& validation) {
    for (const conf::ExpandedFile& file : validation.expanded_files) {
        if (file.process != "drv-modbus") {
            continue;
        }
        Result<conf::ExpandedConfig> loaded =
            conf::load_expanded_config(file.text, "drv-modbus");
        if (!loaded.ok()) {
            ADD_FAILURE() << loaded.status().message();
            return {};
        }
        const ModbusProtocol protocol;
        driver::CompiledConfig config;
        conf::Diagnostics errors;
        if (!driver::compile_config(
                 driver::CompileSource{.file = &loaded.value()}, protocol,
                 config, errors)
                 .ok()) {
            ADD_FAILURE() << "scada-conf's expanded file does not compile";
            return {};
        }
        return shape_of(config);
    }
    ADD_FAILURE() << "no expanded file for drv-modbus";
    return {};
}

bool contains(const std::string& line, std::string_view text) {
    return line.find(text) != std::string::npos;
}

Answer validated(const Device& device) {
    Answer answer;
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-drv-modbus-no-read-");
    if (!temp) {
        ADD_FAILURE() << "no temporary directory";
        return answer;
    }
    for (const auto& [path, content] : source_of(device)) {
        const fs::path full = temp->path() / path;
        fs::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
    }
    const Result<conf::Validation> validation =
        conf::validate_and_expand(temp->path(), conf::Users::offline());
    if (!validation.ok()) {
        ADD_FAILURE() << "not validated: " << validation.status().message();
        return answer;
    }
    for (const conf::Diagnostic& error : validation.value().report.errors) {
        const std::string line = conf::format(error);
        if (contains(line, "CF-610") && contains(line, "range no_read") &&
            contains(line, "reads it")) {
            answer.no_read = true;
            answer.by_identity =
                answer.by_identity || contains(line, ": identity check ");
        } else {
            answer.other.push_back(line);
        }
    }
    answer.accepted = validation.value().report.errors.empty();
    if (answer.accepted) {
        answer.shape = shape_of_written(validation.value());
    }
    return answer;
}

Answer compiled(const Device& device) {
    Answer answer;
    const test::Compiled compile = test::compile_modbus(expanded_of(device));
    answer.accepted = compile.status.ok();
    if (answer.accepted) {
        answer.shape = shape_of(compile.config);
    }
    for (const std::string& line : compile.errors) {
        // The planner's two refusals of a read of a `no_read` range
        // (plan.cpp, validate_points and check_point_in).
        if (contains(line, "point in a no_read range") ||
            contains(line, "an identity point in a side-effect range")) {
            answer.no_read = true;
        } else {
            answer.other.push_back(line);
        }
    }
    return answer;
}

std::string described(const Device& device) {
    return expanded_of(device);
}

// One case through both sides: false, with a failure added, when they
// disagree or either refuses it for anything else.
bool agrees(int number, const Device& device, const Answer& stage5,
            const Answer& planner) {
    const auto fail = [&](std::string_view what) {
        ADD_FAILURE() << "case " << number << ": " << what << "\n"
                      << described(device);
        return false;
    };
    if (!stage5.other.empty()) {
        return fail("validation refused it otherwise: " + stage5.other.front());
    }
    if (!planner.other.empty()) {
        return fail("the compile refused it otherwise: " +
                    planner.other.front());
    }
    if (stage5.accepted != planner.accepted ||
        stage5.no_read != planner.no_read) {
        return fail("validation and the compile disagree");
    }
    if (stage5.accepted &&
        (stage5.shape.empty() || stage5.shape != planner.shape)) {
        return fail("scada-conf's expanded file is another device:\n" +
                    stage5.shape + "against\n" + planner.shape);
    }
    return true;
}

TEST(NoReadParity, ValidationAndThePlannerAgreeOnEveryDevice) {
    Random random(SEED);
    int refused = 0;
    int by_identity = 0;
    for (int number = 0; number < CASES; ++number) {
        const Device device = random_device(random);
        const Answer stage5 = validated(device);
        if (!agrees(number, device, stage5, compiled(device))) {
            return;
        }
        if (!stage5.accepted) {
            ++refused;
            by_identity += stage5.by_identity ? 1 : 0;
        }
    }
    // The seed reaches both outcomes, and refusals with an identity check.
    EXPECT_GT(refused, CASES / 10);
    EXPECT_LT(refused, CASES - (CASES / 10));
    EXPECT_GT(by_identity, 0);
}

// The cases that matter, fixed: a read point, a field across the range's
// edge, a write-only point, another table, and an identity check.
TEST(NoReadParity, FixedCases) {
    const auto agree = [](const Device& device, bool refused) {
        const Answer stage5 = validated(device);
        const Answer planner = compiled(device);
        EXPECT_TRUE(stage5.other.empty()) << described(device);
        EXPECT_TRUE(planner.other.empty()) << described(device);
        EXPECT_EQ(stage5.no_read, refused) << described(device);
        EXPECT_EQ(planner.no_read, refused) << described(device);
    };
    const Range at_two{.table = "holding", .first = 2, .last = 2};
    // One point of `table` at `reg`, and the range at holding 2.
    const auto one = [&at_two](std::string_view table, std::uint32_t reg,
                               bool wide, bool write_only) {
        return Device{.points = {Point{.table = table,
                                       .reg = reg,
                                       .wide = wide,
                                       .write_only = write_only}},
                      .ranges = {at_two},
                      .identity = std::nullopt};
    };
    agree(one("holding", 2, false, false), true);
    agree(one("holding", 1, true, false), true);
    agree(one("holding", 2, false, true), false);
    agree(one("input", 2, false, false), false);
    constexpr std::uint32_t AWAY = 9;  // a coil far from the range
    Device checked = one("coil", AWAY, false, false);
    checked.identity = at_two;
    agree(checked, true);
}

}  // namespace
}  // namespace scada::drv_modbus
