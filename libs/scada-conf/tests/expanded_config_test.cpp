// The expanded files (configuration schemas contract 13.3; decision D-192):
// conformance tests 21 and 23, the limits of 13.3 and CF-1016, and the
// loader's refusals. Invented names only.

#include "scada/conf/expanded_config.h"

#include "expand_cases.h"
#include "expanded_compare.h"
#include "expanded_files.h"
#include "scada/common/fd.h"
#include "scada/common/json_strings.h"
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
#include "scada/conf/yaml.h"
#include "scada/test/temp_directory.h"
#include "tag_set_cases.h"
#include "validate_internal.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <ios>
#include <map>
#include <optional>
#include <span>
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
    "  - { name: c4, access: rw, storage: volatile, address: { table: coil, "
    "register: 13 } }\n"
    "  - { name: c5, access: rw, storage: volatile, address: { table: coil, "
    "register: 14 } }\n"
    "  - { name: c6, access: rw, storage: volatile, address: { table: coil, "
    "register: 15 } }\n"
    "  - { name: danger, access: rw, storage: volatile, dangerous: true, "
    "address: { table: coil, register: 20 } }\n"
    "  - { name: sp3, access: rw, storage: volatile, address: { table: "
    "holding, register: 5, type: uint16 } }\n"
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
    "direction: output, at_start: safe } }\n"
    "  - { name: horn, access: rw, storage: volatile, dangerous: true, "
    "address: { line: 6, direction: output, at_start: hold } }\n"
    "  - { name: p1, access: rw, storage: volatile, address: { line: 2, "
    "direction: output, at_start: hold } }\n"
    "  - { name: t1, access: rw, storage: volatile, address: { line: 3, "
    "direction: output, at_start: hold } }\n";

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
    // On a protocol driver, `safe_state: on` is a remote switching output
    // too (O-12), and so is an on-only output with it.
    "  - { name: ps1.h, area: ps1, kind: single, target: ps1.m1.c4, "
    "no_feedback: true, interlocks: [], safe_state: on }\n"
    "  - { name: ps1.j, area: ps1, kind: single, target: ps1.m1.c6, "
    "no_feedback: true, interlocks: [], on_only: true, safe_state: on }\n"
    // `safe` written on a generation change; the rest by the defaults.
    "  - { name: ps1.i, area: ps1, kind: single, target: ps1.m1.c5, "
    "no_feedback: true, interlocks: [], safe_state: off, "
    "on_generation_change: safe }\n"
    // `release` and `safe` written on a setpoint, the retry keys and the
    // latch's (D-401).
    "  - { name: ps1.k, area: ps1, kind: setpoint, target: ps1.m1.sp3, "
    "no_feedback: true, safe_state: { value: 0 }, limits: { release: { "
    "value: 1 } }, on_shutdown: release, on_control_loss: { action: safe, "
    "after: 10s, latch_after: 7, latch_window: 1h, latch_clear_after: 0s }, "
    "failsafe_retry: 10s, failsafe_max_refusals: 5 }\n"
    // On scada-io, whose default is safe: a dangerous target, a pulse and a
    // trigger hold, whatever the protocol. (A step needs a number, which no
    // line of scada-io is.)
    "  - { name: ps1.l, area: ps1, kind: single, target: ps1.io.horn, "
    "no_feedback: true, interlocks: [], safe_state: hold }\n"
    "  - { name: ps1.m, area: ps1, kind: pulse, target: ps1.io.p1, "
    "no_feedback: true, interlocks: [], safe_state: hold }\n"
    "  - { name: ps1.n, area: ps1, kind: trigger, target: ps1.io.t1, "
    "no_feedback: true, interlocks: [], safe_state: hold }\n"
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

// The fail-safe actions conformance test 23 expects of output `name`.
FailSafeActions actions(std::string name, std::string shutdown,
                        std::string loss, std::string after,
                        std::string generation = "hold",
                        std::string retry = "5s", std::string refusals = "3") {
    // The latch's defaults (D-401): 3 for a safe or release control-loss
    // action, 0 for hold.
    std::string latch = loss == "hold" ? "0" : "3";
    return {.output = std::move(name),
            .on_shutdown = std::move(shutdown),
            .on_control_loss = std::move(loss),
            .control_loss_after = std::move(after),
            .on_generation_change = std::move(generation),
            .failsafe_retry = std::move(retry),
            .failsafe_max_refusals = std::move(refusals),
            .latch_after = std::move(latch),
            .latch_window = "10m",
            .latch_clear_after = "30m"};
}
// `entry` with its latch as written (D-401).
FailSafeActions latched(FailSafeActions entry, std::string after,
                        std::string window, std::string clear) {
    entry.latch_after = std::move(after);
    entry.latch_window = std::move(window);
    entry.latch_clear_after = std::move(clear);
    return entry;
}
// A remote switching output (O-12): safe after 30 s, hold at a stop.
FailSafeActions remote(std::string name) {
    return actions(std::move(name), "hold", "safe", "30s");
}
FailSafeActions held(std::string name) {
    return actions(std::move(name), "hold", "hold", "");
}
// scada-io: safe at a stop and at once on control loss.
FailSafeActions local_io(std::string name) {
    return actions(std::move(name), "safe", "safe", "0s");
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
                                        "ps1.f", "ps1.h", "ps1.j", "ps1.i",
                                        "ps1.k", "ps1.g"}));
    EXPECT_EQ(output_names(*local),
              (std::vector<std::string>{"ps1.e", "ps1.l", "ps1.m", "ps1.n"}));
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
        load_expanded_config(expanded.files[0].text, "drv-modbus");
    ASSERT_TRUE(loaded.ok());
    EXPECT_FALSE(loaded.value().config_hash.has_value());
}

// --- Conformance test 23 (ruling O-12): the fail-safe defaults ------------

TEST(ExpandedFiles, TheFailSafeDefaultsOfAProtocolDriver) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* modbus = config_of(expanded, "drv-modbus");
    ASSERT_NE(modbus, nullptr);
    EXPECT_EQ(modbus->fail_safe,
              (std::vector<FailSafeActions>{
                  // A remote single with safe_state off.
                  remote("ps1.a"),
                  // safe_state hold; a dangerous target; a setpoint.
                  held("ps1.b"), held("ps1.c"), held("ps1.d"),
                  // hold written on control loss, as written.
                  held("ps1.f"),
                  // safe_state on, and an on-only output with it.
                  remote("ps1.h"), remote("ps1.j"),
                  // safe written on a generation change, the rest default.
                  actions("ps1.i", "hold", "safe", "30s", "safe"),
                  // release and safe written on a setpoint, and the retry.
                  latched(actions("ps1.k", "release", "safe", "10s", "hold",
                                  "10s", "5"),
                          "7", "1h", "0s"),
                  // A double with safe_state off.
                  remote("ps1.g")}));
}

TEST(ExpandedFiles, TheFailSafeDefaultsOfScadaIo) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(local->fail_safe,
              (std::vector<FailSafeActions>{local_io("ps1.e"),
                                            // A dangerous target, a pulse and a
                                            // trigger hold on scada-io too.
                                            held("ps1.l"), held("ps1.m"),
                                            held("ps1.n")}));
}

// `after` written without `action` is no valid tree (the schema requires
// `action`), so no file carries it.
TEST(ExpandedFiles, AnAfterWithoutAnActionIsRefused) {
    Files files = test_tree(false);
    files.emplace("outputs/ps1.yaml",
                  "outputs:\n  - { name: ps1.a, area: ps1, kind: single, "
                  "target: ps1.m1.c1, no_feedback: true, interlocks: [], "
                  "safe_state: off, on_control_loss: { after: 10s } }\n");
    const Result<Validation> validation = validate_files(files, {});
    ASSERT_TRUE(validation.ok());
    EXPECT_GT(validation.value().report.error_count, 0U);
    EXPECT_TRUE(validation.value().expanded_files.empty());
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
        const Result<ExpandedConfig> loaded = load_expanded_config(
            expanded.files[i].text, expanded.files[i].process);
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
        const Result<ExpandedConfig> loaded = load_expanded_config(
            expanded.files[i].text, expanded.files[i].process, {}, &error);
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
        load_expanded_config(expanded.files.at(0).text, "drv-modbus");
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
        load_expanded_config(expanded.files.at(0).text, "drv-modbus");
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
    EXPECT_TRUE(load_expanded_config(file.text, "drv-modbus", exact).ok());
    for (const auto change :
         {+[](ExpandedFileLimits& limits) { --limits.nodes; },
          +[](ExpandedFileLimits& limits) { --limits.depth; },
          +[](ExpandedFileLimits& limits) { --limits.bytes; }}) {
        ExpandedFileLimits less = exact;
        change(less);
        EXPECT_EQ(
            load_expanded_config(file.text, "drv-modbus", less).status().code(),
            StatusCode::OUT_OF_RANGE);
    }
}

// --- The loader's refusals --------------------------------------------------

// A small valid file to change: io, one channel, four outputs.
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
    ASSERT_TRUE(load_expanded_config(text, "io").ok());
    // The last byte is the line break after the object, which the format
    // allows to be missing.
    for (std::size_t length = 0; length + 1 < text.size(); ++length) {
        EXPECT_FALSE(
            load_expanded_config(std::string_view(text).substr(0, length), "io")
                .ok())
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

// The fail-safe entries of ps1.e and ps1.l in small_file().
constexpr std::string_view LAMP =
    R"(["ps1.e","safe","safe","0s","hold","5s","3","3","10m","30m"])";
constexpr std::string_view HORN =
    R"(["ps1.l","hold","hold","","hold","5s","3","0","10m","30m"])";

StatusCode refusal(std::string_view text) {
    const Result<ExpandedConfig> loaded = load_expanded_config(text, "io");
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
        {LAMP,
         R"(["ps1.e","stop","safe","0s","hold","5s","3","3","10m","30m"])"},
        {LAMP,
         R"(["ps1.e","safe","safe","0s","hold","5s","3","3","10m","30m"],)"
         R"(["ps1.e","safe","safe","0s","hold","5s","3","3","10m","30m"])"},
        {LAMP,
         R"(["ps1.e","safe","safe","zero","hold","5s","3","3","10m","30m"])"},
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
        EXPECT_EQ(load_expanded_config(text, "io", limits).status().code(),
                  StatusCode::OUT_OF_RANGE);
    }
}

// The largest text of a key and of any other scalar of `document`.
std::pair<std::size_t, std::size_t> longest_texts(const Document& document) {
    std::size_t key = 0;
    std::size_t scalar = 0;
    for (NodeId node = 0; node < document.size(); ++node) {
        if (document.kind(node) == NodeKind::SCALAR) {
            scalar = std::max(scalar, document.text(node).size());
        } else if (document.kind(node) == NodeKind::MAP) {
            for (const auto& entry : document.entries(node)) {
                key = std::max(key, document.text(entry.key).size());
            }
        }
    }
    return {key, scalar};
}

// Each limit of the file at the file's own figure passes, and one below
// it is OUT_OF_RANGE.
TEST(ExpandedLoader, AScalarKeyFileInstanceAndOutputLimitAtItsEdge) {
    const std::string text = small_file();
    const Result<ExpandedConfig> loaded = load_expanded_config(text, "io");
    ASSERT_TRUE(loaded.ok());
    const ExpandedConfig& config = loaded.value();
    const auto [key, scalar] = longest_texts(config.tree.document);
    ASSERT_GT(scalar, key);
    ExpandedFileLimits exact;
    exact.scalar_bytes = scalar;
    exact.key_bytes = key;
    exact.files = config.tree.document.files().size();
    exact.instances = config.tree.instances.size();
    exact.outputs = config.fail_safe.size();
    ASSERT_EQ(exact.outputs, 4U);
    EXPECT_TRUE(load_expanded_config(text, "io", exact).ok());
    for (const auto change :
         {+[](ExpandedFileLimits& limits) { --limits.scalar_bytes; },
          +[](ExpandedFileLimits& limits) { --limits.key_bytes; },
          +[](ExpandedFileLimits& limits) { --limits.files; },
          +[](ExpandedFileLimits& limits) { --limits.instances; },
          +[](ExpandedFileLimits& limits) { --limits.outputs; }}) {
        ExpandedFileLimits less = exact;
        change(less);
        EXPECT_EQ(load_expanded_config(text, "io", less).status().code(),
                  StatusCode::OUT_OF_RANGE);
    }
}

// The counts of the root of an expanded file, as recounted() makes them.
class Recount {
public:
    // One token of the file, with the reader's text.
    void take(json::Token token, std::string_view text) {
        switch (token) {
            case json::Token::KEY:
                in_root_ = text == "root";
                break;
            case json::Token::BEGIN_ARRAY:
                begin();
                break;
            case json::Token::END_ARRAY:
                end();
                break;
            case json::Token::STRING:
                string(text);
                break;
            default:
                break;
        }
    }

    [[nodiscard]] std::string counts() const {
        return "\"" + std::to_string(nodes_) + "\",\"" + std::to_string(text_) +
               "\",\"" + std::to_string(items_) + "\",\"" +
               std::to_string(entries_) + "\"";
    }

private:
    struct Open {
        bool headed = false;
        bool map = false;
        std::size_t elements = 0;
    };

    void begin() {
        if (!in_root_) {
            return;
        }
        if (!open_.empty()) {
            ++open_.back().elements;
        }
        open_.push_back({});
    }

    void end() {
        if (!in_root_ || open_.empty()) {
            return;
        }
        const Open done = open_.back();
        open_.pop_back();
        if (done.map) {
            entries_ += done.elements / 2;
        } else {
            items_ += done.elements;
        }
    }

    void string(std::string_view text) {
        if (!in_root_ || open_.empty()) {
            return;
        }
        ++nodes_;
        Open& here = open_.back();
        if (!here.headed) {
            here.headed = true;
            here.map = text.starts_with('m');
            return;
        }
        ++here.elements;
        text_ += text.size() - text.find(' ') - 1;
    }

    bool in_root_ = false;
    std::vector<Open> open_;
    std::size_t nodes_ = 0;
    std::size_t text_ = 0;
    std::size_t items_ = 0;
    std::size_t entries_ = 0;
};

// `text` with the counts of its header made those of its root, so that a
// change to the root meets the check it is aimed at and not the counts:
// each string of the root is a node; the first of an array is the head of a
// map or a sequence; the others are its items, or its keys and values; a
// scalar's text follows the first space.
std::string recounted(std::string text) {
    json::ReaderLimits limits;
    limits.bytes = text.size();
    limits.allow_null = true;
    Recount recount;
    {
        json::Reader reader(text, limits);
        while (true) {
            const Result<json::Token> token = reader.next();
            if (!token.ok() || token.value() == json::Token::END) {
                break;
            }
            recount.take(token.value(), reader.text());
        }
    }
    constexpr std::string_view COUNTS = R"("counts":[)";
    const std::size_t first = text.find(COUNTS) + COUNTS.size();
    const std::size_t last = text.find(']', first);
    text.replace(first, last - first, recount.counts());
    return text;
}

// A duplicate key inside a point, with the counts made right, which only
// the builder's duplicate check finds: the loader keeps it, as every reader
// of outside input does (only stage 7's copy of a validated tree skips it).
TEST(ExpandedLoader, RefusesADuplicateKeyInsideAPoint) {
    const std::string text = small_file();
    ASSERT_EQ(recounted(text), text);
    // The lamp point's `access` key written as a second `name`.
    const std::string twice =
        recounted(changed(text, R"("nP4.19 access")", R"("nP4.19 name")"));
    ExpandedLoadError error;
    EXPECT_EQ(load_expanded_config(twice, "io", {}, &error).status().code(),
              StatusCode::DATA_CORRUPT);
    EXPECT_NE(error.reason.find("a key twice"), std::string::npos)
        << error.reason;
}

// The rules of a fail-safe entry (FailSafeActions; 7.2, 7.4), at their
// edges: each refusal is DATA_CORRUPT, and the value next to it passes.
TEST(ExpandedLoader, RefusesAFailSafeEntryOutsideItsRules) {
    const std::string text = small_file();
    ASSERT_EQ(recounted(text), text);
    const std::vector<std::string_view> accepted{
        R"(["ps1.e","safe","safe","10m","hold","5s","3","3","10m","30m"])",
        R"(["ps1.e","safe","safe","600s","hold","1s","1","3","10m","30m"])",
        R"(["ps1.e","hold","safe","0s","safe","60s","10","3","10m","30m"])",
        // `after` given with hold.
        R"(["ps1.e","hold","hold","5s","hold","5s","3","0","10m","30m"])",
        // The latch at its edges (D-401): 0 to 100 actions, a window of 1m
        // to 24h, a clear of 0s to 24h.
        R"(["ps1.e","safe","safe","0s","hold","5s","3","0","1m","0s"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","100","24h","24h"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","1","60s","1440m"])",
    };
    for (const std::string_view entry : accepted) {
        EXPECT_EQ(refusal(changed(text, LAMP, entry)), StatusCode::OK) << entry;
    }
    const std::vector<std::string_view> refused{
        // safe without its delay, or a delay past 10 minutes.
        R"(["ps1.e","safe","safe","","hold","5s","3","3","10m","30m"])",
        R"(["ps1.e","safe","safe","601s","hold","5s","3","3","10m","30m"])",
        R"(["ps1.e","safe","safe","10m1s","hold","5s","3","3","10m","30m"])",
        // release of a switching output, on a stop or on control loss.
        R"(["ps1.e","release","safe","0s","hold","5s","3","3","10m","30m"])",
        R"(["ps1.e","safe","release","0s","hold","5s","3","3","10m","30m"])",
        // Actions that do not exist; release on a generation change.
        R"(["ps1.e","safe","stop","0s","hold","5s","3","3","10m","30m"])",
        R"(["ps1.e","stop","safe","0s","hold","5s","3","3","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","release","5s","3","3","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","stop","5s","3","3","10m","30m"])",
        // A retry out of 1s to 60s, refusals out of 1 to 10.
        R"(["ps1.e","safe","safe","0s","hold","999ms","3","3","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","61s","3","3","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","","3","3","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","0","3","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","11","3","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","03","3","10m","30m"])",
        // The latch (D-401): a count out of 0 to 100 or not a decimal, a
        // count above 0 on a hold, a window out of 1m to 24h, a clear past
        // 24h, a field empty.
        R"(["ps1.e","safe","safe","0s","hold","5s","3","101","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","03","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","","10m","30m"])",
        R"(["ps1.e","safe","hold","","hold","5s","3","1","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","3","59s","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","3","1441m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","3","","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","3","10m","1441m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","3","10m",""])",
        // Another output's name, or none.
        R"(["ps1.x","safe","safe","0s","hold","5s","3","3","10m","30m"])",
        R"(["","safe","safe","0s","hold","5s","3"])",
        // A field missing, a field more.
        R"(["ps1.e","safe","safe","0s","hold","5s","3","10m","30m"])",
        R"(["ps1.e","safe","safe","0s","hold","5s","3","3","10m","30m","x"])",
    };
    for (const std::string_view entry : refused) {
        EXPECT_EQ(refusal(changed(text, LAMP, entry)), StatusCode::DATA_CORRUPT)
            << entry;
    }
    // Two entries swapped: each is valid, but of the other output.
    const std::string both = std::string(LAMP) + "," + std::string(HORN);
    EXPECT_EQ(refusal(changed(text, both,
                              std::string(HORN) + "," + std::string(LAMP))),
              StatusCode::DATA_CORRUPT);
}

// A fail-safe entry without a field is refused by the field's name, never
// given a default at load (D-401). An entry without the latch's fields, as
// every file written before configuration schemas 0.69 has, is refused with
// the remedy: commit again right after the upgrade.
TEST(ExpandedLoader, AnEntryWithoutAFieldIsRefusedByItsName) {
    const std::string text = small_file();
    ASSERT_EQ(recounted(text), text);
    struct Case {
        std::string_view entry;
        std::string_view missing;
        bool remedy;
    };
    const std::vector<Case> cases{
        {R"(["ps1.e","safe","safe","0s","hold","5s","3"])", "latch_after",
         true},
        {R"(["ps1.e","safe","safe","0s","hold","5s","3","3"])", "latch_window",
         true},
        {R"(["ps1.e","safe","safe","0s","hold","5s","3","3","10m"])",
         "latch_clear_after", true},
        {R"(["ps1.e","safe","safe","0s","hold","5s"])", "failsafe_max_refusals",
         false},
    };
    for (const Case& one : cases) {
        ExpandedLoadError error;
        EXPECT_EQ(
            load_expanded_config(recounted(changed(text, LAMP, one.entry)),
                                 "io", {}, &error)
                .status()
                .code(),
            StatusCode::DATA_CORRUPT)
            << one.entry;
        EXPECT_NE(error.reason.find("a fail_safe entry has no " +
                                    std::string(one.missing)),
                  std::string::npos)
            << error.reason;
        EXPECT_EQ(error.reason.find("commit the tree again right after the "
                                    "upgrade") != std::string::npos,
                  one.remedy)
            << error.reason;
    }
}

// --------------------------------------------------------- enumerations

// The test tree with enums.yaml and a point of the meter naming one of its
// tables: the expanded file is self-contained for enumerations (13.3).
Files tree_with_enums() {
    Files files = test_tree(false);
    files["enums.yaml"] =
        "enums:\n  meter_state: { 0: stopped, 1: running }\n"
        "  unused: { 0: off }\n";
    files["templates/meter_b.yaml"] =
        std::string(METER) +
        "  - { name: state, address: { table: holding, register: 40, "
        "type: uint16 }, enum: meter_state }\n";
    return files;
}

TEST(ExpandedFiles, AProcessGetsTheTablesItsPointsName) {
    const Expanded expanded = expanded_of(tree_with_enums());
    ASSERT_TRUE(expanded.ok);
    const ExpandedConfig* remote = config_of(expanded, "drv-modbus");
    ASSERT_NE(remote, nullptr);
    const Document& document = remote->tree.document;
    const NodeId enums = at(*remote, {"enums"});
    ASSERT_EQ(document.kind(enums), NodeKind::MAP);
    EXPECT_EQ(document.entry_count(enums), 1U) << "unused is not copied";
    EXPECT_EQ(document.text(at(*remote, {"enums", "meter_state", "0"})),
              "stopped");
    // The device keeps its own enums as written: none here.
    const NodeId device = at(*remote, {"channels", "[0]", "devices", "[0]"});
    EXPECT_FALSE(document.find(device, "enums").has_value());
}

// A name the device's own `enums` holds resolves there (5.5): the process
// section does not get the table of enums.yaml with that name.
TEST(ExpandedFiles, ADevicesOwnTableComesFirst) {
    Files files = tree_with_enums();
    files["templates/meter_b.yaml"] =
        "enums:\n  meter_state: { 0: off, 1: on }\n" +
        files["templates/meter_b.yaml"];
    const Expanded expanded = expanded_of(files);
    ASSERT_TRUE(expanded.ok);
    const ExpandedConfig* remote = config_of(expanded, "drv-modbus");
    ASSERT_NE(remote, nullptr);
    const Document& document = remote->tree.document;
    EXPECT_FALSE(document.find(document.root(), "enums").has_value());
    EXPECT_EQ(document.text(at(*remote, {"channels", "[0]", "devices", "[0]",
                                         "enums", "meter_state", "0"})),
              "off");
}

// The loader refuses an `enum` name that its device's `enums` lacks.
TEST(ExpandedLoader, RefusesAnEnumNameTheDeviceLacks) {
    const Expanded expanded = expanded_of(tree_with_enums());
    ASSERT_TRUE(expanded.ok);
    ASSERT_EQ(expanded.files.size(), 1U);
    const std::string& text = expanded.files[0].text;
    ASSERT_TRUE(load_expanded_config(text, "drv-modbus").ok());
    // The point's name of the table, not the table's key.
    const std::size_t named = text.find(" meter_state\"", text.find(" enum\""));
    ASSERT_NE(named, std::string::npos);
    std::string other = text;
    other.replace(named, std::string_view(" meter_state").size(),
                  " meter_other");
    const Result<ExpandedConfig> loaded =
        load_expanded_config(recounted(other), "drv-modbus");
    EXPECT_EQ(loaded.status().code(), StatusCode::DATA_CORRUPT);
}

constexpr int LARGE_CODES = 1'000;
constexpr int LARGE_CHANNELS = 17;
constexpr int LARGE_PER_CHANNEL = 236;  // 4,012 devices; 247 at most a channel

// A Modbus channel `line<line>` of LARGE_PER_CHANNEL devices of template
// `one`.
std::string large_channel(int line) {
    const std::string number = std::to_string(line);
    std::string text = "channel:\n  name: line" + number +
                       "\n  type: rtu\n  device: /dev/serial/by-path/"
                       "platform-serial" +
                       number + "\n  baud: 9600\ndevices:\n";
    for (int unit = 1; unit <= LARGE_PER_CHANNEL; ++unit) {
        const std::string unit_text = std::to_string(unit);
        text += "  - { name: ps1.d";
        text += number;
        text += "_";
        text += unit_text;
        text += ", template: one, unit_id: ";
        text += unit_text;
        text += " }\n";
    }
    return text;
}

// enums.yaml with one table `big` of LARGE_CODES codes.
std::string large_table() {
    std::string table = "enums:\n  big:\n";
    for (int code = 0; code < LARGE_CODES; ++code) {
        table += "    ";
        table += std::to_string(code);
        table += ": s";
        table += std::to_string(code);
        table += "\n";
    }
    return table;
}

// D-192's example: about 4,000 devices whose points name one table of
// 1,000 codes. A copy per device would be 8,000,000 nodes and fail CF-1016
// on a tree 1.3 accepts; the process section holds the table once.
TEST(ExpandedFiles, ManyDevicesNamingOneLargeTableStayBelowTheLimits) {
    constexpr int CODES = LARGE_CODES;
    constexpr int CHANNELS = LARGE_CHANNELS;
    constexpr int PER_CHANNEL = LARGE_PER_CHANNEL;
    Files files{
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"enums.yaml", large_table()},
        {"templates/one.yaml",
         "template: one\nprotocol: modbus\npoints:\n"
         "  - { name: state, address: { table: holding, register: 1, type: "
         "uint16 }, enum: big }\n"},
        {"system.yaml",
         std::string(SYSTEM) +
             "limits: { max_devices: 10000, max_tags: 1000000 }\n"},
    };
    for (int line = 0; line < CHANNELS; ++line) {
        files["drivers/modbus/line" + std::to_string(line) + ".yaml"] =
            large_channel(line);
    }
    const Expanded expanded = expanded_of(files);
    // Valid, so no CF-1016 either.
    ASSERT_TRUE(expanded.ok);
    EXPECT_EQ(expanded.report.error_count, 0U);
    const ExpandedConfig* remote = config_of(expanded, "drv-modbus");
    ASSERT_NE(remote, nullptr);
    const Document& document = remote->tree.document;
    const NodeId enums = at(*remote, {"enums"});
    ASSERT_EQ(document.entry_count(enums), 1U);
    EXPECT_EQ(document.entry_count(at(*remote, {"enums", "big"})),
              static_cast<std::size_t>(CODES));
    // One table, not one per device: far below a copy per device.
    EXPECT_LT(document.size(),
              static_cast<std::size_t>(CHANNELS * PER_CHANNEL * CODES));
}

// The code of the drv-modbus loader's refusal of `text`, or OK.
StatusCode modbus_refusal(std::string_view text) {
    const Result<ExpandedConfig> loaded =
        load_expanded_config(text, "drv-modbus");
    return loaded.ok() ? StatusCode::OK : loaded.status().code();
}

// The process section holds maps of codes: a table of another shape is
// refused, as in a device's `enums`, and the same file with a table of codes
// in its place is read.
TEST(ExpandedLoader, RefusesAProcessTableThatIsNotAMap) {
    const Expanded expanded = expanded_of(tree_with_enums());
    ASSERT_TRUE(expanded.ok);
    const std::string& text = expanded.files[0].text;
    constexpr std::string_view HEAD = "\"mf3:2.3\",\n";
    ASSERT_NE(text.find(HEAD), std::string::npos);
    const auto with = [&](std::string_view table) {
        return recounted(changed(text, HEAD,
                                 std::string(HEAD) + "\"sP2.3 other\"," +
                                     std::string(table) + ",\n"));
    };
    EXPECT_EQ(modbus_refusal(with(R"(["m2.3","iP2.3 0","sPv2.3 x"])")),
              StatusCode::OK);
    EXPECT_EQ(modbus_refusal(with(R"("sPv2.3 x")")), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(modbus_refusal(with(R"(["s2.3","sPv2.3 x"])")),
              StatusCode::DATA_CORRUPT);
}

// A file whose points name no table of enums.yaml has no process section,
// and one with an empty section, or a section that is not a map, is refused.
TEST(ExpandedLoader, RefusesAnEmptyOrMisshapenProcessSection) {
    Files files = tree_with_enums();
    files["templates/meter_b.yaml"] =
        "enums:\n  meter_state: { 0: off, 1: on }\n" +
        files["templates/meter_b.yaml"];
    const Expanded expanded = expanded_of(files);
    ASSERT_TRUE(expanded.ok);
    const std::string& text = expanded.files[0].text;
    constexpr std::string_view END = "]\n]\n}\n";
    ASSERT_TRUE(text.ends_with(END));
    const auto with = [&](std::string_view section) {
        std::string other = text.substr(0, text.size() - END.size());
        other += "]\n,\"nP1.1 enums\",\n";
        other += section;
        other += "\n]\n}\n";
        return recounted(other);
    };
    EXPECT_EQ(modbus_refusal(
                  with(R"(["m2.3","sP2.3 t",["m2.3","iP2.3 0","sPv2.3 x"]])")),
              StatusCode::OK);
    EXPECT_EQ(modbus_refusal(with(R"(["m2.3"])")), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(modbus_refusal(with(R"(["s2.3",["m2.3","iP2.3 0","sPv2.3 x"]])")),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(modbus_refusal(with(R"("sPv2.3 x")")), StatusCode::DATA_CORRUPT);
}

// Checks that no other check makes up for: with the counts made right, each
// change meets only the check it names.
TEST(ExpandedLoader, RefusesWhatOnlyItsOwnCheckFinds) {
    const std::string text = small_file();
    ASSERT_EQ(recounted(text), text);
    constexpr std::string_view WRITER = R"("writer":"scada-conf 0.1.0")";
    constexpr std::size_t MAX_WRITER = 256;
    EXPECT_EQ(
        refusal(changed(text, WRITER,
                        R"("writer":")" + std::string(MAX_WRITER, 'w') + "\"")),
        StatusCode::OK);
    EXPECT_EQ(refusal(changed(
                  text, WRITER,
                  R"("writer":")" + std::string(MAX_WRITER + 1, 'w') + "\"")),
              StatusCode::DATA_CORRUPT);
    // A device instance at line 0 or column 0.
    constexpr std::string_view INSTANCES = R"("instances":[["1","3","13"]])";
    EXPECT_EQ(
        refusal(changed(text, INSTANCES, R"("instances":[["1","0","13"]])")),
        StatusCode::DATA_CORRUPT);
    EXPECT_EQ(
        refusal(changed(text, INSTANCES, R"("instances":[["1","3","0"]])")),
        StatusCode::DATA_CORRUPT);
    // `outputs` with no item, and no fail-safe table: the writer never
    // writes it. Without `outputs` at all the file is valid.
    const std::size_t items = text.find(R"("sf3:2.3",)");
    const std::size_t end = text.rfind("\n]\n]\n}");
    ASSERT_NE(items, std::string::npos);
    ASSERT_NE(end, std::string::npos);
    std::string empty = text;
    empty.replace(items, end - items, R"("sf3:2.3")");
    const std::size_t table = empty.find(R"("fail_safe":[)");
    const std::size_t table_end = empty.find("]],", table);
    ASSERT_NE(table, std::string::npos);
    empty.replace(table, table_end + 2 - table, R"("fail_safe":[])");
    const std::size_t rights = empty.find(R"("authority":[)");
    const std::size_t rights_end = empty.find("}],", rights);
    ASSERT_NE(rights, std::string::npos);
    ASSERT_NE(rights_end, std::string::npos);
    empty.replace(rights, rights_end + 2 - rights, R"("authority":[])");
    EXPECT_EQ(refusal(recounted(empty)), StatusCode::DATA_CORRUPT);
    std::string none = empty;
    const std::size_t key = none.find(R"(,
"nPf3:1.1 outputs")");
    ASSERT_NE(key, std::string::npos);
    constexpr std::string_view EMPTY_OUTPUTS = "\"sf3:2.3\"\n]";
    none.erase(key, none.find(EMPTY_OUTPUTS, key) + EMPTY_OUTPUTS.size() - key);
    EXPECT_EQ(refusal(recounted(none)), StatusCode::OK);
    // A release of a switching output, and an entry of another output.
    EXPECT_EQ(
        refusal(changed(
            text, LAMP,
            R"(["ps1.e","release","safe","0s","hold","5s","3","3","10m","30m"])")),
        StatusCode::DATA_CORRUPT);
    EXPECT_EQ(
        refusal(changed(
            text, LAMP,
            R"(["ps1.l","safe","safe","0s","hold","5s","3","3","10m","30m"])")),
        StatusCode::DATA_CORRUPT);
}

// The file of another process is refused: a driver loads only its own.
TEST(ExpandedLoader, RefusesTheFileOfAnotherProcess) {
    const std::string text = small_file();
    EXPECT_TRUE(load_expanded_config(text, "io").ok());
    EXPECT_EQ(load_expanded_config(text, "drv-modbus").status().code(),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(load_expanded_config(text, "").status().code(),
              StatusCode::DATA_CORRUPT);
    ExpandedLoadError error;
    EXPECT_FALSE(load_expanded_config(text, "drv-x", {}, &error).ok());
    EXPECT_NE(error.reason.find("drv-x"), std::string::npos) << error.reason;
}

// A reader that does not know the process in advance takes the file of any
// process its predicate accepts, and refuses the others as a file of another
// process is refused (the check mode, the review of 8a-4, Q2).
bool takes_io(std::string_view process) noexcept {
    return process == "io";
}
bool takes_modbus(std::string_view process) noexcept {
    return process.starts_with("drv-modbus");
}

TEST(ExpandedLoader, APredicateChoosesTheProcessesTaken) {
    const std::string text = small_file();
    const Result<ExpandedConfig> taken = load_expanded_config(text, &takes_io);
    ASSERT_TRUE(taken.ok()) << taken.status().message();
    EXPECT_EQ(taken.value().process, "io");
    EXPECT_EQ(config_difference(taken.value(),
                                load_expanded_config(text, "io").value()),
              "");
    ExpandedLoadError error;
    EXPECT_EQ(
        load_expanded_config(text, &takes_modbus, {}, &error).status().code(),
        StatusCode::DATA_CORRUPT);
    EXPECT_NE(error.reason.find("io"), std::string::npos) << error.reason;
    EXPECT_EQ(
        load_expanded_config(text, ProcessPredicate{nullptr}).status().code(),
        StatusCode::INVALID_ARGUMENT);
}

// --- The read path (read_expanded_file) -------------------------------------

// `text` written to `name` in `dir`, opened to read.
Fd file_with(const fs::path& dir, std::string_view name,
             std::string_view text) {
    const fs::path path = dir / name;
    std::ofstream(path, std::ios::binary) << text;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    return Fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
}

TEST(ExpandedReadPath, AFileOfExactlyItsLimitIsRead) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-conf-read-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const std::string text = small_file();
    const Fd file = file_with(temp.value().path(), "io.json", text);
    ASSERT_TRUE(file.valid());
    ExpandedFileLimits limits;
    limits.bytes = text.size();
    const Result<ExpandedConfig> loaded =
        read_expanded_file(file.get(), "io", limits);
    ASSERT_TRUE(loaded.ok()) << loaded.status().message();
    EXPECT_EQ(config_difference(loaded.value(),
                                load_expanded_config(text, "io").value()),
              "");
    // Read again from offset 0, wherever the descriptor's offset is.
    EXPECT_TRUE(read_expanded_file(file.get(), "io", limits).ok());
    --limits.bytes;
    EXPECT_EQ(read_expanded_file(file.get(), "io", limits).status().code(),
              StatusCode::OUT_OF_RANGE);
    // Its refusals are the loader's.
    EXPECT_EQ(read_expanded_file(file.get(), "drv-modbus").status().code(),
              StatusCode::DATA_CORRUPT);
}

// The predicate form reads the same way, with the same bound.
TEST(ExpandedReadPath, ThePredicateFormHasTheSameLimit) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-conf-read-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const std::string text = small_file();
    const Fd file = file_with(temp.value().path(), "io.json", text);
    ASSERT_TRUE(file.valid());
    ExpandedFileLimits limits;
    limits.bytes = text.size() - 1;
    EXPECT_EQ(read_expanded_file(file.get(), &takes_io, limits).status().code(),
              StatusCode::OUT_OF_RANGE);
    ++limits.bytes;
    EXPECT_TRUE(read_expanded_file(file.get(), &takes_io, limits).ok());
    EXPECT_EQ(read_expanded_file(file.get(), &takes_modbus).status().code(),
              StatusCode::DATA_CORRUPT);
    // No predicate is refused, as by the loader.
    EXPECT_EQ(read_expanded_file(file.get(), ProcessPredicate{nullptr})
                  .status()
                  .code(),
              StatusCode::INVALID_ARGUMENT);
}

// A size past the limit is refused from fstat: a sparse file of 1 GiB is
// never read into memory.
TEST(ExpandedReadPath, ASizePastTheLimitIsRefusedBeforeAnyRead) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-conf-read-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path dir = temp.value().path();
    const Fd file = file_with(dir, "big.json", "");
    ASSERT_TRUE(file.valid());
    constexpr off_t ONE_GIB = off_t{1} << 30U;
    ASSERT_EQ(::truncate((dir / "big.json").c_str(), ONE_GIB), 0);
    EXPECT_EQ(read_expanded_file(file.get(), "io").status().code(),
              StatusCode::OUT_OF_RANGE);
}

TEST(ExpandedReadPath, ADirectoryOrAFifoIsRefused) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-conf-read-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path dir = temp.value().path();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd directory(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    ASSERT_TRUE(directory.valid());
    EXPECT_EQ(read_expanded_file(directory.get(), "io").status().code(),
              StatusCode::FAILED_PRECONDITION);
    const fs::path fifo = dir / "io.json";
    constexpr mode_t FIFO_MODE = 0600;
    ASSERT_EQ(::mkfifo(fifo.c_str(), FIFO_MODE), 0);
    // Opened without waiting for a writer.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd reader(::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    ASSERT_TRUE(reader.valid());
    EXPECT_EQ(read_expanded_file(reader.get(), "io").status().code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(read_expanded_file(reader.get(), &takes_io).status().code(),
              StatusCode::FAILED_PRECONDITION);
}

TEST(ExpandedReadPath, NoDescriptorIsAnIoError) {
    EXPECT_EQ(read_expanded_file(-1, "io").status().code(),
              StatusCode::IO_ERROR);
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

// `text` with its counts replaced by `counts` (nodes, text, items, entries).
std::string with_counts(std::string text,
                        const std::array<std::size_t, 4>& counts) {
    constexpr std::string_view COUNTS = R"("counts":[)";
    const std::size_t first = text.find(COUNTS) + COUNTS.size();
    const std::size_t last = text.find(']', first);
    text.replace(first, last - first,
                 "\"" + std::to_string(counts[0]) + "\",\"" +
                     std::to_string(counts[1]) + "\",\"" +
                     std::to_string(counts[2]) + "\",\"" +
                     std::to_string(counts[3]) + "\"");
    return text;
}

// The counts of `text` as written.
std::array<std::size_t, 4> counts_of(std::string_view text) {
    constexpr std::string_view COUNTS = R"("counts":[")";
    std::size_t offset = text.find(COUNTS) + COUNTS.size();
    std::array<std::size_t, 4> counts{};
    for (std::size_t& count : counts) {
        const std::size_t end = text.find('"', offset);
        count = std::stoul(std::string(text.substr(offset, end - offset)));
        offset = end + 3;  // past `","`
    }
    return counts;
}

// The loader's refusal of `text` and its reason.
std::pair<StatusCode, std::string> refusal_and_reason(std::string_view text) {
    ExpandedLoadError error;
    const Result<ExpandedConfig> loaded =
        load_expanded_config(text, "io", {}, &error);
    return {loaded.ok() ? StatusCode::OK : loaded.status().code(),
            error.reason};
}

// The bounds that the text, item and entry counts of the header are held to
// before they size memory, each at its edge: the text at most the file's
// bytes, the items fewer than the nodes, twice the entries fewer than the
// nodes. They are hints for the reserve, so a value within them that is not
// the file's own loads.
TEST(ExpandedLoader, TheTextCountIsAtMostTheFile) {
    const std::string text = small_file();
    const auto counts = counts_of(text);
    // The size whose count makes a file of that size.
    std::size_t bytes = text.size();
    const auto with_text = [&](std::size_t count) {
        return with_counts(text, {counts[0], count, counts[2], counts[3]});
    };
    while (with_text(bytes).size() != bytes) {
        bytes = with_text(bytes).size();
    }
    EXPECT_EQ(refusal_and_reason(with_text(bytes)).first, StatusCode::OK);
    const auto past = refusal_and_reason(with_text(bytes + 1));
    EXPECT_EQ(past.first, StatusCode::DATA_CORRUPT);
    EXPECT_EQ(past.second, "counts that cannot be");
}

TEST(ExpandedLoader, TheItemCountIsBelowTheNodes) {
    const std::string text = small_file();
    const auto counts = counts_of(text);
    const std::size_t nodes = counts[0];
    EXPECT_EQ(refusal_and_reason(
                  with_counts(text, {nodes, counts[1], nodes - 1, counts[3]}))
                  .first,
              StatusCode::OK);
    const auto past = refusal_and_reason(
        with_counts(text, {nodes, counts[1], nodes, counts[3]}));
    EXPECT_EQ(past.first, StatusCode::DATA_CORRUPT);
    EXPECT_EQ(past.second, "counts that cannot be");
}

TEST(ExpandedLoader, TwiceTheEntryCountIsBelowTheNodes) {
    const std::string text = small_file();
    const auto counts = counts_of(text);
    const std::size_t nodes = counts[0];
    const std::size_t most = (nodes - 1) / 2;
    EXPECT_EQ(refusal_and_reason(
                  with_counts(text, {nodes, counts[1], counts[2], most}))
                  .first,
              StatusCode::OK);
    const auto past = refusal_and_reason(
        with_counts(text, {nodes, counts[1], counts[2], most + 1}));
    EXPECT_EQ(past.first, StatusCode::DATA_CORRUPT);
    EXPECT_EQ(past.second, "counts that cannot be");
}

// A header that counts one node more or one less than the file holds.
TEST(ExpandedLoader, RefusesFewerOrMoreNodesThanCounted) {
    const std::string text = small_file();
    auto counts = counts_of(text);
    ++counts[0];
    const auto fewer = refusal_and_reason(with_counts(text, counts));
    EXPECT_EQ(fewer.first, StatusCode::DATA_CORRUPT);
    EXPECT_EQ(fewer.second, "fewer nodes than counted");
    counts[0] -= 2;
    const auto more = refusal_and_reason(with_counts(text, counts));
    EXPECT_EQ(more.first, StatusCode::DATA_CORRUPT);
    EXPECT_EQ(more.second, "more nodes than counted");
}

// One past each edge of a fail-safe entry, in milliseconds: `after` up to
// 10 minutes, the retry from 1 s to 60 s.
TEST(ExpandedLoader, AFailSafeEntryOnePastEachEdge) {
    const std::string text = small_file();
    for (
        const std::string_view entry :
        {R"(["ps1.e","safe","safe","600000ms","hold","5s","3","3","10m","30m"])",
         R"(["ps1.e","safe","safe","0s","hold","1000ms","3","3","10m","30m"])",
         R"(["ps1.e","safe","safe","0s","hold","60000ms","3","3","10m","30m"])"}) {
        EXPECT_EQ(refusal(changed(text, LAMP, entry)), StatusCode::OK) << entry;
    }
    for (
        const std::string_view entry :
        {R"(["ps1.e","safe","safe","600001ms","hold","5s","3","3","10m","30m"])",
         R"(["ps1.e","safe","safe","0s","hold","60001ms","3","3","10m","30m"])"}) {
        EXPECT_EQ(refusal(changed(text, LAMP, entry)), StatusCode::DATA_CORRUPT)
            << entry;
    }
}

// An output's name in its fail-safe entry: 127 bytes load, 128 do not. The
// output itself is renamed too, with the counts made right, so that only
// the length is judged and not the pairing by name.
TEST(ExpandedLoader, AnOutputNameOfOneByteTooMany) {
    const std::string text = small_file();
    constexpr std::size_t MAX_NAME = 127;
    const auto named = [&](std::size_t length) {
        const std::string name = "ps1." + std::string(length - 4, 'x');
        std::string renamed =
            changed(text, R"("sPv6.13 ps1.e")", "\"sPv6.13 " + name + "\"");
        renamed = changed(renamed, R"(["ps1.e",)", "[\"" + name + "\",");
        renamed = changed(renamed, R"({"output":"ps1.e",)",
                          R"({"output":")" + name + "\",");
        return refusal(recounted(renamed));
    };
    EXPECT_EQ(named(MAX_NAME), StatusCode::OK);
    EXPECT_EQ(named(MAX_NAME + 1), StatusCode::DATA_CORRUPT);
}

// A file that holds more than `fstat` gave when it was read is refused: a
// file of /proc reports a size of 0 and has content, so the read finds a
// byte past the size, as for a file that grew while it was read.
TEST(ExpandedReadPath, AFileThatGrewWhileReadIsRefused) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open("/proc/self/status", O_RDONLY | O_CLOEXEC));
    ASSERT_TRUE(file.valid());
    struct stat info {};
    ASSERT_EQ(::fstat(file.get(), &info), 0);
    ASSERT_TRUE(S_ISREG(info.st_mode));
    ASSERT_EQ(info.st_size, 0);
    EXPECT_EQ(read_expanded_file(file.get(), "io").status().code(),
              StatusCode::IO_ERROR);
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
        // A fail-safe entry of another output, a release of a switching
        // output, a safe action without its delay, a retry out of range.
        [](ExpandedConfig& config) { config.fail_safe.at(0).output = "ps1.x"; },
        [](ExpandedConfig& config) {
            std::swap(config.fail_safe.at(0), config.fail_safe.at(1));
        },
        [](ExpandedConfig& config) {
            config.fail_safe.at(0).on_shutdown = "release";
        },
        [](ExpandedConfig& config) {
            config.fail_safe.at(0).control_loss_after.clear();
        },
        [](ExpandedConfig& config) {
            config.fail_safe.at(0).failsafe_retry = "0s";
        },
        // Process settings out of range, or io without its priority.
        [](ExpandedConfig& config) {
            config.process_settings.generation_change_limit = "0s";
        },
        [](ExpandedConfig& config) {
            config.process_settings.control_attach_grace.clear();
        },
        [](ExpandedConfig& config) { config.process_settings.cpus = {"4096"}; },
        [](ExpandedConfig& config) {
            config.process_settings.cpus.assign(EXPANDED_MAX_CPUS + 1, "0");
        },
        [](ExpandedConfig& config) {
            config.process_settings.io_priority.reset();
        },
        // io without its scan period, or with one past the cap.
        [](ExpandedConfig& config) {
            config.process_settings.scan_period.reset();
        },
        [](ExpandedConfig& config) {
            config.process_settings.scan_period = "101ms";
        },
        [](ExpandedConfig& config) {
            config.process_settings.scan_period_ns = 1;
        },
        // Parsed values that disagree with their text.
        [](ExpandedConfig& config) {
            config.process_settings.cpu_numbers = {2};
        },
        [](ExpandedConfig& config) {
            config.process_settings.control_attach_grace_ns = 1;
        },
        // An authority table that does not pair, or out of its rules;
        // sources out of order.
        [](ExpandedConfig& config) { config.authority.clear(); },
        [](ExpandedConfig& config) { config.authority.at(0).area = "ps2"; },
        [](ExpandedConfig& config) {
            config.authority.at(0).local_blocks_auto = "true";
        },
        [](ExpandedConfig& config) { config.sources = {"normal", "cmd"}; },
        [](ExpandedConfig& config) {
            config.sources.clear();
            for (std::size_t i = 0; i <= EXPANDED_MAX_SOURCES; ++i) {
                const std::string name = std::to_string(i);
                config.sources.push_back(
                    "t" + std::string(3 - name.size(), '0') + name);
            }
        },
    };
    for (const auto& change : changes) {
        ExpandedConfig config = *local;
        change(config);
        EXPECT_FALSE(write_expanded_config(config).ok());
    }
}

// ------------------------------------------------------- process settings

constexpr std::int64_t MS_NS = 1'000'000;
constexpr std::int64_t SECOND_NS = 1'000 * MS_NS;

// The settings of system.yaml a process acts on (13.3), with the defaults
// of defaults.h when the tree gives none: io alone has io_priority and
// scan_period.
TEST(ExpandedFiles, ProcessSettingsTakeTheirDefaults) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* remote = config_of(expanded, "drv-modbus");
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_NE(remote, nullptr);
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(remote->process_settings,
              (ProcessSettings{.generation_change_limit = "5s",
                               .control_attach_grace = "60s",
                               .cpus = {},
                               .io_priority = std::nullopt,
                               .scan_period = std::nullopt,
                               .generation_change_limit_ns = 5 * SECOND_NS,
                               .control_attach_grace_ns = 60 * SECOND_NS,
                               .cpu_numbers = {},
                               .io_priority_value = std::nullopt,
                               .scan_period_ns = std::nullopt}));
    EXPECT_EQ(local->process_settings,
              (ProcessSettings{.generation_change_limit = "5s",
                               .control_attach_grace = "60s",
                               .cpus = {},
                               .io_priority = "95",
                               .scan_period = "10ms",
                               .generation_change_limit_ns = 5 * SECOND_NS,
                               .control_attach_grace_ns = 60 * SECOND_NS,
                               .cpu_numbers = {},
                               .io_priority_value = 95,
                               .scan_period_ns = 10 * MS_NS}));
}

// Each file of `expanded` read back carries the settings in memory.
void expect_settings_read_back(const Expanded& expanded) {
    for (const ExpandedFile& file : expanded.files) {
        const Result<ExpandedConfig> loaded =
            load_expanded_config(file.text, file.process);
        const ExpandedConfig* kept = config_of(expanded, file.process);
        if (!loaded.ok() || kept == nullptr) {
            ADD_FAILURE() << file.process << " does not read back";
            continue;
        }
        EXPECT_EQ(loaded.value().process_settings, kept->process_settings);
    }
}

// Each as written, each process with its own control_attach_grace, a CPU
// in hex kept as written.
TEST(ExpandedFiles, ProcessSettingsAreAsWritten) {
    Files files = test_tree();
    files["system.yaml"] =
        std::string(SYSTEM) +
        "data_plane:\n  generation_change_limit: 2500ms\n"
        "  processes:\n    drv-modbus: { control_attach_grace: 10m }\n"
        "    io: { control_attach_grace: 0s }\n"
        "realtime: { cpus: [1, 0x2], io_priority: 80 }\n";
    const Expanded expanded = expanded_of(files);
    const ExpandedConfig* remote = config_of(expanded, "drv-modbus");
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_NE(remote, nullptr);
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(remote->process_settings,
              (ProcessSettings{.generation_change_limit = "2500ms",
                               .control_attach_grace = "10m",
                               .cpus = {"1", "0x2"},
                               .io_priority = std::nullopt,
                               .scan_period = std::nullopt,
                               .generation_change_limit_ns = 2'500 * MS_NS,
                               .control_attach_grace_ns = 600 * SECOND_NS,
                               .cpu_numbers = {1, 2},
                               .io_priority_value = std::nullopt,
                               .scan_period_ns = std::nullopt}));
    EXPECT_EQ(local->process_settings,
              (ProcessSettings{.generation_change_limit = "2500ms",
                               .control_attach_grace = "0s",
                               .cpus = {"1", "0x2"},
                               .io_priority = "80",
                               .scan_period = "10ms",
                               .generation_change_limit_ns = 2'500 * MS_NS,
                               .control_attach_grace_ns = 0,
                               .cpu_numbers = {1, 2},
                               .io_priority_value = 80,
                               .scan_period_ns = 10 * MS_NS}));
    expect_settings_read_back(expanded);
}

// The section of small_file(), the file of io.
constexpr std::string_view IO_SETTINGS =
    R"("process_settings":{"generation_change_limit":"5s",)"
    R"("control_attach_grace":"60s","cpus":[],"io_priority":"95",)"
    R"("scan_period":"10ms"},)";

// The section with these values; no `io_priority` when `priority` is
// empty, and no `scan_period` when `period` is.
std::string settings_with(std::string_view limit, std::string_view grace,
                          std::string_view cpus, std::string_view priority,
                          std::string_view period = "10ms") {
    std::string out = R"("process_settings":{"generation_change_limit":")" +
                      std::string(limit) + R"(","control_attach_grace":")" +
                      std::string(grace) + R"(","cpus":[)" + std::string(cpus) +
                      "]";
    if (!priority.empty()) {
        out += R"(,"io_priority":")" + std::string(priority) + "\"";
    }
    if (!period.empty()) {
        out += R"(,"scan_period":")" + std::string(period) + "\"";
    }
    return out + "},";
}

// Test 21: a format-1 file without process_settings is refused.
TEST(ExpandedLoader, RefusesAFileWithoutProcessSettings) {
    const std::string text = small_file();
    ASSERT_EQ(refusal(text), StatusCode::OK);
    EXPECT_EQ(refusal(changed(text, IO_SETTINGS, "")),
              StatusCode::DATA_CORRUPT);
    // Its keys are those of the encoding, in its order.
    EXPECT_EQ(refusal(changed(text, IO_SETTINGS, R"("process_settings":{},)")),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(
        refusal(changed(
            text, IO_SETTINGS,
            R"("process_settings":{"control_attach_grace":"60s",)"
            R"("generation_change_limit":"5s","cpus":[],"io_priority":"95",)"
            R"("scan_period":"10ms"},)")),
        StatusCode::DATA_CORRUPT);
    EXPECT_EQ(
        refusal(changed(text, IO_SETTINGS,
                        settings_with("5s", "60s", "", "95") + R"("x":"1",)")),
        StatusCode::DATA_CORRUPT);
}

TEST(ExpandedLoader, ProcessSettingsAtEachEdge) {
    const std::string text = small_file();
    for (const std::string& accepted : {
             settings_with("1s", "0s", "", "2"),
             settings_with("60s", "600s", R"("0","4095","0xFFF")", "98"),
             settings_with("1000ms", "10m", R"("3","3")", "95"),
         }) {
        EXPECT_EQ(refusal(changed(text, IO_SETTINGS, accepted)), StatusCode::OK)
            << accepted;
    }
}

TEST(ExpandedLoader, ProcessSettingsOnePastEachEdge) {
    const std::string text = small_file();
    for (const std::string& refused : {
             settings_with("999ms", "60s", "", "95"),
             settings_with("61s", "60s", "", "95"),
             settings_with("60001ms", "60s", "", "95"),
             settings_with("", "60s", "", "95"),
             settings_with("5", "60s", "", "95"),
             settings_with("5s", "601s", "", "95"),
             settings_with("5s", "600001ms", "", "95"),
             settings_with("5s", "-1s", "", "95"),
             settings_with("5s", "60s", R"("4096")", "95"),
             settings_with("5s", "60s", R"("-1")", "95"),
             settings_with("5s", "60s", R"("x")", "95"),
             settings_with("5s", "60s", R"("")", "95"),
             settings_with("5s", "60s", "", "1"),
             settings_with("5s", "60s", "", "99"),
             settings_with("5s", "60s", "", "9x"),
             // io without its priority.
             settings_with("5s", "60s", "", ""),
         }) {
        EXPECT_EQ(refusal(changed(text, IO_SETTINGS, refused)),
                  StatusCode::DATA_CORRUPT)
            << refused;
    }
    // A CPU that is not a string.
    EXPECT_EQ(refusal(changed(text, IO_SETTINGS,
                              settings_with("5s", "60s", "[]", "95"))),
              StatusCode::DATA_CORRUPT);
}

// Test 24: the scan period at each end of its range (13.3, D-317).
TEST(ExpandedLoader, ScanPeriodAtEachEnd) {
    const std::string text = small_file();
    for (const auto& [period, period_ns] :
         std::vector<std::pair<std::string, std::int64_t>>{
             {"10ms", 10 * MS_NS},
             {"99ms", 99 * MS_NS},
             {"100ms", 100 * MS_NS}}) {
        const Result<ExpandedConfig> loaded = load_expanded_config(
            changed(text, IO_SETTINGS,
                    settings_with("5s", "60s", "", "95", period)),
            "io");
        ASSERT_TRUE(loaded.ok()) << period;
        EXPECT_EQ(loaded.value().process_settings.scan_period, period);
        EXPECT_EQ(loaded.value().process_settings.scan_period_ns, period_ns);
    }
}

// Test 24: out of its range, or outside `[1-9][0-9]*ms`. 2^64 + 10 ms would
// be 10 ms if it wrapped.
TEST(ExpandedLoader, RefusesAScanPeriodOutsideItsFormOrRange) {
    const std::string text = small_file();
    for (const std::string_view period : {"9ms",
                                          "101ms",
                                          "3600000ms",
                                          "18446744073709551616ms",
                                          "18446744073709551626ms",
                                          "0ms",
                                          "010ms",
                                          "+10ms",
                                          "-10ms",
                                          "1s",
                                          "1.5s",
                                          "10",
                                          "ms",
                                          "10 ms",
                                          " 10ms",
                                          "10ms ",
                                          "10MS",
                                          "10mss",
                                          "0x10ms",
                                          "10.0ms"}) {
        EXPECT_EQ(
            refusal(changed(text, IO_SETTINGS,
                            settings_with("5s", "60s", "", "95", period))),
            StatusCode::DATA_CORRUPT)
            << period;
    }
    // io's file without the key, and with it before io_priority.
    EXPECT_EQ(refusal(changed(text, IO_SETTINGS,
                              settings_with("5s", "60s", "", "95", ""))),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(
        refusal(changed(text, IO_SETTINGS,
                        R"("process_settings":{"generation_change_limit":"5s",)"
                        R"("control_attach_grace":"60s","cpus":[],)"
                        R"("scan_period":"10ms","io_priority":"95"},)")),
        StatusCode::DATA_CORRUPT);
}

// io_priority and scan_period belong to io's file alone.
TEST(ExpandedLoader, RefusesIosSettingsInADriversFile) {
    const Expanded expanded = expanded_of(test_tree());
    ASSERT_TRUE(expanded.ok);
    const ExpandedFile* remote = nullptr;
    for (const ExpandedFile& file : expanded.files) {
        if (file.process == "drv-modbus") {
            remote = &file;
        }
    }
    ASSERT_NE(remote, nullptr);
    constexpr std::string_view OWN =
        R"("control_attach_grace":"60s","cpus":[]})";
    ASSERT_TRUE(load_expanded_config(remote->text, "drv-modbus").ok());
    for (const std::string_view own : {
             R"("control_attach_grace":"60s","cpus":[],"io_priority":"95"})",
             R"("control_attach_grace":"60s","cpus":[],"scan_period":"10ms"})",
         }) {
        const Result<ExpandedConfig> loaded =
            load_expanded_config(changed(remote->text, OWN, own), "drv-modbus");
        EXPECT_EQ(loaded.status().code(), StatusCode::DATA_CORRUPT) << own;
    }
}

// The CPUs are the entries of one sequence at most (1.3).
TEST(ExpandedLoader, CpusAtTheirLimitAndOnePast) {
    const std::string text = small_file();
    std::string cpus;
    for (std::size_t i = 0; i < EXPANDED_MAX_CPUS; ++i) {
        cpus += i == 0 ? R"("0")" : R"(,"0")";
    }
    EXPECT_EQ(refusal(changed(text, IO_SETTINGS,
                              settings_with("5s", "60s", cpus, "95"))),
              StatusCode::OK);
    cpus += R"(,"0")";
    EXPECT_EQ(refusal(changed(text, IO_SETTINGS,
                              settings_with("5s", "60s", cpus, "95"))),
              StatusCode::OUT_OF_RANGE);
}

// ------------------------------------------------ authority and sources

// Each output's area authority (7.1), resolved for the driver's check 6:
// by default, no panel and AUTO not blocked.
TEST(ExpandedFiles, AuthorityTakesTheAreasDefaults) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* remote = config_of(expanded, "drv-modbus");
    ASSERT_NE(remote, nullptr);
    ASSERT_EQ(remote->authority.size(), remote->fail_safe.size());
    for (std::size_t i = 0; i < remote->authority.size(); ++i) {
        EXPECT_EQ(remote->authority[i],
                  (OutputAuthority{
                      .output = remote->fail_safe[i].output,
                      .area = "ps1",
                      .local_blocks_auto = "false",
                      .panel_input = "",
                      .panel_active = "",
                      .at = {.file = "areas.yaml", .line = 2, .column = 3}}));
    }
}

// Every entry blocks AUTO on the panel input ps1.m1.c6, local when false.
void expect_panel(std::span<const OutputAuthority> authority) {
    for (const OutputAuthority& entry : authority) {
        EXPECT_EQ(entry,
                  (OutputAuthority{
                      .output = entry.output,
                      .area = "ps1",
                      .local_blocks_auto = "true",
                      .panel_input = "ps1.m1.c6",
                      .panel_active = "false",
                      .at = {.file = "areas.yaml", .line = 2, .column = 3}}));
    }
}

// Each file of `expanded` read back carries the authority in memory.
void expect_authority_read_back(const Expanded& expanded) {
    for (const ExpandedFile& file : expanded.files) {
        const Result<ExpandedConfig> loaded =
            load_expanded_config(file.text, file.process);
        const ExpandedConfig* kept = config_of(expanded, file.process);
        if (!loaded.ok() || kept == nullptr) {
            ADD_FAILURE() << file.process << " does not read back";
            continue;
        }
        EXPECT_EQ(loaded.value().authority, kept->authority);
    }
}

TEST(ExpandedFiles, AuthorityCarriesTheAreasPanel) {
    Files files = test_tree();
    files["areas.yaml"] =
        "areas:\n  ps1:\n    description: Station\n    authority:\n"
        "      local_panel: { input: ps1.m1.c6, active: false }\n"
        "      local_blocks_auto: true\n";
    const Expanded expanded = expanded_of(files);
    ASSERT_TRUE(expanded.ok);
    for (const ExpandedConfig& config : expanded.configs) {
        EXPECT_FALSE(config.authority.empty()) << config.process;
        expect_panel(config.authority);
    }
    expect_authority_read_back(expanded);
}

// The sources of each process's command queues (12.3): with no control
// task, `cmd` alone, for a protocol with a point.
TEST(ExpandedFiles, SourcesAreThoseOfTheCommandQueues) {
    const Expanded expanded = expanded_of(test_tree());
    for (const std::string_view process : {"drv-modbus", "io"}) {
        const ExpandedConfig* config = config_of(expanded, process);
        ASSERT_NE(config, nullptr) << process;
        EXPECT_EQ(config->sources, std::vector<std::string>{"cmd"}) << process;
    }
}

// A task that drives an output of io is a source of io's queues only.
TEST(ExpandedFiles, ATaskIsASourceOfTheProcessItDrives) {
    Files files = test_tree();
    files["control/tasks.yaml"] =
        "tasks:\n  normal: { period: 100ms, programs: [ps1_horn] }\n";
    files["control/ps1_horn.yaml"] =
        "program: ps1_horn\nblocks:\n  - id: run\n    type: digital_output\n"
        "    in: { value: true }\n    output: ps1.l\n";
    const Expanded expanded = expanded_of(files);
    ASSERT_TRUE(expanded.ok);
    const ExpandedConfig* local = config_of(expanded, "io");
    const ExpandedConfig* remote = config_of(expanded, "drv-modbus");
    ASSERT_NE(local, nullptr);
    ASSERT_NE(remote, nullptr);
    EXPECT_EQ(local->sources, (std::vector<std::string>{"cmd", "normal"}));
    EXPECT_EQ(remote->sources, std::vector<std::string>{"cmd"});
}

// The writer fails closed (command handling): a boolean of an area it
// cannot read, or an output whose area it does not find, stops the file
// with INTERNAL rather than default `local_blocks_auto` to false. Validation
// refuses both trees, so the paths are reached with hand-built documents.
std::optional<Document> areas_document(std::string_view text) {
    Diagnostics diagnostics;
    return parse_yaml(text, "areas.yaml", diagnostics);
}

TEST(ExpandedFiles, AnUnreadableAuthorityStopsTheWriter) {
    for (const std::string_view text :
         {"areas:\n  ps1: { authority: { local_blocks_auto: maybe } }\n",
          "areas:\n  ps1:\n    authority:\n      local_panel: { input: "
          "ps1.panel.local, active: 2 }\n"}) {
        const std::optional<Document> document = areas_document(text);
        if (!document.has_value()) {
            ADD_FAILURE() << "not parsed: " << text;
            continue;
        }
        const std::array<const Document*, 1> files{&document.value()};
        EXPECT_EQ(area_authorities(files).status().code(), StatusCode::INTERNAL)
            << text;
    }
}

TEST(ExpandedFiles, AnOutputOfAnUnknownAreaStopsTheWriter) {
    const std::optional<Document> document = areas_document(
        "areas:\n  ps1:\n    authority:\n      local_panel: { input: "
        "ps1.panel.local, active: true }\n      local_blocks_auto: true\n");
    if (!document.has_value()) {
        GTEST_FAIL() << "not parsed";
    }
    const std::array<const Document*, 1> files{&document.value()};
    const Result<AreaAuthorities> areas = area_authorities(files);
    ASSERT_TRUE(areas.ok());
    const Result<OutputAuthority> known =
        output_authority("ps1.a", "ps1", areas.value());
    ASSERT_TRUE(known.ok());
    EXPECT_EQ(known.value().local_blocks_auto, "true");
    EXPECT_EQ(known.value().panel_input, "ps1.panel.local");
    EXPECT_EQ(output_authority("ps1.a", "ps2", areas.value()).status().code(),
              StatusCode::INTERNAL);
}

// `cmd` stands first even when a task's short name sorts before it.
TEST(ExpandedFiles, CmdComesFirstWhateverTheTasksNames) {
    Files files = test_tree();
    files["control/tasks.yaml"] =
        "tasks:\n  b1: { period: 100ms, programs: [ps1_horn] }\n"
        "  normal: { period: 100ms }\n";
    files["control/ps1_horn.yaml"] =
        "program: ps1_horn\nblocks:\n  - id: run\n    type: digital_output\n"
        "    in: { value: true }\n    output: ps1.l\n";
    const Expanded expanded = expanded_of(files);
    ASSERT_TRUE(expanded.ok);
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(local->sources, (std::vector<std::string>{"cmd", "b1"}));
}

// The authority entry of ps1.e and the sources of small_file().
// The fields before `at`: an entry changed here keeps its place.
constexpr std::string_view LAMP_AUTHORITY =
    R"({"output":"ps1.e","area":"ps1","local_blocks_auto":"false",)"
    R"("panel_input":"","panel_active":"")";
constexpr std::string_view SOURCES = R"("sources":["cmd"])";

std::string authority_entry(std::string_view blocks, std::string_view input,
                            std::string_view active) {
    return R"({"output":"ps1.e","area":"ps1","local_blocks_auto":")" +
           std::string(blocks) + R"(","panel_input":")" + std::string(input) +
           R"(","panel_active":")" + std::string(active) + "\"";
}

// The `at` of ps1.e's entry in `text`, `"at":"<file>:<line>.<column>"`.
std::string lamp_at(const std::string& text) {
    const std::size_t entry = text.find(LAMP_AUTHORITY);
    const std::size_t start = text.find(R"("at":")", entry);
    const std::size_t end =
        text.find('"', start + std::string_view(R"("at":")").size());
    if (entry == std::string::npos || start == std::string::npos ||
        end == std::string::npos) {
        ADD_FAILURE() << "no at";
        return {};
    }
    return text.substr(start, end + 1 - start);
}

// Where ps1.e's area is named: in areas.yaml, at its key `ps1`.
TEST(ExpandedLoader, AnAuthorityEntryNamesItsAreasPlace) {
    const std::string text = small_file();
    const std::string place = lamp_at(text);
    const Result<ExpandedConfig> loaded = load_expanded_config(text, "io");
    ASSERT_TRUE(loaded.ok());
    ASSERT_FALSE(loaded.value().authority.empty());
    EXPECT_EQ(loaded.value().authority.front().at,
              (Location{.file = "areas.yaml", .line = 2, .column = 3}));
    const std::string index = place.substr(6, place.find(':', 6) - 6);
    EXPECT_EQ(refusal(changed(text, place, R"("at":")" + index + R"(:1.1")")),
              StatusCode::OK);
    const std::vector<std::string> refused{R"("at":"x:2.3")",
                                           R"("at":"99:2.3")",
                                           R"("at":")" + index + ":0.3\"",
                                           R"("at":")" + index + ":2.0\"",
                                           R"("at":")" + index + ":02.3\"",
                                           R"("at":")" + index + ":2\"",
                                           R"("at":")" + index + "-2.3\"",
                                           R"("at":"")",
                                           R"("place":"0:2.3")"};
    for (const std::string& change : refused) {
        EXPECT_EQ(refusal(changed(text, place, change)),
                  StatusCode::DATA_CORRUPT)
            << change;
    }
}

// A node's own place: its line and column count from 1, as an `at` does.
// The first node of the root with each changed to 0 is refused, and with
// each changed to 1 is read.
TEST(ExpandedLoader, RefusesANodeAtLineOrColumnZero) {
    const std::string text = small_file();
    // The `channels` key: its place is the digits before its space.
    const std::size_t token = text.find(" channels\"");
    ASSERT_NE(token, std::string::npos);
    const std::size_t dot = text.rfind('.', token);
    std::size_t line = dot;
    while (line > 0 && text[line - 1] >= '0' && text[line - 1] <= '9') {
        --line;
    }
    ASSERT_LT(line, dot);
    const auto with = [&](std::string_view new_line,
                          std::string_view new_column) {
        std::string other = text;
        other.replace(dot + 1, token - dot - 1, new_column);
        other.replace(line, dot - line, new_line);
        return refusal(other);
    };
    EXPECT_EQ(with("1", "1"), StatusCode::OK);
    EXPECT_EQ(with("0", "1"), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(with("1", "0"), StatusCode::DATA_CORRUPT);
}

// The protocol `io` runs as the process `io` (12.2): a file of `drv-io`
// is refused, whoever loads it.
TEST(ExpandedLoader, RefusesAFileOfDrvIo) {
    const Expanded expanded = expanded_of(test_tree());
    ASSERT_TRUE(expanded.ok);
    ASSERT_EQ(expanded.files.size(), 2U);
    const std::string& text = expanded.files[0].text;
    ASSERT_EQ(expanded.files[0].process, "drv-modbus");
    constexpr std::string_view PROCESS = R"("process":"drv-modbus")";
    ASSERT_NE(text.find(PROCESS), std::string::npos);
    // The same file under another driver's name is read; under `drv-io`,
    // not.
    EXPECT_TRUE(load_expanded_config(
                    changed(text, PROCESS, R"("process":"drv-iox")"), "drv-iox")
                    .ok());
    EXPECT_EQ(load_expanded_config(
                  changed(text, PROCESS, R"("process":"drv-io")"), "drv-io")
                  .status()
                  .code(),
              StatusCode::DATA_CORRUPT);
}

// Test 21: a format-1 file without either part is refused (0.11).
TEST(ExpandedLoader, RefusesAFileWithoutAuthorityOrSources) {
    const std::string text = small_file();
    ASSERT_EQ(refusal(text), StatusCode::OK);
    const std::size_t table = text.find(R"("authority":[)");
    const std::size_t end = text.find('\n', table);
    ASSERT_NE(table, std::string::npos);
    std::string without = text;
    without.erase(table, end + 1 - table);
    EXPECT_EQ(refusal(without), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(refusal(changed(text, std::string(SOURCES) + ",\n", "")),
              StatusCode::DATA_CORRUPT);
}

TEST(ExpandedLoader, AnAuthorityEntryAtItsEdges) {
    const std::string text = small_file();
    for (const std::string& accepted :
         {authority_entry("true", "ps1.panel.local", "true"),
          authority_entry("false", "ps1.panel.local", "false"),
          authority_entry("false", "", "")}) {
        EXPECT_EQ(refusal(changed(text, LAMP_AUTHORITY, accepted)),
                  StatusCode::OK)
            << accepted;
    }
}

TEST(ExpandedLoader, RefusesAnAuthorityEntryOutsideItsRules) {
    const std::string text = small_file();
    for (const std::string& refused : {
             // Blocking needs a panel (CF-718); booleans as text only.
             authority_entry("true", "", ""),
             authority_entry("yes", "", ""),
             authority_entry("yes", "ps1.panel.local", "true"),
             authority_entry("", "", ""),
             // The panel's input and value together, the input a tag name.
             authority_entry("false", "ps1.panel.local", ""),
             authority_entry("false", "", "true"),
             authority_entry("false", "ps1.panel.local", "1"),
             authority_entry("false", "PS1.Panel", "true"),
             // Another output or area; a key out of order, missing or more.
             std::string(R"({"output":"ps1.l","area":"ps1",)"
                         R"("local_blocks_auto":"false","panel_input":"",)"
                         R"("panel_active":"")"),
             std::string(R"({"output":"ps1.e","area":"ps2",)"
                         R"("local_blocks_auto":"false","panel_input":"",)"
                         R"("panel_active":"")"),
             std::string(R"({"area":"ps1","output":"ps1.e",)"
                         R"("local_blocks_auto":"false","panel_input":"",)"
                         R"("panel_active":"")"),
             std::string(R"({"output":"ps1.e","area":"ps1",)"
                         R"("local_blocks_auto":"false","panel_input":"")"),
             std::string(R"({"output":"ps1.e","area":"ps1",)"
                         R"("local_blocks_auto":"false","panel_input":"",)"
                         R"("panel_active":"","x":"")"),
         }) {
        EXPECT_EQ(refusal(changed(text, LAMP_AUTHORITY, refused)),
                  StatusCode::DATA_CORRUPT)
            << refused;
    }
}

TEST(ExpandedLoader, SourcesAtTheirEdges) {
    const std::string text = small_file();
    for (const std::string_view accepted :
         {R"("sources":[])", R"("sources":["cmd","fast","normal"])",
          R"("sources":["normal"])", R"("sources":["cmd","abc-0123abcd"])",
          R"("sources":["cmd","abcdefghijkl"])"}) {
        EXPECT_EQ(refusal(changed(text, SOURCES, accepted)), StatusCode::OK)
            << accepted;
    }
    for (const std::string_view refused :
         {R"("sources":["fast","cmd"])", R"("sources":["cmd","normal","fast"])",
          R"("sources":["cmd","cmd"])", R"("sources":["normal","normal"])",
          R"("sources":["Normal"])", R"("sources":["abcdefghijklm"])",
          R"("sources":["abc-0123ABCD"])", R"("sources":["abcd-0123abc"])",
          R"("sources":["abc-0123abcz"])", R"("sources":["abc.0123abcd"])",
          R"("sources":["abc-0123abc"])", R"("sources":[""])",
          R"("sources":["a.b"])", R"("sources":[[]])"}) {
        EXPECT_EQ(refusal(changed(text, SOURCES, refused)),
                  StatusCode::DATA_CORRUPT)
            << refused;
    }
}

// At most 126 sources: one wait set's command queues (tag database
// contract 8.4).
TEST(ExpandedLoader, SourcesAtTheirLimitAndOnePast) {
    const std::string text = small_file();
    std::string sources = R"("sources":["cmd")";
    for (std::size_t i = 1; i < EXPANDED_MAX_SOURCES; ++i) {
        const std::string name = std::to_string(i);
        sources += ",\"t" + std::string(3 - name.size(), '0') + name + "\"";
    }
    EXPECT_EQ(refusal(changed(text, SOURCES, sources + "]")), StatusCode::OK);
    EXPECT_EQ(refusal(changed(text, SOURCES, sources + R"(,"t999"])")),
              StatusCode::OUT_OF_RANGE);
}

// The writer stops at its size limit, the limit the loader reads (13.3).
TEST(ExpandedWriter, StopsAtItsSizeLimit) {
    const Expanded expanded = expanded_of(test_tree());
    const ExpandedConfig* local = config_of(expanded, "io");
    ASSERT_NE(local, nullptr);
    const Result<std::string> whole = write_expanded_config(*local);
    ASSERT_TRUE(whole.ok());
    const std::size_t size = whole.value().size();
    EXPECT_TRUE(write_expanded_config(*local, size).ok());
    EXPECT_EQ(write_expanded_config(*local, size - 1).status().code(),
              StatusCode::OUT_OF_RANGE);
    EXPECT_EQ(write_expanded_config(*local, 1).status().code(),
              StatusCode::OUT_OF_RANGE);
}

// --- The identity of a live reload (D-324) ---------------------------------

// The text of `io`'s expanded file of `files`.
std::string io_text_of(const Files& files) {
    const Expanded expanded = expanded_of(files);
    for (const auto& file : expanded.files) {
        if (file.process == "io") {
            return file.text;
        }
    }
    ADD_FAILURE() << "no file of io";
    return {};
}

// The text of `io`'s expanded file of the test tree.
std::string io_text() {
    return io_text_of(test_tree());
}

// `text`, an expanded file of io, with the scan period `period`.
std::string with_period(std::string text, std::string_view period) {
    constexpr std::string_view KEY = R"("scan_period":")";
    const std::size_t key = text.find(KEY);
    if (key == std::string::npos) {
        ADD_FAILURE() << "no scan_period";
        return text;
    }
    const std::size_t from = key + KEY.size();
    text.replace(from, text.find('"', from) - from, period);
    return text;
}

// The offsets of the first character of a non-empty string value: the
// first of each member of the outer object but `config_id`, and every one
// of `process_settings` but the period's.
std::vector<std::size_t> one_per_section(std::string_view text) {
    json::ReaderLimits limits;
    limits.bytes = text.size();
    limits.string_bytes = text.size();
    limits.key_bytes = text.size();
    json::Reader reader(text, limits);
    std::vector<std::size_t> out;
    bool wanted = false;
    bool in_settings = false;
    bool period = false;
    for (Result<json::Token> token = reader.next();
         token.ok() && token.value() != json::Token::END;
         token = reader.next()) {
        if (token.value() == json::Token::KEY && reader.depth() == 1) {
            wanted = reader.text() != "config_id";
            in_settings = reader.text() == "process_settings";
            period = false;
        } else if (token.value() == json::Token::KEY && in_settings &&
                   reader.depth() == 2) {
            wanted = true;
            period = reader.text() == "scan_period";
        } else if (token.value() == json::Token::STRING && wanted && !period &&
                   !reader.text().empty()) {
            out.push_back(reader.offset() + 1);
            wanted = false;
        }
    }
    return out;
}

TEST(ExpandedIdentity, TheSameTextHasTheSameIdentity) {
    const std::string text = io_text();
    const std::optional<Sha256Digest> first = expanded_identity(text);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(expanded_identity(std::string(text)), first);
}

// Only the period differs: the same identity, wherever the texts sit.
TEST(ExpandedIdentity, APeriodOnlyChangeIsIdentical) {
    const std::string text = io_text();
    const std::optional<Sha256Digest> ten =
        expanded_identity(with_period(text, "10ms"));
    ASSERT_TRUE(ten.has_value());
    EXPECT_EQ(expanded_identity(with_period(text, "100ms")), ten);
    EXPECT_EQ(expanded_identity(with_period(text, "25ms")), ten);
}

// A task's new period, written by validation, changes io's scan period and
// `config_id` alone: a live re-time (D-317). Past the cap, not even it.
TEST(ExpandedIdentity, AChangedTaskPeriodIsIdentical) {
    const auto with_task = [](std::string_view period) {
        Files files = test_tree();
        files["control/tasks.yaml"] =
            "tasks:\n  normal: { period: " + std::string(period) + " }\n";
        return io_text_of(files);
    };
    const std::string fifty = with_task("50ms");
    const std::string twenty = with_task("20ms");
    EXPECT_NE(fifty.find(R"("scan_period":"50ms")"), std::string::npos);
    EXPECT_NE(twenty.find(R"("scan_period":"20ms")"), std::string::npos);
    const std::optional<Sha256Digest> identity = expanded_identity(fifty);
    ASSERT_TRUE(identity.has_value());
    EXPECT_EQ(expanded_identity(twenty), identity);
    EXPECT_NE(with_task("1s").find(R"("scan_period":"100ms")"),
              std::string::npos);
}

// Each version's file carries its own `config_id`: a new version whose
// file is otherwise the same, its period too, is identical.
TEST(ExpandedIdentity, AnotherConfigIdIsIdentical) {
    const std::string plain = io_text();
    constexpr std::string_view KEY = R"("config_id":")";
    const std::size_t key = plain.find(KEY);
    ASSERT_NE(key, std::string::npos);
    std::string other = plain;
    const std::size_t first = key + KEY.size();
    other[first] = other[first] == 'a' ? 'b' : 'a';
    ASSERT_NE(other, plain);
    const std::optional<Sha256Digest> base =
        expanded_identity(with_period(plain, "10ms"));
    ASSERT_TRUE(base.has_value());
    EXPECT_EQ(expanded_identity(with_period(other, "10ms")), base);
    EXPECT_EQ(expanded_identity(with_period(other, "50ms")), base);
}

// One changed character in each section of the file, the period present
// in both: never identical.
TEST(ExpandedIdentity, AnyOtherChangeIsNotIdentical) {
    const std::string text = with_period(io_text(), "10ms");
    const std::optional<Sha256Digest> base = expanded_identity(text);
    ASSERT_TRUE(base.has_value());
    // How much of the text a failure shows, in bytes.
    constexpr std::size_t HEAD_BYTES = 400;
    constexpr std::size_t PLACE_BYTES = 40;
    const std::vector<std::size_t> places = one_per_section(text);
    ASSERT_GE(places.size(), 5U) << text.substr(0, HEAD_BYTES);
    for (const std::size_t place : places) {
        std::string changed = text;
        changed[place] = changed[place] == 'x' ? 'y' : 'x';
        EXPECT_NE(expanded_identity(changed), base)
            << "at byte " << place << ": " << text.substr(place, PLACE_BYTES);
    }
}

// A text that is not such an object has no identity: the reload then
// takes the detach.
TEST(ExpandedIdentity, ATextWithoutProcessSettingsHasNone) {
    EXPECT_FALSE(expanded_identity("").has_value());
    EXPECT_FALSE(expanded_identity("[]").has_value());
    EXPECT_FALSE(expanded_identity(R"({"a":"b"})").has_value());
    EXPECT_FALSE(expanded_identity(R"({"process_settings":"b"})").has_value());
    EXPECT_FALSE(expanded_identity(R"({"process_settings":{)").has_value());
    EXPECT_TRUE(expanded_identity(R"({"process_settings":{}})").has_value());
}

// Another process's change that leaves the tag set alone (a modbus unit
// address) changes the tree's config_id and nothing else of io's file.
TEST(ExpandedIdentity, AnotherProcessesChangeKeepsIoIdentical) {
    Files changed = test_tree();
    changed["drivers/modbus/line1.yaml"] =
        channel("  - name: ps1.m1\n    template: meter_b\n    unit_id: 2\n");
    const std::string before = io_text();
    const std::string after = io_text_of(changed);
    ASSERT_NE(before, after);
    EXPECT_EQ(expanded_identity(before), expanded_identity(after));
}

// config_hash is the whole tag set's (TD 13.2): a point added to another
// process changes io's identity, so that reload goes through the detach.
TEST(ExpandedIdentity, ATagAddedElsewhereIsNotIdentical) {
    Files changed = test_tree();
    changed["templates/meter_b.yaml"] =
        std::string(METER) +
        "  - { name: extra, address: { table: holding, register: 40, "
        "type: uint16 } }\n";
    EXPECT_NE(expanded_identity(io_text()),
              expanded_identity(io_text_of(changed)));
}

// Each node of the file carries its line and column (D-192): a line moved
// in a file io shares, by a comment here, changes io's identity too.
TEST(ExpandedIdentity, ALineMovedInASharedFileIsNotIdentical) {
    Files changed = test_tree();
    changed["outputs/ps1.yaml"] = "# moved\n" + std::string(OUTPUTS);
    EXPECT_NE(expanded_identity(io_text()),
              expanded_identity(io_text_of(changed)));
}

}  // namespace
}  // namespace scada::conf
