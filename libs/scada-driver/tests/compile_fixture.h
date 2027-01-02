#ifndef SCADA_DRIVER_TESTS_COMPILE_FIXTURE_H
#define SCADA_DRIVER_TESTS_COMPILE_FIXTURE_H

// Expanded files for the compile step's tests, written as YAML: the text
// is parsed with libscada-conf's parser into the Document of an
// ExpandedConfig, every node outside a device instance, so that a
// diagnostic stands at its own line. The tests of rules that no file of the
// corpus holds use it; the corpus's pinned files are read by
// compile_test.cpp.

#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/types.h"
#include "scada/conf/yaml.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::test {

// One channel `c1` of type tcp with one device `d1` (unit 1) whose points
// are `points`, the YAML of a list item each, indented by six spaces.
inline std::string one_device(std::string_view points,
                              std::string_view device_keys = {}) {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        unit_id: 1\n";
    text += device_keys;
    text += "        points:\n";
    text += points;
    return text;
}

// Limits as the expanded file's loader has them: nodes only, no bound on
// the entries of one sequence (CS 13.3), for the compile's second lines
// past what validation writes.
inline conf::ParseLimits loader_limits() {
    return conf::ParseLimits{.max_nodes = conf::EXPANDED_MAX_NODES,
                             .max_entries = conf::EXPANDED_MAX_NODES};
}

// The text of scalar `key` of map `map`, else `fallback`.
inline std::string text_at(const conf::Document& document, conf::NodeId map,
                           std::string_view key, std::string_view fallback) {
    const std::optional<conf::NodeId> node = document.find(map, key);
    return std::string(node && document.kind(*node) == conf::NodeKind::SCALAR
                           ? document.text(*node)
                           : fallback);
}

// The fail-safe entry of `output`, as the writer resolves it (CS 7.2,
// 13.3): each key as the output gives it, else `hold` (a remote output
// whose safe_state is hold), a retry of 5s and 3 refusals, and the latch
// off with its window and clear by default (D-401).
inline conf::FailSafeActions fail_safe_entry(const conf::Document& document,
                                             conf::NodeId output) {
    const std::optional<conf::NodeId> name = document.find(output, "name");
    const std::optional<conf::NodeId> loss =
        document.find(output, "on_control_loss");
    // A key of `on_control_loss`, else `fallback`.
    const auto loss_at = [&](std::string_view key, std::string_view fallback) {
        return loss ? text_at(document, *loss, key, fallback)
                    : std::string(fallback);
    };
    return conf::FailSafeActions{
        .output = name ? std::string(document.text(*name)) : "",
        .on_shutdown = text_at(document, output, "on_shutdown", "hold"),
        .on_control_loss = loss_at("action", "hold"),
        .control_loss_after = loss_at("after", ""),
        .on_generation_change =
            text_at(document, output, "on_generation_change", "hold"),
        .failsafe_retry = text_at(document, output, "failsafe_retry", "5s"),
        .failsafe_max_refusals =
            text_at(document, output, "failsafe_max_refusals", "3"),
        .latch_after = loss_at("latch_after", "0"),
        .latch_window = loss_at("latch_window", "10m"),
        .latch_clear_after = loss_at("latch_clear_after", "30m")};
}

// The ExpandedConfig of `yaml`, or nothing (a failure is added).
inline std::optional<conf::ExpandedConfig> expanded_of(
    std::string_view yaml, const conf::ParseLimits& limits = {}) {
    conf::Diagnostics diagnostics;
    std::optional<conf::Document> document =
        conf::parse_yaml(yaml, "drivers/modbus/c1.yaml", diagnostics, limits);
    if (!document) {
        conf::Report report;
        diagnostics.move_into(report);
        ADD_FAILURE() << "the fixture's YAML does not parse: "
                      << (report.errors.empty()
                              ? std::string()
                              : conf::format(report.errors.front()));
        return std::nullopt;
    }
    conf::ScalarTypes types(*document);
    LargeVector<std::uint32_t> instance_of(document->size(),
                                           conf::ExpandedTree::NO_INSTANCE);
    // One authority entry per output, as the writer gives them (CS 13.3):
    // area `a`, which blocks nothing and has no panel.
    std::vector<conf::OutputAuthority> authority;
    // One fail-safe entry per output (`fail_safe_entry`).
    std::vector<conf::FailSafeActions> fail_safe;
    if (const std::optional<conf::NodeId> outputs =
            document->find(document->root(), "outputs")) {
        for (const conf::NodeId output : document->items(*outputs)) {
            const std::optional<conf::NodeId> name =
                document->find(output, "name");
            fail_safe.push_back(fail_safe_entry(*document, output));
            authority.push_back(conf::OutputAuthority{
                .output = name ? std::string(document->text(*name)) : "",
                .area = "a",
                .local_blocks_auto = "false",
                .panel_input = {},
                .panel_active = {},
                .at = {}});
        }
    }
    return conf::ExpandedConfig{
        .process = "drv-modbus",
        .writer = "test",
        .config_id = {},
        .config_hash = std::nullopt,
        .secrets = {},
        .tree = conf::ExpandedTree{.document = std::move(*document),
                                   .types = std::move(types),
                                   .instance_of = std::move(instance_of),
                                   .instances = {},
                                   .computed = {},
                                   .from_defaults = {}},
        .fail_safe = std::move(fail_safe),
        .authority = std::move(authority),
        .sources = {},
        .process_settings = {}};
}

// The diagnostics of `errors` as formatted lines.
inline std::vector<std::string> lines_of(conf::Diagnostics& errors) {
    conf::Report report;
    errors.move_into(report);
    std::vector<std::string> lines;
    lines.reserve(report.errors.size());
    for (const conf::Diagnostic& error : report.errors) {
        lines.push_back(conf::format(error));
    }
    return lines;
}

// The result of compiling a fixture with the test protocol.
struct Compiled {
    Status status;
    CompiledConfig config;
    std::vector<std::string> errors;
};

inline Compiled compile_yaml(
    std::string_view yaml, const ZoneSource* zones = nullptr,
    std::uint64_t health_pattern_work = conf::MAX_HEALTH_PATTERN_WORK,
    const conf::ParseLimits& limits = {},
    const TestProtocol& protocol = TestProtocol()) {
    Compiled out;
    const std::optional<conf::ExpandedConfig> file = expanded_of(yaml, limits);
    if (!file) {
        out.status = {StatusCode::INVALID_ARGUMENT, "no fixture"};
        return out;
    }
    conf::Diagnostics errors;
    out.status = compile_config(
        CompileSource{.file = &*file,
                      .zones = zones,
                      .health_pattern_work = health_pattern_work},
        protocol, out.config, errors);
    out.errors = lines_of(errors);
    return out;
}

// All lines of `errors`, for a failure message.
inline std::string joined(const std::vector<std::string>& errors) {
    std::ostringstream out;
    for (const std::string& line : errors) {
        out << line << "\n";
    }
    return out.str();
}

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_COMPILE_FIXTURE_H
