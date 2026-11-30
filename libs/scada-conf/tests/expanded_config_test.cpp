// The expanded files (configuration schemas contract 13.3; decision D-192):
// conformance tests 21 and 23, the limits of 13.3 and CF-1016, and the
// loader's refusals. Invented names only.

#include "scada/conf/expanded_config.h"

#include "expand_cases.h"
#include "expanded_compare.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/schema.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/types.h"
#include "scada/conf/validate.h"
#include "scada/test/temp_directory.h"
#include "tag_set_cases.h"
#include "validate_internal.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <ios>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

constexpr std::string_view METER =
    "template: meter_b\nprotocol: modbus\npoints:\n"
    "  - { name: c1, access: rw, storage: volatile, address: { table: coil, "
    "register: 10 } }\n"
    "  - { name: c2, access: rw, storage: volatile, address: { table: coil, "
    "register: 11 } }\n"
    "  - { name: c3, access: rw, storage: volatile, address: { table: coil, "
    "register: 12 } }\n"
    "  - { name: danger, access: rw, storage: volatile, dangerous: true, "
    "address: { table: coil, register: 20 } }\n"
    "  - { name: sp, access: rw, storage: volatile, address: { table: "
    "holding, register: 2, type: uint16 } }\n"
    "  - { name: brk, kind: double_point, access: wo, storage: volatile, "
    "address: { write: { on: { table: holding, register: 60, value: 1 }, "
    "off: { table: holding, register: 61, value: 1 } } } }\n"
    "  - { name: whole, scale: { gain: 10 }, address: { table: holding, "
    "register: 3, type: uint16 } }\n"
    "  - { name: real, scale: { gain: 10.0 }, address: { table: holding, "
    "register: 4, type: int16 } }\n"
    "  - name: energy\n"
    "    value_type: uint64\n"
    "    address: { table: holding, register: 20, type: uint64 }\n"
    "    kind: counter\n"
    "    counter: { limit: 0xFFFFFFFFFFFFFFFF, at_limit: wrap, on_decrease: "
    "hold }\n";

constexpr std::string_view IO_TEMPLATE =
    "template: io_b\nprotocol: io\npoints:\n"
    "  - { name: lamp, access: rw, storage: volatile, address: { line: 1, "
    "direction: output, at_start: safe } }\n";

constexpr std::string_view IO_CHANNEL =
    "channel: { name: local, backend: gpio, chip: gpiochip0 }\n"
    "devices:\n  - { name: ps1.io, template: io_b }\n";

// The outputs of conformance test 23, one per default the table gives.
constexpr std::string_view OUTPUTS =
    "outputs:\n"
    // A remote switching output, safe_state off: safe after 30 s, hold at
    // a stop.
    "  - { name: ps1.a, area: ps1, kind: single, target: ps1.m1.c1, "
    "no_feedback: true, interlocks: [], safe_state: off }\n"
    // safe_state hold: hold for both.
    "  - { name: ps1.b, area: ps1, kind: single, target: ps1.m1.c2, "
    "no_feedback: true, interlocks: [], safe_state: hold }\n"
    // A dangerous target: hold for both.
    "  - { name: ps1.c, area: ps1, kind: single, target: ps1.m1.danger, "
    "no_feedback: true, interlocks: [], safe_state: hold }\n"
    // A setpoint: hold for both.
    "  - { name: ps1.d, area: ps1, kind: setpoint, target: ps1.m1.sp, "
    "no_feedback: true, safe_state: { value: 0 } }\n"
    // scada-io: safe at a stop and at once on control loss.
    "  - { name: ps1.e, area: ps1, kind: single, target: ps1.io.lamp, "
    "no_feedback: true, interlocks: [], safe_state: off }\n"
    // Written: hold on control loss although safe_state is on (CW-721).
    "  - { name: ps1.f, area: ps1, kind: single, target: ps1.m1.c3, "
    "no_feedback: true, interlocks: [], safe_state: on, on_control_loss: { "
    "action: hold } }\n"
    // A double output, safe_state off: as a single.
    "  - { name: ps1.g, area: ps1, kind: double, target: ps1.m1.brk, "
    "no_feedback: true, interlocks: { on: [], off: [] }, safe_state: off "
    "}\n";

Files test_tree(bool with_io = true) {
    Files files{
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"templates/meter_b.yaml", std::string(METER)},
        {"drivers/modbus/line1.yaml",
         channel("  - name: ps1.m1\n    template: meter_b\n    unit_id: 1\n")},
    };
    if (with_io) {
        files.emplace("templates/io_b.yaml", std::string(IO_TEMPLATE));
        files.emplace("drivers/io/local.yaml", std::string(IO_CHANNEL));
        files.emplace("outputs/ps1.yaml", std::string(OUTPUTS));
    }
    return files;
}

constexpr std::uint16_t CW_HOLDS_ON_CONTROL_LOSS = 721;
constexpr std::uint16_t CF_A_PROTOCOL_CODE = 650;

// The validation of `files` on the test unit (or offline), with stage 7
// following `hooks`.
Result<Validation> validate_files(const Files& files,
                                  const StageSevenHooks& hooks,
                                  bool offline = false) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-conf-expanded-");
    if (!temp) {
        return Status(StatusCode::INTERNAL, "no temporary directory");
    }
    Files all = files;
    all.try_emplace("system.yaml", SYSTEM);
    for (const auto& [path, content] : all) {
        const fs::path full = temp->path() / path;
        fs::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
    }
    const FixedUidLookup lookup(unit_users());
    return validate_and_expand_with(
        temp->path(), offline ? Users::offline() : Users::on_unit(lookup), {},
        {}, SchemaSet::builtin(), {}, hooks);
}

// The configurations of a tree, kept, and their texts; `ok` false, with a
// failure added, when the tree did not validate without an error.
struct Expanded {
    std::vector<ExpandedConfig> configs;
    std::vector<ExpandedFile> files;
    Report report;
    bool ok = false;
};

Expanded expanded_of(const Files& files, bool offline = false) {
    std::vector<ExpandedConfig> kept;
    StageSevenHooks hooks;
    hooks.keep = &kept;
    Result<Validation> validation = validate_files(files, hooks, offline);
    if (!validation.ok()) {
        ADD_FAILURE() << validation.status().message();
        return {};
    }
    Validation& done = validation.value();
    for (const Diagnostic& error : done.report.errors) {
        ADD_FAILURE() << format(error);
    }
    const bool valid = done.report.error_count == 0 &&
                       kept.size() == done.expanded_files.size();
    return Expanded{.configs = std::move(kept),
                    .files = std::move(done.expanded_files),
                    .report = std::move(done.report),
                    .ok = valid};
}

// The configuration of `process`, or nullptr.
const ExpandedConfig* config_of(const Expanded& expanded,
                                std::string_view process) {
    for (const ExpandedConfig& config : expanded.configs) {
        if (config.process == process) {
            return &config;
        }
    }
    return nullptr;
}

// The node at `path` below the root of `config`: a key names a map entry,
// a number in brackets a sequence item. The root, with a failure added,
// when there is none.
NodeId at(const ExpandedConfig& config,
          std::initializer_list<std::string_view> path) {
    const Document& document = config.tree.document;
    NodeId node = document.root();
    for (const std::string_view step : path) {
        std::optional<NodeId> next;
        if (!step.empty() && step.front() == '[') {
            const std::size_t index =
                std::stoul(std::string(step.substr(1, step.size() - 2)));
            if (document.kind(node) == NodeKind::SEQUENCE &&
                index < document.items(node).size()) {
                next = document.items(node)[index];
            }
        } else {
            next = document.find(node, step);
        }
        if (!next.has_value()) {
            ADD_FAILURE() << "no node " << step;
            return document.root();
        }
        node = next.value();
    }
    return node;
}

std::string_view text_at(const ExpandedConfig& config,
                         std::initializer_list<std::string_view> path) {
    return config.tree.document.text(at(config, path));
}

// The point `name` of the first device of the first channel.
NodeId point_named(const ExpandedConfig& config, std::string_view name) {
    const Document& document = config.tree.document;
    for (const NodeId point : document.items(
             at(config, {"channels", "[0]", "devices", "[0]", "points"}))) {
        if (document.text(document.find(point, "name").value_or(point)) ==
            name) {
            return point;
        }
    }
    ADD_FAILURE() << "no point " << name;
    return document.root();
}

// The scalar at `key` of `map`, or the map with a failure added.
NodeId child(const ExpandedConfig& config, NodeId map, std::string_view key) {
    const std::optional<NodeId> found = config.tree.document.find(map, key);
    if (!found.has_value()) {
        ADD_FAILURE() << "no key " << key;
        return map;
    }
    return found.value();
}

// The names of the items of `outputs`.
std::vector<std::string> output_names(const ExpandedConfig& config) {
    std::vector<std::string> names;
    const Document& document = config.tree.document;
    const std::optional<NodeId> outputs =
        document.find(document.root(), "outputs");
    if (!outputs.has_value()) {
        return names;
    }
    for (const NodeId output : document.items(outputs.value())) {
        names.emplace_back(document.text(child(config, output, "name")));
    }
    return names;
}

// The fail-safe actions conformance test 23 expects.
FailSafeActions remote() {
    return {.on_shutdown = "hold",
            .on_control_loss = "safe",
            .control_loss_after = "30s",
            .on_generation_change = "hold"};
}
FailSafeActions held() {
    return {.on_shutdown = "hold",
            .on_control_loss = "hold",
            .control_loss_after = "",
            .on_generation_change = "hold"};
}
FailSafeActions local_io() {
    return {.on_shutdown = "safe",
            .on_control_loss = "safe",
            .control_loss_after = "0s",
            .on_generation_change = "hold"};
}

// --- What a process gets ---------------------------------------------------

TEST(ExpandedFiles, OneFilePerProcessThatLoadsOne) {
    const Expanded expanded = expanded_of(test_tree());
    ASSERT_TRUE(expanded.ok);
    ASSERT_EQ(expanded.files.size(), 2U);
    EXPECT_EQ(expanded.files[0].process, "drv-modbus");
    EXPECT_EQ(expanded.files[1].process, "io");
}

TEST(ExpandedFiles, EachProcessGetsTheChannelsOfItsProtocol) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* modbus = config_of(expanded, "drv-modbus");
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_TRUE(modbus != nullptr && local != nullptr);
    EXPECT_EQ(modbus->tree.document.items(at(*modbus, {"channels"})).size(),
              1U);
    EXPECT_EQ(text_at(*modbus, {"channels", "[0]", "protocol"}), "modbus");
    EXPECT_EQ(text_at(*local, {"channels", "[0]", "protocol"}), "io");
}

TEST(ExpandedFiles, EachProcessGetsTheOutputsOfItsTargets) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* modbus = config_of(expanded, "drv-modbus");
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_TRUE(modbus != nullptr && local != nullptr);
    EXPECT_EQ(output_names(*modbus),
              (std::vector<std::string>{"ps1.a", "ps1.b", "ps1.c", "ps1.d",
                                        "ps1.f", "ps1.g"}));
    EXPECT_EQ(output_names(*local), std::vector<std::string>{"ps1.e"});
}

TEST(ExpandedFiles, TheHeader) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* modbus = config_of(expanded, "drv-modbus");
    ASSERT_NE(modbus, nullptr);
    EXPECT_TRUE(modbus->secrets.empty());
    EXPECT_EQ(modbus->writer, EXPANDED_WRITER);
    EXPECT_EQ(modbus->config_id.size(), 2 * SHA256_DIGEST_BYTES);
    EXPECT_EQ(modbus->config_hash.value_or("").size(), 2 * SHA256_DIGEST_BYTES);
}

TEST(ExpandedFiles, NoFileForAProtocolWithoutAChannel) {
    const Expanded expanded = expanded_of(test_tree(false));
    ASSERT_TRUE(expanded.ok);
    ASSERT_EQ(expanded.files.size(), 1U);
    EXPECT_EQ(expanded.files[0].process, "drv-modbus");
    // No output: no `outputs` key, and an empty fail-safe table.
    const Document& document = expanded.configs[0].tree.document;
    EXPECT_FALSE(document.find(document.root(), "outputs").has_value());
    EXPECT_TRUE(expanded.configs[0].fail_safe.empty());
}

TEST(ExpandedFiles, OfflineTheHashIsNull) {
    const Expanded expanded = expanded_of(test_tree(), true);
    ASSERT_TRUE(expanded.ok);
    ASSERT_FALSE(expanded.files.empty());
    EXPECT_FALSE(expanded.configs[0].config_hash.has_value());
    EXPECT_NE(expanded.files[0].text.find(R"("config_hash":null)"),
              std::string::npos);
    const Result<ExpandedConfig> loaded =
        load_expanded_config(expanded.files[0].text);
    ASSERT_TRUE(loaded.ok());
    EXPECT_FALSE(loaded.value().config_hash.has_value());
}

// --- Conformance test 23 (ruling O-12): the fail-safe defaults ------------

TEST(ExpandedFiles, TheFailSafeDefaultsOfAProtocolDriver) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* modbus = config_of(expanded, "drv-modbus");
    ASSERT_NE(modbus, nullptr);
    // ps1.a, a remote single with safe_state off; ps1.b, safe_state hold;
    // ps1.c, a dangerous target; ps1.d, a setpoint; ps1.f, hold written;
    // ps1.g, a double with safe_state off.
    EXPECT_EQ(modbus->fail_safe,
              (std::vector<FailSafeActions>{remote(), held(), held(), held(),
                                            held(), remote()}));
}

TEST(ExpandedFiles, TheFailSafeDefaultsOfScadaIo) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(local->fail_safe, std::vector<FailSafeActions>{local_io()});
}

// ps1.f writes `on_control_loss: { action: hold }` with safe_state on: it
// warns (CW-721) and the file keeps it as written.
TEST(ExpandedFiles, AWrittenHoldWarnsAndIsKept) {
    const Expanded expanded = expanded_of(test_tree());
    std::size_t warnings = 0;
    for (const Diagnostic& warning : expanded.report.warnings) {
        warnings += warning.code == CW_HOLDS_ON_CONTROL_LOSS ? 1 : 0;
    }
    EXPECT_EQ(warnings, 1U);
    const ExpandedConfig* modbus = config_of(expanded, "drv-modbus");
    ASSERT_NE(modbus, nullptr);
    EXPECT_EQ(text_at(*modbus, {"outputs", "[4]", "on_control_loss", "action"}),
              "hold");
}

TEST(ExpandedFiles, TheFailSafeTableReadsBack) {
    const Expanded expanded = expanded_of(test_tree());
    ASSERT_TRUE(expanded.ok);
    for (std::size_t i = 0; i < expanded.files.size(); ++i) {
        const Result<ExpandedConfig> loaded =
            load_expanded_config(expanded.files[i].text);
        ASSERT_TRUE(loaded.ok());
        EXPECT_EQ(loaded.value().fail_safe, expanded.configs[i].fail_safe);
    }
}

// --- Conformance test 21: the round trip -----------------------------------

TEST(ExpandedFiles, ReadBackEqualsTheConfigurationInMemory) {
    const Expanded expanded = expanded_of(test_tree());
    ASSERT_TRUE(expanded.ok);
    for (std::size_t i = 0; i < expanded.files.size(); ++i) {
        ExpandedLoadError error;
        const Result<ExpandedConfig> loaded =
            load_expanded_config(expanded.files[i].text, {}, &error);
        ASSERT_TRUE(loaded.ok()) << error.reason << " at " << error.offset;
        EXPECT_EQ(config_difference(loaded.value(), expanded.configs[i]), "");
        const Result<std::string> again = write_expanded_config(loaded.value());
        EXPECT_EQ(again.ok() ? again.value() : std::string(),
                  expanded.files[i].text);
    }
}

TEST(ExpandedFiles, ValuesKeepTheirWrittenFormAndType) {
    const Expanded expanded = expanded_of(test_tree(false));
    ASSERT_TRUE(expanded.ok);
    const Result<ExpandedConfig> loaded =
        load_expanded_config(expanded.files.at(0).text);
    ASSERT_TRUE(loaded.ok());
    const ExpandedConfig& config = loaded.value();
    const ScalarTypes& types = config.tree.types;
    const Document& document = config.tree.document;
    const NodeId whole = child(
        config, child(config, point_named(config, "whole"), "scale"), "gain");
    const NodeId real = child(
        config, child(config, point_named(config, "real"), "scale"), "gain");
    const NodeId limit =
        child(config, child(config, point_named(config, "energy"), "counter"),
              "limit");
    EXPECT_EQ(document.text(whole), "10");
    EXPECT_EQ(types.of(whole), ScalarType::INTEGER);
    EXPECT_EQ(document.text(real), "10.0");
    EXPECT_EQ(types.of(real), ScalarType::DECIMAL);
    EXPECT_EQ(document.text(limit), "0xFFFFFFFFFFFFFFFF");
    EXPECT_EQ(types.of(limit), ScalarType::INTEGER);
}

// A node from a template is placed at its instance with a note naming the
// template line, from the file as from validation (test 22's locations).
TEST(ExpandedFiles, ATemplateNodeIsPlacedAtItsInstance) {
    const Expanded expanded = expanded_of(test_tree(false));
    ASSERT_TRUE(expanded.ok);
    const ExpandedConfig& kept = expanded.configs.at(0);
    const Result<ExpandedConfig> loaded =
        load_expanded_config(expanded.files.at(0).text);
    ASSERT_TRUE(loaded.ok());
    const NodeId name = child(kept, point_named(kept, "c1"), "name");
    const std::string from_memory =
        format(expanded_diagnostic(kept.tree, CF_A_PROTOCOL_CODE, name,
                                   "protocol modbus: a test", "detail"));
    const std::string from_file =
        format(expanded_diagnostic(loaded.value().tree, CF_A_PROTOCOL_CODE,
                                   name, "protocol modbus: a test", "detail"));
    EXPECT_EQ(from_file, from_memory);
    EXPECT_EQ(from_file,
              "drivers/modbus/line1.yaml:7:11: error CF-650: protocol modbus: "
              "a test\n  from template templates/meter_b.yaml:4:13 (detail)");
}

// --- CF-1016: the limits on the file scada-conf writes ---------------------

// The one error of the tree of `test_tree(false)` validated under `limits`.
std::string limit_error(const ExpandedFileLimits& limits) {
    StageSevenHooks hooks;
    hooks.limits = limits;
    const Result<Validation> validation =
        validate_files(test_tree(false), hooks);
    if (!validation.ok() || validation.value().report.errors.size() != 1 ||
        !validation.value().expanded_files.empty()) {
        return "not one error, or a file written";
    }
    return format(validation.value().report.errors[0]);
}

constexpr std::string_view CF_1016_PREFIX =
    "system.yaml:1:1: error CF-1016: process drv-modbus: the expanded "
    "configuration has ";

TEST(ExpandedFiles, AFileOverALimitIsCF1016) {
    constexpr std::size_t FEW_NODES = 10;
    constexpr std::size_t FEW_BYTES = 100;
    const std::vector<
        std::pair<std::function<void(ExpandedFileLimits&)>, std::string_view>>
        cases{
            {[](ExpandedFileLimits& limits) { limits.nodes = FEW_NODES; },
             " nodes, the limit is 10"},
            {[](ExpandedFileLimits& limits) { limits.depth = 3; },
             " levels, the limit is 3"},
            {[](ExpandedFileLimits& limits) { limits.bytes = FEW_BYTES; },
             " bytes, the limit is 100"},
            {[](ExpandedFileLimits& limits) { limits.files = 1; },
             " files, the limit is 1"},
            {[](ExpandedFileLimits& limits) { limits.instances = 0; },
             " instances, the limit is 0"},
        };
    for (const auto& [change, unit] : cases) {
        ExpandedFileLimits limits;
        change(limits);
        const std::string line = limit_error(limits);
        EXPECT_TRUE(line.starts_with(CF_1016_PREFIX) && line.ends_with(unit))
            << line;
    }
}

// The configuration of `test_tree(false)` and its text.
struct OneFile {
    std::vector<ExpandedConfig> configs;
    std::string text;
};

OneFile one_file() {
    Expanded expanded = expanded_of(test_tree(false));
    if (!expanded.ok || expanded.files.size() != 1) {
        ADD_FAILURE() << "no file";
        return {};
    }
    return OneFile{.configs = std::move(expanded.configs),
                   .text = std::move(expanded.files[0].text)};
}

// The limits that `file` meets exactly.
ExpandedFileLimits exact_limits(const OneFile& file) {
    ExpandedFileLimits exact;
    const ExpandedMeasure size = measure(file.configs.at(0));
    exact.nodes = size.nodes;
    exact.depth = size.depth;
    exact.bytes = file.text.size();
    return exact;
}

TEST(ExpandedFiles, AtItsLimitsAFileIsWritten) {
    const OneFile file = one_file();
    ASSERT_FALSE(file.configs.empty());
    StageSevenHooks hooks;
    hooks.limits = exact_limits(file);
    const Result<Validation> validation =
        validate_files(test_tree(false), hooks);
    ASSERT_TRUE(validation.ok());
    EXPECT_EQ(validation.value().report.error_count, 0U);
    EXPECT_EQ(validation.value().expanded_files.size(), 1U);
}

TEST(ExpandedLoader, AtItsLimitsAFileIsReadAndOneBelowRefused) {
    const OneFile file = one_file();
    ASSERT_FALSE(file.configs.empty());
    const ExpandedFileLimits exact = exact_limits(file);
    EXPECT_TRUE(load_expanded_config(file.text, exact).ok());
    for (const auto change :
         {+[](ExpandedFileLimits& limits) { --limits.nodes; },
          +[](ExpandedFileLimits& limits) { --limits.depth; },
          +[](ExpandedFileLimits& limits) { --limits.bytes; }}) {
        ExpandedFileLimits less = exact;
        change(less);
        EXPECT_EQ(load_expanded_config(file.text, less).status().code(),
                  StatusCode::OUT_OF_RANGE);
    }
}

// --- The loader's refusals --------------------------------------------------

// A small valid file to change: io, one channel, one output.
std::string small_file() {
    const Expanded expanded = expanded_of(test_tree());
    if (!expanded.ok || expanded.files.size() != 2) {
        ADD_FAILURE() << "no file";
        return {};
    }
    return expanded.files[1].text;
}

TEST(ExpandedLoader, ACutShortFileIsRefusedAtEveryLength) {
    const std::string text = small_file();
    ASSERT_TRUE(load_expanded_config(text).ok());
    // The last byte is the line break after the object, which the format
    // allows to be missing.
    for (std::size_t length = 0; length + 1 < text.size(); ++length) {
        EXPECT_FALSE(
            load_expanded_config(std::string_view(text).substr(0, length)).ok())
            << "length " << length;
    }
}

// `text` with its first `from` replaced by `replacement`.
std::string changed(std::string text, std::string_view from,
                    std::string_view replacement) {
    const std::size_t found = text.find(from);
    if (found == std::string::npos) {
        ADD_FAILURE() << "not in the file: " << from;
        return text;
    }
    text.replace(found, from.size(), replacement);
    return text;
}

StatusCode refusal(std::string_view text) {
    const Result<ExpandedConfig> loaded = load_expanded_config(text);
    return loaded.ok() ? StatusCode::OK : loaded.status().code();
}

TEST(ExpandedLoader, RefusesAnotherFormatOrVersion) {
    const std::string text = small_file();
    ASSERT_FALSE(text.empty());
    constexpr std::string_view VERSION = R"("format_version":"1")";
    EXPECT_EQ(refusal(changed(text, VERSION, R"("format_version":"2")")),
              StatusCode::UNSUPPORTED);
    EXPECT_EQ(refusal(changed(text, VERSION, R"("format_version":"0")")),
              StatusCode::UNSUPPORTED);
    EXPECT_EQ(refusal(changed(text, "scada-expanded", "scada-tag-set")),
              StatusCode::DATA_CORRUPT);
    // The format version as a JSON number.
    EXPECT_EQ(refusal(changed(text, VERSION, R"("format_version":1)")),
              StatusCode::DATA_CORRUPT);
}

TEST(ExpandedLoader, RefusesAFileOutsideTheFormat) {
    const std::string text = small_file();
    ASSERT_FALSE(text.empty());
    const std::vector<std::pair<std::string_view, std::string_view>> changes{
        // The keys in another order, or one more.
        {R"("writer":)", R"("writeR":)"},
        {R"("secrets":[])", R"("secrets":[],"extra":[])"},
        // A process name, an id or a hash of the wrong form.
        {R"("process":"io")", R"("process":"IO")"},
        {R"("config_id":")", R"("config_id":"g)"},
        {R"("config_hash":")", R"("config_hash":"0)"},
        // A secret name of the wrong form.
        {R"("secrets":[])", R"("secrets":["a b"])"},
        // A file name outside the tree's grammar.
        {R"("files":[")", R"("files":["../x.yaml",")"},
        // A fail-safe action that does not exist; a table of another
        // length than `outputs`; an `after` that is no duration.
        {R"(["safe","safe","0s","hold"])", R"(["stop","safe","0s","hold"])"},
        {R"(["safe","safe","0s","hold"])",
         R"(["safe","safe","0s","hold"],["safe","safe","0s","hold"])"},
        {R"(["safe","safe","0s","hold"])", R"(["safe","safe","zero","hold"])"},
        // A position outside the file table, an instance outside its table.
        {R"("mf0:1.1")", R"("mf99:1.1")"},
        {R"("mf0:1.1")", R"("mf0:i7:1.1")"},
        // The root without its file.
        {R"("mf0:1.1")", R"("m1.1")"},
        // A line of 0, a leading zero, a column missing.
        {R"("mf0:1.1")", R"("mf0:0.1")"},
        {R"("mf0:1.1")", R"("mf0:01.1")"},
        {R"("mf0:1.1")", R"("mf0:1.")"},
        // A scalar without its space, a collection with text after it.
        {R"("nP1.1 channels")", R"("nP1.1")"},
        {R"("s1.1")", R"("s1.1 x")"},
        // A collection where a key must be.
        {R"("nP1.1 channels")", R"(["m1.1"])"},
        // A type or style letter that does not exist; a verbatim key.
        {R"("nP)", R"("qP)"},
        {R"("nP)", R"("nQ)"},
        {R"("nP)", R"("nPv)"},
        // Counts that do not match the nodes.
        {R"("counts":[")", R"("counts":["1)"},
    };
    for (const auto& [from, replacement] : changes) {
        EXPECT_NE(refusal(changed(text, from, replacement)), StatusCode::OK)
            << from << " -> " << replacement;
    }
}

TEST(ExpandedLoader, RefusesADuplicateKeyInAMap) {
    const std::string text = small_file();
    ASSERT_FALSE(text.empty());
    // The root's `channels` key written a second time instead of `outputs`.
    EXPECT_EQ(refusal(changed(text, R"( outputs")", R"( channels")")),
              StatusCode::DATA_CORRUPT);
}

TEST(ExpandedLoader, LimitsOfTheHeaderAndOfScalars) {
    const std::string text = small_file();
    ASSERT_FALSE(text.empty());
    constexpr std::size_t SHORT = 4;  // "gpiochip0" and "channels" are longer
    for (const auto change :
         {+[](ExpandedFileLimits& limits) { limits.scalar_bytes = SHORT; },
          +[](ExpandedFileLimits& limits) { limits.key_bytes = SHORT; },
          +[](ExpandedFileLimits& limits) { limits.files = 1; },
          +[](ExpandedFileLimits& limits) { limits.instances = 0; },
          +[](ExpandedFileLimits& limits) { limits.outputs = 0; }}) {
        ExpandedFileLimits limits;
        change(limits);
        EXPECT_EQ(load_expanded_config(text, limits).status().code(),
                  StatusCode::OUT_OF_RANGE);
    }
}

// A header that counts more nodes than the file can hold is refused before
// anything is reserved: no small file makes the loader take much memory.
TEST(ExpandedLoader, CountsBeyondTheFileAreRefused) {
    const std::string text = small_file();
    constexpr std::string_view COUNTS = R"("counts":[")";
    const std::size_t found = text.find(COUNTS);
    ASSERT_NE(found, std::string::npos);
    const std::size_t first = found + COUNTS.size();
    std::string many = text;
    many.replace(first, text.find('"', first) - first, "7000000");
    EXPECT_EQ(refusal(many), StatusCode::DATA_CORRUPT);
}

TEST(ExpandedWriter, RefusesWhatCannotBeReadBack) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_NE(local, nullptr);
    EXPECT_TRUE(write_expanded_config(*local).ok());
    constexpr std::uint32_t NO_SUCH_INSTANCE = 9;
    const std::vector<std::function<void(ExpandedConfig&)>> changes{
        [](ExpandedConfig& config) { config.process = "IO"; },
        [](ExpandedConfig& config) { config.config_id = "abc"; },
        [](ExpandedConfig& config) { config.config_hash = "abc"; },
        [](ExpandedConfig& config) { config.secrets = {"a b"}; },
        [](ExpandedConfig& config) { config.fail_safe.clear(); },
        [](ExpandedConfig& config) {
            config.fail_safe.at(0).on_shutdown = "stop";
        },
        [](ExpandedConfig& config) {
            config.tree.instances.at(0).file = "x.yaml";
        },
        [](ExpandedConfig& config) {
            config.tree.instance_of.at(1) = NO_SUCH_INSTANCE;
        },
    };
    for (const auto& change : changes) {
        ExpandedConfig config = *local;
        change(config);
        EXPECT_FALSE(write_expanded_config(config).ok());
    }
}

}  // namespace
}  // namespace scada::conf
