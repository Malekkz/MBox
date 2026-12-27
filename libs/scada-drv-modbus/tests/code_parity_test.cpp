// Validation against the framework's compile on the value type of a code
// (#136 c21.2, D-393): an enumeration and a double point are INT64 tags
// (configuration schemas 4.7, 5.4). Stage 5 of `scada-conf` refuses another
// written `value_type` as CF-504; the framework's compile, with the Modbus
// protocol, refuses it in `validate_point_rules` (CF-641, the backstop).
// Every pair of kind and value type is written twice, as a tree for
// validation and as the expanded file the compile reads, and both sides
// must refuse exactly the same pairs.

#include "modbus_fixture.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::drv_modbus {
namespace {

namespace fs = std::filesystem;

struct Case {
    bool enumeration = false;  // else a double point
    std::string_view value_type;
};

// The point's line, at `indent`: an enumeration of a holding register, or
// a double point of two discrete inputs, with `value_type`.
std::string point_line(const Case& one, std::string_view indent) {
    const std::string keys =
        one.enumeration
            ? "enum: { 0: off, 1: on }, address: { table: holding, "
              "register: 1, type: uint16 }"
            : "kind: double_point, address: { on: { table: discrete, "
              "register: 1 }, off: { table: discrete, register: 2 } }";
    return std::string(indent) +
           "- { name: p, value_type: " + std::string(one.value_type) + ", " +
           keys + " }\n";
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
        scada::test::TempDirectory::create("scada-drv-modbus-code-");
    if (!temp) {
        ADD_FAILURE() << "no temporary directory";
        return answer;
    }
    const std::string channel =
        "channel:\n"
        "  name: c1\n"
        "  type: tcp\n"
        "  host: 192.0.2.1\n"
        "devices:\n"
        "  - name: ps1.d1\n"
        "    unit_id: 1\n"
        "    points:\n" +
        point_line(one, "      ");
    for (const auto& [path, content] :
         {std::pair<std::string, std::string>{
              "system.yaml",
              "unit: { id: site-0042, name: Test unit }\n"
              "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
          {"drivers/modbus/c1.yaml", channel}}) {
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
    const test::Compiled compile =
        test::compile_modbus(test::one_device(point_line(one, "          ")));
    answer.accepted = compile.status.ok();
    for (const std::string& line : compile.errors) {
        // `validate_point_rules`' refusals of a tag type: those that name
        // CF-504, and an enumeration's.
        if (contains(line, "CF-504") ||
            contains(line, "enumeration not valid")) {
            answer.value_type = true;
        } else {
            answer.other.push_back(line);
        }
    }
    return answer;
}

// Both sides accept the case, or both refuse it for the value type only.
void expect_agreement(const Case& one, bool refused) {
    const Answer stage5 = validated(one);
    const Answer planner = compiled(one);
    EXPECT_TRUE(stage5.other.empty()) << described(one) << stage5.other.front();
    EXPECT_TRUE(planner.other.empty())
        << described(one) << planner.other.front();
    EXPECT_EQ(stage5.value_type, refused) << "validation: " << described(one);
    EXPECT_EQ(planner.value_type, refused) << "the compile: " << described(one);
    EXPECT_EQ(stage5.accepted, !refused) << described(one);
    EXPECT_EQ(planner.accepted, !refused) << described(one);
}

// Every value type of 4.7 on an enumeration and on a double point: only
// int64 is accepted, by both sides.
TEST(CodeParity, ValidationAndTheCompileAgreeOnEveryValueType) {
    for (const bool enumeration : {true, false}) {
        for (const std::string_view type :
             {"int64", "uint64", "float64", "bool", "string"}) {
            expect_agreement(
                Case{.enumeration = enumeration, .value_type = type},
                type != "int64");
        }
    }
}

}  // namespace
}  // namespace scada::drv_modbus
