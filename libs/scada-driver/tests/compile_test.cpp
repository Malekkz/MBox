// The compile step (D-185) on the expanded files that `scada-conf`'s own
// corpus pins (`libs/scada-conf/tests/corpus/*/expanded-files`), so that
// the driver compiles exactly what validation wrote; and each default
// against `scada/conf/defaults.h`.

#include "scada/driver/compile.h"

#include "compile_fixture.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/defaults.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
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
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

namespace defaults = conf::defaults;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the corpus's numbers

std::string corpus_file(const std::string& name) {
    const std::filesystem::path path(std::string(SCADA_CONF_CORPUS_DIR) + "/" +
                                     name + "/expanded-files/drv-modbus.json");
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    return input.gcount() == static_cast<std::streamsize>(text.size())
               ? text
               : std::string();
}

std::optional<conf::ExpandedConfig> load(const std::string& name) {
    const std::string text = corpus_file(name);
    Result<conf::ExpandedConfig> loaded =
        conf::load_expanded_config(text, "drv-modbus");
    if (!loaded.ok()) {
        ADD_FAILURE() << name << ": " << loaded.status().message();
        return std::nullopt;
    }
    return std::move(loaded).value();
}

std::string all_errors(conf::Diagnostics& errors) {
    conf::Report report;
    errors.move_into(report);
    std::ostringstream out;
    for (const conf::Diagnostic& error : report.errors) {
        out << conf::format(error) << "\n";
    }
    return out.str();
}

// One compiled field against its expected value, for the tables below.
struct Field {
    std::string name;
    std::int64_t got;
    std::int64_t want;
};

void expect_fields(const std::vector<Field>& fields) {
    for (const Field& field : fields) {
        EXPECT_EQ(field.got, field.want) << field.name;
    }
}

std::int64_t flag(bool value) {
    return value ? 1 : 0;
}

template <class E>
std::int64_t code(E value) {
    return static_cast<std::int64_t>(value);
}

// 4.6: a channel that gives none of its keys has the table's.
std::vector<Field> channel_defaults(const CompiledChannel& channel) {
    std::vector<Field> fields{
        {"enabled", flag(channel.enabled), flag(defaults::ENABLED)},
        {"poll groups", static_cast<std::int64_t>(channel.poll_groups.size()),
         static_cast<std::int64_t>(defaults::POLL_GROUPS.size())},
        {"reconnect.min", channel.connection.reconnect_min_ns,
         defaults::RECONNECT_MIN_NS},
        {"reconnect.max", channel.connection.reconnect_max_ns,
         defaults::RECONNECT_MAX_NS},
        {"lost_after_timeouts", channel.connection.lost_after_timeouts,
         defaults::LOST_AFTER_TIMEOUTS},
        {"connect_timeout", channel.connection.connect_timeout_ns,
         defaults::CONNECT_TIMEOUT_NS},
        {"max_pending_writes",
         static_cast<std::int64_t>(channel.max_pending_writes),
         defaults::MAX_PENDING_WRITES},
        {"min_request_interval", channel.pacing.min_request_interval_ns,
         defaults::MIN_REQUEST_INTERVAL_NS},
        {"min_write_interval", channel.pacing.min_write_interval_ns,
         defaults::MIN_WRITE_INTERVAL_NS},
    };
    const std::size_t groups =
        std::min(channel.poll_groups.size(), defaults::POLL_GROUPS.size());
    for (std::size_t index = 0; index < groups; ++index) {
        const CompiledPollGroup& group = channel.poll_groups[index];
        const defaults::PollGroup& want = defaults::POLL_GROUPS.at(index);
        fields.push_back(
            {"group " + group.name, group.period_ns, want.period_ns});
        fields.push_back(
            {"priority " + group.name, group.priority, want.priority});
        fields.push_back(
            {"name " + group.name, flag(group.name == want.name), 1});
    }
    return fields;
}

// 4.6: a device that gives none of its keys has the table's.
std::vector<Field> device_defaults(const CompiledDevice& device) {
    const FailureRules& failure = device.failure;
    return {
        {"enabled", flag(device.enabled), flag(defaults::ENABLED)},
        {"timeout", failure.timeout_ns, defaults::TIMEOUT_NS},
        // `write_timeout` is the device's `timeout` (4.6).
        {"write_timeout", failure.write_timeout_ns, defaults::TIMEOUT_NS},
        {"write_timeout_per_value", failure.write_timeout_per_value_ns,
         defaults::WRITE_TIMEOUT_PER_VALUE_NS},
        {"retries", failure.retries, defaults::RETRIES},
        {"busy_retries", failure.busy_retries, defaults::BUSY_RETRIES},
        {"demote_after", failure.demote_after, defaults::DEMOTE_AFTER},
        {"backoff", failure.backoff_ns, defaults::BACKOFF_NS},
        {"backoff_max", failure.backoff_max_ns, defaults::BACKOFF_MAX_NS},
        {"startup_grace", failure.startup_grace_ns, defaults::STARTUP_GRACE_NS},
        {"keepalive", device.keepalive_ns, 0},  // `off` (4.6)
        {"on_mismatch refuse", flag(device.refuse_on_mismatch), 1},
        // The protocol's limit: no limit of the framework's own.
        {"max_values_per_request", device.read_rules.max_values, 0},
    };
}

// The five points of template meter_a.
std::vector<Field> meter_points(const CompiledDevice& device) {
    if (device.points.size() != 5) {
        return {{"points", static_cast<std::int64_t>(device.points.size()), 5}};
    }
    const PointRules& voltage = device.points[0].rules;
    const PointRules& current = device.points[1].rules;
    return {
        {"voltage access", code(device.points[0].access), code(Access::RO)},
        // `normal` (4.7)
        {"voltage poll group", device.points[0].poll_group.value_or(99), 1},
        {"voltage max_age", voltage.max_age_ns,
         10 * defaults::SECOND},  // written
        {"voltage raw kind", code(voltage.raw_kind), code(RawKind::FLOAT)},
        {"voltage raw width", voltage.raw_width, 32},
        {"voltage tag type", code(voltage.tag_type),
         code(tag::TagType::FLOAT64)},  // derived
        {"voltage tag", flag(voltage.has_tag), 1},
        // 4.7: three periods of its poll group.
        {"current max_age", current.max_age_ns,
         defaults::MAX_AGE_PERIODS * defaults::POLL_GROUPS[1].period_ns},
        {"current raw kind", code(current.raw_kind), code(RawKind::SIGNED)},
        {"current raw width", current.raw_width, 16},
        {"current_exp tag", flag(device.points[2].rules.has_tag),
         0},  // tag: false
        {"energy raw width", device.points[3].rules.raw_width, 64},
        {"energy tag type", code(device.points[3].rules.tag_type),
         code(tag::TagType::UINT64)},  // `value_type: uint64`
        {"status tag type", code(device.points[4].rules.tag_type),
         code(tag::TagType::INT64)},  // a uint16, derived
        {"status writes a day",
         static_cast<std::int64_t>(device.points[4].write_limits.max_per_day),
         0},
    };
}

// Compiles `file` with the test protocol into `out`.
::testing::AssertionResult compiled_into(const conf::ExpandedConfig& file,
                                         CompiledConfig& out) {
    const test::TestProtocol protocol;
    conf::Diagnostics errors;
    const Status status =
        compile_config(CompileSource{.file = &file}, protocol, out, errors);
    if (!status.ok()) {
        return ::testing::AssertionFailure() << status.message() << "\n"
                                             << all_errors(errors);
    }
    return ::testing::AssertionSuccess();
}

// The power meter of the corpus (s3-valid-power-meter): one `tcp` channel
// with no poll groups, one device of template meter_a, five points.
TEST(Compile, ThePowerMeterWithItsDefaults) {
    const std::optional<conf::ExpandedConfig> file =
        load("s3-valid-power-meter");
    if (!file) {
        FAIL();
    }
    CompiledConfig compiled;
    ASSERT_TRUE(compiled_into(*file, compiled));
    ASSERT_EQ(compiled.channels.size(), 1U);
    const CompiledChannel& channel = compiled.channels.front();
    ASSERT_EQ(channel.devices.size(), 1U);
    const CompiledDevice& device = channel.devices.front();
    EXPECT_EQ(channel.name, "meters");
    EXPECT_EQ(device.name, "ps1.meter1");
    std::vector<Field> fields{
        {"transport", code(channel.transport), code(TransportKind::TCP)},
        {"unit", device.unit, 0},
        // Planned: one list per poll group, every point read.
        {"plan groups", static_cast<std::int64_t>(device.plan.by_group.size()),
         static_cast<std::int64_t>(channel.poll_groups.size())},
        {"planned", flag(device.plan.requests.empty()), 0},
    };
    for (const std::vector<Field>& more :
         {channel_defaults(channel), device_defaults(device),
          meter_points(device)}) {
        fields.insert(fields.end(), more.begin(), more.end());
    }
    expect_fields(fields);
}

// The corpus's enumerations (s5-valid-enums-from-file): point `state`
// names `meter_state`, which only the file's root `enums` holds (copied
// from enums.yaml); `mode` names `local_mode` of its device's own `enums`.
TEST(Compile, TheCorpusEnumerationsResolve) {
    const std::optional<conf::ExpandedConfig> file =
        load("s5-valid-enums-from-file");
    if (!file) {
        FAIL();
    }
    CompiledConfig compiled;
    ASSERT_TRUE(compiled_into(*file, compiled));
    const auto& points = compiled.channels.at(0).devices.at(0).points;
    ASSERT_GE(points.size(), 7U);
    EXPECT_EQ(points[5].name, "state");
    EXPECT_EQ(points[5].rules.enum_codes, (std::vector<std::int64_t>{0, 1, 3}));
    EXPECT_EQ(points[6].name, "mode");
    EXPECT_EQ(points[6].rules.enum_codes, (std::vector<std::int64_t>{0, 1}));
}

// Every Modbus expanded file the corpus pins compiles: what validation
// accepted, the driver accepts (D-185).
TEST(Compile, EveryPinnedModbusFileCompiles) {
    for (const char* name :
         {"s3-valid-power-meter", "s5-valid-contract-examples",
          "s5-valid-fail-safe-defaults", "s5-valid-enums-from-file",
          "s5-valid-process-settings"}) {
        const std::optional<conf::ExpandedConfig> file = load(name);
        if (!file) {
            ADD_FAILURE() << name;
            continue;
        }
        const test::TestProtocol protocol;
        CompiledConfig compiled;
        conf::Diagnostics errors;
        const Status status = compile_config(CompileSource{.file = &*file},
                                             protocol, compiled, errors);
        EXPECT_TRUE(status.ok()) << name << ": " << status.message() << "\n"
                                 << all_errors(errors);
        EXPECT_FALSE(compiled.channels.empty()) << name;
    }
}

// One entry of a map in the file's encoding: the key's token and the
// value's (`"nPi0:3.60 retries"`, `"iPvi0:3.68 7"`); the text of each is
// what follows its first space.
struct Added {
    std::string key;
    std::string value;
};

std::size_t text_bytes(const std::string& token) {
    const std::size_t space = token.find(' ');
    return space == std::string::npos ? 0 : token.size() - space - 1;
}

// The power meter's file with `added` entries in its device map (after
// `unit_id`), and the header's counts (nodes, text bytes, items, entries)
// raised to match.
std::optional<conf::ExpandedConfig> meter_with(
    const std::vector<Added>& added) {
    std::string text = corpus_file("s3-valid-power-meter");
    const std::string unit = R"("iPvi0:3.53 0",)";
    const std::size_t found = text.find(unit);
    const std::size_t counts_at = text.find(R"("counts":[")");
    if (found == std::string::npos || counts_at == std::string::npos) {
        ADD_FAILURE() << "the corpus file changed";
        return std::nullopt;
    }
    std::string extra;
    std::size_t bytes = 0;
    for (const Added& entry : added) {
        extra += "\"" + entry.key + "\",\"" + entry.value + "\",";
        bytes += text_bytes(entry.key) + text_bytes(entry.value);
    }
    text.insert(found + unit.size(), extra);
    // "counts":["145","693","16","64"]
    const std::size_t open = counts_at + std::string(R"("counts":[)").size();
    const std::size_t close = text.find(']', open);
    std::vector<std::size_t> counts;
    std::istringstream fields(text.substr(open, close - open));
    std::string field;
    while (std::getline(fields, field, ',')) {
        counts.push_back(std::stoul(field.substr(1, field.size() - 2)));
    }
    if (counts.size() != 4) {
        ADD_FAILURE() << "the counts changed";
        return std::nullopt;
    }
    counts[0] += 2 * added.size();
    counts[1] += bytes;
    counts[3] += added.size();
    std::string header;
    for (const std::size_t count : counts) {
        header +=
            (header.empty() ? "\"" : ",\"") + std::to_string(count) + "\"";
    }
    text.replace(open, close - open, header);
    Result<conf::ExpandedConfig> loaded =
        conf::load_expanded_config(text, "drv-modbus");
    if (!loaded.ok()) {
        ADD_FAILURE() << loaded.status().message();
        return std::nullopt;
    }
    return std::move(loaded).value();
}

// Keys written in the file win over the table, `write_timeout` included.
TEST(Compile, WrittenDeviceKeys) {
    const std::optional<conf::ExpandedConfig> file = meter_with({
        {.key = "nPi0:3.60 retries", .value = "iPvi0:3.68 7"},
        {.key = "nPi0:3.71 timeout", .value = "tPvi0:3.80 250ms"},
        {.key = "nPi0:3.90 keepalive", .value = "tPvi0:3.99 5s"},
        {.key = "nPi0:3.105 on_mismatch", .value = "sPvi0:3.117 warn"},
        {.key = "nPi0:3.125 max_values_per_request", .value = "iPvi0:3.150 20"},
    });
    if (!file) {
        FAIL();
    }
    CompiledConfig compiled;
    ASSERT_TRUE(compiled_into(*file, compiled));
    const CompiledDevice& device = compiled.channels.at(0).devices.at(0);
    expect_fields({
        {"retries", device.failure.retries, 7},
        {"timeout", device.failure.timeout_ns, 250 * defaults::MILLISECOND},
        {"write_timeout", device.failure.write_timeout_ns,
         250 * defaults::MILLISECOND},
        {"keepalive", device.keepalive_ns, 5 * defaults::SECOND},
        {"on_mismatch refuse", flag(device.refuse_on_mismatch), 0},
        {"max_values_per_request", device.read_rules.max_values, 20},
    });
}

// A value outside its range is refused at its place (conformance test
// 22), and nothing is compiled.
TEST(Compile, AValueOutOfRangeIsRefusedWhereItIs) {
    const std::optional<conf::ExpandedConfig> file =
        meter_with({{.key = "nPi0:3.60 retries", .value = "iPvi0:3.68 11"}});
    if (!file) {
        FAIL();
    }
    const test::TestProtocol protocol;
    CompiledConfig compiled;
    conf::Diagnostics errors;
    EXPECT_EQ(compile_config(CompileSource{.file = &*file}, protocol, compiled,
                             errors)
                  .code(),
              StatusCode::INVALID_ARGUMENT);
    EXPECT_TRUE(compiled.channels.empty());
    const std::string text = all_errors(errors);
    EXPECT_NE(text.find("drivers/modbus/meters.yaml:3:68: error CF-641"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("`retries`"), std::string::npos) << text;
}

// A protocol's refusal stands where validation places it (the committee
// on #233, item 3): at the device instance, with the template's line in a
// note. The power meter's first address names a table with the same
// number of bytes, so the header's counts still hold.
TEST(Compile, AProtocolRefusalStandsAtTheInstance) {
    std::string text = corpus_file("s3-valid-power-meter");
    const std::string table = R"("sPv6.23 holding")";
    const std::size_t found = text.find(table);
    ASSERT_NE(found, std::string::npos) << "the corpus file changed";
    text.replace(found, table.size(), R"("sPv6.23 holdinx")");
    Result<conf::ExpandedConfig> loaded =
        conf::load_expanded_config(text, "drv-modbus");
    ASSERT_TRUE(loaded.ok()) << loaded.status().message();
    const test::TestProtocol protocol;
    CompiledConfig compiled;
    conf::Diagnostics errors;
    EXPECT_FALSE(compile_config(CompileSource{.file = &loaded.value()},
                                protocol, compiled, errors)
                     .ok());
    const std::string lines = all_errors(errors);
    // The instance's `name` in the channel file, then the template's line.
    EXPECT_NE(lines.find("drivers/modbus/meters.yaml:3:"), std::string::npos)
        << lines;
    EXPECT_NE(lines.find("error CF-650"), std::string::npos) << lines;
    EXPECT_NE(lines.find("from template templates/meter_a.yaml:6:"),
              std::string::npos)
        << lines;
}

// The compile leaves `out` as it was when it refuses.
TEST(Compile, NoFileIsRefusedAndOutIsUntouched) {
    const test::TestProtocol protocol;
    CompiledConfig compiled;
    compiled.sources = {"cmd"};
    conf::Diagnostics errors;
    EXPECT_EQ(
        compile_config(CompileSource{}, protocol, compiled, errors).code(),
        StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(compiled.sources.size(), 1U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver

namespace scada::driver {
namespace {

// The test protocol, which declares channel `c1` not runnable in its
// `configure` (D-244).
class NotRunning final : public FrameProtocol {
public:
    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override {
        const Status configured = inner_.configure(config, out, errors);
        for (CompiledChannel& channel : out.channels) {
            if (channel.name == "c1") {
                channel.not_run = "not supported by this build";
            }
        }
        return configured;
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
        return inner_.plan(device, rules, out);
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

private:
    test::TestProtocol inner_;
};

// A channel the protocol declares not runnable in `configure` is compiled
// as a disabled one, with its reason kept for the driver's record (DI
// 11.3, D-244); its devices and points are compiled as any others.
TEST(Compile, AChannelTheProtocolCannotRunIsDisabledWithItsReason) {
    const std::optional<conf::ExpandedConfig> file = test::expanded_of(
        test::one_device("          - { name: p, address: { table: holding, "
                         "register: 1, type: uint16 } }\n"));
    if (!file) {
        FAIL() << "the fixture does not load";
    }
    const NotRunning protocol;
    CompiledConfig config;
    conf::Diagnostics errors;
    const Status compiled =
        compile_config(CompileSource{.file = &*file}, protocol, config, errors);
    ASSERT_TRUE(compiled.ok()) << compiled.message();
    ASSERT_EQ(config.channels.size(), 1U);
    const CompiledChannel& channel = config.channels.front();
    EXPECT_FALSE(channel.enabled);
    EXPECT_EQ(channel.not_run, "not supported by this build");
    ASSERT_EQ(channel.devices.size(), 1U);
    EXPECT_EQ(channel.devices.front().points.size(), 1U);
}

// A channel the file disables keeps no reason, even when the protocol
// gives one: the record of DI 11.3 is for a channel the file enables (the
// C++ review of PR 318).
TEST(Compile, AChannelTheFileDisablesKeepsNoReason) {
    std::string yaml = test::one_device(
        "          - { name: p, address: { table: holding, "
        "register: 1, type: uint16 } }\n");
    const std::string_view keys = "{ name: c1, type: tcp }";
    yaml.replace(yaml.find(keys), keys.size(),
                 "{ name: c1, type: tcp, enabled: false }");
    const std::optional<conf::ExpandedConfig> file = test::expanded_of(yaml);
    if (!file) {
        FAIL() << "the fixture does not load";
    }
    const NotRunning protocol;
    CompiledConfig config;
    conf::Diagnostics errors;
    ASSERT_TRUE(
        compile_config(CompileSource{.file = &*file}, protocol, config, errors)
            .ok());
    ASSERT_EQ(config.channels.size(), 1U);
    EXPECT_FALSE(config.channels.front().enabled);
    EXPECT_TRUE(config.channels.front().not_run.empty());
}

// The shape of the memory gate's converting tree (D-255): `latin1` strings
// whose quality comes from a register no request of theirs reaches are
// planned as chains holding STRING points (read first, in address order), and
// the device declares a decoded-text bound above its frame, so its channel has
// a decode text buffer and the device a chain text room.
TEST(Compile, ConvertingStringsWithAFarCompanionAreChainedWithABound) {
    const std::string quality =
        "quality_from: [ { point: h, bit: 0, map: { 1: bad } } ], ";
    const std::optional<conf::ExpandedConfig> file =
        test::expanded_of(test::one_device(
            "          - { name: s0, " + quality +
            "address: { table: holding, register: 0, type: string, length: 2, "
            "encoding: latin1 } }\n"
            "          - { name: s1, " +
            quality +
            "address: { table: holding, register: 1, type: string, length: 2, "
            "encoding: latin1 } }\n"
            "          - { name: h, address: { table: holding, register: 1000, "
            "type: uint16 } }\n"));
    if (!file) {
        FAIL() << "the fixture does not load";
    }
    const test::TestProtocol protocol;
    CompiledConfig config;
    conf::Diagnostics errors;
    const Status compiled =
        compile_config(CompileSource{.file = &*file}, protocol, config, errors);
    ASSERT_TRUE(compiled.ok()) << compiled.message();
    ASSERT_EQ(config.channels.size(), 1U);
    const CompiledDevice& device = config.channels.front().devices.at(0);
    const DeviceCaps caps = protocol.device_caps(device);
    EXPECT_GT(decoded_text_bound(caps), caps.max_frame_bytes);
    const bool chained_string =
        std::ranges::any_of(device.plan.requests, [&](const Request& request) {
            return request.chained &&
                   std::ranges::any_of(
                       request.points, [&](std::uint32_t point) {
                           return device.points.at(point).rules.raw_kind ==
                                  RawKind::STRING;
                       });
        });
    EXPECT_TRUE(chained_string);
}

// The test protocol declares none: an enabled channel stays enabled.
TEST(Compile, AChannelTheProtocolRunsKeepsItsEnabled) {
    const std::optional<conf::ExpandedConfig> file = test::expanded_of(
        test::one_device("          - { name: p, address: { table: holding, "
                         "register: 1, type: uint16 } }\n"));
    if (!file) {
        FAIL() << "the fixture does not load";
    }
    const test::TestProtocol protocol;
    CompiledConfig config;
    conf::Diagnostics errors;
    ASSERT_TRUE(
        compile_config(CompileSource{.file = &*file}, protocol, config, errors)
            .ok());
    ASSERT_EQ(config.channels.size(), 1U);
    EXPECT_TRUE(config.channels.front().enabled);
    EXPECT_TRUE(config.channels.front().not_run.empty());
}

}  // namespace
}  // namespace scada::driver
