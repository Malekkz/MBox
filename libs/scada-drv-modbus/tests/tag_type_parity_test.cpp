// The tag set against the framework's compile on every Modbus raw type
// (#136 c21.9 P4, D-398): a point's tag in the tag set that `scada-conf`
// writes must have the type that the compile gives the same point, since
// the driver's start refuses a tag of another type (`resolve_owned`). One
// tree with a point of each raw type and no `value_type`, so each type is
// derived (configuration schemas 4.7, A.2); the compile reads the expanded
// file that `scada-conf` wrote for it.

#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace scada::drv_modbus {
namespace {

namespace fs = std::filesystem;

// Each raw type, the keys its address needs, and the type CS derives;
// `mod10k` of each `count` (2 to 4: 1 is the schema's CF-204), int64
// whatever its count (D-398).
struct RawType {
    std::string_view name;
    std::string_view keys;
    std::string_view derived;
};

constexpr std::array<RawType, 18> RAW_TYPES{{
    {"bool", "table: coil", "bool"},
    {"int8", "table: holding, type: int8, byte: low", "int64"},
    {"uint8", "table: holding, type: uint8, byte: low", "int64"},
    {"int16", "table: holding, type: int16", "int64"},
    {"uint16", "table: holding, type: uint16", "int64"},
    {"int32", "table: holding, type: int32", "int64"},
    {"uint32", "table: holding, type: uint32", "int64"},
    {"int64", "table: holding, type: int64", "int64"},
    {"uint64", "table: holding, type: uint64", "uint64"},
    {"float32", "table: holding, type: float32", "float64"},
    {"float64", "table: holding, type: float64", "float64"},
    {"string", "table: holding, type: string, length: 4", "string"},
    {"bytes", "table: holding, type: bytes, length: 4", "string"},
    {"mod10k_2", "table: holding, type: mod10k, count: 2", "int64"},
    {"mod10k_3", "table: holding, type: mod10k, count: 3", "int64"},
    {"mod10k_4", "table: holding, type: mod10k, count: 4", "int64"},
    {"epoch", "table: holding, type: epoch, width: 32, resolution: 1s",
     "int64"},
    {"datetime",
     "table: holding, type: datetime, fields: [year, month, day, hour, "
     "minute, second]",
     "int64"},
}};

// Points ten registers apart, so that none overlaps another.
constexpr unsigned REGISTER_STRIDE = 10;

std::string type_name(tag::TagType type) {
    switch (type) {
        case tag::TagType::BOOL:
            return "bool";
        case tag::TagType::INT64:
            return "int64";
        case tag::TagType::UINT64:
            return "uint64";
        case tag::TagType::FLOAT64:
            return "float64";
        case tag::TagType::STRING:
            return "string";
    }
    return "?";
}

std::map<std::string, std::string> written_files() {
    std::string points;
    unsigned reg = 1;
    for (const RawType& raw : RAW_TYPES) {
        points += "      - { name: " + std::string(raw.name) + ", address: { " +
                  std::string(raw.keys) + ", register: " + std::to_string(reg) +
                  " } }\n";
        reg += REGISTER_STRIDE;
    }
    return {{"system.yaml",
             "unit: { id: site-0042, name: Test unit }\n"
             "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
            {"drivers/modbus/c1.yaml",
             "channel: { name: c1, type: tcp, host: 192.0.2.1 }\n"
             "devices:\n"
             "  - name: ps1.d1\n"
             "    unit_id: 1\n"
             "    points:\n" +
                 points}};
}

// The type of each point's tag, by raw type: in the tag set, and as the
// compile gives it from scada-conf's own expanded file.
struct Types {
    std::map<std::string, std::string> tag_set;
    std::map<std::string, std::string> compiled;
};

Types types_of_tree() {
    Types out;
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-drv-modbus-tag-type-");
    if (!temp) {
        ADD_FAILURE() << "no temporary directory";
        return out;
    }
    for (const auto& [path, content] : written_files()) {
        const fs::path full = temp->path() / path;
        fs::create_directories(full.parent_path());
        std::ofstream file(full, std::ios::binary);
        file << content;
    }
    const Result<conf::Validation> validation =
        conf::validate_and_expand(temp->path(), conf::Users::offline());
    if (!validation.ok() || !validation.value().report.errors.empty() ||
        !validation.value().tag_set) {
        ADD_FAILURE() << "the tree does not validate";
        return out;
    }
    for (const tag::TagDefinition& tag :
         validation.value().tag_set->tag_set.tags) {
        if (tag.name.starts_with("ps1.d1.")) {
            out.tag_set[tag.name.substr(std::string_view("ps1.d1.").size())] =
                type_name(tag.type);
        }
    }
    for (const conf::ExpandedFile& file : validation.value().expanded_files) {
        if (file.process != "drv-modbus") {
            continue;
        }
        Result<conf::ExpandedConfig> loaded =
            conf::load_expanded_config(file.text, "drv-modbus");
        if (!loaded.ok()) {
            ADD_FAILURE() << loaded.status().message();
            return out;
        }
        const ModbusProtocol protocol;
        driver::CompiledConfig config;
        conf::Diagnostics errors;
        if (!driver::compile_config(
                 driver::CompileSource{.file = &loaded.value()}, protocol,
                 config, errors)
                 .ok()) {
            ADD_FAILURE() << "scada-conf's expanded file does not compile";
            return out;
        }
        for (const driver::CompiledChannel& channel : config.channels) {
            for (const driver::CompiledDevice& device : channel.devices) {
                for (const driver::CompiledPoint& point : device.points) {
                    out.compiled[point.name] = type_name(point.rules.tag_type);
                }
            }
        }
    }
    return out;
}

// The driver starts only when the two agree; and each is the type CS
// derives (epoch and datetime INT64 ns, A.2).
TEST(TagTypeParity, TheTagSetAndTheCompileAgreeOnEveryRawType) {
    const Types types = types_of_tree();
    std::map<std::string, std::string> expected;
    for (const RawType& raw : RAW_TYPES) {
        expected[std::string(raw.name)] = std::string(raw.derived);
    }
    EXPECT_EQ(types.tag_set, types.compiled);
    EXPECT_EQ(types.compiled, expected);
}

}  // namespace
}  // namespace scada::drv_modbus
