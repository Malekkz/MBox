// The compile step's outputs (configuration schemas 7.1, 7.2, 13.3; D-185,
// slice 8a-2c-1), on fixtures written as YAML.

#include "compile_outputs.h"
#include "compile_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/write_conversion.h"
#include "scada/tag/types.h"
#include "stop_budget_refusal.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using test::compile_yaml;
using test::Compiled;
using test::joined;
using test::one_device;
using test::TestProtocol;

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
    const Compiled compiled = compile_yaml(
        with_outputs("  - { name: pump.run_cmd, area: a, safe_state: hold, "
                     "kind: single, target: d1.run, "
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
            "  - { name: o, area: a, safe_state: hold, kind: " + each.kind +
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
    const Compiled given = compile_yaml(
        with_outputs("  - { name: o, area: a, safe_state: hold, kind: single, "
                     "on_only: true, target: d1.run, "
                     "no_feedback: true }\n"));
    ASSERT_TRUE(given.status.ok()) << joined(given.errors);
    EXPECT_TRUE(device_of(given).outputs.at(0).on_only);
}

TEST(CompileOutputs, SelectBeforeOperateAndItsTimeout) {
    const Compiled compiled =
        compile_yaml(with_outputs("  - { name: o, area: a, safe_state: hold, "
                                  "kind: single, target: d1.run, sbo: true, "
                                  "select_timeout: 5s, no_feedback: true }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledOutput& output = device_of(compiled).outputs.at(0);
    EXPECT_EQ(output.model, ControlModel::SBO);
    EXPECT_EQ(output.select_timeout_ns, 5 * SECOND_NS);
}

TEST(CompileOutputs, LimitsInTheTargetsType) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.speed, "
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
        "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.count, "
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
    const Compiled compiled =
        compile_yaml(one_device(POINTS) + second_device +
                     "outputs:\n"
                     "  - { name: a1, area: a, safe_state: hold, kind: single, "
                     "target: d1.run, feedback: "
                     "d1.state }\n"
                     "  - { name: a2, area: a, safe_state: hold, kind: "
                     "setpoint, target: d1.speed, feedback: "
                     "{ tag: d1.speed, within: 1, settle: 2s } }\n"
                     "  - { name: a3, area: a, safe_state: hold, kind: "
                     "setpoint, target: d1.count, "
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

    const Compiled two =
        compile_yaml(one_device(POINTS) + second_device +
                     "outputs:\n"
                     "  - { name: b1, area: a, safe_state: hold, kind: single, "
                     "target: d1.run, feedback: "
                     "{ on: d2.on_fb, off: d2.off_fb } }\n"
                     "  - { name: b2, area: a, safe_state: hold, kind: "
                     "setpoint, target: d1.speed, feedback: "
                     "elsewhere.speed }\n"
                     "  - { name: b3, area: a, safe_state: hold, kind: "
                     "setpoint, target: d1.count, feedback: "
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
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "target: d1.nothing, "
                  "no_feedback: true }\n",
                  "CF-644", "d1.nothing"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "target: d1.state, "
                  "no_feedback: true }\n",
                  "CF-641", "not rw or wo"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "target: d1.speed, "
                  "no_feedback: true }\n",
                  "CF-641", "does not fit"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: toggle, "
                  "target: d1.run, "
                  "no_feedback: true }\n",
                  "CF-641", "kind is"},
             Case{"  - { name: o, area: a, safe_state: hold, target: d1.run, "
                  "no_feedback: true "
                  "}\n",
                  "CF-642", "no kind"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "no_feedback: true }\n",
                  "CF-642", "no target"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "target: d1.run, "
                  "no_feedback: true }\n"
                  "  - { name: p, area: a, safe_state: hold, kind: single, "
                  "target: d1.run, "
                  "no_feedback: true }\n",
                  "CF-641", "another output's"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "target: d1.run, "
                  "sbo: true, select_timeout: 61s, no_feedback: true }\n",
                  "CF-641", "select_timeout"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: setpoint, "
                  "target: d1.speed, "
                  "no_feedback: true, limits: { rate: 0 } }\n",
                  "CF-641", "positive"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: setpoint, "
                  "target: d1.count, "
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
        "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.w, no_feedback: "
        "true, limits: { rate: 1 } }\n",
        "          - { name: w, access: wo, storage: volatile, address: "
        "{ table: holding, register: 1, type: uint16 } }\n"));
    EXPECT_TRUE(refused_with(rated, "CF-641", "CF-724"))
        << joined(rated.errors);
    const Compiled exponent = compile_yaml(with_outputs(
        "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.p, no_feedback: "
        "true }\n",
        "          - { name: e, address: { table: holding, register: 1, type: "
        "int16 } }\n"
        "          - { name: p, access: rw, storage: volatile, exponent_from: "
        "{ point: e, direction: multiply }, address: { table: holding, "
        "register: 2, type: int16 } }\n"));
    EXPECT_TRUE(refused_with(exponent, "CF-641", "CF-708"))
        << joined(exponent.errors);
}

// A value list the protocol cannot write is refused at the target, CF-641,
// in the compile the start and the check mode share (the review of 8a-4,
// Q3): a setpoint and a single without encodings; a single with encodings
// is written through them and passes.
TEST(CompileOutputs, ATargetThatCannotTakeTheValueListIsRefused) {
    const TestProtocol unwritable(true);
    const Compiled setpoint = compile_yaml(
        with_outputs(
            "  - { name: o, area: a, safe_state: hold, kind: setpoint, "
            "target: d1.speed, no_feedback: true }\n"),
        nullptr, conf::MAX_HEALTH_PATTERN_WORK, {}, unwritable);
    EXPECT_TRUE(refused_with(setpoint, "CF-641",
                             "cannot be written without an encoding"))
        << joined(setpoint.errors);
    EXPECT_NE(joined(setpoint.errors).find(':'), std::string::npos);
    const Compiled single = compile_yaml(
        with_outputs("  - { name: o, area: a, safe_state: hold, kind: single, "
                     "target: d1.run, no_feedback: true }\n"),
        nullptr, conf::MAX_HEALTH_PATTERN_WORK, {}, unwritable);
    EXPECT_TRUE(
        refused_with(single, "CF-641", "cannot be written without an encoding"))
        << joined(single.errors);
    const Compiled encoded = compile_yaml(
        with_outputs("  - { name: o, area: a, safe_state: hold, kind: double, "
                     "target: d1.cb, no_feedback: true }\n",
                     ENCODED),
        nullptr, conf::MAX_HEALTH_PATTERN_WORK, {}, unwritable);
    EXPECT_TRUE(encoded.status.ok()) << joined(encoded.errors);
    // The same file with a protocol that writes the shape compiles.
    const Compiled writable = compile_yaml(with_outputs(
        "  - { name: o, area: a, safe_state: hold, kind: setpoint, "
        "target: d1.speed, no_feedback: true }\n"));
    EXPECT_TRUE(writable.status.ok()) << joined(writable.errors);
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
        "  - { name: o, area: a, safe_state: hold, kind: single, target: "
        "d1.run, feedback: "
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
        "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.#identify.0, "
        "no_feedback: true }\n");
    EXPECT_TRUE(refused_with(compiled, "CF-644", "#identify.0"))
        << joined(compiled.errors);
}

// The test protocol compiles the lists of writes from the target's
// address (D-180; CS A.5), as a protocol's `configure` does: the value at
// the point's units, `on` and `off` encodings, `values`, a fixed `value`.
TEST(CompileOutputs, TheProtocolCompilesTheListsOfWrites) {
    const Compiled compiled =
        compile_yaml(with_outputs("  - { name: a, area: a, safe_state: hold, "
                                  "kind: single, target: d1.run, no_feedback: "
                                  "true }\n"
                                  "  - { name: b, area: a, safe_state: hold, "
                                  "kind: setpoint, target: d1.speed, "
                                  "no_feedback: true }\n"
                                  "  - { name: c, area: a, safe_state: hold, "
                                  "kind: double, target: d1.cb, no_feedback: "
                                  "true }\n"
                                  "  - { name: d, area: a, safe_state: hold, "
                                  "kind: trigger, target: d1.reset, "
                                  "no_feedback: true }\n"
                                  "  - { name: e, area: a, safe_state: hold, "
                                  "kind: single, target: d1.mode, no_feedback: "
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
        "  - { name: a, area: a, safe_state: hold, kind: single, target: "
        "d1.opener, "
        "no_feedback: true }\n"
        "  - { name: b, area: a, safe_state: hold, kind: single, target: "
        "d1.starter, "
        "no_feedback: true }\n"
        "  - { name: c, area: a, safe_state: hold, kind: single, target: "
        "d1.mode, "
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

// `invert` and an explicit write encoding exclude each other (CS A.5;
// #136 c69, D-363): CF-646 at the target, for `on` and `off` and for
// `values`, and a fixed `value` (the test protocol has no `mask`; the
// Modbus tests cover it). Before D-363 the encoding was written as it
// stands.
TEST(CompileOutputs, InvertWithAnExplicitWriteEncodingIsCf646) {
    const std::string points =
        std::string(POINTS) +
        "          - { name: lamp, access: wo, storage: volatile, invert: "
        "true, address: { table: coil, register: 20, write: { on: { table: "
        "holding, register: 20, value: 1 }, off: { table: holding, register: "
        "20, value: 0 } } } }\n"
        "          - { name: horn, access: wo, storage: volatile, invert: "
        "true, address: { table: coil, register: 21, write: { values: { "
        "true: 0, false: 1 } } } }\n"
        "          - { name: bell, access: wo, storage: volatile, invert: "
        "true, address: { table: coil, register: 22, write: { value: 1 } } "
        "}\n";
    // `value` fills the `on` list alone (a pulse): a rule that looked at
    // `off` only would let it through.
    for (const auto& [target, kind] :
         {std::pair{"d1.lamp", "single"}, std::pair{"d1.horn", "single"},
          std::pair{"d1.bell", "pulse"}}) {
        const Compiled compiled = compile_yaml(with_outputs(
            "  - { name: a, area: a, safe_state: hold, kind: " +
                std::string(kind) + ", target: " + std::string(target) +
                ", no_feedback: true }\n",
            points));
        EXPECT_TRUE(refused_with(compiled, "CF-646",
                                 "has invert: true and an explicit write "
                                 "encoding"))
            << target << ": " << joined(compiled.errors);
    }
}

// Either alone is accepted: `invert` on a target written as the converted
// value, and an encoding on a target without `invert` (D-363).
TEST(CompileOutputs, InvertOrAnEncodingAloneIsAccepted) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: a, area: a, safe_state: off, kind: single, target: "
        "d1.inverted, no_feedback: true }\n"
        "  - { name: b, area: a, safe_state: hold, kind: single, target: "
        "d1.lamp, no_feedback: true }\n",
        std::string(POINTS) +
            "          - { name: inverted, access: rw, storage: volatile, "
            "invert: true, address: { table: coil, register: 9 } }\n"
            "          - { name: lamp, access: wo, storage: volatile, address: "
            "{ table: coil, register: 20, write: { values: { true: 0, false: "
            "1 } } } }\n"));
    EXPECT_TRUE(compiled.status.ok()) << joined(compiled.errors);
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
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "target: d1.closer, "
                  "no_feedback: true }\n",
                  "no on writes"},
             // A bit of a register, written alone, has no list (8.4).
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "target: d1.flag, "
                  "no_feedback: true }\n",
                  "no on writes"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: setpoint, "
                  "target: d1.flag, "
                  "no_feedback: true }\n",
                  "no value writes"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: pulse, "
                  "target: d1.run, "
                  "no_feedback: true }\n",
                  "no on writes"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: trigger, "
                  "target: d1.run, "
                  "no_feedback: true }\n",
                  "no on writes"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: double, "
                  "target: d1.half, "
                  "no_feedback: true }\n",
                  "no off writes"},
         }) {
        const Compiled compiled =
            compile_yaml(with_outputs(each.outputs, points));
        EXPECT_TRUE(refused_with(compiled, "CF-641", each.text))
            << each.outputs << joined(compiled.errors);
    }
    // An on-only double needs no off.
    const Compiled on_only =
        compile_yaml(with_outputs("  - { name: o, area: a, safe_state: hold, "
                                  "kind: double, on_only: true, target: "
                                  "d1.half, no_feedback: true }\n",
                                  points));
    EXPECT_TRUE(on_only.status.ok()) << joined(on_only.errors);
}

// An on-only output has no off value (CF-707): given, or a pulse's and a
// trigger's by default.
TEST(CompileOutputs, AnOnOnlyOutputWithAnOffValueIsRefused) {
    for (const std::string& output : {
             std::string("  - { name: o, area: a, safe_state: hold, kind: "
                         "single, on_only: "
                         "true, target: d1.mode, no_feedback: true }\n"),
             std::string("  - { name: o, area: a, safe_state: hold, kind: "
                         "pulse, target: "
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
            "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
            "d1.speed, "
            "no_feedback: true, limits: { min: 10, max: 9.9 } }\n")),
        "CF-641", "below `min`"));
    EXPECT_TRUE(refused_with(
        compile_yaml(with_outputs(
            "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
            "d1.speed, "
            "no_feedback: true, limits: { ranges: [[0, 1], [5, 4]] } }\n")),
        "CF-641", "below its lo"));
    const Compiled equal = compile_yaml(with_outputs(
        "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.count, "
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
    const Compiled compiled =
        compile_yaml(with_outputs("  - { name: a, area: a, safe_state: hold, "
                                  "kind: single, target: d1.run, feedback: { "
                                  "on: d1.closed, off: d1.open } }\n"
                                  "  - { name: b, area: a, safe_state: hold, "
                                  "kind: setpoint, target: d1.count, feedback: "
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
        compile_yaml(with_outputs("  - { name: o, area: a, safe_state: hold, "
                                  "kind: single, target: d1.closed, "
                                  "no_feedback: true }\n",
                                  points)),
        "CF-644", "d1.closed"));
}

// The fail-safe data (CS 7.2, 7.4; DI 8.13): the actions of the table's
// entry, the delay, retry, refusals and latch (D-401), and the order `safe`
// sends, computed as a request's: an inverted coil's off writes 1.
TEST(CompileOutputs, TheFailSafeDataOfAnOutput) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: a, area: a, safe_state: off, kind: single, target: "
        "d1.run, no_feedback: true, on_shutdown: safe, on_control_loss: { "
        "action: safe, after: 30s, latch_after: 5, latch_window: 1h, "
        "latch_clear_after: 0s }, failsafe_retry: 2s, "
        "failsafe_max_refusals: 7 }\n"
        "  - { name: b, area: a, safe_state: on, kind: single, target: "
        "d1.inverted, no_feedback: true, on_generation_change: safe }\n"
        "  - { name: c, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.speed, no_feedback: true }\n",
        std::string(POINTS) +
            "          - { name: inverted, access: rw, storage: volatile, "
            "invert: true, address: { table: coil, register: 9 } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const std::vector<CompiledOutput>& outputs = device_of(compiled).outputs;
    ASSERT_EQ(outputs.size(), 3U);
    const OutputFailSafe& first = outputs[0].fail_safe;
    EXPECT_EQ(first.on_shutdown, FailSafeAction::SAFE);
    EXPECT_EQ(first.on_control_loss, FailSafeAction::SAFE);
    EXPECT_EQ(first.on_generation_change, FailSafeAction::HOLD);
    EXPECT_EQ(first.control_loss_after_ns, 30 * SECOND_NS);
    EXPECT_EQ(first.retry_ns, 2 * SECOND_NS);
    EXPECT_EQ(first.max_refusals, 7U);
    EXPECT_EQ(first.latch_after, 5U);
    EXPECT_EQ(first.latch_window_ns, 3'600 * SECOND_NS);
    EXPECT_EQ(first.latch_clear_after_ns, 0);
    ASSERT_TRUE(first.safe.has_value());
    EXPECT_EQ(first.safe.value_or(OrderChoice{}).list, OrderList::VALUE);
    EXPECT_EQ(first.safe.value_or(OrderChoice{.pattern = 9}).pattern, 0U);
    EXPECT_EQ(first.safe.value_or(OrderChoice{}).width, 1U);
    EXPECT_FALSE(first.release.has_value());
    // On an inverted coil, on writes the device's 0 (CS 4.7).
    const OutputFailSafe& second = outputs[1].fail_safe;
    EXPECT_EQ(second.on_generation_change, FailSafeAction::SAFE);
    EXPECT_EQ(second.safe.value_or(OrderChoice{.pattern = 9}).pattern, 0U);
    // A safe_state of hold has no order; every action holds.
    const OutputFailSafe& third = outputs[2].fail_safe;
    EXPECT_FALSE(third.safe.has_value());
    EXPECT_EQ(third.on_shutdown, FailSafeAction::HOLD);
    EXPECT_EQ(third.on_control_loss, FailSafeAction::HOLD);
    EXPECT_EQ(third.retry_ns, 5 * SECOND_NS);
    EXPECT_EQ(third.max_refusals, 3U);
    EXPECT_EQ(third.latch_after, 0U);
    EXPECT_EQ(third.latch_window_ns, 600 * SECOND_NS);
    EXPECT_EQ(third.latch_clear_after_ns, 1'800 * SECOND_NS);
    EXPECT_EQ(third.refresh_ns, 0);
}

// Each safe_state form: a double's on and off are its lists; a setpoint's
// `{ value }` is scaled as a request's, `{ raw }` written as it stands in
// the raw width (a negative pattern as its two's complement);
// `limits.release` the same; `refresh` a setpoint's period.
TEST(CompileOutputs, TheSafeAndReleaseOrders) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: a, area: a, safe_state: on, kind: double, target: d1.cb, "
        "no_feedback: true }\n"
        "  - { name: b, area: a, safe_state: off, kind: double, target: "
        "d1.cb2, no_feedback: true }\n"
        "  - { name: c, area: a, safe_state: { value: 12.3 }, kind: setpoint, "
        "target: d1.speed, no_feedback: true, refresh: 10s, limits: { "
        "release: { raw: -1 } } }\n"
        "  - { name: d, area: a, safe_state: { raw: 0xFFFF }, kind: setpoint, "
        "target: d1.level, no_feedback: true, limits: { release: { value: 7 "
        "} } }\n",
        std::string(POINTS) + ENCODED +
            "          - { name: cb2, access: wo, storage: volatile, address: "
            "{ write: { on: { table: holding, register: 14, value: 1 }, off: "
            "{ table: holding, register: 15, value: 1 } } } }\n"
            "          - { name: level, access: rw, storage: volatile, "
            "address: { table: holding, register: 16, type: uint16 } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const std::vector<CompiledOutput>& outputs = device_of(compiled).outputs;
    ASSERT_EQ(outputs.size(), 4U);
    EXPECT_EQ(outputs[0].fail_safe.safe.value_or(OrderChoice{}).list,
              OrderList::ON);
    EXPECT_EQ(outputs[1].fail_safe.safe.value_or(OrderChoice{}).list,
              OrderList::OFF);
    const OutputFailSafe& third = outputs[2].fail_safe;
    EXPECT_EQ(third.safe.value_or(OrderChoice{}).pattern, 123U);
    EXPECT_EQ(third.safe.value_or(OrderChoice{}).width, 16U);
    EXPECT_EQ(third.release.value_or(OrderChoice{}).pattern, 0xFFFFU);
    EXPECT_EQ(third.refresh_ns, 10 * SECOND_NS);
    const OutputFailSafe& fourth = outputs[3].fail_safe;
    EXPECT_EQ(fourth.safe.value_or(OrderChoice{}).pattern, 0xFFFFU);
    EXPECT_EQ(fourth.safe.value_or(OrderChoice{}).list, OrderList::VALUE);
    EXPECT_EQ(fourth.release.value_or(OrderChoice{}).pattern, 7U);
}

// The same tag value: type and every number field.
void expect_same(const TagValue& got, const TagValue& want) {
    EXPECT_EQ(got.type, want.type);
    EXPECT_EQ(got.b, want.b);
    EXPECT_EQ(got.i, want.i);
    EXPECT_EQ(got.u, want.u);
    EXPECT_DOUBLE_EQ(got.f, want.f);
}

// What each safe and release write shows in the target's tag on OK (D-272):
// a double's requested state; a setpoint's value as an order of the same
// value carries it (check 4's to_raw_value `written`: 12.3 held as 123 at a
// division by 10); a `{ raw }` pattern as reading it back gives it (-1 in an
// int16 divided by 10, and 0xFFFF in a uint16, an unscaled INT64 tag).
TEST(CompileOutputs, TheValuesTheSafeAndReleaseWritesShow) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: a, area: a, safe_state: on, kind: double, target: d1.cb, "
        "no_feedback: true }\n"
        "  - { name: c, area: a, safe_state: { value: 12.3 }, kind: setpoint, "
        "target: d1.speed, no_feedback: true, limits: { release: { raw: -1 } "
        "} }\n"
        "  - { name: d, area: a, safe_state: { raw: 0xFFFF }, kind: setpoint, "
        "target: d1.level, no_feedback: true, limits: { release: { value: 7 "
        "} } }\n",
        std::string(POINTS) + ENCODED +
            "          - { name: level, access: rw, storage: volatile, "
            "address: { table: holding, register: 16, type: uint16 } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = device_of(compiled);
    ASSERT_EQ(device.outputs.size(), 3U);
    expect_same(device.outputs[0].fail_safe.safe_shown,
                int64_value(DOUBLE_CLOSED));

    const CompiledOutput& speed = device.outputs[1];
    const CompiledPoint& speed_point = device.points.at(speed.point);
    const std::optional<WriteValue> order =
        to_raw_value(write_rules(speed_point, speed), float64_value(12.3));
    ASSERT_TRUE(order.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    expect_same(speed.fail_safe.safe_shown, order->written);
    const std::optional<TagValue> shown =
        shown_value(speed_point, speed, float64_value(12.3));
    ASSERT_TRUE(shown.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    expect_same(speed.fail_safe.safe_shown, *shown);
    EXPECT_EQ(speed.fail_safe.release_shown.type, tag::TagType::FLOAT64);
    EXPECT_DOUBLE_EQ(speed.fail_safe.release_shown.f, -0.1);

    const CompiledOutput& level = device.outputs[2];
    expect_same(level.fail_safe.safe_shown, int64_value(0xFFFF));
    const std::optional<TagValue> seven =
        shown_value(device.points.at(level.point), level, int64_value(7));
    ASSERT_TRUE(seven.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    expect_same(level.fail_safe.release_shown, *seven);
}

// An action whose order cannot be sent is refused (CF-643): `safe` with an
// off the output cannot write (an on-only single), a raw pattern outside
// the raw width, a value outside the raw type, `release` with no
// `limits.release`. The same orders unused are no refusal.
TEST(CompileOutputs, AnActionThatCannotBeSentIsRefused) {
    const std::string points =
        std::string(POINTS) + ENCODED +
        "          - { name: opener, access: wo, storage: volatile, address: "
        "{ table: coil, register: 20, write: { on: { table: holding, "
        "register: 20, value: 1 } } } }\n"
        "          - { name: level, access: rw, storage: volatile, address: "
        "{ table: holding, register: 16, type: uint16 } }\n";
    for (const std::string& output : {
             std::string("  - { name: o, area: a, safe_state: off, kind: "
                         "single, target: d1.opener, no_feedback: true, "
                         "on_shutdown: safe }\n"),
             // A given on_only: the single has its value list, but no off.
             std::string("  - { name: o, area: a, safe_state: off, kind: "
                         "single, on_only: true, target: d1.run, "
                         "no_feedback: true, on_shutdown: safe }\n"),
             std::string("  - { name: o, area: a, safe_state: { raw: "
                         "0x10000 }, kind: setpoint, target: d1.level, "
                         "no_feedback: true, on_generation_change: safe }\n"),
             std::string("  - { name: o, area: a, safe_state: { value: -1 }, "
                         "kind: setpoint, target: d1.level, no_feedback: "
                         "true, on_control_loss: { action: safe, after: 0s } "
                         "}\n"),
             std::string("  - { name: o, area: a, safe_state: hold, kind: "
                         "setpoint, target: d1.level, no_feedback: true, "
                         "on_shutdown: release }\n"),
             std::string("  - { name: o, area: a, safe_state: hold, kind: "
                         "setpoint, target: d1.level, no_feedback: true, "
                         "on_shutdown: release, limits: { release: { raw: "
                         "-32769 } } }\n"),
         }) {
        const Compiled compiled = compile_yaml(with_outputs(output, points));
        EXPECT_TRUE(refused_with(compiled, "CF-643", "cannot send"))
            << output << joined(compiled.errors);
    }
    const Compiled unused = compile_yaml(with_outputs(
        "  - { name: o, area: a, safe_state: off, kind: single, target: "
        "d1.opener, no_feedback: true }\n",
        points));
    ASSERT_TRUE(unused.status.ok()) << joined(unused.errors);
    EXPECT_FALSE(device_of(unused).outputs.at(0).fail_safe.safe.has_value());
}

// What the contract refuses of the fail-safe keys is refused again: a
// safe_state of another kind's form, none at all, `refresh` on a kind
// other than a setpoint or out of range.
TEST(CompileOutputs, FailSafeKeysTheContractRefusesAreRefusedAgain) {
    struct Case {
        std::string outputs;
        std::string code;
        std::string text;
    };
    for (const Case& each : {
             Case{"  - { name: o, area: a, safe_state: off, kind: setpoint, "
                  "target: d1.speed, no_feedback: true }\n",
                  "CF-641", "a single's or a double's"},
             Case{"  - { name: o, area: a, safe_state: { value: 1 }, kind: "
                  "single, target: d1.run, no_feedback: true }\n",
                  "CF-641", "{ value } or { raw }"},
             Case{"  - { name: o, area: a, safe_state: { value: 1, raw: 1 }, "
                  "kind: setpoint, target: d1.speed, no_feedback: true }\n",
                  "CF-641", "{ value } or { raw }"},
             Case{"  - { name: o, area: a, safe_state: shut, kind: single, "
                  "target: d1.run, no_feedback: true }\n",
                  "CF-641", "a safe_state is"},
             Case{"  - { name: o, area: a, kind: single, target: d1.run, "
                  "no_feedback: true }\n",
                  "CF-642", "needs a safe_state"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: single, "
                  "target: d1.run, no_feedback: true, refresh: 10s }\n",
                  "CF-641", "for a setpoint"},
             // CF-714: a refresh never acts on a selected output (D-184),
             // nor writes non-volatile memory cyclically.
             Case{"  - { name: o, area: a, safe_state: hold, kind: setpoint, "
                  "target: d1.speed, no_feedback: true, sbo: true, refresh: "
                  "10s }\n",
                  "CF-641", "not for an sbo output"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: setpoint, "
                  "target: d1.stored, no_feedback: true, refresh: 10s }\n",
                  "CF-641", "not for an nvm target"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: setpoint, "
                  "target: d1.speed, no_feedback: true, refresh: 500ms }\n",
                  "CF-641", "refresh"},
             Case{"  - { name: o, area: a, safe_state: hold, kind: setpoint, "
                  "target: d1.speed, no_feedback: true, refresh: 2d }\n",
                  "CF-641", "refresh"},
         }) {
        const Compiled compiled = compile_yaml(with_outputs(
            each.outputs,
            std::string(POINTS) +
                "          - { name: stored, access: rw, storage: nvm, "
                "address: { table: holding, register: 41, type: uint16 } }\n"));
        EXPECT_TRUE(refused_with(compiled, each.code, each.text))
            << each.outputs << joined(compiled.errors);
    }
    // The same refresh on a direct output of a volatile target is accepted.
    const Compiled refreshed = compile_yaml(with_outputs(
        "  - { name: o, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.speed, no_feedback: true, refresh: 10s }\n"));
    EXPECT_TRUE(refreshed.status.ok()) << joined(refreshed.errors);
}

// Two devices on channel c1, units 1 and 2, each with a writable register
// and a setpoint output on it, `write_timeout` `write_timeout_ms`; the
// output of d<n> writes a list of `steps[n - 1]` steps (the test
// protocol's `write: { steps: N }`).
std::string two_units(int write_timeout_ms,
                      const std::array<int, 2>& steps = {1, 1},
                      const std::string& type = "tcp") {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: " +
        type +
        " }\n"
        "    devices:\n";
    for (std::size_t unit = 1; unit <= steps.size(); ++unit) {
        const int count = steps.at(unit - 1);
        text += "      - name: d" + std::to_string(unit) +
                "\n"
                "        unit_id: " +
                std::to_string(unit) +
                "\n"
                "        write_timeout: " +
                std::to_string(write_timeout_ms) +
                "ms\n"
                "        points:\n"
                "          - { name: sp, access: rw, storage: volatile, "
                "address: { table: holding, register: 2, type: int16" +
                (count > 1 ? ", write: { steps: " + std::to_string(count) + " }"
                           : std::string()) +
                " } }\n";
    }
    text += "outputs:\n";
    for (std::size_t unit = 1; unit <= steps.size(); ++unit) {
        text += "  - { name: o" + std::to_string(unit) +
                ", area: a, safe_state: hold, kind: setpoint, target: d" +
                std::to_string(unit) + ".sp, no_feedback: true }\n";
    }
    return text;
}

// The owner's amended ruling on #105 (D-286): a channel's stop budget, 2 s,
// each unit's longest list of several writes and the channel's longest
// single write, may be 62 s, not more. Two units of two-step lists of
// `write_timeout` 14,980 ms take 15,000 ms a step on tcp (the margin of
// 20 ms after the answer, 7.1), 30,000 ms a list: exactly 62 s.
TEST(CompileOutputs, AChannelWhoseStopBudgetIsAtTheLimitIsAccepted) {
    const Compiled compiled = compile_yaml(two_units(14'980, {2, 2}));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const TestProtocol protocol;
    EXPECT_EQ(stop_budget_ns(compiled.config.channels.at(0), protocol),
              STOP_BUDGET_LIMIT_NS);
}

TEST(CompileOutputs, AChannelPastTheStopBudgetLimitIsCF645) {
    // One millisecond more on each step: 62,004 ms, refused at the channel,
    // naming it, its units' lists and their parts.
    const Compiled compiled = compile_yaml(two_units(14'981, {2, 2}));
    EXPECT_TRUE(refused_with(compiled, "CF-645",
                             "channel c1: stop budget 62004 ms exceeds "
                             "62000 ms (lists of several writes: d1 30002 ms, "
                             "d2 30002 ms)"))
        << joined(compiled.errors);
}

TEST(CompileOutputs, OnRtuOverTcpTheSameTreeCountsEachWriteTimeOutTwice) {
    // D-372: the tree at exactly 62 s on tcp (above) waits its write
    // time-out again for the rest of each answer on rtu_over_tcp, 29,960 ms
    // a step, 59,920 ms a list: 121,840 ms, refused.
    const Compiled compiled =
        compile_yaml(two_units(14'980, {2, 2}, "rtu_over_tcp"));
    EXPECT_TRUE(refused_with(compiled, "CF-645",
                             "channel c1: stop budget 121840 ms exceeds "
                             "62000 ms (lists of several writes: d1 59920 ms, "
                             "d2 59920 ms); on rtu_over_tcp the rest of a "
                             "forwarded answer has the time-out again"))
        << joined(compiled.errors);
}

TEST(CompileOutputs, TheLongestSingleWriteCountsOnceAfterTheLists) {
    // d1's list of two steps of 20,020 ms and d2's single write of
    // 20,020 ms: 2 s + 40,040 ms + 20,020 ms, 62,060 ms.
    const Compiled compiled = compile_yaml(two_units(20'000, {2, 1}));
    EXPECT_TRUE(refused_with(compiled, "CF-645",
                             "channel c1: stop budget 62060 ms exceeds "
                             "62000 ms (lists of several writes: d1 40040 ms; "
                             "longest single write: d2 20020 ms)"))
        << joined(compiled.errors);
}

TEST(CompileOutputs, AGatewayOfSingleWritesIsAccepted) {
    // Two units whose single writes wait the most (60 s, each capped at the
    // order's lifetime of 60 s): one write at most is in flight at a stop,
    // so 62 s, not 122 s.
    const Compiled compiled = compile_yaml(two_units(60'000));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const TestProtocol protocol;
    EXPECT_EQ(stop_budget_ns(compiled.config.channels.at(0), protocol),
              STOP_BUDGET_LIMIT_NS);
}

TEST(CompileOutputs, AStopBudgetPastTheLimitByLessThanAMillisecondIsRoundedUp) {
    // The C++ review of PR 399: the message rounds up, so that a budget
    // just past 62 s never reads "62000 ms exceeds 62000 ms". Durations
    // are whole milliseconds (CS 2.2), so only a serial line's frame times
    // give such a budget; the message is taken directly.
    CompiledChannel channel;
    channel.name = "c1";
    channel.devices.resize(2);
    channel.devices[0].name = "d1";
    channel.devices[1].name = "d2";
    const std::vector<UnitBudget> parts{
        {.device = 0, .longest_ns = 40'000'000'001, .single = false},
        {.device = 1, .longest_ns = 19'999'999'999, .single = true}};
    EXPECT_EQ(
        detail::stop_budget_refusal(channel, STOP_BUDGET_LIMIT_NS + 1, parts),
        "channel c1: stop budget 62001 ms exceeds 62000 ms (lists of "
        "several writes: d1 40001 ms; longest single write: d2 20000 "
        "ms)");
}

TEST(CompileOutputs, DevicesOfOneUnitCountOnceInTheStopBudget) {
    // Both devices on unit 1, lists of two steps of 30,020 ms, each capped
    // at 60 s: one list at a time, so 62 s (two units would be 122 s).
    std::string one_unit = two_units(30'000, {2, 2});
    const std::string second = "        unit_id: 2\n";
    one_unit.replace(one_unit.find(second), second.size(),
                     "        unit_id: 1\n");
    const Compiled compiled = compile_yaml(one_unit);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
}

TEST(CompileOutputs, ADisabledChannelHasNoStopBudget) {
    // Its workers never run, so nothing is completed at a stop.
    std::string disabled = two_units(30'000, {2, 2});
    const std::string keys = "{ name: c1, type: tcp }";
    disabled.replace(disabled.find(keys), keys.size(),
                     "{ name: c1, type: tcp, enabled: false }");
    const Compiled compiled = compile_yaml(disabled);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
}

// A `{ raw }` safe or release value is written in the raw width of the
// output's `write.type` when it differs from the type read (8.4): a 32-bit
// pattern on a register read as uint16 and written as uint32.
TEST(CompileOutputs, ARawValueTakesTheWriteTypesWidth) {
    const Compiled compiled = compile_yaml(with_outputs(
        "  - { name: o, area: a, safe_state: { raw: 0x10000 }, kind: setpoint, "
        "target: d1.wide, no_feedback: true, on_shutdown: safe, "
        "on_control_loss: { action: release, after: 0s }, limits: { release: "
        "{ raw: 0x12345 } } }\n",
        std::string(POINTS) +
            "          - { name: wide, access: rw, storage: volatile, address: "
            "{ table: holding, register: 40, type: uint16, write: { type: "
            "uint32 } } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledOutput& output = device_of(compiled).outputs.at(0);
    ASSERT_TRUE(output.write_type.has_value());
    EXPECT_EQ(output.write_type.value_or(WriteType{}).width, 32U);
    EXPECT_EQ(output.value.steps[0].count, 2U);
    EXPECT_EQ(output.fail_safe.safe.value_or(OrderChoice{}).pattern, 0x10000U);
    EXPECT_EQ(output.fail_safe.safe.value_or(OrderChoice{}).width, 32U);
    EXPECT_EQ(output.fail_safe.release.value_or(OrderChoice{}).pattern,
              0x12345U);
    EXPECT_EQ(output.fail_safe.release.value_or(OrderChoice{}).width, 32U);
}

// The fail-safe table pairs with `outputs` by name, entry by entry: a
// missing, short or misnamed table is refused, and so is an entry outside
// the contract. Nothing defaults to hold (the committee on the 8a-2c plan).
TEST(CompileOutputs, TheFailSafeTablePairsByName) {
    const std::string yaml = with_outputs(
        "  - { name: o, area: a, safe_state: off, kind: single, target: "
        "d1.run, no_feedback: true }\n");
    const auto refusal = [](conf::ExpandedConfig& file) {
        const test::TestProtocol protocol;
        CompiledConfig out;
        conf::Diagnostics errors;
        const bool accepted =
            compile_config(CompileSource{.file = &file}, protocol, out, errors)
                .ok();
        return accepted ? std::string("accepted")
                        : joined(test::lines_of(errors));
    };
    std::optional<conf::ExpandedConfig> file = test::expanded_of(yaml);
    if (!file) {
        FAIL();
    }
    EXPECT_EQ(refusal(*file), "accepted");
    const conf::FailSafeActions good = file->fail_safe.at(0);
    struct Case {
        const char* what;
        std::vector<conf::FailSafeActions> table;
        const char* text;
    };
    const auto changed = [&good](auto change) {
        conf::FailSafeActions entry = good;
        change(entry);
        return std::vector<conf::FailSafeActions>{entry};
    };
    for (const Case& each : {
             Case{"empty", {}, "does not pair"},
             Case{"misnamed",
                  changed([](auto& entry) { entry.output = "other"; }),
                  "does not pair"},
             Case{"release on a generation change", changed([](auto& entry) {
                      entry.on_generation_change = "release";
                  }),
                  "outside the contract"},
             Case{"an unknown action",
                  changed([](auto& entry) { entry.on_shutdown = "stop"; }),
                  "outside the contract"},
             Case{"safe without its delay", changed([](auto& entry) {
                      entry.on_control_loss = "safe";
                      entry.control_loss_after = "";
                  }),
                  "outside the contract"},
             Case{"a delay past 10m", changed([](auto& entry) {
                      entry.on_control_loss = "safe";
                      entry.control_loss_after = "11m";
                  }),
                  "outside the contract"},
             Case{"a retry of 0s",
                  changed([](auto& entry) { entry.failsafe_retry = "0s"; }),
                  "outside the contract"},
             Case{"a retry past 60s",
                  changed([](auto& entry) { entry.failsafe_retry = "61s"; }),
                  "outside the contract"},
             Case{"11 refusals", changed([](auto& entry) {
                      entry.failsafe_max_refusals = "11";
                  }),
                  "outside the contract"},
             Case{"0 refusals", changed([](auto& entry) {
                      entry.failsafe_max_refusals = "0";
                  }),
                  "outside the contract"},
             Case{"refusals not a number", changed([](auto& entry) {
                      entry.failsafe_max_refusals = "3x";
                  }),
                  "outside the contract"},
             // The latch (D-401).
             Case{"a latch after 101 actions", changed([](auto& entry) {
                      entry.on_control_loss = "safe";
                      entry.control_loss_after = "0s";
                      entry.latch_after = "101";
                  }),
                  "outside the contract"},
             Case{"a latch on a hold", changed([](auto& entry) {
                      entry.on_control_loss = "hold";
                      entry.latch_after = "1";
                  }),
                  "outside the contract"},
             Case{"a latch count not a number",
                  changed([](auto& entry) { entry.latch_after = ""; }),
                  "outside the contract"},
             Case{"a latch window under 1m",
                  changed([](auto& entry) { entry.latch_window = "59s"; }),
                  "outside the contract"},
             Case{"a latch window past 24h",
                  changed([](auto& entry) { entry.latch_window = "1441m"; }),
                  "outside the contract"},
             Case{"a latch clear past 24h", changed([](auto& entry) {
                      entry.latch_clear_after = "1441m";
                  }),
                  "outside the contract"},
         }) {
        file->fail_safe = each.table;
        const std::string lines = refusal(*file);
        EXPECT_NE(lines.find(each.text), std::string::npos)
            << each.what << ": " << lines;
    }
    // The edges are accepted.
    file->fail_safe = changed([](auto& entry) {
        entry.on_control_loss = "safe";
        entry.control_loss_after = "10m";
        entry.failsafe_retry = "60s";
        entry.failsafe_max_refusals = "10";
        entry.latch_after = "100";
        entry.latch_window = "24h";
        entry.latch_clear_after = "24h";
    });
    EXPECT_EQ(refusal(*file), "accepted");
    file->fail_safe = changed([](auto& entry) {
        entry.on_control_loss = "hold";
        entry.control_loss_after = "0s";
        entry.failsafe_retry = "1s";
        entry.failsafe_max_refusals = "1";
        entry.latch_after = "0";
        entry.latch_window = "1m";
        entry.latch_clear_after = "0s";
    });
    EXPECT_EQ(refusal(*file), "accepted");
}

// The output's reload digest covers each latch field of its fail-safe
// entry (D-401): a change of one there alone, with the same outputs file,
// is a change of the output (row 3), so a reload ends its selection.
TEST(CompileOutputs, TheDigestCoversTheLatch) {
    std::optional<conf::ExpandedConfig> file = test::expanded_of(with_outputs(
        "  - { name: o, area: a, safe_state: off, kind: single, target: "
        "d1.run, no_feedback: true }\n"));
    if (!file) {
        FAIL();
    }
    const auto digest_of = [](const conf::ExpandedConfig& config) {
        const test::TestProtocol protocol;
        CompiledConfig out;
        conf::Diagnostics errors;
        EXPECT_TRUE(compile_config(CompileSource{.file = &config}, protocol,
                                   out, errors)
                        .ok())
            << joined(test::lines_of(errors));
        return out.channels.at(0).devices.at(0).outputs.at(0).digest;
    };
    file->fail_safe.at(0).on_control_loss = "safe";
    file->fail_safe.at(0).control_loss_after = "0s";
    const RowDigest base = digest_of(*file);
    for (const auto change :
         {+[](conf::FailSafeActions& entry) { entry.latch_after = "4"; },
          +[](conf::FailSafeActions& entry) { entry.latch_window = "11m"; },
          +[](conf::FailSafeActions& entry) {
              entry.latch_clear_after = "31m";
          }}) {
        conf::ExpandedConfig other = *file;
        change(other.fail_safe.at(0));
        EXPECT_NE(digest_of(other), base);
    }
}

// The area authority comes from the `authority` table (CS 13.3), which
// must pair with `outputs` by name.
TEST(CompileOutputs, TheAreaAuthorityPairsByName) {
    std::optional<conf::ExpandedConfig> file = test::expanded_of(
        with_outputs("  - { name: o, area: a, safe_state: hold, kind: single, "
                     "target: d1.run, no_feedback: "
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

// --- read_back_value (#415) ---------------------------------------------

TEST(CompileOutputs, AReadBackOfAStringPointIsRefused) {
    // Its text would point into the read-back's own state, freed on
    // return. The message reads the text: a value taken from the freed
    // state fails here under the address sanitizer.
    CompiledPoint point;
    point.rules.tag_type = tag::TagType::STRING;
    point.rules.raw_kind = RawKind::STRING;
    const std::string text = "unit 7";
    const std::optional<TagValue> back = detail::read_back_value(
        point, raw_string(std::as_bytes(std::span(text))));
    EXPECT_FALSE(back.has_value())
        << "text: " << (back ? std::string(back->text) : std::string());
}

TEST(CompileOutputs, AReadBackOfANumericPointIsTheValueItsReadShows) {
    CompiledPoint point;
    point.rules.raw_width = 16;
    const std::optional<TagValue> back =
        detail::read_back_value(point, raw_unsigned(1234, 16));
    ASSERT_TRUE(back.has_value());
    const TagValue value = back.value_or(TagValue{});
    EXPECT_EQ(value.type, tag::TagType::INT64);
    EXPECT_EQ(value.i, 1234);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
