// The compile step's outputs (configuration schemas 7.1, 7.2, 13.3; D-185,
// slice 8a-2c-1), on fixtures written as YAML.

#include "compile_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/types.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace scada::driver {
namespace {

using test::compile_yaml;
using test::Compiled;
using test::joined;
using test::one_device;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the test data

constexpr std::int64_t SECOND_NS = 1'000'000'000;

// A writable coil `run`, a writable int16 register `speed` (divide_by 10),
// a read-only coil `state` and a writable uint64 register `count`.
constexpr const char* POINTS =
    "          - { name: run, access: rw, storage: volatile, address: "
    "{ table: coil, register: 1 } }\n"
    "          - { name: speed, access: rw, storage: volatile, scale: "
    "{ divide_by: 10 }, address: { table: holding, register: 2, type: int16 } "
    "}\n"
    "          - { name: state, address: { table: coil, register: 3 } }\n"
    "          - { name: count, access: rw, storage: volatile, address: "
    "{ table: holding, register: 4, type: uint64 } }\n";

// Write-only points whose addresses carry encodings (CS A.5): `cb` an
// `on` and an `off`, `reset` a fixed `value`, `mode` `values` for both
// states.
constexpr const char* ENCODED =
    "          - { name: cb, access: wo, storage: volatile, address: "
    "{ write: { on: { table: holding, register: 10, value: 0xFF00 }, "
    "off: { table: holding, register: 11, value: 0xFF00 } } } }\n"
    "          - { name: reset, access: wo, storage: volatile, address: "
    "{ table: coil, register: 12, write: { value: 1 } } }\n"
    "          - { name: mode, access: wo, storage: volatile, address: "
    "{ table: coil, register: 13, write: { values: { true: 0, false: "
    "1 } } } }\n";

// The fixture with `outputs`, each a line of the outputs list.
std::string with_outputs(const std::string& outputs,
                         const std::string& points = POINTS) {
    return one_device(points) + "outputs:\n" + outputs;
}

const CompiledDevice& device_of(const Compiled& compiled) {
    return compiled.config.channels.at(0).devices.at(0);
}

bool refused_with(const Compiled& compiled, const std::string& code,
                  const std::string& text) {
    const std::string all = joined(compiled.errors);
    return !compiled.status.ok() && all.find(code) != std::string::npos &&
           all.find(text) != std::string::npos;
}

TEST(CompileOutputs, AnOutputIsPlacedOnItsTarget) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: pump.run_cmd, area: a, kind: single, target: d1.run, "
        "feedback: d1.state, interlocks: [] }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = device_of(compiled);
    ASSERT_EQ(device.outputs.size(), 1U);
    const CompiledOutput& output = device.outputs[0];
    EXPECT_EQ(output.name, "pump.run_cmd");
    EXPECT_EQ(output.point, 0U);
    EXPECT_EQ(output.kind, OutputKind::SINGLE);
    EXPECT_FALSE(output.on_only);
    EXPECT_EQ(output.model, ControlModel::DIRECT);
    EXPECT_EQ(output.select_timeout_ns, DEFAULT_SELECT_TIMEOUT_NS);
    EXPECT_EQ(output.raw_width, 1U);
    EXPECT_FALSE(output.local_blocks_auto);
    EXPECT_TRUE(output.panel_input.empty());
}

// Each kind; `on_only` is true by default for a trigger and a pulse only,
// and `latch` behaves as `single` (CS 7.2).
TEST(CompileOutputs, EachKindAndItsOnOnlyDefault) {
    struct Case {
        std::string kind;
        std::string target;
        OutputKind expected;
        bool on_only;
    };
    for (const Case& each :
         {Case{"single", "d1.run", OutputKind::SINGLE, false},
          Case{"latch", "d1.run", OutputKind::SINGLE, false},
          Case{"trigger", "d1.reset", OutputKind::TRIGGER, true},
          Case{"pulse", "d1.reset", OutputKind::PULSE, true},
          Case{"setpoint", "d1.speed", OutputKind::SETPOINT, false}}) {
        const Compiled compiled = compile_yaml(with_outputs(
            "  - { name: o, area: a, kind: " + each.kind +
                ", target: " + each.target + ", no_feedback: true }\n",
            std::string(POINTS) + ENCODED));
        ASSERT_TRUE(compiled.status.ok()) << each.kind << "\n"
                                          << joined(compiled.errors);
        const CompiledOutput& output = device_of(compiled).outputs.at(0);
        EXPECT_EQ(output.kind, each.expected) << each.kind;
        EXPECT_EQ(output.on_only, each.on_only) << each.kind;
    }
}

TEST(CompileOutputs, AGivenOnOnlyIsKept) {
    const Compiled given = compile_yaml(with_outputs(
        "  - { name: o, area: a, kind: single, on_only: true, target: d1.run, "
        "no_feedback: true }\n"));
    ASSERT_TRUE(given.status.ok()) << joined(given.errors);
    EXPECT_TRUE(device_of(given).outputs.at(0).on_only);
}

TEST(CompileOutputs, SelectBeforeOperateAndItsTimeout) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: o, area: a, kind: single, target: d1.run, sbo: true, "
        "select_timeout: 5s, no_feedback: true }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledOutput& output = device_of(compiled).outputs.at(0);
    EXPECT_EQ(output.model, ControlModel::SBO);
    EXPECT_EQ(output.select_timeout_ns, 5 * SECOND_NS);
}

TEST(CompileOutputs, LimitsInTheTargetsType) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: o, area: a, kind: setpoint, target: d1.speed, "
        "no_feedback: true, limits: { min: 0, max: 100.5, ranges: [[0, 10], "
        "[20, 30]], rate: 5 } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledOutput& output = device_of(compiled).outputs.at(0);
    const TagValue min = output.limits.min.value_or(TagValue{});
    const TagValue max = output.limits.max.value_or(TagValue{});
    EXPECT_EQ(min.type, tag::TagType::FLOAT64);
    EXPECT_EQ(min.f, 0.0);
    EXPECT_EQ(max.f, 100.5);
    ASSERT_EQ(output.limits.ranges.size(), 2U);
    EXPECT_EQ(output.limits.ranges[1].lo.f, 20.0);
    EXPECT_EQ(output.limits.ranges[1].hi.f, 30.0);
    EXPECT_EQ(output.limits.rate, 5.0);
    EXPECT_EQ(output.raw_width, 16U);
}

// A UINT64 bound is kept exactly, never rounded to a double (PR 193 M1).
TEST(CompileOutputs, AnIntegerBoundIsExact) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: o, area: a, kind: setpoint, target: d1.count, "
        "no_feedback: true, limits: { min: 0, max: 18446744073709551615 } "
        "}\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledOutput& output = device_of(compiled).outputs.at(0);
    const TagValue max = output.limits.max.value_or(TagValue{});
    EXPECT_EQ(max.type, tag::TagType::UINT64);
    EXPECT_EQ(max.u, std::numeric_limits<std::uint64_t>::max());
}

// Feedback on the target's device, on another device of the channel (its
// device kept), with a settle time, none, and on no point of this driver
// (no read-back: it waits for its own poll).
TEST(CompileOutputs, TheFeedbackForms) {
    const std::string second_device =
        "      - name: d2\n"
        "        unit_id: 2\n"
        "        points:\n"
        "          - { name: on_fb, address: { table: coil, register: 1 } }\n"
        "          - { name: off_fb, address: { table: coil, register: 2 } "
        "}\n";
    const Compiled compiled = compile_yaml(
        one_device(POINTS) + second_device +
        "outputs:\n"
        "  - { name: a1, area: a, kind: single, target: d1.run, feedback: "
        "d1.state }\n"
        "  - { name: a2, area: a, kind: setpoint, target: d1.speed, feedback: "
        "{ tag: d1.speed, within: 1, settle: 2s } }\n"
        "  - { name: a3, area: a, kind: setpoint, target: d1.count, "
        "no_feedback: true }\n");
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const std::vector<CompiledOutput>& outputs = device_of(compiled).outputs;
    ASSERT_EQ(outputs.size(), 3U);
    EXPECT_EQ(outputs[0].feedback_count, 1U);
    EXPECT_EQ(outputs[0].feedback_points[0], 2U);
    EXPECT_FALSE(outputs[0].feedback_device.has_value());
    EXPECT_EQ(outputs[1].feedback_count, 1U);
    EXPECT_EQ(outputs[1].feedback_points[0], 1U);
    EXPECT_EQ(outputs[1].settle_ns, 2 * SECOND_NS);
    EXPECT_EQ(outputs[2].feedback_count, 0U);

    const Compiled two = compile_yaml(
        one_device(POINTS) + second_device +
        "outputs:\n"
        "  - { name: b1, area: a, kind: single, target: d1.run, feedback: "
        "{ on: d2.on_fb, off: d2.off_fb } }\n"
        "  - { name: b2, area: a, kind: setpoint, target: d1.speed, feedback: "
        "elsewhere.speed }\n"
        "  - { name: b3, area: a, kind: setpoint, target: d1.count, feedback: "
        "{ on: d2.on_fb, off: d1.state } }\n");
    ASSERT_TRUE(two.status.ok()) << joined(two.errors);
    const std::vector<CompiledOutput>& others = device_of(two).outputs;
    ASSERT_EQ(others.size(), 3U);
    EXPECT_EQ(others[0].feedback_count, 2U);
    EXPECT_EQ(others[0].feedback_device, 1U);
    EXPECT_EQ(others[0].feedback_points[0], 0U);
    EXPECT_EQ(others[0].feedback_points[1], 1U);
    EXPECT_EQ(others[1].feedback_count, 0U);
    // On two devices: no read-back, as on another channel.
    EXPECT_EQ(others[2].feedback_count, 0U);
}

// What the contract refuses of a target or a value is refused again at
// its place (a second line behind validation).
TEST(CompileOutputs, WhatTheContractRefusesIsRefusedAgain) {
    struct Case {
        std::string outputs;
        std::string code;
        std::string text;
    };
    for (const Case& each : {
             Case{"  - { name: o, area: a, kind: single, target: d1.nothing, "
                  "no_feedback: true }\n",
                  "CF-644", "d1.nothing"},
             Case{"  - { name: o, area: a, kind: single, target: d1.state, "
                  "no_feedback: true }\n",
                  "CF-641", "not rw or wo"},
             Case{"  - { name: o, area: a, kind: single, target: d1.speed, "
                  "no_feedback: true }\n",
                  "CF-641", "does not fit"},
             Case{"  - { name: o, area: a, kind: toggle, target: d1.run, "
                  "no_feedback: true }\n",
                  "CF-641", "kind is"},
             Case{"  - { name: o, area: a, target: d1.run, no_feedback: true "
                  "}\n",
                  "CF-642", "no kind"},
             Case{"  - { name: o, area: a, kind: single, no_feedback: true }\n",
                  "CF-642", "no target"},
             Case{"  - { name: o, area: a, kind: single, target: d1.run, "
                  "no_feedback: true }\n"
                  "  - { name: p, area: a, kind: single, target: d1.run, "
                  "no_feedback: true }\n",
                  "CF-641", "another output's"},
             Case{"  - { name: o, area: a, kind: single, target: d1.run, "
                  "sbo: true, select_timeout: 61s, no_feedback: true }\n",
                  "CF-641", "select_timeout"},
             Case{"  - { name: o, area: a, kind: setpoint, target: d1.speed, "
                  "no_feedback: true, limits: { rate: 0 } }\n",
                  "CF-641", "positive"},
             Case{"  - { name: o, area: a, kind: setpoint, target: d1.count, "
                  "no_feedback: true, limits: { max: -1 } }\n",
                  "CF-641", "not of the point's type"},
         }) {
        const Compiled compiled = compile_yaml(with_outputs(each.outputs));
        EXPECT_TRUE(refused_with(compiled, each.code, each.text))
            << each.outputs << joined(compiled.errors);
    }
}

// `rate` on a `wo` target has no reference (CF-724); an `exponent_from`
// target is not writable (CF-708).
TEST(CompileOutputs, ARateOnAWriteOnlyTargetAndAnExponentAreRefused) {
    const Compiled rated = compile_yaml(with_outputs(
        "  - { name: o, area: a, kind: setpoint, target: d1.w, no_feedback: "
        "true, limits: { rate: 1 } }\n",
        "          - { name: w, access: wo, storage: volatile, address: "
        "{ table: holding, register: 1, type: uint16 } }\n"));
    EXPECT_TRUE(refused_with(rated, "CF-641", "CF-724"))
        << joined(rated.errors);
    const Compiled exponent = compile_yaml(with_outputs(
        "  - { name: o, area: a, kind: setpoint, target: d1.p, no_feedback: "
        "true }\n",
        "          - { name: e, address: { table: holding, register: 1, type: "
        "int16 } }\n"
        "          - { name: p, access: rw, storage: volatile, exponent_from: "
        "{ point: e, direction: multiply }, address: { table: holding, "
        "register: 2, type: int16 } }\n"));
    EXPECT_TRUE(refused_with(exponent, "CF-641", "CF-708"))
        << joined(exponent.errors);
}

// Feedback on another channel has no read-back (8.10): it waits for its
// own poll.
TEST(CompileOutputs, FeedbackOnAnotherChannelHasNoReadBack) {
    const Compiled compiled = compile_yaml(
        one_device(POINTS) +
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c2.yaml\n"
        "    channel: { name: c2, type: tcp }\n"
        "    devices:\n"
        "      - name: e1\n"
        "        unit_id: 1\n"
        "        points:\n"
        "          - { name: fb, address: { table: coil, register: 1 } }\n"
        "outputs:\n"
        "  - { name: o, area: a, kind: single, target: d1.run, feedback: "
        "e1.fb }\n");
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    EXPECT_EQ(device_of(compiled).outputs.at(0).feedback_count, 0U);
}

// The point an identity check reads is no tag, so no output targets it.
TEST(CompileOutputs, AnIdentityPointIsNoTarget) {
    const Compiled compiled = compile_yaml(
        one_device(POINTS,
                   "        identify:\n"
                   "          - { address: { table: input, register: 100, "
                   "type: uint16 }, equals: 1 }\n") +
        "outputs:\n"
        "  - { name: o, area: a, kind: setpoint, target: d1.#identify.0, "
        "no_feedback: true }\n");
    EXPECT_TRUE(refused_with(compiled, "CF-644", "#identify.0"))
        << joined(compiled.errors);
}

// The test protocol compiles the lists of writes from the target's
// address (D-180; CS A.5), as a protocol's `configure` does: the value at
// the point's units, `on` and `off` encodings, `values`, a fixed `value`.
TEST(CompileOutputs, TheProtocolCompilesTheListsOfWrites) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: a, area: a, kind: single, target: d1.run, no_feedback: "
        "true }\n"
        "  - { name: b, area: a, kind: setpoint, target: d1.speed, "
        "no_feedback: true }\n"
        "  - { name: c, area: a, kind: double, target: d1.cb, no_feedback: "
        "true }\n"
        "  - { name: d, area: a, kind: trigger, target: d1.reset, "
        "no_feedback: true }\n"
        "  - { name: e, area: a, kind: single, target: d1.mode, no_feedback: "
        "true }\n",
        std::string(POINTS) + ENCODED));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const std::vector<CompiledOutput>& outputs = device_of(compiled).outputs;
    ASSERT_EQ(outputs.size(), 5U);
    EXPECT_EQ(outputs[0].value.size, 1U);
    EXPECT_EQ(outputs[0].value.steps[0].carries, WriteStep::Carries::VALUE);
    EXPECT_EQ(outputs[0].value.steps[0].width, 1U);
    EXPECT_EQ(outputs[1].value.steps[0].width, 16U);
    EXPECT_EQ(outputs[1].value.steps[0].first, 2U);
    EXPECT_EQ(outputs[2].on.steps[0].first, 10U);
    EXPECT_EQ(outputs[2].on.steps[0].pattern, 0xFF00U);
    EXPECT_EQ(outputs[2].off.steps[0].first, 11U);
    EXPECT_EQ(outputs[2].value.size, 0U);
    EXPECT_EQ(outputs[3].on.steps[0].carries, WriteStep::Carries::FIXED);
    EXPECT_EQ(outputs[3].on.steps[0].pattern, 1U);
    EXPECT_EQ(outputs[4].on.steps[0].pattern, 0U);
    EXPECT_EQ(outputs[4].off.steps[0].pattern, 1U);
}

// A single whose encodings give only its on state is on-only: its off is
// refused at check 4 (CS 7.2, A.5).
TEST(CompileOutputs, ASingleEncodedForOnAloneIsOnOnly) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: a, area: a, kind: single, target: d1.opener, "
        "no_feedback: true }\n"
        "  - { name: b, area: a, kind: single, target: d1.starter, "
        "no_feedback: true }\n"
        "  - { name: c, area: a, kind: single, target: d1.mode, "
        "no_feedback: true }\n",
        std::string(POINTS) + ENCODED +
            "          - { name: opener, access: wo, storage: volatile, "
            "address: { table: coil, register: 20, write: { on: { table: "
            "holding, register: 20, value: 1 } } } }\n"
            "          - { name: starter, access: wo, storage: volatile, "
            "address: { table: coil, register: 21, write: { values: { true: "
            "1 } } } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const std::vector<CompiledOutput>& outputs = device_of(compiled).outputs;
    ASSERT_EQ(outputs.size(), 3U);
    EXPECT_TRUE(outputs[0].on_only);
    EXPECT_TRUE(outputs[1].on_only);
    EXPECT_FALSE(outputs[2].on_only);  // both states encoded
}

// A list of writes the output's kind needs, which the protocol left empty,
// is refused at compile, not at the first command.
TEST(CompileOutputs, AKindWithoutTheWritesItNeedsIsRefused) {
    const std::string points =
        std::string(POINTS) + ENCODED +
        "          - { name: closer, access: wo, storage: volatile, address: "
        "{ table: coil, register: 20, write: { values: { false: 1 } } } }\n"
        "          - { name: word, access: rw, storage: volatile, address: "
        "{ table: holding, register: 21, type: uint16 } }\n"
        "          - { name: flag, access: rw, storage: volatile, address: "
        "{ table: holding, register: 22, bit: 3 } }\n"
        "          - { name: half, access: wo, storage: volatile, "
        "address: { write: { on: { table: holding, register: 23, value: 1 } "
        "} } }\n";
    struct Case {
        std::string outputs;
        std::string text;
    };
    for (const Case& each : {
             // Only an `off` list: nothing for on.
             Case{"  - { name: o, area: a, kind: single, target: d1.closer, "
                  "no_feedback: true }\n",
                  "no on writes"},
             // A bit of a register, written alone, has no list (8.4).
             Case{"  - { name: o, area: a, kind: single, target: d1.flag, "
                  "no_feedback: true }\n",
                  "no on writes"},
             Case{"  - { name: o, area: a, kind: setpoint, target: d1.flag, "
                  "no_feedback: true }\n",
                  "no value writes"},
             Case{"  - { name: o, area: a, kind: pulse, target: d1.run, "
                  "no_feedback: true }\n",
                  "no on writes"},
             Case{"  - { name: o, area: a, kind: trigger, target: d1.run, "
                  "no_feedback: true }\n",
                  "no on writes"},
             Case{"  - { name: o, area: a, kind: double, target: d1.half, "
                  "no_feedback: true }\n",
                  "no off writes"},
         }) {
        const Compiled compiled =
            compile_yaml(with_outputs(each.outputs, points));
        EXPECT_TRUE(refused_with(compiled, "CF-641", each.text))
            << each.outputs << joined(compiled.errors);
    }
    // An on-only double needs no off.
    const Compiled on_only = compile_yaml(with_outputs(
        "  - { name: o, area: a, kind: double, on_only: true, target: "
        "d1.half, no_feedback: true }\n",
        points));
    EXPECT_TRUE(on_only.status.ok()) << joined(on_only.errors);
}

// An on-only output has no off value (CF-707): given, or a pulse's and a
// trigger's by default.
TEST(CompileOutputs, AnOnOnlyOutputWithAnOffValueIsRefused) {
    for (const std::string& output : {
             std::string("  - { name: o, area: a, kind: single, on_only: "
                         "true, target: d1.mode, no_feedback: true }\n"),
             std::string("  - { name: o, area: a, kind: pulse, target: "
                         "d1.mode, no_feedback: true }\n"),
         }) {
        const Compiled compiled =
            compile_yaml(with_outputs(output, std::string(POINTS) + ENCODED));
        EXPECT_TRUE(refused_with(compiled, "CF-641", "CF-707"))
            << output << joined(compiled.errors);
    }
}

// `min` above `max`, and a range whose `hi` is below its `lo`, are refused;
// equal bounds are not.
TEST(CompileOutputs, BoundsOutOfOrderAreRefused) {
    EXPECT_TRUE(refused_with(
        compile_yaml(with_outputs(
            "  - { name: o, area: a, kind: setpoint, target: d1.speed, "
            "no_feedback: true, limits: { min: 10, max: 9.9 } }\n")),
        "CF-641", "below `min`"));
    EXPECT_TRUE(refused_with(
        compile_yaml(with_outputs(
            "  - { name: o, area: a, kind: setpoint, target: d1.speed, "
            "no_feedback: true, limits: { ranges: [[0, 1], [5, 4]] } }\n")),
        "CF-641", "below its lo"));
    const Compiled equal = compile_yaml(with_outputs(
        "  - { name: o, area: a, kind: setpoint, target: d1.count, "
        "no_feedback: true, limits: { min: 18446744073709551615, max: "
        "18446744073709551615, ranges: [[3, 3]] } }\n"));
    EXPECT_TRUE(equal.status.ok()) << joined(equal.errors);
}

// Feedback named by bit tags reads back the word that holds them (CS 5.4),
// once; a bit tag is no target.
TEST(CompileOutputs, FeedbackOnBitTagsReadsBackTheirWord) {
    const std::string points =
        std::string(POINTS) +
        "          - { name: status, address: { table: holding, register: "
        "30, type: uint16 }, bits: { 0: closed, 1: open } }\n"
        "          - { name: other, tag: false, address: { table: holding, "
        "register: 31, type: uint16 }, bits: { 2: tripped } }\n";
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: a, area: a, kind: single, target: d1.run, feedback: { "
        "on: d1.closed, off: d1.open } }\n"
        "  - { name: b, area: a, kind: setpoint, target: d1.count, feedback: "
        "d1.tripped }\n",
        points));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const std::vector<CompiledOutput>& outputs = device_of(compiled).outputs;
    ASSERT_EQ(outputs.size(), 2U);
    EXPECT_EQ(outputs[0].feedback_count, 1U);
    EXPECT_EQ(outputs[0].feedback_points[0], 4U);
    EXPECT_FALSE(outputs[0].feedback_device.has_value());
    EXPECT_EQ(outputs[1].feedback_count, 1U);
    EXPECT_EQ(outputs[1].feedback_points[0], 5U);

    EXPECT_TRUE(refused_with(
        compile_yaml(with_outputs(
            "  - { name: o, area: a, kind: single, target: d1.closed, "
            "no_feedback: true }\n",
            points)),
        "CF-644", "d1.closed"));
}

// The area authority comes from the `authority` table (CS 13.3), which
// must pair with `outputs` by name.
TEST(CompileOutputs, TheAreaAuthorityPairsByName) {
    std::optional<conf::ExpandedConfig> file = test::expanded_of(with_outputs(
        "  - { name: o, area: a, kind: single, target: d1.run, no_feedback: "
        "true }\n"));
    if (!file) {
        FAIL();
    }
    file->authority.at(0).local_blocks_auto = "true";
    file->authority.at(0).panel_input = "ps1.panel.local";
    file->authority.at(0).panel_active = "false";
    const test::TestProtocol protocol;
    CompiledConfig out;
    conf::Diagnostics errors;
    ASSERT_TRUE(
        compile_config(CompileSource{.file = &*file}, protocol, out, errors)
            .ok());
    const CompiledOutput& output =
        out.channels.at(0).devices.at(0).outputs.at(0);
    EXPECT_TRUE(output.local_blocks_auto);
    EXPECT_EQ(output.panel_input, "ps1.panel.local");
    EXPECT_FALSE(output.panel_active);

    file->authority.at(0).output = "other";
    CompiledConfig refused;
    conf::Diagnostics refusals;
    EXPECT_FALSE(compile_config(CompileSource{.file = &*file}, protocol,
                                refused, refusals)
                     .ok());
    const std::string lines = joined(test::lines_of(refusals));
    EXPECT_NE(lines.find("authority table does not pair"), std::string::npos)
        << lines;
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
