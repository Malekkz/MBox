// Validation against the framework's compile on the value type of every
// Modbus raw type (#136 c21.9, D-396): stage 5 of `scada-conf` refuses a
// value type that cannot hold the raw type as CF-504; the compile refuses
// it in `validate_point_rules` (CF-641 naming CF-504). Every pair of raw
// type and value type without a scale, and the scaled and `field` cases
// both sides accept, is written twice, as a tree for validation and as the
// expanded file the compile reads; both must give the same answer. The
// compile does no range arithmetic: a scaled pair whose range does not fit
// is stage 5's alone (CF-516), and the run time's OVERFLOW.

#include "modbus_fixture.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::drv_modbus {
namespace {

namespace fs = std::filesystem;

// A raw type and the keys of its address.
struct Raw {
    std::string_view name;
    std::string_view keys;
};

constexpr std::array<Raw, 17> RAWS{{
    {"bool", "table: coil"},
    {"int8", "table: holding, type: int8, byte: low"},
    {"uint8", "table: holding, type: uint8, byte: low"},
    {"int16", "table: holding, type: int16"},
    {"uint16", "table: holding, type: uint16"},
    {"int32", "table: holding, type: int32"},
    {"uint32", "table: holding, type: uint32"},
    {"int64", "table: holding, type: int64"},
    {"uint64", "table: holding, type: uint64"},
    {"float32", "table: holding, type: float32"},
    {"float64", "table: holding, type: float64"},
    {"string", "table: holding, type: string, length: 4"},
    {"bytes", "table: holding, type: bytes, length: 4"},
    {"mod10k", "table: holding, type: mod10k, count: 2"},
    {"mod10k", "table: holding, type: mod10k, count: 4"},
    {"epoch", "table: holding, type: epoch, width: 32, resolution: 1s"},
    {"datetime",
     "table: holding, type: datetime, fields: [year, month, day, hour, "
     "minute, second]"},
}};

constexpr std::array<std::string_view, 5> VALUE_TYPES{"bool", "int64", "uint64",
                                                      "float64", "string"};

// One point: its address keys, its other keys, and whether it is refused.
struct Case {
    std::string address;
    std::string keys;
    bool refused = false;
};

bool is_one_of(std::string_view name,
               std::initializer_list<std::string_view> names) {
    return std::ranges::any_of(
        names, [name](std::string_view one) { return name == one; });
}

// The rulings of D-396 for a pair without a scale: true if refused.
bool refused(std::string_view raw, std::string_view type) {
    const bool text = is_one_of(raw, {"string", "bytes"});
    if (text || type == "string") {
        return text != (type == "string");
    }
    if (type == "bool") {
        return raw != "bool";
    }
    if (is_one_of(raw, {"float32", "float64"})) {
        return type != "float64";  // D-134
    }
    if (is_one_of(raw, {"epoch", "datetime"})) {
        return type != "int64";  // P5
    }
    if (is_one_of(raw, {"int8", "int16", "int32", "int64"})) {
        return type == "uint64";  // P1
    }
    return raw == "uint64" && type == "int64";  // P2
}

std::vector<Case> all_cases() {
    std::vector<Case> cases;
    for (const Raw& raw : RAWS) {
        for (const std::string_view type : VALUE_TYPES) {
            cases.push_back(Case{.address = std::string(raw.keys),
                                 .keys = "value_type: " + std::string(type),
                                 .refused = refused(raw.name, type)});
        }
    }
    // Accepted at both: a scaled range that fits, and a `field` whose range
    // fits (D-396).
    cases.push_back(Case{.address = "table: holding, type: int16",
                         .keys = "value_type: uint64, scale: { offset: 32768 }",
                         .refused = false});
    cases.push_back(
        Case{.address = "table: holding, type: uint64, field: [0, 15]",
             .keys = "value_type: int64",
             .refused = false});
    // A field of a signed raw is sign-extended from its `hi` (A.2), so it
    // can be negative: refused at both, as its whole raw.
    cases.push_back(
        Case{.address = "table: holding, type: int16, field: [0, 7]",
             .keys = "value_type: uint64",
             .refused = true});
    return cases;
}

std::string point_line(const Case& one, std::string_view indent) {
    return std::string(indent) + "- { name: p, " + one.keys +
           ", address: { register: 1, " + one.address + " } }\n";
}

std::string described(const Case& one) {
    return point_line(one, "");
}

// What one side said: accepted, refused for the value type, or refused for
// something else, which the table must not hold.
struct Answer {
    bool accepted = false;
    bool value_type = false;
    std::vector<std::string> other;
};

bool contains(const std::string& line, std::string_view text) {
    return line.find(text) != std::string::npos;
}

Answer validated(const Case& one) {
    Answer answer;
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-drv-modbus-value-type-");
    if (!temp) {
        ADD_FAILURE() << "no temporary directory";
        return answer;
    }
    // `bit_order` is a template's key (A.2): the point is a template's.
    const std::string templ =
        "template: t1\nprotocol: modbus\nbit_order: lsb0\npoints:\n" +
        point_line(one, "  ");
    for (const auto& [path, content] :
         {std::pair<std::string, std::string>{
              "system.yaml",
              "unit: { id: site-0042, name: Test unit }\n"
              "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
          {"templates/t1.yaml", templ},
          {"drivers/modbus/c1.yaml",
           "channel: { name: c1, type: tcp, host: 192.0.2.1 }\n"
           "devices:\n  - { name: ps1.d1, template: t1, unit_id: 1 }\n"}}) {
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
        if (contains(line, "CF-504")) {
            answer.value_type = true;
        } else {
            answer.other.push_back(line);
        }
    }
    answer.accepted = validation.value().report.errors.empty();
    return answer;
}

Answer compiled(const Case& one) {
    Answer answer;
    const test::Compiled compile = test::compile_modbus(test::one_device(
        point_line(one, "          "), "        bit_order: lsb0\n"));
    answer.accepted = compile.status.ok();
    for (const std::string& line : compile.errors) {
        // `validate_point_rules`' refusals of a tag type name CF-504.
        if (contains(line, "CF-504")) {
            answer.value_type = true;
        } else {
            answer.other.push_back(line);
        }
    }
    return answer;
}

// Both sides accept the case, or both refuse it for the value type only.
void expect_agreement(const Case& one) {
    const Answer stage5 = validated(one);
    const Answer planner = compiled(one);
    EXPECT_TRUE(stage5.other.empty()) << described(one) << stage5.other.front();
    EXPECT_TRUE(planner.other.empty())
        << described(one) << planner.other.front();
    EXPECT_EQ(stage5.value_type, one.refused)
        << "validation: " << described(one);
    EXPECT_EQ(planner.value_type, one.refused)
        << "the compile: " << described(one);
    EXPECT_EQ(stage5.accepted, !one.refused) << described(one);
    EXPECT_EQ(planner.accepted, !one.refused) << described(one);
}

TEST(ValueTypeParity, ValidationAndTheCompileAgreeOnEveryPair) {
    for (const Case& one : all_cases()) {
        expect_agreement(one);
    }
}

}  // namespace
}  // namespace scada::drv_modbus
