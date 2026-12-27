// Validation against the Modbus `configure` on the same `field` addresses
// (#136 c21.8, D-394): a field takes an integer raw type and ends within its
// bits (configuration schemas A.2). Stage 5 of `scada-conf` refuses any
// other as CF-603; the framework's compile, with the Modbus protocol,
// refuses it in `bind_field` (CF-641, the backstop). Each case is written
// twice, as a tree for validation and as the expanded file the compile
// reads, and both must give the same answer.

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

// The schema's last bit (`field` is 0 to 63); past it is CF-204, not here.
constexpr unsigned SCHEMA_LAST_BIT = 63;

struct Case {
    std::string_view type;
    unsigned hi = 0;
};

// The point's line, at `indent`: one holding register value of `type` with
// `field: [0, hi]`, and the byte an 8-bit type needs (A.2).
std::string point_line(const Case& one, std::string_view indent) {
    const bool eight = one.type == "int8" || one.type == "uint8";
    return std::string(indent) +
           "- { name: p, address: { table: holding, register: 1, type: " +
           std::string(one.type) + ", field: [0, " + std::to_string(one.hi) +
           "]" + (eight ? ", byte: low" : "") + " } }\n";
}

std::string described(const Case& one) {
    return point_line(one, "");
}

// What one side said: accepted, refused for the field, or refused for
// something else, which the table must not hold.
struct Answer {
    bool accepted = false;
    bool field = false;
    std::vector<std::string> other;
};

bool contains(const std::string& line, std::string_view text) {
    return line.find(text) != std::string::npos;
}

Answer validated(const Case& one) {
    Answer answer;
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-drv-modbus-field-");
    if (!temp) {
        ADD_FAILURE() << "no temporary directory";
        return answer;
    }
    // `bit_order` is a template's key (A.2), so the point is a template's.
    const std::string templ =
        "template: t1\n"
        "protocol: modbus\n"
        "bit_order: lsb0\n"
        "points:\n" +
        point_line(one, "  ");
    const std::string channel =
        "channel:\n"
        "  name: c1\n"
        "  type: tcp\n"
        "  host: 192.0.2.1\n"
        "devices:\n"
        "  - { name: ps1.d1, template: t1, unit_id: 1 }\n";
    for (const auto& [path, content] :
         {std::pair<std::string, std::string>{
              "system.yaml",
              "unit: { id: site-0042, name: Test unit }\n"
              "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
          {"templates/t1.yaml", templ},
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
        if (contains(line, "CF-603") &&
            (contains(line, "is wider than") ||
             contains(line, "a field takes an integer raw type"))) {
            answer.field = true;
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
        // `bind_field`'s refusals: a bound past the width, or a field on a
        // type that takes none.
        if (contains(line, "field")) {
            answer.field = true;
        } else {
            answer.other.push_back(line);
        }
    }
    return answer;
}

// Every integer type at `hi` = width - 1 and at `hi` = width (to bit 63,
// the schema's bound), and each other type a field may name; each with
// whether it is refused.
std::vector<std::pair<Case, bool>> all_cases() {
    std::vector<std::pair<Case, bool>> cases;
    for (const auto& [type, bits] :
         {std::pair<std::string_view, unsigned>{"int8", 8},
          {"uint8", 8},
          {"int16", 16},
          {"uint16", 16},
          {"int32", 32},
          {"uint32", 32},
          {"int64", 64},
          {"uint64", 64}}) {
        cases.emplace_back(Case{.type = type, .hi = bits - 1}, false);
        if (bits <= SCHEMA_LAST_BIT) {
            cases.emplace_back(Case{.type = type, .hi = bits}, true);
        }
    }
    for (const std::string_view type : {"float32", "float64", "bool"}) {
        cases.emplace_back(Case{.type = type, .hi = 3}, true);
    }
    return cases;
}

// Both sides accept the case, or both refuse it for the field only.
void expect_agreement(const Case& one, bool refused) {
    const Answer stage5 = validated(one);
    const Answer planner = compiled(one);
    EXPECT_TRUE(stage5.other.empty()) << described(one) << stage5.other.front();
    EXPECT_TRUE(planner.other.empty())
        << described(one) << planner.other.front();
    EXPECT_EQ(stage5.field, refused) << "validation: " << described(one);
    EXPECT_EQ(planner.field, refused) << "the compile: " << described(one);
    EXPECT_EQ(stage5.accepted, !refused) << described(one);
    EXPECT_EQ(planner.accepted, !refused) << described(one);
}

TEST(FieldParity, ValidationAndTheCompileAgreeOnEveryRawType) {
    for (const auto& [one, refused] : all_cases()) {
        expect_agreement(one, refused);
    }
}

}  // namespace
}  // namespace scada::drv_modbus
