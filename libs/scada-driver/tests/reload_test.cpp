// The plan of a reload (DI 12; D-214): one test per row of DI 12's table,
// the refusals of a structural change under the same hash (the lead's Q2),
// matching by name when objects are reordered, and the coverage of the
// row table against libscada-conf's schemas.

#include "scada/driver/reload.h"
#include "../src/reload_digest.h"
#include "compile_fixture.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/schema.h"
#include "scada/conf/yaml.h"
#include "scada/driver/carry.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using test::compile_yaml;
using test::Compiled;
using test::joined;

// Two channels: c1 with devices d1 (outputs run_cmd on `run`, speed_sp on
// `speed`; `temp` read only) and d2, and c2 with d3 (output flow_sp).
constexpr std::string_view BASE =
    "channels:\n"
    "  - protocol: modbus\n"
    "    file: drivers/modbus/first.yaml\n"
    "    channel: { name: c1, type: tcp }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        unit_id: 1\n"
    "        points:\n"
    "          - { name: run, access: rw, storage: volatile, address: "
    "{ table: coil, register: 1 } }\n"
    "          - { name: speed, access: rw, storage: volatile, scale: "
    "{ divide_by: 10 }, address: { table: holding, register: 2, type: int16 } "
    "}\n"
    "          - { name: temp, scale: { divide_by: 10 }, address: "
    "{ table: holding, register: 5, type: int16 } }\n"
    "      - name: d2\n"
    "        unit_id: 2\n"
    "        points:\n"
    "          - { name: level, address: { table: holding, register: 1, "
    "type: int16 } }\n"
    "  - protocol: modbus\n"
    "    file: drivers/modbus/c2.yaml\n"
    "    channel: { name: c2, type: tcp }\n"
    "    devices:\n"
    "      - name: d3\n"
    "        unit_id: 3\n"
    "        points:\n"
    "          - { name: flow, access: rw, storage: volatile, address: "
    "{ table: holding, register: 1, type: int16 } }\n"
    "outputs:\n"
    "  - { name: run_cmd, area: a, safe_state: hold, kind: single, "
    "target: d1.run, no_feedback: true }\n"
    "  - { name: speed_sp, area: a, safe_state: hold, kind: setpoint, "
    "target: d1.speed, no_feedback: true }\n"
    "  - { name: flow_sp, area: a, safe_state: hold, kind: setpoint, "
    "target: d3.flow, no_feedback: true }\n";

// BASE with each `from` replaced once by its `to`; a `from` that is not
// there fails the test.
std::string with(
    const std::vector<std::pair<std::string, std::string>>& edits) {
    std::string text(BASE);
    for (const auto& [from, to] : edits) {
        const std::size_t place = text.find(from);
        if (place == std::string::npos) {
            ADD_FAILURE() << "the fixture has no " << from;
            continue;
        }
        text.replace(place, from.size(), to);
    }
    return text;
}

CompiledConfig compiled(std::string_view yaml) {
    Compiled out = compile_yaml(yaml);
    EXPECT_TRUE(out.status.ok()) << joined(out.errors);
    return std::move(out.config);
}

ReloadPlan plan_of(std::string_view old, std::string_view now) {
    const CompiledConfig before = compiled(old);
    const CompiledConfig after = compiled(now);
    Result<ReloadPlan> plan = reload_plan(before, after);
    EXPECT_TRUE(plan.ok());
    return plan.ok() ? std::move(plan).value() : ReloadPlan{};
}

const ChannelPlan& channel(const ReloadPlan& plan, std::size_t index) {
    return plan.channels.at(index);
}

const DevicePlan& device(const ReloadPlan& plan, std::size_t channel_index,
                         std::size_t index) {
    return plan.channels.at(channel_index).devices.at(index);
}

// The plan of the output named `name` in the new configuration.
const OutputPlan& output(const ReloadPlan& plan, const CompiledConfig& now,
                         std::string_view name) {
    for (const OutputPlan& each : plan.outputs) {
        const OutputAt& place = each.new_place;
        if (now.channels.at(place.channel)
                .devices.at(place.device)
                .outputs.at(place.output)
                .name == name) {
            return each;
        }
    }
    ADD_FAILURE() << "no output " << name;
    static const OutputPlan NONE{};
    return NONE;
}

// The names of the outputs whose selections end.
std::set<std::string> ended(std::string_view old, std::string_view now) {
    const CompiledConfig before = compiled(old);
    const CompiledConfig after = compiled(now);
    Result<ReloadPlan> plan = reload_plan(before, after);
    EXPECT_TRUE(plan.ok());
    std::set<std::string> out;
    if (!plan.ok()) {
        return out;
    }
    for (const OutputPlan& each : plan.value().outputs) {
        if (each.ends) {
            const OutputAt& place = each.new_place;
            out.insert(after.channels.at(place.channel)
                           .devices.at(place.device)
                           .outputs.at(place.output)
                           .name);
        }
    }
    return out;
}

bool nothing_but(const ReloadPlan& plan, std::size_t only_channel,
                 std::size_t only_device) {
    for (std::size_t ci = 0; ci < plan.channels.size(); ++ci) {
        const ChannelPlan& each = plan.channels[ci];
        if (each.reconnect || each.enable != EnableChange::NONE ||
            (each.live && ci != only_channel)) {
            return false;
        }
        for (std::size_t di = 0; di < each.devices.size(); ++di) {
            const DevicePlan& dev = each.devices[di];
            if ((ci != only_channel || di != only_device) &&
                (dev.reset || dev.live || dev.enable != EnableChange::NONE)) {
                return false;
            }
        }
    }
    return true;
}

TEST(ReloadPlan, TheSameFileChangesNothing) {
    const ReloadPlan plan = plan_of(BASE, BASE);
    EXPECT_FALSE(plan.refusal.has_value());
    EXPECT_TRUE(unchanged(plan));
    ASSERT_EQ(plan.channels.size(), 2U);
    EXPECT_EQ(plan.outputs.size(), 3U);
}

TEST(ReloadPlan, TheCompileSetsTheDigests) {
    const CompiledConfig config = compiled(BASE);
    const RowDigest zero{};
    EXPECT_NE(config.channels.at(0).digests.live, zero);
    EXPECT_NE(config.channels.at(0).digests.reset, zero);
    EXPECT_NE(config.channels.at(0).devices.at(0).digests.reset, zero);
    EXPECT_NE(config.channels.at(0).devices.at(0).outputs.at(0).digest, zero);
    EXPECT_NE(
        config.channels.at(0).devices.at(0).outputs.at(0).authority_digest,
        zero);
}

// Row 1: device timing is live; nothing ends.
TEST(ReloadPlan, ADeviceTimeoutIsLive) {
    const ReloadPlan plan =
        plan_of(BASE, with({{"        unit_id: 1\n",
                             "        unit_id: 1\n        timeout: 300ms\n"}}));
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    EXPECT_TRUE(device(plan, 0, 0).live);
    EXPECT_FALSE(device(plan, 0, 0).reset);
    EXPECT_TRUE(nothing_but(plan, 0, 0));
    EXPECT_TRUE(std::all_of(plan.outputs.begin(), plan.outputs.end(),
                            [](const OutputPlan& each) { return !each.ends; }));
}

// Row 1: a poll group's period is live on its channel; no reconnect.
TEST(ReloadPlan, APollPeriodIsLive) {
    const ReloadPlan plan =
        plan_of(BASE, with({{"channel: { name: c1, type: tcp }",
                             "channel: { name: c1, type: tcp, poll_groups: "
                             "{ normal: { period: 2s, priority: 2 } } }"}}));
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    EXPECT_TRUE(channel(plan, 0).live);
    EXPECT_FALSE(channel(plan, 0).reconnect);
    EXPECT_FALSE(channel(plan, 1).live);
    EXPECT_TRUE(ended(BASE, with({{"channel: { name: c1, type: tcp }",
                                   "channel: { name: c1, type: tcp, "
                                   "min_request_interval: 50ms }"}}))
                    .empty());
}

// Row 1: the scaling of a read-only point is live, and ends no selection.
TEST(ReloadPlan, TheScalingOfAPointNoOutputTargetsIsLive) {
    const std::string now = with({{"{ name: temp, scale: { divide_by: 10 }",
                                   "{ name: temp, scale: { divide_by: 100 }"}});
    const ReloadPlan plan = plan_of(BASE, now);
    EXPECT_TRUE(device(plan, 0, 0).live);
    EXPECT_FALSE(device(plan, 0, 0).reset);
    EXPECT_TRUE(ended(BASE, now).empty());
}

// Row 3 and the lead's B2: a gain change of an output's target is a change
// of that output's encoding; its selection ends, the others' do not. (A
// `divide_by: 1` makes the tag an integer, a structural change.)
TEST(ReloadPlan, AGainChangeOfATargetEndsThatOutputOnly) {
    const std::string now =
        with({{"scale: { divide_by: 10 }, address: { table: holding, "
               "register: 2",
               "scale: { divide_by: 100 }, address: { table: holding, "
               "register: 2"}});
    EXPECT_EQ(ended(BASE, now), (std::set<std::string>{"speed_sp"}));
    const ReloadPlan plan = plan_of(BASE, now);
    EXPECT_FALSE(device(plan, 0, 0).reset);
}

// Row 3: an output's own keys.
TEST(ReloadPlan, AnOutputsOwnKeysEndItsSelection) {
    EXPECT_EQ(ended(BASE, with({{"name: speed_sp, area: a, safe_state: hold,",
                                 "name: speed_sp, area: a, safe_state: hold, "
                                 "select_timeout: 20s,"}})),
              (std::set<std::string>{"speed_sp"}));
    EXPECT_EQ(ended(BASE, with({{"name: run_cmd, area: a,",
                                 "name: run_cmd, area: a, failsafe_retry: "
                                 "10s,"}})),
              (std::set<std::string>{"run_cmd"}));
}

// Row 3: the fail-safe latch's keys (D-401) are an output's own keys too:
// a change of one ends its selection.
TEST(ReloadPlan, AChangeOfTheLatchEndsTheOutput) {
    const std::string loss =
        "name: run_cmd, area: a, on_control_loss: { "
        "action: hold";
    const std::string from = with({{"name: run_cmd, area: a,", loss + " },"}});
    for (const std::string_view key :
         {"latch_window: 1h", "latch_clear_after: 0s"}) {
        EXPECT_EQ(ended(from, with({{"name: run_cmd, area: a,",
                                     loss + ", " + std::string(key) + " },"}})),
                  (std::set<std::string>{"run_cmd"}))
            << key;
    }
}

// Row 3: a write-side key of the target (`write_limits`).
TEST(ReloadPlan, AWriteLimitOfTheTargetEndsThatOutput) {
    EXPECT_EQ(ended(BASE, with({{"{ name: flow, access: rw,",
                                 "{ name: flow, write_limits: { min_interval: "
                                 "1s }, access: rw,"}})),
              (std::set<std::string>{"flow_sp"}));
}

// Row 4: the area authority; nothing ends outright (R-23).
TEST(ReloadPlan, AnAreaChangeIsTheAuthorityRow) {
    const std::string now =
        with({{"name: flow_sp, area: a,", "name: flow_sp, area: b,"}});
    const CompiledConfig after = compiled(now);
    const ReloadPlan plan = plan_of(BASE, now);
    const OutputPlan& flow = output(plan, after, "flow_sp");
    EXPECT_TRUE(flow.authority);
    EXPECT_FALSE(flow.ends);
    EXPECT_FALSE(output(plan, after, "run_cmd").authority);
}

// Row 2: an address resets the device; every output on it ends.
TEST(ReloadPlan, AnAddressResetsTheDevice) {
    const std::string now =
        with({{"{ table: holding, register: 5, type: int16 }",
               "{ table: holding, register: 6, type: int16 }"}});
    const ReloadPlan plan = plan_of(BASE, now);
    EXPECT_TRUE(device(plan, 0, 0).reset);
    EXPECT_FALSE(device(plan, 0, 1).reset);
    EXPECT_FALSE(channel(plan, 0).reconnect);
    EXPECT_EQ(ended(BASE, now), (std::set<std::string>{"run_cmd", "speed_sp"}));
}

// Row 2 and Q4: a device's protocol key (`unit_id`) resets it.
TEST(ReloadPlan, ADeviceProtocolKeyResetsTheDevice) {
    const ReloadPlan plan =
        plan_of(BASE, with({{"        unit_id: 2\n", "        unit_id: 4\n"}}));
    EXPECT_TRUE(device(plan, 0, 1).reset);
    EXPECT_TRUE(nothing_but(plan, 0, 1));
}

// Row 2: identity.
TEST(ReloadPlan, AnIdentityCheckResetsTheDevice) {
    const ReloadPlan plan = plan_of(
        BASE, with({{"        unit_id: 3\n",
                     "        unit_id: 3\n        on_mismatch: warn\n"}}));
    EXPECT_TRUE(device(plan, 1, 0).reset);
}

// Row 5 and Q4: a channel's protocol key reconnects it; every output of
// the channel ends, the other channel's do not.
TEST(ReloadPlan, AChannelProtocolKeyReconnectsIt) {
    const std::string now = with({{"channel: { name: c2, type: tcp }",
                                   "channel: { name: c2, type: tcp, "
                                   "host: h2 }"}});
    const ReloadPlan plan = plan_of(BASE, now);
    EXPECT_TRUE(channel(plan, 1).reconnect);
    EXPECT_FALSE(channel(plan, 0).reconnect);
    EXPECT_FALSE(device(plan, 1, 0).reset);
    EXPECT_EQ(ended(BASE, now), (std::set<std::string>{"flow_sp"}));
}

// Row 6: a device or a channel disabled or enabled; its outputs end.
TEST(ReloadPlan, DisablingAndEnabling) {
    const std::string device_off = with(
        {{"      - name: d1\n", "      - name: d1\n        enabled: false\n"}});
    ReloadPlan plan = plan_of(BASE, device_off);
    EXPECT_EQ(device(plan, 0, 0).enable, EnableChange::DISABLED);
    EXPECT_TRUE(nothing_but(plan, 0, 0));
    EXPECT_EQ(ended(BASE, device_off),
              (std::set<std::string>{"run_cmd", "speed_sp"}));
    plan = plan_of(device_off, BASE);
    EXPECT_EQ(device(plan, 0, 0).enable, EnableChange::ENABLED);

    const std::string channel_off =
        with({{"channel: { name: c2, type: tcp }",
               "channel: { name: c2, type: tcp, enabled: false }"}});
    plan = plan_of(BASE, channel_off);
    EXPECT_EQ(channel(plan, 1).enable, EnableChange::DISABLED);
    EXPECT_FALSE(channel(plan, 1).reconnect);
    EXPECT_EQ(ended(BASE, channel_off), (std::set<std::string>{"flow_sp"}));
    // Enabled with another endpoint: CONNECTING, not a reconnect.
    plan = plan_of(channel_off, with({{"channel: { name: c2, type: tcp }",
                                       "channel: { name: c2, type: tcp, "
                                       "host: h2 }"}}));
    EXPECT_EQ(channel(plan, 1).enable, EnableChange::ENABLED);
    EXPECT_FALSE(channel(plan, 1).reconnect);
}

// Keys the driver never reads, and the order of a map's keys, change
// nothing.
TEST(ReloadPlan, IgnoredKeysAndKeyOrderChangeNothing) {
    EXPECT_TRUE(unchanged(
        plan_of(BASE, with({{"{ name: temp, scale",
                             "{ name: temp, description: hot, unit: degC, "
                             "scale"}}))));
    EXPECT_TRUE(unchanged(
        plan_of(BASE, with({{"{ name: temp, scale: { divide_by: 10 "
                             "}, address: { table: holding, register: "
                             "5, type: int16 } }",
                             "{ address: { type: int16, register: 5, "
                             "table: holding }, scale: { divide_by: "
                             "10 }, name: temp }"}}))));
}

// Run-time objects follow the name (the lead's ruling): reordered
// channels, devices, points and outputs map by name and change no row.
std::string between(std::string_view text, std::string_view from,
                    std::string_view until) {
    const std::size_t start = text.find(from);
    return std::string(text.substr(start, text.find(until) - start));
}

TEST(ReloadPlan, ReorderedChannelsMatchByName) {
    const std::string first = between(
        BASE, "  - protocol: modbus\n    file: drivers/modbus/first.yaml",
        "  - protocol: modbus\n    file: drivers/modbus/c2.yaml");
    const std::string second =
        between(BASE, "  - protocol: modbus\n    file: drivers/modbus/c2.yaml",
                "outputs:\n");
    std::string swapped(BASE);
    swapped.replace(swapped.find(first), first.size() + second.size(),
                    second + first);
    const ReloadPlan plan = plan_of(BASE, swapped);
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    EXPECT_EQ(channel(plan, 0).old_index, 1U);
    EXPECT_EQ(channel(plan, 1).old_index, 0U);
    EXPECT_FALSE(unchanged(plan));
    EXPECT_TRUE(std::all_of(
        plan.outputs.begin(), plan.outputs.end(), [](const OutputPlan& each) {
            return !each.ends &&
                   each.old_place.channel != each.new_place.channel;
        }));
}

TEST(ReloadPlan, ReorderedPointsMatchByName) {
    // `temp` before `run`.
    const std::string temp =
        "          - { name: temp, scale: { divide_by: 10 }, address: "
        "{ table: holding, register: 5, type: int16 } }\n";
    std::string points(BASE);
    points.erase(points.find(temp), temp.size());
    points.insert(points.find("          - { name: run,"), temp);
    const ReloadPlan plan = plan_of(BASE, points);
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    EXPECT_EQ(device(plan, 0, 0).point_from,
              (std::vector<std::uint32_t>{2, 0, 1}));
    EXPECT_FALSE(device(plan, 0, 0).reset);
    EXPECT_FALSE(device(plan, 0, 0).live);
    EXPECT_TRUE(ended(BASE, points).empty());
}

TEST(ReloadPlan, ReorderedOutputsMatchByName) {
    // speed_sp before run_cmd, on the same device.
    const std::string run =
        "  - { name: run_cmd, area: a, safe_state: hold, kind: single, "
        "target: d1.run, no_feedback: true }\n";
    std::string outputs(BASE);
    outputs.erase(outputs.find(run), run.size());
    outputs.insert(outputs.find("  - { name: flow_sp"), run);
    const CompiledConfig after = compiled(outputs);
    const ReloadPlan plan = plan_of(BASE, outputs);
    const OutputPlan& moved = output(plan, after, "run_cmd");
    EXPECT_EQ(moved.old_place.output, 0U);
    EXPECT_EQ(moved.new_place.output, 1U);
    EXPECT_FALSE(moved.ends);
}

void expect_refused(const ReloadPlan& plan, const std::string& what) {
    EXPECT_TRUE(plan.refusal.has_value()) << what;
    EXPECT_TRUE(plan.channels.empty()) << what;
    EXPECT_TRUE(plan.outputs.empty()) << what;
    EXPECT_FALSE(unchanged(plan)) << what;
}

// The carry of a channel from its plan (D-216): devices, points and
// outputs by name, the rows of each, and the poll groups by name.
TEST(ChannelCarry, IsBuiltFromThePlanByName) {
    const std::string temp =
        "          - { name: temp, scale: { divide_by: 10 }, address: "
        "{ table: holding, register: 5, type: int16 } }\n";
    std::string now(BASE);
    now.erase(now.find(temp), temp.size());
    now.insert(now.find("          - { name: run,"), temp);
    // d2's address changes: it is reset.
    now.replace(
        now.find("register: 1, type: int16 } }\n  - protocol"),
        std::string("register: 1, type: int16 } }\n  - protocol").size(),
        "register: 7, type: int16 } }\n  - protocol");
    const CompiledConfig before = compiled(BASE);
    const CompiledConfig after = compiled(now);
    const Result<ReloadPlan> plan = reload_plan(before, after);
    ASSERT_TRUE(plan.ok());
    const Result<ChannelCarry> carry = channel_carry(
        plan.value(), 0, before.channels.at(0), after.channels.at(0));
    ASSERT_TRUE(carry.ok());
    const ChannelCarry& first = carry.value();
    ASSERT_EQ(first.devices.size(), 2U);
    EXPECT_EQ(first.devices[0].from, 0U);
    EXPECT_FALSE(first.devices[0].reset);
    EXPECT_EQ(first.devices[0].point_from,
              (std::vector<std::uint32_t>{2, 0, 1}));
    EXPECT_TRUE(first.devices[1].reset);
    EXPECT_EQ(first.device_to, (std::vector<std::uint32_t>{0, 1}));
    ASSERT_EQ(first.outputs.size(), 2U);
    ASSERT_EQ(first.outputs[0].size(), 2U);
    EXPECT_FALSE(first.outputs[0][0].ends);
    EXPECT_EQ(first.outputs[0][1].device, 0U);
    EXPECT_EQ(first.group_from.size(), after.channels[0].poll_groups.size());
    EXPECT_FALSE(first.reconnect);
    // A plan that does not pair with the channels is refused.
    EXPECT_FALSE(channel_carry(plan.value(), 0, before.channels.at(0),
                               after.channels.at(1))
                     .ok());
}

// Q2: what only a generation change may change is refused.
TEST(ReloadPlan, AStructuralChangeIsRefused) {
    const std::vector<std::pair<std::string, std::string>> cases{
        {"          - { name: level,",
         "          - { name: depth, address: { table: holding, register: 9, "
         "type: int16 } }\n          - { name: level,"},
        {"      - name: d2\n        unit_id: 2\n        points:\n"
         "          - { name: level, address: { table: holding, register: 1, "
         "type: int16 } }\n",
         ""},
        {"  - { name: flow_sp, area: a, safe_state: hold, kind: setpoint, "
         "target: d3.flow, no_feedback: true }\n",
         ""},
        {"register: 1, type: int16 } }\n  - protocol",
         "register: 1, type: float32 } }\n  - protocol"},
    };
    for (const auto& edit : cases) {
        expect_refused(plan_of(BASE, with({edit})), edit.second);
    }
    // And the other way round: an object removed from the new one.
    EXPECT_TRUE(plan_of(with({cases[0]}), BASE).refusal.has_value());
}

// The committee on PR 266 (C++): `access` changes what is polled, so it is
// the device's reset row even on a point no output targets.
TEST(ReloadPlan, AnAccessChangeResetsTheDevice) {
    const std::string aux_rw =
        "type: int16 } }\n          - { name: aux, access: rw, storage: "
        "volatile, address: { table: holding, register: 3, type: int16 } }\n"
        "  - protocol";
    const std::string aux_wo =
        "type: int16 } }\n          - { name: aux, access: wo, storage: "
        "volatile, address: { table: holding, register: 3, type: int16 } }\n"
        "  - protocol";
    const std::string level_end = "type: int16 } }\n  - protocol";
    const ReloadPlan plan =
        plan_of(with({{level_end, aux_rw}}), with({{level_end, aux_wo}}));
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    EXPECT_TRUE(device(plan, 0, 1).reset);
    EXPECT_TRUE(nothing_but(plan, 0, 1));
}

// The configuration of `yaml` compiled with its authority, fail-safe and
// sources tables changed by `edit` first.
template <class Edit>
CompiledConfig compiled_with(std::string_view yaml, const Edit& edit) {
    std::optional<conf::ExpandedConfig> file = test::expanded_of(yaml);
    CompiledConfig out;
    if (!file) {
        return out;
    }
    edit(*file);
    conf::Diagnostics errors;
    const Status status = compile_config(CompileSource{.file = &*file},
                                         test::TestProtocol(), out, errors);
    EXPECT_TRUE(status.ok()) << joined(test::lines_of(errors));
    return out;
}

ReloadPlan plan_between(const CompiledConfig& before,
                        const CompiledConfig& after) {
    Result<ReloadPlan> plan = reload_plan(before, after);
    EXPECT_TRUE(plan.ok());
    return plan.ok() ? std::move(plan).value() : ReloadPlan{};
}

// R-23's guard (the committee's SCADA S1): the authority table alone
// changes, `local_blocks_auto` included; that output's authority row only.
TEST(ReloadPlan, AnAuthorityTableChangeAloneIsTheAuthorityRow) {
    const CompiledConfig before = compiled(BASE);
    const CompiledConfig after =
        compiled_with(BASE, [](conf::ExpandedConfig& file) {
            file.authority.at(2).local_blocks_auto = "true";
            file.authority.at(2).panel_input = "d1.run";
            file.authority.at(2).panel_active = "true";
        });
    const ReloadPlan plan = plan_between(before, after);
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    const OutputPlan& flow = output(plan, after, "flow_sp");
    EXPECT_TRUE(flow.authority);
    EXPECT_FALSE(flow.ends);
    EXPECT_FALSE(output(plan, after, "run_cmd").authority);
    EXPECT_FALSE(output(plan, after, "speed_sp").authority);
}

// R-23's new panel tag (the committee's delta on PR 266): `panel_input`
// alone changes, the other authority fields as they were.
TEST(ReloadPlan, APanelInputChangeAloneIsTheAuthorityRow) {
    const auto with_panel = [](const char* input) {
        return [input](conf::ExpandedConfig& file) {
            file.authority.at(1).panel_input = input;
            file.authority.at(1).panel_active = "true";
        };
    };
    const CompiledConfig before = compiled_with(BASE, with_panel("d1.temp"));
    const CompiledConfig after = compiled_with(BASE, with_panel("d2.level"));
    const ReloadPlan plan = plan_between(before, after);
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    const OutputPlan& speed = output(plan, after, "speed_sp");
    EXPECT_TRUE(speed.authority);
    EXPECT_FALSE(speed.ends);
    EXPECT_FALSE(output(plan, after, "run_cmd").authority);
    EXPECT_FALSE(output(plan, after, "flow_sp").authority);
}

// The fail-safe table alone changes, `on_shutdown` included (the
// committee's SCADA S3): that output's own row.
TEST(ReloadPlan, AFailSafeEntryChangeAloneEndsThatOutput) {
    // run_cmd with a safe state, so that `safe` can be its shutdown action.
    const std::string text =
        with({{"name: run_cmd, area: a, safe_state: hold,",
               "name: run_cmd, area: a, safe_state: off,"}});
    const CompiledConfig before = compiled(text);
    const CompiledConfig after =
        compiled_with(text, [](conf::ExpandedConfig& file) {
            file.fail_safe.at(0).on_shutdown = "safe";
        });
    const ReloadPlan plan = plan_between(before, after);
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    EXPECT_TRUE(output(plan, after, "run_cmd").ends);
    EXPECT_FALSE(output(plan, after, "speed_sp").ends);
    EXPECT_FALSE(output(plan, after, "flow_sp").ends);
}

// `config` with the output `name` held by its protocol (D-258).
CompiledConfig held_output_named(CompiledConfig config, std::string_view name) {
    for (CompiledChannel& channel : config.channels) {
        for (CompiledDevice& device : channel.devices) {
            for (CompiledOutput& output : device.outputs) {
                if (output.name == name) {
                    output.held = "writes are not in this build";
                }
            }
        }
    }
    return config;
}

// `held` is compared besides the output's digest (D-258; the C++ review of
// PR 333): a protocol whose hold did not follow its digested keys (D-214)
// still cannot carry a stale hold across a reload. The digest is the same
// on both sides here; only the hold differs, and that output alone ends.
TEST(ReloadPlan, AHoldThatChangesWithTheSameDigestEndsThatOutput) {
    const CompiledConfig plain = compiled(BASE);
    const CompiledConfig holding = held_output_named(compiled(BASE), "run_cmd");
    const ReloadPlan plan = plan_between(plain, holding);
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    EXPECT_TRUE(output(plan, holding, "run_cmd").ends);
    EXPECT_FALSE(output(plan, holding, "speed_sp").ends);
    EXPECT_FALSE(output(plan, holding, "flow_sp").ends);
    // And back: a hold that ends ends the output too.
    const ReloadPlan back = plan_between(holding, plain);
    EXPECT_TRUE(output(back, plain, "run_cmd").ends);
}

// Other command sources are refused; another `generation_change_limit` is
// the plan's live flag.
TEST(ReloadPlan, SourcesAreStructuralAndTheChangeLimitIsLive) {
    const CompiledConfig before = compiled(BASE);
    // The compile takes the sources from its settings (D-151).
    CompiledConfig other_sources = compiled(BASE);
    other_sources.sources = {"cmd"};
    EXPECT_TRUE(plan_between(before, other_sources).refusal.has_value());
    CompiledConfig limit = compiled(BASE);
    limit.generation_change_limit_ns = 2 * before.generation_change_limit_ns;
    const ReloadPlan plan = plan_between(before, limit);
    EXPECT_FALSE(plan.refusal.has_value());
    EXPECT_TRUE(plan.live);
    EXPECT_FALSE(unchanged(plan));
}

// A map's keys are part of its digest, not only its values.
TEST(ReloadPlan, AMapsKeysAreHashed) {
    const ReloadPlan plan =
        plan_of(with({{"channel: { name: c2, type: tcp }",
                       "channel: { name: c2, type: tcp, x: { a: 1 } }"}}),
                with({{"channel: { name: c2, type: tcp }",
                       "channel: { name: c2, type: tcp, x: { b: 1 } }"}}));
    EXPECT_TRUE(channel(plan, 1).reconnect);
}

// Bit names are tags: another name is structural; the same bits in
// another order are no refusal, but reset their device, whose point state
// keeps its bits by position.
TEST(ReloadPlan, BitNamesAreStructural) {
    const std::string level_end = "type: int16 } }\n  - protocol";
    const auto with_bits = [&level_end](const std::string& bits) {
        return with({{level_end,
                      "type: int16 } }\n          - { name: word, address: "
                      "{ table: holding, register: 8, type: uint16 }, bits: " +
                          bits + " }\n  - protocol"}});
    };
    EXPECT_TRUE(
        plan_of(with_bits("{ 0: b0, 1: b1 }"), with_bits("{ 0: b0, 1: c1 }"))
            .refusal.has_value());
    const ReloadPlan reordered =
        plan_of(with_bits("{ 0: b0, 1: b1 }"), with_bits("{ 1: b1, 0: b0 }"));
    EXPECT_FALSE(reordered.refusal.has_value());
    EXPECT_TRUE(device(reordered, 0, 1).reset);
}

// An output moved onto a device that is reset ends, whatever its own row.
TEST(ReloadPlan, AnOutputMovedOntoAResetDeviceEnds) {
    // flow_sp's target moves from d3.flow to d2's new rw point, and d2 is
    // reset by an address change of `level`.
    const std::string level_end = "type: int16 } }\n  - protocol";
    const std::string aux =
        "type: int16 } }\n          - { name: aux, access: rw, storage: "
        "volatile, address: { table: holding, register: 3, type: int16 } }\n"
        "  - protocol";
    const std::string before_text = with({{level_end, aux}});
    std::string after_text = before_text;
    after_text.replace(after_text.find("target: d3.flow"),
                       std::string("target: d3.flow").size(), "target: d2.aux");
    after_text.replace(
        after_text.find(
            "{ name: level, address: { table: holding, register: 1"),
        std::string("{ name: level, address: { table: holding, register: 1")
            .size(),
        "{ name: level, address: { table: holding, register: 2");
    const CompiledConfig after = compiled(after_text);
    const ReloadPlan plan = plan_of(before_text, after_text);
    ASSERT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
    EXPECT_TRUE(device(plan, 0, 1).reset);
    const OutputPlan& flow = output(plan, after, "flow_sp");
    EXPECT_TRUE(flow.ends);
    EXPECT_EQ(flow.old_place.channel, 1U);
    EXPECT_EQ(flow.new_place.channel, 0U);
}

// Two outputs of one name are refused, in either configuration, never
// one of them dropped (the committee's item 7; the compile refuses them
// first: a second line).
TEST(ReloadPlan, TwoOutputsOfOneNameAreRefused) {
    const CompiledConfig base = compiled(BASE);
    CompiledConfig twice = compiled(BASE);
    twice.channels.at(0).devices.at(0).outputs.at(1).name = "run_cmd";
    EXPECT_TRUE(plan_between(base, twice).refusal.has_value());
    EXPECT_TRUE(plan_between(twice, base).refusal.has_value());
}

// Every key of each row list in its row, one by one (the committee's SCADA
// S2): a key moved to another row fails here, `invert` filed as ignored
// included.
TEST(ReloadPlan, EachKeyIsInItsRow) {
    using detail::KeyClass;
    using Row = std::pair<std::string_view, KeyClass>;
    const std::vector<Row> channel_rows{
        {"name", KeyClass::NAME},
        {"enabled", KeyClass::IGNORED},
        {"poll_groups", KeyClass::LIVE},
        {"min_request_interval", KeyClass::LIVE},
        {"min_write_interval", KeyClass::LIVE},
        {"reconnect", KeyClass::LIVE},
        {"lost_after_timeouts", KeyClass::LIVE},
        {"connect_timeout", KeyClass::LIVE},
        {"max_pending_writes", KeyClass::RESET},
        {"role", KeyClass::RESET},
        {"process_group", KeyClass::RESET},
        {"change_ring_capacity", KeyClass::RESET},
        {"a_protocol_key", KeyClass::RESET}};
    const std::vector<Row> device_rows{
        {"name", KeyClass::NAME},
        {"enabled", KeyClass::IGNORED},
        {"points", KeyClass::CHILDREN},
        {"timeout", KeyClass::LIVE},
        {"write_timeout", KeyClass::LIVE},
        {"write_timeout_per_value", KeyClass::LIVE},
        {"retries", KeyClass::LIVE},
        {"busy_retries", KeyClass::LIVE},
        {"demote_after", KeyClass::LIVE},
        {"backoff", KeyClass::LIVE},
        {"backoff_max", KeyClass::LIVE},
        {"startup_grace", KeyClass::LIVE},
        {"min_request_interval", KeyClass::LIVE},
        {"min_write_interval", KeyClass::LIVE},
        {"keepalive", KeyClass::LIVE},
        {"max_values_per_request", KeyClass::LIVE},
        {"read", KeyClass::LIVE},
        {"idle_timeout", KeyClass::LIVE},
        {"enums", KeyClass::LIVE},
        {"device_time", KeyClass::RESET},
        {"time_sync", KeyClass::RESET},
        {"acquisition", KeyClass::RESET},
        {"on_mismatch", KeyClass::RESET},
        {"identify", KeyClass::RESET},
        {"health", KeyClass::RESET},
        {"restart_indication", KeyClass::RESET},
        {"bit_order", KeyClass::RESET},
        {"functions", KeyClass::RESET},
        {"address_base", KeyClass::RESET},
        {"template", KeyClass::RESET},
        {"params", KeyClass::RESET},
        {"defaults", KeyClass::RESET},
        {"overrides", KeyClass::RESET},
        {"disable", KeyClass::RESET},
        {"only", KeyClass::RESET},
        {"unit_id", KeyClass::RESET}};
    const std::vector<Row> point_rows{{"name", KeyClass::NAME},
                                      {"scale", KeyClass::LIVE},
                                      {"range", KeyClass::LIVE},
                                      {"raw_range", KeyClass::LIVE},
                                      {"invert", KeyClass::LIVE},
                                      {"on_invalid", KeyClass::LIVE},
                                      {"invalid_values", KeyClass::LIVE},
                                      {"counter", KeyClass::LIVE},
                                      {"quality_from", KeyClass::LIVE},
                                      {"max_age", KeyClass::LIVE},
                                      {"poll_group", KeyClass::LIVE},
                                      {"enum", KeyClass::LIVE},
                                      {"states", KeyClass::LIVE},
                                      {"address", KeyClass::RESET},
                                      {"value_type", KeyClass::RESET},
                                      {"storage", KeyClass::RESET},
                                      {"kind", KeyClass::RESET},
                                      {"tag", KeyClass::RESET},
                                      {"bits", KeyClass::RESET},
                                      {"exponent_from", KeyClass::RESET},
                                      {"source_time_from", KeyClass::RESET},
                                      {"device_time", KeyClass::RESET},
                                      {"replace", KeyClass::RESET},
                                      {"access", KeyClass::RESET},
                                      {"write_limits", KeyClass::WRITE},
                                      {"dangerous", KeyClass::WRITE},
                                      {"alarms", KeyClass::IGNORED},
                                      {"logging", KeyClass::IGNORED},
                                      {"description", KeyClass::IGNORED},
                                      {"label", KeyClass::IGNORED},
                                      {"unit", KeyClass::IGNORED},
                                      {"retain", KeyClass::IGNORED},
                                      {"retain_max_age", KeyClass::IGNORED},
                                      {"update_period", KeyClass::IGNORED},
                                      {"when", KeyClass::IGNORED}};
    const auto check = [](const std::vector<Row>& expected,
                          std::span<const detail::KeyEntry> rows,
                          std::string_view what) {
        for (const auto& [key, row] : expected) {
            EXPECT_EQ(detail::row_of(rows, key), row) << what << ": " << key;
        }
        // And nothing listed that the table here does not name.
        for (const detail::KeyEntry& entry : rows) {
            EXPECT_TRUE(std::any_of(
                expected.begin(), expected.end(),
                [&entry](const Row& each) { return each.first == entry.key; }))
                << what << ": " << entry.key << " is not in the test's table";
        }
    };
    check(channel_rows, detail::channel_key_rows(), "channel");
    check(device_rows, detail::device_key_rows(), "device");
    check(point_rows, detail::point_key_rows(), "point");
}

// Every framework key of libscada-conf's schemas has a row, so that a key
// added there must be given one here (the lead's coverage rule).
std::set<std::string> properties(const conf::Document& document,
                                 conf::NodeId node,
                                 const std::vector<std::string_view>& path) {
    for (const std::string_view step : path) {
        const std::optional<conf::NodeId> next = document.find(node, step);
        if (!next) {
            ADD_FAILURE() << "the schema has no " << step;
            return {};
        }
        node = *next;
    }
    std::set<std::string> out;
    for (const conf::Entry& entry : document.entries(node)) {
        out.emplace(document.text(entry.key));
    }
    return out;
}

std::optional<conf::Document> schema(std::string_view name) {
    for (const conf::SchemaSource& source : conf::builtin_schema_sources()) {
        if (source.name == name) {
            conf::Diagnostics diagnostics;
            return conf::parse_yaml(source.text, source.name, diagnostics,
                                    test::loader_limits());
        }
    }
    ADD_FAILURE() << "no schema " << name;
    return std::nullopt;
}

bool listed(std::span<const detail::KeyEntry> rows, std::string_view key) {
    return std::any_of(
        rows.begin(), rows.end(),
        [key](const detail::KeyEntry& entry) { return entry.key == key; });
}

struct SchemaCase {
    std::string_view file;
    std::vector<std::string_view> path;
    std::span<const detail::KeyEntry> rows;
};

void expect_rows(const SchemaCase& each) {
    const std::optional<conf::Document> document = schema(each.file);
    if (!document) {
        ADD_FAILURE() << each.file;
        return;
    }
    const std::set<std::string> keys =
        properties(*document, document->root(), each.path);
    EXPECT_FALSE(keys.empty()) << each.file;
    for (const std::string& key : keys) {
        EXPECT_TRUE(listed(each.rows, key))
            << each.file << ": " << key << " has no row";
    }
}

TEST(ReloadPlan, EveryFrameworkKeyHasARow) {
    expect_rows({"channel.schema.json",
                 {"$defs", "channel", "properties"},
                 detail::channel_key_rows()});
    expect_rows({"channel.schema.json",
                 {"$defs", "device", "properties"},
                 detail::device_key_rows()});
    expect_rows({"point.schema.json",
                 {"$defs", "point_keys", "properties"},
                 detail::point_key_rows()});
    expect_rows({"point.schema.json",
                 {"$defs", "point", "properties"},
                 detail::point_key_rows()});
    // A template's device keys that the expansion merges into a device
    // (CS 4.5, steps 3.1 and 3.5).
    for (const std::string_view key :
         {"read", "bit_order", "functions", "address_base", "device_time",
          "keepalive", "idle_timeout", "on_mismatch", "enums", "identify",
          "health", "restart_indication"}) {
        EXPECT_TRUE(listed(detail::device_key_rows(), key)) << key;
    }
}

detail::KeyClass expected_output_row(std::string_view key) {
    if (key == "name") {
        return detail::KeyClass::NAME;
    }
    return key == "area" ? detail::KeyClass::AUTHORITY
                         : detail::KeyClass::RESET;
}

// Every output key but `name` and `area` is the output's own row.
TEST(ReloadPlan, EveryOutputKeyIsTheOutputsRow) {
    const std::optional<conf::Document> outputs = schema("outputs.schema.json");
    if (!outputs) {
        ADD_FAILURE() << "no outputs schema";
        return;
    }
    const std::set<std::string> keys = properties(
        *outputs, outputs->root(), {"$defs", "output", "properties"});
    EXPECT_FALSE(keys.empty());
    for (const std::string& key : keys) {
        EXPECT_EQ(detail::row_of(detail::output_key_rows(), key),
                  expected_output_row(key))
            << key;
    }
}

}  // namespace
}  // namespace scada::driver
