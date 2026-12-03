// The plan of a reload (DI 12; D-214): one test per row of DI 12's table,
// the refusals of a structural change under the same hash (the lead's Q2),
// matching by name when objects are reordered, and the coverage of the
// row table against libscada-conf's schemas.

#include "scada/driver/reload.h"
#include "../src/reload_digest.h"
#include "compile_fixture.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/node.h"
#include "scada/conf/schema.h"
#include "scada/conf/yaml.h"
#include "scada/driver/carry.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/compiled.h"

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

// The carry of a channel from its plan (D-215): devices, points and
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
