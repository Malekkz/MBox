// The tag set and the driver agree on the type of every `io` point (D-361):
// a tree is validated by `scada-conf`, and its expanded file for process
// `io` is compiled by the framework with the I/O HAL, as `scada-io` does at
// its start. Each point's tag in the tag set (stage 6) has the type the
// compile derives (4.7), for a `gpio` line, an `iio` channel, and a
// simulator line and channel, none of which gives `value_type`. A simulator
// line is a digital line "as for `gpio`" (B.3): BOOL on both sides.

#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/driver/compiled.h"
#include "scada/driver/load.h"
#include "scada/driver/transport.h"
#include "scada/io/io_hal.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io {
namespace {

namespace fs = std::filesystem;

using Files = std::map<std::string, std::string>;

constexpr std::string_view SYSTEM =
    "unit: { id: site-0042, name: Test unit }\n"
    "time: { timezone: Etc/UTC, sync: { mode: none } }\n";

class Clock final : public driver::Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return 0;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return 0;
    }
};

std::string all_of(const std::vector<conf::Diagnostic>& diagnostics) {
    std::ostringstream out;
    for (const conf::Diagnostic& each : diagnostics) {
        out << conf::format(each) << "\n";
    }
    return out.str();
}

// The tree of `files`, with a system.yaml and an area `ps1`, validated
// offline.
Result<conf::Validation> validated(const Files& files) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-io-tag-type-");
    if (!temp) {
        return Status(StatusCode::INTERNAL, "no temporary directory");
    }
    Files all = files;
    all.try_emplace("system.yaml", SYSTEM);
    all.try_emplace("areas.yaml", "areas:\n  ps1: { description: Station }\n");
    for (const auto& [path, content] : all) {
        const fs::path full = temp->path() / path;
        fs::create_directories(full.parent_path());
        std::ofstream(full, std::ios::binary) << content;
    }
    return conf::validate_and_expand(temp->path(), conf::Users::offline());
}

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

// Each io point's tag type, from the tag set and from the compile, by tag
// name; a failure is added when either side cannot be had.
struct Types {
    std::map<std::string, std::string> tag_set;
    std::map<std::string, std::string> compiled;
};

Types types_of(const Files& files) {
    Types out;
    const Result<conf::Validation> validation = validated(files);
    if (!validation.ok()) {
        ADD_FAILURE() << validation.status().message();
        return out;
    }
    const conf::Validation& result = validation.value();
    if (!result.report.errors.empty() || !result.tag_set) {
        ADD_FAILURE() << "validation refused the tree:\n"
                      << all_of(result.report.errors);
        return out;
    }
    const conf::ExpandedFile* io_file = nullptr;
    for (const conf::ExpandedFile& file : result.expanded_files) {
        if (file.process == "io") {
            io_file = &file;
        }
    }
    if (io_file == nullptr) {
        ADD_FAILURE() << "no expanded file for process io";
        return out;
    }
    Result<conf::ExpandedConfig> loaded =
        conf::load_expanded_config(io_file->text, "io");
    if (!loaded.ok()) {
        ADD_FAILURE() << loaded.status().message();
        return out;
    }
    const Clock clock;
    const IoHal hal(clock, nullptr);
    const driver::DirectoryZones zones{std::string(driver::zone_directory())};
    const driver::FileCompile compiled = driver::compile_file(
        std::make_unique<conf::ExpandedConfig>(std::move(loaded).value()), hal,
        zones);
    if (!compiled.status.ok() || !compiled.config) {
        ADD_FAILURE() << "the compile refused the file: "
                      << compiled.status.message() << "\n"
                      << all_of(compiled.report.errors);
        return out;
    }
    for (const driver::CompiledChannel& channel : compiled.config->channels) {
        for (const driver::CompiledDevice& device : channel.devices) {
            for (const driver::CompiledPoint& point : device.points) {
                out.compiled[device.name + "." + point.name] =
                    type_name(point.rules.tag_type);
            }
        }
    }
    for (const tag::TagDefinition& tag : result.tag_set->tag_set.tags) {
        if (out.compiled.contains(tag.name)) {
            out.tag_set[tag.name] = type_name(tag.type);
        }
    }
    return out;
}

// One channel of each backend, inputs only, no `value_type`. The simulator
// points give a `profile`, so that the tree is valid before D-361 too and
// only the types differ there.
Files one_of_each() {
    return {
        {"drivers/io/gpio1.yaml",
         "channel: { name: gpio1, backend: gpio, chip: board }\n"
         "devices:\n"
         "  - name: ps1.g1\n"
         "    points:\n"
         "      - { name: button, address: { line: 3, direction: input } }\n"},
        {"drivers/io/adc1.yaml",
         "channel: { name: adc1, backend: iio, device: adc0 }\n"
         "devices:\n"
         "  - name: ps1.a1\n"
         "    points:\n"
         "      - { name: level, address: { channel: in_voltage0 } }\n"},
        {"drivers/io/sim1.yaml",
         "channel: { name: sim1, backend: simulator }\n"
         "devices:\n"
         "  - name: ps1.s1\n"
         "    points:\n"
         "      - { name: button, address: { line: 3, direction: input, "
         "profile: { type: constant, value: 1 } } }\n"
         "      - { name: level, address: { channel: in0, profile: { type: "
         "ramp, max: 10, period: 1s } } }\n"},
    };
}

TEST(IoTagTypes, TheTagSetAndTheCompileAgreeOnEveryBackend) {
    const Types types = types_of(one_of_each());
    EXPECT_EQ(types.tag_set, types.compiled);
    const std::map<std::string, std::string> expected = {
        {"ps1.g1.button", "bool"},
        {"ps1.a1.level", "float64"},
        {"ps1.s1.button", "bool"},
        {"ps1.s1.level", "float64"},
    };
    EXPECT_EQ(types.compiled, expected);
}

// B.3: a simulator point without `profile` is `constant` 0, and an output
// takes none. Validation accepts both (D-361), and the types still agree.
TEST(IoTagTypes, ASimulatorTreeWithoutProfilesIsValid) {
    const Files files = {
        {"drivers/io/sim1.yaml",
         "channel: { name: sim1, backend: simulator }\n"
         "devices:\n"
         "  - name: ps1.s1\n"
         "    points:\n"
         "      - { name: button, address: { line: 3, direction: input } }\n"
         "      - { name: level, address: { channel: in0 } }\n"
         "      - { name: lamp, access: rw, storage: volatile, address: { "
         "line: 5, direction: output, at_start: safe } }\n"},
        {"outputs/lamps.yaml",
         "outputs:\n"
         "  - { name: ps1.lamp, area: ps1, kind: single, target: ps1.s1.lamp, "
         "no_feedback: true, interlocks: [], safe_state: off }\n"},
    };
    const Types types = types_of(files);
    EXPECT_EQ(types.tag_set, types.compiled);
    const std::map<std::string, std::string> expected = {
        {"ps1.s1.button", "bool"},
        {"ps1.s1.level", "float64"},
        {"ps1.s1.lamp", "bool"},
    };
    EXPECT_EQ(types.compiled, expected);
}

}  // namespace
}  // namespace scada::io
