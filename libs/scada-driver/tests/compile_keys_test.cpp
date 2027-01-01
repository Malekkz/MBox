// The compile step's framework keys (D-185): each range edge against the
// validator's own numbers (libscada-conf's schemas), the keys that are
// required, the keys written, the test protocol's binding and where each
// refusal stands. Fixtures are written as YAML (compile_fixture.h).

#include "compile_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/defaults.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/tag/types.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

namespace defaults = conf::defaults;
using test::AllocationFaults;
using test::compile_yaml;
using test::Compiled;
using test::joined;
using test::TestProtocol;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the contract's numbers

// A tree of one channel with `channel_keys` and one device with
// `device_keys` (`key: value` pairs joined by ", ", scalars only), and
// `points` (flow maps, one per line, joined by ",\n").
std::string tree(const std::string& channel_keys,
                 const std::string& device_keys, const std::string& points) {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp" +
        (channel_keys.empty() ? "" : ", " + channel_keys) +
        " }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        unit_id: 1\n";
    std::size_t start = 0;
    while (start < device_keys.size()) {
        const std::size_t end = device_keys.find(", ", start);
        text += "        " +
                device_keys.substr(start, end == std::string::npos
                                              ? std::string::npos
                                              : end - start) +
                "\n";
        start = end == std::string::npos ? device_keys.size() : end + 2;
    }
    text += "        points:\n";
    start = 0;
    while (start < points.size()) {
        const std::size_t end = points.find(",\n", start);
        text +=
            "          - " +
            points.substr(start, end == std::string::npos ? std::string::npos
                                                          : end - start) +
            "\n";
        start = end == std::string::npos ? points.size() : end + 2;
    }
    return text;
}

constexpr const char* PLAIN =
    "{ name: p, address: { table: holding, register: 1, type: uint16 } }";

std::string point_with(const std::string& keys,
                       const std::string& type = "uint16") {
    return "{ name: p, address: { table: holding, register: 1, type: " + type +
           " }, " + keys + " }";
}

bool refused_with(const Compiled& compiled, const std::string& code) {
    if (compiled.status.ok()) {
        return false;
    }
    return std::ranges::any_of(compiled.errors, [&](const std::string& line) {
        return line.find("error " + code) != std::string::npos;
    });
}

// --- Each range edge (CS 4.6, 4.7; channel, modbus, point schemas)
// -------------

struct Edge {
    std::string what;
    std::string channel;
    std::string device;
    std::string point;
    bool accepted;
};

std::vector<Edge> edges() {
    return {
        // poll_groups: period 10ms to 1d, priority 1 to 16
        {"period 10ms", "poll_groups: { g: { period: 10ms, priority: 1 } }", "",
         "", true},
        {"period 9ms", "poll_groups: { g: { period: 9ms, priority: 1 } }", "",
         "", false},
        {"period 1d", "poll_groups: { g: { period: 1d, priority: 16 } }", "",
         "", true},
        {"period over 1d",
         "poll_groups: { g: { period: 86400001ms, priority: 1 } }", "", "",
         false},
        {"priority 0", "poll_groups: { g: { period: 1s, priority: 0 } }", "",
         "", false},
        {"priority 17", "poll_groups: { g: { period: 1s, priority: 17 } }", "",
         "", false},
        // pacing 0s to 60s
        {"min_request_interval 60s", "min_request_interval: 60s", "", "", true},
        {"min_request_interval 61s", "min_request_interval: 61s", "", "",
         false},
        {"min_write_interval 60s", "min_write_interval: 60s", "", "", true},
        {"min_write_interval 61s", "min_write_interval: 61s", "", "", false},
        // reconnect 100ms to 10m
        {"reconnect edges", "reconnect: { min: 100ms, max: 10m }", "", "",
         true},
        {"reconnect.min 99ms", "reconnect: { min: 99ms }", "", "", false},
        {"reconnect.max over 10m", "reconnect: { max: 601s }", "", "", false},
        {"max_pending_writes 1 and 256", "max_pending_writes: 256", "", "",
         true},
        {"max_pending_writes 0", "max_pending_writes: 0", "", "", false},
        {"max_pending_writes 257", "max_pending_writes: 257", "", "", false},
        {"lost_after_timeouts 10", "lost_after_timeouts: 10", "", "", true},
        {"lost_after_timeouts 11", "lost_after_timeouts: 11", "", "", false},
        {"lost_after_timeouts 0", "lost_after_timeouts: 0", "", "", false},
        // connect_timeout 100ms to 60s (modbus schema)
        {"connect_timeout 100ms", "connect_timeout: 100ms", "", "", true},
        {"connect_timeout 99ms", "connect_timeout: 99ms", "", "", false},
        {"connect_timeout 61s", "connect_timeout: 61s", "", "", false},
        // device keys
        {"timeout 10ms and 60s", "", "timeout: 10ms, write_timeout: 60s", "",
         true},
        {"timeout 9ms", "", "timeout: 9ms", "", false},
        {"write_timeout 61s", "", "write_timeout: 61s", "", false},
        {"write_timeout_per_value 10s", "", "write_timeout_per_value: 10s", "",
         true},
        {"write_timeout_per_value 11s", "", "write_timeout_per_value: 11s", "",
         false},
        {"retries 0 and 10", "", "retries: 0, busy_retries: 10", "", true},
        {"retries 11", "", "retries: 11", "", false},
        {"busy_retries 11", "", "busy_retries: 11", "", false},
        {"demote_after 1 and 100", "", "demote_after: 100", "", true},
        {"demote_after 0", "", "demote_after: 0", "", false},
        {"demote_after 101", "", "demote_after: 101", "", false},
        {"backoff 1s to 1h", "", "backoff: 1s, backoff_max: 1h", "", true},
        {"backoff 999ms", "", "backoff: 999ms", "", false},
        {"backoff_max over 1h", "", "backoff_max: 3601s", "", false},
        {"startup_grace 10m", "", "startup_grace: 10m", "", true},
        {"startup_grace over 10m", "", "startup_grace: 601s", "", false},
        {"keepalive 1s", "", "keepalive: 1s", "", true},
        {"keepalive 1h", "", "keepalive: 1h", "", true},
        {"keepalive 999ms", "", "keepalive: 999ms", "", false},
        {"keepalive over 1h", "", "keepalive: 3601s", "", false},
        {"max_values_per_request 1 and 65535", "",
         "max_values_per_request: 65535", "", true},
        {"max_values_per_request 0", "", "max_values_per_request: 0", "",
         false},
        {"max_values_per_request 65536", "", "max_values_per_request: 65536",
         "", false},
        // point keys
        {"max_age 10ms and 1d", "", "", "max_age: 10ms", true},
        {"max_age 9ms", "", "", "max_age: 9ms", false},
        {"max_age over 1d", "", "", "max_age: 86400001ms", false},
        // write_limits: min_interval from 1ms with no upper bound,
        // max_per_day 0 to 100000 (D-127)
        {"min_interval 1ms and a week", "", "",
         "access: rw, storage: volatile, write_limits: { min_interval: 1ms, "
         "max_per_day: 100000 }",
         true},
        {"min_interval 7d", "", "",
         "access: rw, storage: volatile, write_limits: { min_interval: 7d }",
         true},
        {"min_interval 0s", "", "",
         "access: rw, storage: volatile, write_limits: { min_interval: 0s }",
         false},
        {"max_per_day 100001", "", "",
         "access: rw, storage: volatile, write_limits: { max_per_day: 100001 }",
         false},
    };
}

TEST(CompileKeys, EachRangeEdge) {
    for (const Edge& edge : edges()) {
        const std::string point =
            edge.point.empty() ? PLAIN : point_with(edge.point);
        const std::string poll =
            edge.channel.find("poll_groups") == std::string::npos
                ? point
                : point_with("poll_group: g");
        const Compiled compiled =
            compile_yaml(tree(edge.channel, edge.device, poll));
        if (edge.accepted) {
            EXPECT_TRUE(compiled.status.ok()) << edge.what << "\n"
                                              << joined(compiled.errors);
        } else {
            EXPECT_TRUE(refused_with(compiled, "CF-641"))
                << edge.what << "\n"
                << joined(compiled.errors);
        }
    }
}

// --- Keys that are required (the committee on #233, item 1)
// -------------------------

struct Required {
    std::string what;
    std::string channel;
    std::string point;
    std::string code;
};

TEST(CompileKeys, ARequiredKeyIsNeverDefaulted) {
    const std::vector<Required> cases{
        {"a poll group without period", "poll_groups: { g: { priority: 1 } }",
         point_with("poll_group: g"), "CF-642"},
        {"a poll group without priority", "poll_groups: { g: { period: 1s } }",
         point_with("poll_group: g"), "CF-642"},
        {"a writable point without storage", "", point_with("access: rw"),
         "CF-642"},
        {"a wo point without storage", "", point_with("access: wo"), "CF-642"},
        {"an unknown storage", "", point_with("access: rw, storage: flash"),
         "CF-641"},
        {"an unknown access", "", point_with("access: rx"), "CF-641"},
        {"a point without a name", "",
         "{ address: { table: holding, register: 1, type: uint16 } }",
         "CF-642"},
    };
    for (const Required& each : cases) {
        const Compiled compiled =
            compile_yaml(tree(each.channel, "", each.point));
        EXPECT_TRUE(refused_with(compiled, each.code))
            << each.what << "\n"
            << joined(compiled.errors);
    }
}

// --- Written keys
// --------------------------------------------------------------------

const CompiledPoint* only_point(const Compiled& compiled) {
    if (!compiled.status.ok()) {
        ADD_FAILURE() << joined(compiled.errors);
        return nullptr;
    }
    const auto& points = compiled.config.channels.at(0).devices.at(0).points;
    return points.empty() ? nullptr : &points.front();
}

TEST(CompileKeys, AnNvmPointGetsTheDefaultLimits) {
    const Compiled point_compiled =
        compile_yaml(tree("", "", point_with("access: rw, storage: nvm")));
    const CompiledPoint* point = only_point(point_compiled);
    ASSERT_NE(point, nullptr);
    EXPECT_TRUE(point->nvm);
    EXPECT_EQ(point->write_limits.min_interval_ns,
              defaults::NVM_WRITE_MIN_INTERVAL_NS);
    EXPECT_EQ(point->write_limits.max_per_day,
              static_cast<std::uint64_t>(defaults::NVM_WRITE_MAX_PER_DAY));
}

// The lead's ruling: a member an nvm point leaves out is the nvm default,
// never "no limit".
TEST(CompileKeys, AnNvmPointWithOneLimitGetsTheOtherFromTheDefault) {
    const Compiled interval_compiled = compile_yaml(tree(
        "", "",
        point_with("access: rw, storage: nvm, write_limits: { min_interval: "
                   "10m }")));
    const CompiledPoint* interval = only_point(interval_compiled);
    ASSERT_NE(interval, nullptr);
    EXPECT_EQ(interval->write_limits.min_interval_ns, 600 * defaults::SECOND);
    EXPECT_EQ(interval->write_limits.max_per_day,
              static_cast<std::uint64_t>(defaults::NVM_WRITE_MAX_PER_DAY));
    const Compiled per_day_compiled = compile_yaml(tree(
        "", "",
        point_with("access: rw, storage: nvm, write_limits: { max_per_day: 4 "
                   "}")));
    const CompiledPoint* per_day = only_point(per_day_compiled);
    ASSERT_NE(per_day, nullptr);
    EXPECT_EQ(per_day->write_limits.min_interval_ns,
              defaults::NVM_WRITE_MIN_INTERVAL_NS);
    EXPECT_EQ(per_day->write_limits.max_per_day, 4U);
}

TEST(CompileKeys, AVolatilePointHasNoLimitUnlessGiven) {
    const Compiled point_compiled =
        compile_yaml(tree("", "", point_with("access: rw, storage: volatile")));
    const CompiledPoint* point = only_point(point_compiled);
    ASSERT_NE(point, nullptr);
    EXPECT_FALSE(point->nvm);
    EXPECT_EQ(point->write_limits.min_interval_ns, 0);
    EXPECT_EQ(point->write_limits.max_per_day, 0U);
}

TEST(CompileKeys, AWoPointIsInNoPollGroup) {
    const Compiled point_compiled =
        compile_yaml(tree("", "", point_with("access: wo, storage: volatile")));
    const CompiledPoint* point = only_point(point_compiled);
    ASSERT_NE(point, nullptr);
    EXPECT_EQ(point->access, Access::WO);
    EXPECT_FALSE(point->poll_group.has_value());
    EXPECT_EQ(point->rules.max_age_ns, 0);
}

TEST(CompileKeys, KeepaliveOffAndAValueType) {
    const Compiled compiled = compile_yaml(
        tree("", "keepalive: off", point_with("value_type: float64")));
    const CompiledPoint* point = only_point(compiled);
    ASSERT_NE(point, nullptr);
    EXPECT_EQ(compiled.config.channels.at(0).devices.at(0).keepalive_ns, 0);
    EXPECT_EQ(point->rules.tag_type, tag::TagType::FLOAT64);
}

// `reconnect`: a member left out is its default; `max` below `min` is
// refused.
TEST(CompileKeys, ReconnectMembersAndTheirOrder) {
    const Compiled max_only =
        compile_yaml(tree("reconnect: { max: 5m }", "", PLAIN));
    ASSERT_TRUE(max_only.status.ok()) << joined(max_only.errors);
    const ConnectionRules& max_rules =
        max_only.config.channels.at(0).connection;
    EXPECT_EQ(max_rules.reconnect_min_ns, defaults::RECONNECT_MIN_NS);
    EXPECT_EQ(max_rules.reconnect_max_ns, 300 * defaults::SECOND);
    const Compiled min_only =
        compile_yaml(tree("reconnect: { min: 2s }", "", PLAIN));
    ASSERT_TRUE(min_only.status.ok()) << joined(min_only.errors);
    const ConnectionRules& min_rules =
        min_only.config.channels.at(0).connection;
    EXPECT_EQ(min_rules.reconnect_min_ns, 2 * defaults::SECOND);
    EXPECT_EQ(min_rules.reconnect_max_ns, defaults::RECONNECT_MAX_NS);
    const Compiled equal =
        compile_yaml(tree("reconnect: { min: 2s, max: 2s }", "", PLAIN));
    EXPECT_TRUE(equal.status.ok()) << joined(equal.errors);
    const Compiled reversed =
        compile_yaml(tree("reconnect: { min: 2s, max: 1999ms }", "", PLAIN));
    EXPECT_TRUE(refused_with(reversed, "CF-641")) << joined(reversed.errors);
}

TEST(CompileKeys, DangerousIsCarried) {
    const Compiled marked = compile_yaml(tree(
        "", "", point_with("access: rw, storage: volatile, dangerous: true")));
    const CompiledPoint* point = only_point(marked);
    ASSERT_NE(point, nullptr);
    EXPECT_TRUE(point->dangerous);
    const Compiled plain =
        compile_yaml(tree("", "", point_with("access: rw, storage: volatile")));
    const CompiledPoint* unmarked = only_point(plain);
    ASSERT_NE(unmarked, nullptr);
    EXPECT_FALSE(unmarked->dangerous);
}

// A device's pacing: the table's default, or its own key; never the
// channel's.
TEST(CompileKeys, DevicePacingHasItsOwnDefault) {
    const Compiled defaulted = compile_yaml(
        tree("min_request_interval: 5s, min_write_interval: 6s", "", PLAIN));
    ASSERT_TRUE(defaulted.status.ok()) << joined(defaulted.errors);
    const Pacing& device_default =
        defaulted.config.channels.at(0).devices.at(0).pacing;
    EXPECT_EQ(device_default.min_request_interval_ns,
              defaults::MIN_REQUEST_INTERVAL_NS);
    EXPECT_EQ(device_default.min_write_interval_ns,
              defaults::MIN_WRITE_INTERVAL_NS);
    const Compiled written = compile_yaml(
        tree("", "min_request_interval: 7s, min_write_interval: 8s", PLAIN));
    ASSERT_TRUE(written.status.ok()) << joined(written.errors);
    const Pacing& device_written =
        written.config.channels.at(0).devices.at(0).pacing;
    EXPECT_EQ(device_written.min_request_interval_ns, 7 * defaults::SECOND);
    EXPECT_EQ(device_written.min_write_interval_ns, 8 * defaults::SECOND);
}

TEST(CompileKeys, InvertOnAPointAndOnABit) {
    const Compiled point_compiled = compile_yaml(tree(
        "", "",
        point_with("invert: true, bits: { 2: two, 3: { name: three, invert: "
                   "true } }")));
    const CompiledPoint* point = only_point(point_compiled);
    ASSERT_NE(point, nullptr);
    EXPECT_TRUE(point->rules.invert);
    ASSERT_EQ(point->rules.bits.size(), 2U);
    EXPECT_EQ(point->rules.bits[0].bit, 2U);
    EXPECT_FALSE(point->rules.bits[0].invert);
    EXPECT_EQ(point->rules.bits[1].name, "three");
    EXPECT_TRUE(point->rules.bits[1].invert);
}

// 4.7: UINT64 only for an unsigned raw type of 64 bits.
struct Width {
    std::string type;
    tag::TagType tag;
};

TEST(CompileKeys, TheUnsignedBoundaryOfTheDerivedType) {
    for (const Width& width : std::vector<Width>{
             {"uint16", tag::TagType::INT64},
             {"uint32", tag::TagType::INT64},
             {"uint64", tag::TagType::UINT64},
             {"int64", tag::TagType::INT64},
         }) {
        const Compiled point_compiled = compile_yaml(
            tree("", "",
                 "{ name: p, address: { table: holding, register: 1, type: " +
                     width.type + " } }"));
        const CompiledPoint* point = only_point(point_compiled);
        ASSERT_NE(point, nullptr) << width.type;
        EXPECT_EQ(point->rules.tag_type, width.tag) << width.type;
    }
}

// --- Second-line refusals (item 3)
// -------------------------------------------------

TEST(CompileKeys, ABitNameTakenTwiceIsRefused) {
    const Compiled twice =
        compile_yaml(tree("", "", point_with("bits: { 0: alarm, 1: alarm }")));
    EXPECT_TRUE(refused_with(twice, "CF-641")) << joined(twice.errors);
    const Compiled point_name = compile_yaml(
        tree("", "",
             point_with("bits: { 0: q }") +
                 ",\n{ name: q, address: { table: holding, register: 2, type: "
                 "uint16 } }"));
    EXPECT_TRUE(refused_with(point_name, "CF-641"))
        << joined(point_name.errors);
}

TEST(CompileKeys, BitsOfAFloatWordAreRefused) {
    const Compiled compiled =
        compile_yaml(tree("", "", point_with("bits: { 0: b }", "float32")));
    EXPECT_TRUE(refused_with(compiled, "CF-641")) << joined(compiled.errors);
}

TEST(CompileKeys, BitsOfAStringWordAreRefused) {
    const std::string string_point =
        "{ name: p, address: { table: holding, register: 1, type: string, "
        "length: 4 }";
    const Compiled plain = compile_yaml(tree("", "", string_point + " }"));
    const CompiledPoint* point = only_point(plain);
    ASSERT_NE(point, nullptr);
    EXPECT_EQ(point->rules.raw_kind, RawKind::STRING);
    EXPECT_EQ(point->rules.tag_type, tag::TagType::STRING);
    const Compiled with_bits =
        compile_yaml(tree("", "", string_point + ", bits: { 0: b } }"));
    EXPECT_TRUE(refused_with(with_bits, "CF-641")) << joined(with_bits.errors);
}

// A bit number is 0 to 63 (5.4).
TEST(CompileKeys, BitSixtyThreeIsTheLast) {
    const Compiled last =
        compile_yaml(tree("", "", point_with("bits: { 63: top }", "uint64")));
    const CompiledPoint* point = only_point(last);
    ASSERT_NE(point, nullptr);
    ASSERT_EQ(point->rules.bits.size(), 1U);
    EXPECT_EQ(point->rules.bits[0].bit, 63U);
    const Compiled over =
        compile_yaml(tree("", "", point_with("bits: { 64: over }", "uint64")));
    EXPECT_TRUE(refused_with(over, "CF-641")) << joined(over.errors);
}

// --- The test protocol's binding (its configure)
// ------------------------------------

const test::TestPoint* binding(const CompiledPoint& point) {
    return dynamic_cast<const test::TestPoint*>(point.protocol.get());
}

struct Address {
    std::string address;
    std::uint8_t space;
    std::uint32_t first;
    std::uint8_t count;
    bool bit;
    RawKind kind;
    std::uint8_t width;
};

void expect_bound(const Address& each) {
    const std::string extra = each.address.find("write") != std::string::npos
                                  ? ", access: wo, storage: volatile"
                                  : "";
    const Compiled point_compiled = compile_yaml(
        tree("", "", "{ name: p, address: " + each.address + extra + " }"));
    const CompiledPoint* point = only_point(point_compiled);
    ASSERT_NE(point, nullptr) << each.address;
    const test::TestPoint* bound = binding(*point);
    ASSERT_NE(bound, nullptr) << each.address;
    const std::vector<std::pair<std::int64_t, std::int64_t>> fields{
        {bound->space, each.space},
        {bound->first, each.first},
        {bound->count, each.count},
        {bound->bit ? 1 : 0, each.bit ? 1 : 0},
        {static_cast<std::int64_t>(point->rules.raw_kind),
         static_cast<std::int64_t>(each.kind)},
        {point->rules.raw_width, each.width},
    };
    for (std::size_t index = 0; index < fields.size(); ++index) {
        EXPECT_EQ(fields[index].first, fields[index].second)
            << each.address << " field " << index;
    }
}

TEST(CompileKeys, TheTestProtocolBindsEachAddress) {
    const std::vector<Address> cases{
        {"{ table: coil, register: 3 }", 0, 3, 1, false, RawKind::BOOL, 1},
        {"{ table: discrete, register: 4 }", 1, 4, 1, false, RawKind::BOOL, 1},
        {"{ table: input, register: 5, type: int32 }", 2, 5, 2, false,
         RawKind::SIGNED, 32},
        {"{ table: holding, register: 65535, type: float64 }", 3, 65535, 4,
         false, RawKind::FLOAT, 64},
        {"{ table: holding, register: 7, bit: 15 }", 3, 7, 1, true,
         RawKind::BOOL, 1},
        // A register without `type` is `uint16` (CS A.1).
        {"{ table: holding, register: 8 }", 3, 8, 1, false, RawKind::UNSIGNED,
         16},
        {"{ table: input, register: 9 }", 2, 9, 1, false, RawKind::UNSIGNED,
         16},
        {"{ write: { on: { table: holding, register: 60, value: 1 }, off: { "
         "table: holding, register: 61, value: 1 } } }",
         3, 60, 1, false, RawKind::UNSIGNED, 16},
    };
    for (const Address& each : cases) {
        expect_bound(each);
    }
}

TEST(CompileKeys, TheTestProtocolBindsTheTransportAndTheUnit) {
    for (const auto& [type, kind] :
         std::vector<std::pair<std::string, TransportKind>>{
             {"tcp", TransportKind::TCP},
             {"rtu", TransportKind::SERIAL},
             {"rtu_over_tcp", TransportKind::RTU_OVER_TCP}}) {
        std::string text = tree("", "", PLAIN);
        text.replace(text.find("type: tcp"), 9, "type: " + type);
        const Compiled compiled = compile_yaml(text);
        ASSERT_TRUE(compiled.status.ok()) << type << joined(compiled.errors);
        EXPECT_EQ(compiled.config.channels.at(0).transport, kind) << type;
    }
    const Compiled unit =
        compile_yaml(tree("", "", PLAIN)
                         .replace(tree("", "", PLAIN).find("unit_id: 1"), 10,
                                  "unit_id: 255"));
    ASSERT_TRUE(unit.status.ok()) << joined(unit.errors);
    EXPECT_EQ(unit.config.channels.at(0).devices.at(0).unit, 255U);
}

TEST(CompileKeys, TheTestProtocolRefusesWhatItCannotBind) {
    std::vector<std::string> points{"{ name: p }"};
    for (const std::string& address : std::vector<std::string>{
             "{ table: holdings, register: 1, type: uint16 }",
             "{ table: holding, register: 65536, type: uint16 }",
             "{ table: holding, register: 1, bit: 16 }",
             "{ table: holding, register: 1, type: uint8 }",
             "{ table: holding, register: 1, type: { name: uint16 } }",
             // `bool` is a coil's or a discrete input's, not a register's
             "{ table: holding, register: 1, type: bool }",
             "{ table: holding, register: 1, type: string }",
             "{ table: holding, register: 1, type: string, length: 16 }"}) {
        points.push_back("{ name: p, address: " + address + " }");
    }
    for (const std::string& point : points) {
        const Compiled compiled = compile_yaml(tree("", "", point));
        EXPECT_TRUE(refused_with(compiled, "CF-650"))
            << point << "\n"
            << joined(compiled.errors);
    }
    std::string text = tree("", "", PLAIN);
    text.replace(text.find("unit_id: 1"), 10, "unit_id: 256");
    EXPECT_TRUE(refused_with(compile_yaml(text), "CF-650"));
}

// A protocol that refuses but says OK: the compile still stops (item 4).
class SaysOk final : public FrameProtocol {
public:
    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override {
        ++configured_;
        const Status inner = inner_.configure(config, out, errors);
        if (drop_outputs_ && inner.ok()) {
            out.channels.at(0).devices.at(0).outputs.clear();
        }
        if (add_point_ && inner.ok()) {
            out.channels.at(0).devices.at(0).points.emplace_back().name =
                "added";
        }
        if (silent_failure_ && inner.ok()) {
            // Fails with no diagnostic: the compile must stop all the same.
            return {StatusCode::INVALID_ARGUMENT, "refused, unsaid"};
        }
        return {};
    }
    [[nodiscard]] DeviceCaps device_caps(
        const CompiledDevice& device) const noexcept override {
        return inner_.device_caps(device);
    }
    [[nodiscard]] PointCaps point_caps(
        const CompiledPoint& point) const noexcept override {
        return inner_.point_caps(point);
    }
    [[nodiscard]] Status plan(const CompiledDevice& device,
                              const ReadRules& rules,
                              ReadPlan& out) const noexcept override {
        return planned_ ? inner_.plan(device, rules, out)
                        : Status{plan_refusal_, "no plan"};
    }
    [[nodiscard]] std::uint16_t plan_refusal_code() const noexcept override {
        return refusal_code_;
    }
    SCADA_RT [[nodiscard]] EncodeResult encode(
        const CompiledDevice& device, ChannelState& channel,
        const Request& request, Attempt& attempt,
        TxBuffer& out) const noexcept override {
        return inner_.encode(device, channel, request, attempt, out);
    }
    SCADA_RT [[nodiscard]] FrameState frame_state(
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> received) const noexcept override {
        return inner_.frame_state(request, attempt, received);
    }
    SCADA_RT [[nodiscard]] DecodeResult decode(
        const CompiledDevice& device, DeviceState& state,
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> frame,
        SampleSink& out) const noexcept override {
        return inner_.decode(device, state, request, attempt, frame, out);
    }
    void refuse_plans(StatusCode code = StatusCode::INVALID_ARGUMENT) {
        planned_ = false;
        plan_refusal_ = code;
    }
    void set_plan_refusal_code(std::uint16_t code) { refusal_code_ = code; }
    void fail_silently() { silent_failure_ = true; }
    void add_a_point() { add_point_ = true; }
    void drop_the_outputs() { drop_outputs_ = true; }
    [[nodiscard]] int configured() const { return configured_; }

private:
    test::TestProtocol inner_;
    bool planned_ = true;
    StatusCode plan_refusal_ = StatusCode::INVALID_ARGUMENT;
    std::uint16_t refusal_code_ = FrameProtocol::DEFAULT_PLAN_REFUSAL_CODE;
    bool silent_failure_ = false;
    bool add_point_ = false;
    bool drop_outputs_ = false;
    mutable int configured_ = 0;
};

Compiled compile_with(const FrameProtocol& protocol, const std::string& yaml) {
    Compiled out;
    const std::optional<conf::ExpandedConfig> file = test::expanded_of(yaml);
    if (!file) {
        return out;
    }
    conf::Diagnostics errors;
    out.status = compile_config(CompileSource{.file = &*file}, protocol,
                                out.config, errors);
    out.errors = test::lines_of(errors);
    return out;
}

TEST(CompileKeys, AProtocolRefusalStopsTheCompileEvenIfItSaysOk) {
    const SaysOk protocol;
    const Compiled compiled = compile_with(
        protocol,
        tree("", "", "{ name: p, address: { table: nope, register: 1 } }"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(compiled.config.channels.empty());
    EXPECT_TRUE(refused_with(compiled, "CF-650")) << joined(compiled.errors);
}

// `configure` fails and adds no diagnostic (the committee's re-check,
// item 1): the compile stops, and `out` is untouched.
TEST(CompileKeys, AProtocolFailureWithoutADiagnosticStopsTheCompile) {
    SaysOk protocol;
    protocol.fail_silently();
    const Compiled compiled = compile_with(protocol, tree("", "", PLAIN));
    EXPECT_EQ(compiled.status.code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_TRUE(compiled.errors.empty()) << joined(compiled.errors);
    EXPECT_TRUE(compiled.config.channels.empty());
}

// A protocol that adds a point the file does not hold (the committee's
// review of #242, item 2): refused, never compiled as an identity point.
TEST(CompileKeys, AProtocolThatAddsAPointIsRefused) {
    SaysOk protocol;
    protocol.add_a_point();
    const Compiled compiled = compile_with(protocol, tree("", "", PLAIN));
    EXPECT_TRUE(refused_with(compiled, "CF-641")) << joined(compiled.errors);
    EXPECT_NE(joined(compiled.errors).find("changed the device's points"),
              std::string::npos)
        << joined(compiled.errors);
}

// A refused output never reaches `configure` (the committee on the 8a-2c
// plan): the compile stops before it.
TEST(CompileKeys, ARefusedOutputNeverReachesConfigure) {
    const SaysOk protocol;
    const std::string yaml =
        tree("", "",
             "{ name: p, access: rw, storage: volatile, address: "
             "{ table: coil, register: 1 } }") +
        "outputs:\n";
    const Compiled placed =
        compile_with(protocol, yaml +
                                   "  - { name: o, area: a, safe_state: hold, "
                                   "kind: single, target: d1.p, "
                                   "no_feedback: true }\n");
    EXPECT_TRUE(placed.status.ok()) << joined(placed.errors);
    EXPECT_EQ(protocol.configured(), 1);
    const Compiled refused = compile_with(
        protocol,
        yaml +
            "  - { name: o, area: a, safe_state: hold, kind: single, target: "
            "d1.none, no_feedback: true }\n");
    EXPECT_TRUE(refused_with(refused, "CF-644")) << joined(refused.errors);
    EXPECT_EQ(protocol.configured(), 1);
}

// A protocol that drops the outputs the framework placed: refused at the
// output, never compiled in part.
TEST(CompileKeys, AProtocolThatChangesTheOutputsIsRefused) {
    SaysOk protocol;
    protocol.drop_the_outputs();
    const Compiled compiled = compile_with(
        protocol, tree("", "",
                       "{ name: p, access: rw, storage: volatile, address: "
                       "{ table: coil, register: 1 } }") +
                      "outputs:\n  - { name: o, area: a, safe_state: hold, "
                      "kind: single, target: d1.p, "
                      "no_feedback: true }\n");
    EXPECT_TRUE(refused_with(compiled, "CF-641")) << joined(compiled.errors);
    EXPECT_NE(joined(compiled.errors).find("changed the outputs"),
              std::string::npos)
        << joined(compiled.errors);
}

// The test protocol's own `configure` says what it refused: not OK.
TEST(CompileKeys, TheTestProtocolSaysWhenItRefuses) {
    const std::optional<conf::ExpandedConfig> file = test::expanded_of(
        tree("", "", "{ name: p, address: { table: nope, register: 1 } }"));
    if (!file) {
        FAIL();
    }
    CompiledConfig out;
    out.channels.emplace_back().devices.emplace_back().points.emplace_back();
    conf::Diagnostics errors;
    const test::TestProtocol protocol;
    const Status status =
        protocol.configure(DriverConfig{.document = &file->tree.document,
                                        .root = file->tree.document.root(),
                                        .tree = &file->tree},
                           out, errors);
    EXPECT_EQ(status.code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(errors.error_count(), 1U);
}

// A refusal of the plan stands at the device (item 3), not at the root.
TEST(CompileKeys, APlanRefusalStandsAtTheDevice) {
    SaysOk protocol;
    protocol.refuse_plans();
    const Compiled compiled = compile_with(protocol, tree("", "", PLAIN));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    // The device's map starts on line 6 of the fixture.
    EXPECT_NE(compiled.errors[0].find("drivers/modbus/c1.yaml:6:"),
              std::string::npos)
        << compiled.errors[0];
}

// --- Nothing compiled points into the file (item 5; meaningful under ASan)
// ----

// Every field the compile fills, as text: reading it all after the file is
// freed is what ASan checks.
void dump_point(std::ostringstream& out, const CompiledPoint& point) {
    const PointRules& rules = point.rules;
    out << " point " << point.name << ' ' << static_cast<int>(point.access)
        << ' ' << point.poll_group.value_or(99) << ' ' << point.nvm << ' '
        << point.dangerous << ' ' << point.write_limits.min_interval_ns << ' '
        << point.write_limits.max_per_day << ' '
        << static_cast<int>(rules.tag_type) << ' '
        << static_cast<int>(rules.raw_kind) << ' '
        << static_cast<int>(rules.raw_width) << ' ' << rules.has_tag << ' '
        << rules.invert << ' ' << rules.max_age_ns << ' '
        << (point.protocol != nullptr);
    for (const BitRule& bit : rules.bits) {
        out << " bit " << bit.name << ' ' << static_cast<int>(bit.bit) << ' '
            << bit.invert;
    }
}

void dump_device(std::ostringstream& out, const CompiledDevice& device) {
    const FailureRules& failure = device.failure;
    out << " device " << device.name << ' ' << device.enabled << ' '
        << device.unit << ' ' << failure.timeout_ns << ' '
        << failure.write_timeout_ns << ' ' << failure.write_timeout_per_value_ns
        << ' ' << static_cast<int>(failure.retries) << ' '
        << static_cast<int>(failure.busy_retries) << ' '
        << static_cast<int>(failure.demote_after) << ' ' << failure.backoff_ns
        << ' ' << failure.backoff_max_ns << ' ' << failure.startup_grace_ns
        << ' ' << device.pacing.min_request_interval_ns << ' '
        << device.pacing.min_write_interval_ns << ' ' << device.keepalive_ns
        << ' ' << device.refuse_on_mismatch << ' '
        << device.read_rules.max_values << ' ' << device.plan.requests.size()
        << ' ' << device.plan.by_group.size();
    for (const CompiledPoint& point : device.points) {
        dump_point(out, point);
    }
}

std::string dump(const CompiledConfig& config) {
    std::ostringstream out;
    for (const CompiledChannel& channel : config.channels) {
        const ConnectionRules& connection = channel.connection;
        out << "channel " << channel.name << ' ' << channel.enabled << ' '
            << static_cast<int>(channel.transport) << ' '
            << connection.reconnect_min_ns << ' ' << connection.reconnect_max_ns
            << ' ' << connection.lost_after_timeouts << ' '
            << connection.connect_timeout_ns << ' '
            << channel.max_pending_writes << ' '
            << channel.pacing.min_request_interval_ns << ' '
            << channel.pacing.min_write_interval_ns;
        for (const CompiledPollGroup& group : channel.poll_groups) {
            out << " group " << group.name << ' ' << group.period_ns << ' '
                << static_cast<int>(group.priority);
        }
        for (const CompiledDevice& device : channel.devices) {
            dump_device(out, device);
        }
    }
    for (const std::string& source : config.sources) {
        out << " source " << source;
    }
    return out.str();
}

// Written keys everywhere, and names longer than a short-string buffer, so
// that a view into the Document's text would point at freed memory.
std::string long_named_tree() {
    return tree(
        "poll_groups: { group_with_a_long_name: { period: 1s, priority: 2 } "
        "}, reconnect: { min: 2s, max: 1m }, min_request_interval: 5ms",
        "retries: 4, timeout: 300ms, keepalive: 10s",
        point_with("poll_group: group_with_a_long_name, max_age: 9s, bits: { "
                   "0: a_bit_with_a_long_name_too, 5: { name: "
                   "another_bit_with_a_long_name, invert: true } }") +
            ",\n{ name: a_point_with_a_rather_long_name_as_well, access: rw, "
            "storage: nvm, dangerous: true, poll_group: "
            "group_with_a_long_name, "
            "address: { table: holding, "
            "register: 9, type: int32 } }");
}

// The committee's S5: the parsed file, the Document and every text in it,
// is freed before any compiled field is read. The same file compiled and
// kept alive gives the reference.
TEST(CompileKeys, TheCompiledConfigOutlivesTheFile) {
    const Compiled kept = compile_yaml(long_named_tree());
    ASSERT_TRUE(kept.status.ok()) << joined(kept.errors);
    CompiledConfig freed;
    {
        std::optional<conf::ExpandedConfig> parsed =
            test::expanded_of(long_named_tree());
        if (!parsed) {
            FAIL();
        }
        // The one and only copy: moved out, then the optional emptied.
        auto file = std::make_unique<conf::ExpandedConfig>(std::move(*parsed));
        parsed.reset();
        const test::TestProtocol protocol;
        conf::Diagnostics errors;
        ASSERT_TRUE(compile_config(CompileSource{.file = file.get()}, protocol,
                                   freed, errors)
                        .ok());
        file.reset();  // the Document and every text in it are freed
    }
    const std::string text = dump(freed);
    EXPECT_EQ(text, dump(kept.config));
    for (const char* name :
         {"group_with_a_long_name", "a_bit_with_a_long_name_too",
          "another_bit_with_a_long_name",
          "a_point_with_a_rather_long_name_as_well"}) {
        EXPECT_NE(text.find(name), std::string::npos) << name;
    }
}

// --- The compile that owns its file (D-185, the memory of the check mode)
// ----

// The file handed over is freed before the devices are planned; the result
// is the same as the compile of a file the caller keeps.
TEST(CompileKeys, AnOwnedFileGivesTheSameCompile) {
    const Compiled kept = compile_yaml(long_named_tree());
    ASSERT_TRUE(kept.status.ok()) << joined(kept.errors);
    std::optional<conf::ExpandedConfig> parsed =
        test::expanded_of(long_named_tree());
    if (!parsed) {
        FAIL();
    }
    const test::TestProtocol protocol;
    CompiledConfig owned;
    conf::Diagnostics errors;
    const Status status = compile_config(
        std::make_unique<conf::ExpandedConfig>(std::move(*parsed)),
        CompileSource{.sources = {"cmd", "task1"}}, protocol, owned, errors);
    ASSERT_TRUE(status.ok()) << status.message();
    // The same, with the sources given.
    std::string want = dump(kept.config);
    want += " source cmd source task1";
    EXPECT_EQ(dump(owned), want);
}

// A refusal of the plan, decided after the file is freed, still stands at
// the device, with the place taken while the file was there.
TEST(CompileKeys, APlanRefusalOfAnOwnedFileStandsAtTheDevice) {
    SaysOk protocol;
    protocol.refuse_plans();
    std::optional<conf::ExpandedConfig> parsed =
        test::expanded_of(tree("", "", PLAIN));
    if (!parsed) {
        FAIL();
    }
    CompiledConfig out;
    conf::Diagnostics errors;
    const Status status = compile_config(
        std::make_unique<conf::ExpandedConfig>(std::move(*parsed)), {},
        protocol, out, errors);
    EXPECT_EQ(status.code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_TRUE(out.channels.empty());
    const std::vector<std::string> lines = test::lines_of(errors);
    ASSERT_EQ(lines.size(), 1U) << joined(lines);
    EXPECT_NE(lines[0].find("drivers/modbus/c1.yaml:6:"), std::string::npos)
        << lines[0];
    EXPECT_NE(lines[0].find("cannot be planned"), std::string::npos)
        << lines[0];
}

// The code of the one refusal a plan refused with `refusal` gives when the
// protocol names `code`, or the whole line if it has none.
std::string plan_refusal_line(StatusCode refusal, std::uint16_t code) {
    SaysOk protocol;
    protocol.refuse_plans(refusal);
    protocol.set_plan_refusal_code(code);
    CompiledConfig out;
    conf::Diagnostics errors;
    const std::optional<conf::ExpandedConfig> parsed =
        test::expanded_of(tree("", "", PLAIN));
    if (!parsed) {
        ADD_FAILURE() << "no fixture";
        return {};
    }
    EXPECT_FALSE(
        compile_config(CompileSource{.file = &*parsed}, protocol, out, errors)
            .ok());
    const std::vector<std::string> lines = test::lines_of(errors);
    if (lines.size() != 1U) {
        ADD_FAILURE() << joined(lines);
        return {};
    }
    const std::size_t found = lines[0].find("CF-");
    return found == std::string::npos ? lines[0] : lines[0].substr(found, 6);
}

// The code of a refused plan (DI 2.2, 17.1; #136 D-6, D-384): the
// protocol's own, 650 to 699, only for OUT_OF_RANGE (points it cannot read
// within the request limits); any other refusal, a protocol that names no
// code, and a code outside its range are CF-641.
TEST(CompileKeys, APlanRefusalCodeIsTheProtocolsOnlyForOutOfRange) {
    EXPECT_EQ(plan_refusal_line(StatusCode::OUT_OF_RANGE, 650), "CF-650");
    EXPECT_EQ(plan_refusal_line(StatusCode::OUT_OF_RANGE, 699), "CF-699");
    EXPECT_EQ(plan_refusal_line(StatusCode::INVALID_ARGUMENT, 650), "CF-641");
    EXPECT_EQ(plan_refusal_line(StatusCode::OUT_OF_RANGE,
                                FrameProtocol::DEFAULT_PLAN_REFUSAL_CODE),
              "CF-641");
    EXPECT_EQ(plan_refusal_line(StatusCode::OUT_OF_RANGE, 649), "CF-641");
    EXPECT_EQ(plan_refusal_line(StatusCode::OUT_OF_RANGE, 700), "CF-641");
    EXPECT_EQ(plan_refusal_line(StatusCode::OUT_OF_RANGE, 610), "CF-641");
}

// Every device is planned and each refusal is reported, not only the
// first (two devices, two refusals, each at its own device).
TEST(CompileKeys, EachPlanRefusalIsReported) {
    SaysOk protocol;
    protocol.refuse_plans();
    std::string yaml = tree("", "", PLAIN);
    yaml +=
        "      - name: d2\n"
        "        unit_id: 2\n"
        "        points:\n"
        "          - " +
        std::string(PLAIN) + "\n";
    const Compiled compiled = compile_with(protocol, yaml);
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 2U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("device d1 "), std::string::npos)
        << compiled.errors[0];
    EXPECT_NE(compiled.errors[1].find("device d2 "), std::string::npos)
        << compiled.errors[1];
}

TEST(CompileKeys, NoOwnedFileIsRefused) {
    const test::TestProtocol protocol;
    CompiledConfig out;
    conf::Diagnostics errors;
    EXPECT_EQ(compile_config(std::unique_ptr<conf::ExpandedConfig>(), {},
                             protocol, out, errors)
                  .code(),
              StatusCode::INVALID_ARGUMENT);
    // A file given twice, owned and in the settings, is refused too.
    std::optional<conf::ExpandedConfig> parsed =
        test::expanded_of(tree("", "", PLAIN));
    if (!parsed) {
        FAIL();
    }
    const conf::ExpandedConfig other = *parsed;
    const Status twice = compile_config(
        std::make_unique<conf::ExpandedConfig>(std::move(*parsed)),
        CompileSource{.file = &other}, protocol, out, errors);
    EXPECT_EQ(twice.code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_NE(twice.message().find("both owned and in the settings"),
              std::string::npos)
        << twice.message();
    EXPECT_TRUE(out.channels.empty());
}

// #299 (D-250): a protocol out of memory in `plan` or `configure`
// returns RESOURCE_EXHAUSTED (DI 2.2), and the compile ends with it: the
// file is not refused, no diagnostic stands at the device, and the
// process goes on. Without the catches the allocation's std::bad_alloc
// meets a noexcept function and the test process terminates.
TEST(CompileOutOfMemory, APlanOutOfMemoryEndsTheCompileAndRefusesNothing) {
    const TestProtocol protocol(
        false,
        AllocationFaults{
            .configure_unit = std::nullopt, .plan_unit = 1, .plan_left = {}});
    const Compiled compiled =
        compile_yaml(tree("", "", point_with("value_type: float64")), nullptr,
                     conf::MAX_HEALTH_PATTERN_WORK, {}, protocol);
    EXPECT_EQ(compiled.status.code(), StatusCode::RESOURCE_EXHAUSTED)
        << compiled.status.message();
    EXPECT_TRUE(compiled.errors.empty()) << joined(compiled.errors);
}

TEST(CompileOutOfMemory, AConfigureOutOfMemoryEndsTheCompileTheSameWay) {
    const TestProtocol protocol(
        false,
        AllocationFaults{
            .configure_unit = 1, .plan_unit = std::nullopt, .plan_left = {}});
    const Compiled compiled =
        compile_yaml(tree("", "", point_with("value_type: float64")), nullptr,
                     conf::MAX_HEALTH_PATTERN_WORK, {}, protocol);
    EXPECT_EQ(compiled.status.code(), StatusCode::RESOURCE_EXHAUSTED)
        << compiled.status.message();
    EXPECT_TRUE(compiled.errors.empty()) << joined(compiled.errors);
}

// The hook names one unit: the device of another unit compiles.
TEST(CompileOutOfMemory, TheHookOfAnotherUnitChangesNothing) {
    const TestProtocol protocol(
        false,
        AllocationFaults{.configure_unit = 2, .plan_unit = 2, .plan_left = {}});
    const Compiled compiled =
        compile_yaml(tree("", "", point_with("value_type: float64")), nullptr,
                     conf::MAX_HEALTH_PATTERN_WORK, {}, protocol);
    EXPECT_TRUE(compiled.status.ok()) << joined(compiled.errors);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
