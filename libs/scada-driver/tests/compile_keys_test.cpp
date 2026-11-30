// The compile step's framework keys (D-185): each range edge against the
// validator's own numbers (libscada-conf's schemas), the keys that are
// required, the keys written, the test protocol's binding and where each
// refusal stands. Fixtures are written as YAML (compile_fixture.h).

#include "compile_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/defaults.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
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
#include <string>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

namespace defaults = conf::defaults;
using test::compile_yaml;
using test::Compiled;
using test::joined;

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
    const std::vector<CompiledPoint>& points =
        compiled.config.channels.at(0).devices.at(0).points;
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
             "{ table: holding, register: 1, type: uint8 }"}) {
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
        (void)inner_.configure(config, out, errors);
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
                        : Status{StatusCode::INVALID_ARGUMENT, "no plan"};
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
    void refuse_plans() { planned_ = false; }

private:
    test::TestProtocol inner_;
    bool planned_ = true;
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

TEST(CompileKeys, TheCompiledConfigOutlivesTheFile) {
    CompiledConfig compiled;
    {
        std::optional<conf::ExpandedConfig> parsed = test::expanded_of(
            tree("poll_groups: { group_with_a_long_name: { period: 1s, "
                 "priority: 1 } }",
                 "",
                 point_with("poll_group: group_with_a_long_name, bits: { 0: "
                            "a_bit_with_a_long_name_too }")));
        if (!parsed) {
            FAIL();
        }
        auto file = std::make_unique<conf::ExpandedConfig>(std::move(*parsed));
        parsed.reset();
        const test::TestProtocol protocol;
        conf::Diagnostics errors;
        ASSERT_TRUE(compile_config(CompileSource{.file = file.get()}, protocol,
                                   compiled, errors)
                        .ok());
        file.reset();  // the Document and every text in it are freed
    }
    // Every name is read after the file is gone: a view into it would be
    // a use after free, which ASan reports.
    const CompiledChannel& channel = compiled.channels.at(0);
    EXPECT_EQ(std::string(channel.name), "c1");
    EXPECT_EQ(std::string(channel.poll_groups.at(0).name),
              "group_with_a_long_name");
    EXPECT_EQ(std::string(channel.devices.at(0).name), "d1");
    EXPECT_EQ(std::string(channel.devices.at(0).points.at(0).name), "p");
    EXPECT_EQ(
        std::string(channel.devices.at(0).points.at(0).rules.bits.at(0).name),
        "a_bit_with_a_long_name_too");
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
