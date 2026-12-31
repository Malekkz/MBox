// Unit tests of the Modbus protocol's `configure` and `plan` (configuration
// schemas contract annex A.1 to A.4 and A.6; driver interface contract 2.2,
// 6.3; D-242), through the framework's compile step.

#include "compile_fixture.h"
#include "modbus_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/plan.h"
#include "scada/driver/raw_value.h"
#include "scada/drv_modbus/binding.h"
#include "scada/drv_modbus/protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the addresses, widths and counts are the test data, each beside the rule it checks
namespace scada::drv_modbus::test {
namespace {

using driver::RawKind;
using driver::TransportKind;
using driver::test::joined;

std::string point(std::string_view name, std::string_view address) {
    return "        - { name: " + std::string(name) + ", address: { " +
           std::string(address) + " } }\n";
}

TEST(Configure, ATcpChannelHasItsHostAndThePortByDefault) {
    const Compiled compiled =
        compile_ok(one_device(point("p", "table: holding, register: 1")));
    ASSERT_FALSE(compiled.config.channels.empty());
    const driver::CompiledChannel& channel = compiled.config.channels.front();
    EXPECT_EQ(channel.transport, TransportKind::TCP);
    const auto& keys = driver::protocol_data<ModbusChannel>(*channel.protocol);
    EXPECT_EQ(keys.type, ChannelType::TCP);
    EXPECT_EQ(keys.host, "192.0.2.1");
    EXPECT_EQ(keys.port, 502);
}

TEST(Configure, ARtuOverTcpChannelHasItsPort) {
    const Compiled compiled = compile_ok(
        one_device(point("p", "table: holding, register: 1"), {},
                   "type: rtu_over_tcp, host: '2001:db8::1', port: 4001"));
    ASSERT_FALSE(compiled.config.channels.empty());
    const driver::CompiledChannel& channel = compiled.config.channels.front();
    EXPECT_EQ(channel.transport, TransportKind::RTU_OVER_TCP);
    const auto& keys = driver::protocol_data<ModbusChannel>(*channel.protocol);
    EXPECT_EQ(keys.host, "2001:db8::1");
    EXPECT_EQ(keys.port, 4001);
}

TEST(Configure, ARtuChannelHasItsPortAndCharacterFormat) {
    const Compiled compiled = compile_ok(one_device(
        point("p", "table: holding, register: 1"), {},
        "type: rtu, device: /dev/serial/by-id/x, baud: 9600, parity: none, "
        "stop_bits: 2, turnaround: 5ms"));
    ASSERT_FALSE(compiled.config.channels.empty());
    const driver::CompiledChannel& channel = compiled.config.channels.front();
    EXPECT_EQ(channel.transport, TransportKind::SERIAL);
    EXPECT_EQ(channel.line.bit_rate, 9600U);
    EXPECT_EQ(channel.line.bits_per_char, 11U);  // 1 + 8 + 0 + 2
    EXPECT_EQ(channel.line.turnaround_ns, 5'000'000);
    const auto& keys = driver::protocol_data<ModbusChannel>(*channel.protocol);
    EXPECT_EQ(keys.device, "/dev/serial/by-id/x");
    EXPECT_EQ(keys.parity, LineParity::NONE);
}

// Every framing runs (#106, slice r-3c): no channel is disabled with a
// protocol's reason (D-244), an `rtu` one included.
TEST(Configure, EveryChannelTypeRuns) {
    for (const std::string_view keys :
         {"type: tcp, host: 192.0.2.1",
          "type: rtu_over_tcp, host: 192.0.2.7, port: 4001",
          "type: rtu, device: /dev/serial/by-id/x"}) {
        const Compiled runs = compile_ok(
            one_device(point("p", "table: holding, register: 1"), {}, keys));
        ASSERT_FALSE(runs.config.channels.empty()) << keys;
        EXPECT_TRUE(runs.config.channels.front().enabled) << keys;
        EXPECT_TRUE(runs.config.channels.front().not_run.empty()) << keys;
    }
}

// #136 c17.1, D-381: only the standard terminal rates, as the schema lists
// them; the transport sets no other. A rate within 300 to 4,000,000 that
// is not one is refused by the compile too, so check mode agrees with
// validation.
TEST(Configure, ARtuBaudIsAStandardTerminalRate) {
    for (const std::string_view baud : {"1800", "4000000", "300"}) {
        const Compiled runs = compile_ok(one_device(
            point("p", "table: holding, register: 1"), {},
            "type: rtu, device: /dev/ttyS0, baud: " + std::string(baud)));
        ASSERT_FALSE(runs.config.channels.empty()) << baud;
    }
    const Compiled refused = compile_modbus(
        one_device(point("p", "table: holding, register: 1"), {},
                   "type: rtu, device: /dev/ttyS0, baud: 250000"));
    EXPECT_FALSE(refused.status.ok());
    EXPECT_TRUE(
        has_error(refused, "CF-641",
                  "baud 250000 is not a standard terminal rate (CS A.1)"))
        << joined(refused.errors);
}

// The rates modbus.schema.json lists for `baud`; empty when the file or
// the list cannot be read.
std::set<std::uint32_t> schema_baud_rates() {
    // Read by its size: an istreambuf_iterator gives GCC 13 a false
    // -Wnull-dereference at -O2 (as in corpus_test.cpp).
    const std::filesystem::path path =
        std::filesystem::path(SCADA_CONF_SCHEMAS_DIR) / "modbus.schema.json";
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    std::string text(error ? 0 : static_cast<std::size_t>(size), '\0');
    std::ifstream file(path, std::ios::binary);
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (file.gcount() != static_cast<std::streamsize>(text.size())) {
        return {};
    }
    const std::size_t key = text.find("\"baud\":");
    const std::size_t open = text.find("\"enum\": [", key);
    const std::size_t close = text.find(']', open);
    std::set<std::uint32_t> listed;
    if (key == std::string::npos || open == std::string::npos ||
        close == std::string::npos) {
        return listed;
    }
    constexpr std::size_t PREFIX = std::string_view("\"enum\": [").size();
    std::istringstream items(text.substr(open + PREFIX, close - open - PREFIX));
    for (std::string item; std::getline(items, item, ',');) {
        listed.insert(static_cast<std::uint32_t>(std::stoul(item)));
    }
    return listed;
}

// Whether `listed` holds exactly the rates in CS A.1's range of `baud`,
// 300 to 4,000,000, that the transport sets.
::testing::AssertionResult the_transports_rates(
    const std::set<std::uint32_t>& listed) {
    constexpr std::uint32_t LOWEST = 300;
    constexpr std::uint32_t HIGHEST = 4'000'000;
    for (std::uint32_t baud = LOWEST; baud <= HIGHEST; ++baud) {
        if (driver::is_standard_baud(baud) != listed.contains(baud)) {
            return ::testing::AssertionFailure()
                   << baud
                   << (listed.contains(baud) ? " is listed but not set"
                                             : " is set but not listed");
        }
    }
    return ::testing::AssertionSuccess();
}

// The rates of modbus.schema.json's `baud` are exactly those the transport
// sets (`is_standard_baud`), on the architecture the test runs on: a C
// library without one of them fails here, not at a site (D-381).
TEST(Configure, TheSchemasBaudRatesAreTheTransports) {
    const std::set<std::uint32_t> listed = schema_baud_rates();
    ASSERT_EQ(listed.size(), 24U);
    EXPECT_TRUE(the_transports_rates(listed));
}

TEST(Configure, ARtuChannelDefaultsTo19200EvenParity) {
    const Compiled compiled =
        compile_ok(one_device(point("p", "table: holding, register: 1"), {},
                              "type: rtu, device: /dev/ttyS0"));
    ASSERT_FALSE(compiled.config.channels.empty());
    const driver::CompiledChannel& channel = compiled.config.channels.front();
    EXPECT_EQ(channel.line.bit_rate, 19'200U);
    EXPECT_EQ(channel.line.bits_per_char, 11U);  // 1 + 8 + 1 + 1
}

TEST(Configure, ARtuUnitIdOutsideOneTo247IsRefused) {
    std::string yaml = one_device(point("p", "table: holding, register: 1"), {},
                                  "type: rtu, device: /dev/ttyS0");
    yaml.replace(yaml.find("unit_id: 1"), 10, "unit_id: 0");
    const Compiled compiled = compile_modbus(yaml);
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-641", "unit_id: 0 is not allowed"))
        << joined(compiled.errors);
}

// The tree of one `rtu` device of unit 1 with a point, or a read range,
// naming unit `unit`.
std::string rtu_point_of_unit(unsigned unit, std::string_view channel_keys) {
    return one_device(point("p", "unit_id: " + std::to_string(unit) +
                                     ", table: holding, register: 1"),
                      {}, channel_keys);
}

std::string rtu_range_of_unit(unsigned unit, std::string_view channel_keys) {
    return one_device(point("p", "table: holding, register: 1"),
                      "        read: { ranges: [ { kind: atomic, table: "
                      "holding, unit_id: " +
                          std::to_string(unit) + ", first: 1, last: 2 } ] }\n",
                      channel_keys);
}

// The tree of one device of unit `unit` with a point of the device's unit.
std::string device_of_unit(unsigned unit, std::string_view channel_keys) {
    std::string yaml =
        one_device(point("p", "table: holding, register: 1"), {}, channel_keys);
    yaml.replace(yaml.find("unit_id: 1"), 10,
                 "unit_id: " + std::to_string(unit));
    return yaml;
}

// True when `yaml` is refused with CF-641 for `unit_id: UNIT`.
::testing::AssertionResult refused_for_unit(const std::string& yaml,
                                            unsigned unit) {
    const Compiled compiled = compile_modbus(yaml);
    if (compiled.status.ok() ||
        !has_error(compiled, "CF-641",
                   "unit_id: " + std::to_string(unit) + " is not allowed")) {
        return ::testing::AssertionFailure()
               << "unit " << unit << ": " << joined(compiled.errors);
    }
    return ::testing::AssertionSuccess();
}

// A point's and a read range's unit id follow the device's range (CS A.1):
// 1 to 247 on a serial line, where 0 is a broadcast; refused at
// configuration, not left for the encoder to fail at run time.
TEST(Configure, ARtuPointOrRangeUnitIdOutsideOneTo247IsRefused) {
    constexpr std::string_view RTU = "type: rtu, device: /dev/ttyS0";
    for (unsigned unit = 248; unit <= 255; ++unit) {
        EXPECT_TRUE(refused_for_unit(rtu_point_of_unit(unit, RTU), unit));
        EXPECT_TRUE(refused_for_unit(rtu_range_of_unit(unit, RTU), unit));
    }
    EXPECT_TRUE(refused_for_unit(rtu_point_of_unit(0, RTU), 0));
    EXPECT_TRUE(refused_for_unit(rtu_range_of_unit(0, RTU), 0));
}

TEST(Configure, ARtuPointOrRangeMayNameUnit247) {
    constexpr std::string_view RTU = "type: rtu, device: /dev/ttyS0";
    const Compiled edge = compile_ok(rtu_point_of_unit(247, RTU));
    const driver::CompiledDevice* device = first_device(edge);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).unit_id, 247);
    EXPECT_TRUE(compile_modbus(rtu_range_of_unit(247, RTU)).status.ok());
}

// On `rtu_over_tcp` too (CS A.1, 0.24; the owner's ruling of 2026-12-14,
// #106 (a)): the frames reach a serial bus behind the gateway.
constexpr std::string_view GATEWAY =
    "type: rtu_over_tcp, host: 192.0.2.7, port: 4001";

TEST(Configure, ARtuOverTcpUnitIdOutsideOneTo247IsRefused) {
    for (const unsigned unit : {0U, 248U, 255U}) {
        EXPECT_TRUE(refused_for_unit(rtu_point_of_unit(unit, GATEWAY), unit));
        EXPECT_TRUE(refused_for_unit(rtu_range_of_unit(unit, GATEWAY), unit));
    }
    EXPECT_TRUE(compile_modbus(rtu_point_of_unit(247, GATEWAY)).status.ok());
    EXPECT_TRUE(compile_modbus(rtu_range_of_unit(247, GATEWAY)).status.ok());
}

TEST(Configure, ARtuOverTcpDeviceUnitIdOutsideOneTo247IsRefused) {
    for (const unsigned unit : {0U, 248U, 255U}) {
        EXPECT_TRUE(refused_for_unit(device_of_unit(unit, GATEWAY), unit));
    }
    const Compiled edge = compile_ok(device_of_unit(247, GATEWAY));
    const driver::CompiledDevice* device = first_device(edge);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(device->unit, 247U);
}

TEST(Configure, UnitZeroIsAnOrdinaryUnitOnTcp) {
    std::string yaml = one_device(point("p", "table: holding, register: 1"));
    yaml.replace(yaml.find("unit_id: 1"), 10, "unit_id: 0");
    const Compiled compiled = compile_ok(yaml);
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).unit_id, 0);
    EXPECT_EQ(device->unit, 0U);
}

// A Modbus TCP gateway may answer for itself on unit 255 (CS A.1); the
// 1-to-247 limit is only for frames that reach a serial bus.
TEST(Configure, Unit255IsAllowedOnTcp) {
    const Compiled compiled =
        compile_ok(device_of_unit(255, "type: tcp, host: 192.0.2.1"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(device->unit, 255U);
}

TEST(Configure, AddressBaseOneMakesRegisterOneAddressZero) {
    const Compiled compiled = compile_ok(one_device(
        point("p", "table: input, register: 1"), "        address_base: 1\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).address, 0);
    EXPECT_EQ(point_of(*device, 0).table, Table::INPUT);
}

TEST(Configure, RegisterZeroWithBaseOneIsRefused) {
    const Compiled compiled = compile_modbus(one_device(
        point("p", "table: input, register: 0"), "        address_base: 1\n"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-641", "register: 0 is not allowed"))
        << joined(compiled.errors);
}

TEST(Configure, EachRawTypeHasItsKindWidthAndRegisters) {
    struct Case {
        std::string type;
        RawKind kind;
        unsigned width;
        unsigned registers;
    };
    const std::vector<Case> cases{
        {"bool", RawKind::BOOL, 16, 1},
        {"int16", RawKind::SIGNED, 16, 1},
        {"uint16", RawKind::UNSIGNED, 16, 1},
        {"int32", RawKind::SIGNED, 32, 2},
        {"uint32", RawKind::UNSIGNED, 32, 2},
        {"int64", RawKind::SIGNED, 64, 4},
        {"uint64", RawKind::UNSIGNED, 64, 4},
        {"float32", RawKind::FLOAT, 32, 2},
        {"float64", RawKind::FLOAT, 64, 4},
    };
    std::string points;
    for (std::size_t index = 0; index < cases.size(); ++index) {
        points +=
            point("p" + std::to_string(index),
                  "table: holding, register: " + std::to_string(10 * index) +
                      ", type: " + cases[index].type);
    }
    const Compiled compiled = compile_ok(one_device(points));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    for (std::size_t index = 0; index < cases.size(); ++index) {
        EXPECT_EQ(device->points[index].rules.raw_kind, cases[index].kind)
            << cases[index].type;
        EXPECT_EQ(device->points[index].rules.raw_width, cases[index].width)
            << cases[index].type;
        EXPECT_EQ(point_of(*device, index).count, cases[index].registers)
            << cases[index].type;
    }
}

void expect_single_bit(const driver::CompiledDevice& device,
                       std::size_t index) {
    EXPECT_EQ(device.points.at(index).rules.raw_kind, RawKind::BOOL);
    EXPECT_EQ(device.points.at(index).rules.raw_width, 1U);
    EXPECT_EQ(point_of(device, index).count, 1U);
}

TEST(Configure, ARegisterWithoutTypeIsUint16AndACoilIsBool) {
    const Compiled compiled =
        compile_ok(one_device(point("r", "table: holding, register: 1") +
                              point("c", "table: coil, register: 1") +
                              point("d", "table: discrete, register: 1")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(device->points[0].rules.raw_kind, RawKind::UNSIGNED);
    EXPECT_EQ(device->points[0].rules.raw_width, 16U);
    expect_single_bit(*device, 1);
    expect_single_bit(*device, 2);
}

TEST(Configure, OrdersAndUnitIdOfAnAddress) {
    const Compiled compiled = compile_ok(one_device(
        point("p",
              "table: holding, register: 1, type: float32, word_order: little, "
              "byte_order: little, unit_id: 7")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    const ModbusPoint& binding = point_of(*device, 0);
    EXPECT_EQ(binding.word_order, Order::LITTLE);
    EXPECT_EQ(binding.byte_order, Order::LITTLE);
    EXPECT_EQ(binding.unit_id, 7);
}

TEST(Configure, AnEightBitValueNeedsItsByte) {
    Compiled compiled = compile_ok(one_device(
        point("p", "table: holding, register: 1, type: int8, byte: low")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).byte, Byte::LOW);
    EXPECT_EQ(device->points[0].rules.raw_width, 8U);
    compiled = compile_modbus(
        one_device(point("p", "table: holding, register: 1, type: uint8")));
    EXPECT_TRUE(has_error(compiled, "CF-642", "byte is missing"))
        << joined(compiled.errors);
    compiled = compile_modbus(one_device(
        point("p", "table: holding, register: 1, type: uint16, byte: high")));
    EXPECT_TRUE(has_error(compiled, "CF-641", "byte: high is not allowed"))
        << joined(compiled.errors);
}

TEST(Configure, ABitIsNumberedByTheDevicesBitOrder) {
    Compiled compiled =
        compile_ok(one_device(point("p", "table: holding, register: 1, bit: 3"),
                              "        bit_order: lsb0\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).bit, 3);
    EXPECT_EQ(device->points[0].rules.raw_kind, RawKind::BOOL);
    EXPECT_EQ(device->points[0].rules.raw_width, 1U);
    compiled =
        compile_ok(one_device(point("p", "table: holding, register: 1, bit: 3"),
                              "        bit_order: msb0\n"));
    device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).bit, 12);
}

TEST(Configure, ABitWithoutABitOrderIsRefused) {
    const Compiled compiled = compile_modbus(
        one_device(point("p", "table: holding, register: 1, bit: 3")));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-642", "bit_order is missing"))
        << joined(compiled.errors);
}

TEST(Configure, AFieldIsItsBitsWithTheirWidth) {
    Compiled compiled = compile_ok(one_device(
        point("p", "table: holding, register: 1, type: int32, field: [0, 23]"),
        "        bit_order: lsb0\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).field_lo, 0);
    EXPECT_EQ(point_of(*device, 0).field_hi, 23);
    EXPECT_EQ(point_of(*device, 0).count, 2);
    EXPECT_EQ(device->points[0].rules.raw_kind, RawKind::SIGNED);
    EXPECT_EQ(device->points[0].rules.raw_width, 24U);
    compiled = compile_ok(
        one_device(point("p", "table: holding, register: 1, field: [4, 7]"),
                   "        bit_order: msb0\n"));
    device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).field_lo, 8);
    EXPECT_EQ(point_of(*device, 0).field_hi, 11);
}

TEST(Configure, BitsOfAPointFollowTheBitOrder) {
    const Compiled compiled = compile_ok(one_device(
        "        - { name: w, address: { table: holding, register: 1 }, "
        "tag: false, bits: { 0: { name: b0 }, 15: { name: b15 } } }\n",
        "        bit_order: msb0\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    ASSERT_EQ(device->points[0].rules.bits.size(), 2U);
    EXPECT_EQ(device->points[0].rules.bits[0].bit, 15);
    EXPECT_EQ(device->points[0].rules.bits[1].bit, 0);
}

TEST(Configure, AReadFunctionTheDeviceLacksIsCF651) {
    const Compiled compiled = compile_modbus(one_device(
        point("p", "table: holding, register: 1"), "        functions: [4]\n"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-651", "point p needs function 3"))
        << joined(compiled.errors);
}

TEST(Configure, InputAsHoldingLetsFunction3ReadTheInputTable) {
    const Compiled compiled =
        compile_ok(one_device(point("p", "table: input, register: 1"),
                              "        functions: [3]\n"
                              "        read: { input_as_holding: true }\n"));
}

TEST(Configure, AValueThatOneRequestCannotHoldIsCF650) {
    const Compiled compiled = compile_modbus(
        one_device(point("p", "table: holding, register: 1, type: uint64"),
                   "        read: { max_registers: 2 }\n"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-650",
                          "range holding 1 to 4 of unit 1 cannot be read in "
                          "one request"))
        << joined(compiled.errors);
}

TEST(Configure, AnAtomicRangeLargerThanARequestIsCF650) {
    const Compiled compiled = compile_modbus(one_device(
        point("p", "table: holding, register: 1"),
        "        read: { max_registers: 10, ranges: [ { kind: atomic, table: "
        "holding, first: 0, last: 10 } ] }\n"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-650", "range holding 0 to 10"))
        << joined(compiled.errors);
}

TEST(Configure, AnIdentityCheckInASideEffectRangeIsCF653) {
    const Compiled compiled = compile_modbus(one_device(
        point("p", "table: holding, register: 1"),
        "        read: { ranges: [ { kind: side_effect, table: holding, "
        "first: 100, last: 101 } ] }\n"
        "        identify: [ { address: { table: holding, register: 101 }, "
        "equals: 7 } ]\n"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-653",
                          "range holding 100 to 101 of unit 1 cannot be read "
                          "by an identity check"))
        << joined(compiled.errors);
}

// Each table's limits: `bits` for coils and discrete inputs (never a gap),
// `registers` and `gap` for the others.
void expect_spaces(const driver::ReadRules& rules, std::uint64_t bits,
                   std::uint64_t registers, std::uint64_t gap) {
    ASSERT_EQ(rules.spaces.size(), 4U);
    for (const driver::SpaceLimits& space : rules.spaces) {
        const bool bit = bit_table(static_cast<Table>(space.space));
        EXPECT_EQ(space.max_units, bit ? bits : registers) << space.space;
        EXPECT_EQ(space.max_gap, bit ? 0U : gap) << space.space;
    }
}

void expect_range(const driver::ReadRange& got, const driver::ReadRange& want) {
    EXPECT_EQ(got.kind, want.kind);
    EXPECT_EQ(got.space, want.space);
    EXPECT_EQ(got.unit_id, want.unit_id);
    EXPECT_EQ(got.first, want.first);
    EXPECT_EQ(got.last, want.last);
}

TEST(Configure, TheReadRulesGiveEachTableItsLimits) {
    const Compiled compiled = compile_ok(one_device(
        point("p", "table: holding, register: 1"),
        "        read: { max_registers: 60, max_bits: 800, max_gap: 4, "
        "gap_policy: reads_zero, ranges: [ { kind: no_read, table: input, "
        "first: 5, last: 9, unit_id: 3 } ] }\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    expect_spaces(device->read_rules, 800, 60, 4);
    ASSERT_EQ(device->read_rules.ranges.size(), 1U);
    expect_range(
        device->read_rules.ranges[0],
        driver::ReadRange{.kind = driver::ReadRange::Kind::NO_READ,
                          .space = static_cast<std::uint32_t>(Table::INPUT),
                          .unit_id = 3,
                          .first = 5,
                          .last = 9});
}

TEST(Configure, NoGapIsBridgedWhenGapsAreIllegal) {
    const Compiled compiled =
        compile_ok(one_device(point("p", "table: holding, register: 1"),
                              "        read: { max_gap: 0 }\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    for (const driver::SpaceLimits& space : device->read_rules.spaces) {
        EXPECT_EQ(space.max_gap, 0U);
    }
}

// An address's own `device_time` (CS A.2) is the framework's (D-245): the
// Modbus protocol binds the address around it, and the rule merged over the
// device's reaches the point.
TEST(Configure, AnAddressDeviceTimeReachesThePointMergedOverTheDevices) {
    const Compiled compiled = compile_ok(one_device(
        point("t",
              "table: input, register: 40, type: epoch, width: 32, "
              "resolution: 1s, device_time: { trust: synced }") +
            point("u",
                  "table: input, register: 50, type: epoch, width: 32, "
                  "resolution: 1s"),
        "        device_time: { zone: utc, trust: unknown }\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_TRUE(device->points[0].rules.device_time.synced);
    EXPECT_FALSE(device->points[0].rules.device_time.local);
    EXPECT_FALSE(device->points[1].rules.device_time.synced);
    EXPECT_EQ(point_of(*device, 0).address, 40);
}

TEST(Configure, AShapeThatCannotBeWrittenWholeSaysSo) {
    const Compiled compiled = compile_ok(one_device(
        point("whole", "table: holding, register: 1") +
            point("bit", "table: holding, register: 2, bit: 1") +
            point("field", "table: holding, register: 3, field: [0, 3]") +
            point("coil", "table: coil, register: 1") +
            point("input", "table: input, register: 1"),
        "        bit_order: lsb0\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    const ModbusProtocol protocol;
    const std::vector<bool> writable{true, false, false, true, false};
    for (std::size_t index = 0; index < writable.size(); ++index) {
        EXPECT_EQ(protocol.point_caps(device->points[index]).writable_shape,
                  writable[index])
            << device->points[index].name;
    }
}

// --- Plan ----------------------------------------------------------------

// The planned requests of the default poll group (`normal`) by table.
std::vector<driver::Request> planned_in(const driver::CompiledDevice& device,
                                        Table table) {
    std::vector<driver::Request> found;
    for (const std::uint32_t index : device.plan.by_group.at(1)) {
        const driver::Request& request = device.plan.requests.at(index);
        if (request.space == static_cast<std::uint32_t>(table)) {
            found.push_back(request);
        }
    }
    return found;
}

TEST(Plan, AdjacentRegistersAreOneRequestAndTablesAreNeverMerged) {
    const Compiled compiled = compile_ok(
        one_device(point("a", "table: holding, register: 10") +
                   point("b", "table: holding, register: 11, type: uint32") +
                   point("c", "table: input, register: 13") +
                   point("d", "table: coil, register: 10") +
                   point("e", "table: coil, register: 11")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(device->plan.by_group.at(1).size(), 3U);
    const std::vector<driver::Request> holding =
        planned_in(*device, Table::HOLDING);
    ASSERT_EQ(holding.size(), 1U);
    EXPECT_EQ(holding[0].first, 10U);
    EXPECT_EQ(holding[0].count, 3U);
    EXPECT_EQ(holding[0].points, (std::vector<std::uint32_t>{0, 1}));
    EXPECT_EQ(planned_in(*device, Table::INPUT).size(), 1U);
    const std::vector<driver::Request> coils = planned_in(*device, Table::COIL);
    ASSERT_EQ(coils.size(), 1U);
    EXPECT_EQ(coils[0].count, 2U);
}

TEST(Plan, AnotherUnitIdOfAPointIsARequestOfItsOwn) {
    const Compiled compiled = compile_ok(
        one_device(point("a", "table: holding, register: 10") +
                   point("b", "table: holding, register: 11, unit_id: 2")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    ASSERT_EQ(device->plan.by_group.at(1).size(), 2U);  // normal, the default
    std::vector<std::uint32_t> units;
    for (const std::uint32_t index : device->plan.by_group.at(1)) {
        units.push_back(device->plan.requests.at(index).unit_id);
    }
    std::sort(units.begin(), units.end());
    EXPECT_EQ(units, (std::vector<std::uint32_t>{1, 2}));
}

TEST(Plan, AGapIsNotBridgedUnlessTheDeviceAnswersIt) {
    const std::string points = point("a", "table: holding, register: 10") +
                               point("b", "table: holding, register: 13");
    Compiled compiled = compile_ok(one_device(points));
    EXPECT_EQ(first_device(compiled)->plan.by_group.at(1).size(), 2U);
    compiled = compile_ok(one_device(
        points, "        read: { max_gap: 2, gap_policy: reads_zero }\n"));
    EXPECT_EQ(first_device(compiled)->plan.by_group.at(1).size(), 1U);
}

// --- CW-609: a device no request can probe without a side effect ----------

// The warnings of compiling `yaml` with the Modbus protocol, each as
// `conf::format` writes it; the compile must accept the file.
std::vector<std::string> warnings_of(std::string_view yaml) {
    const std::optional<conf::ExpandedConfig> file =
        driver::test::expanded_of(yaml);
    if (!file) {
        ADD_FAILURE() << "no fixture";
        return {};
    }
    const ModbusProtocol protocol;
    conf::Diagnostics diagnostics;
    driver::CompiledConfig config;
    const Status status = driver::compile_config(
        driver::CompileSource{.file = &*file}, protocol, config, diagnostics);
    conf::Report report;
    diagnostics.move_into(report);
    EXPECT_TRUE(status.ok()) << status.message();
    std::vector<std::string> out;
    out.reserve(report.warnings.size());
    for (const conf::Diagnostic& warning : report.warnings) {
        out.push_back(conf::format(warning));
    }
    return out;
}

bool has_no_probe_warning(const std::vector<std::string>& warnings) {
    return std::ranges::any_of(warnings, [](const std::string& warning) {
        return warning.find("CW-609") != std::string::npos;
    });
}

TEST(Configure, ADeviceThatReadsOnlySideEffectsIsCW609) {
    // #136 c8.1, D-366: given at stage 7 by the framework, at the device,
    // naming it, for a `side_effect` and an `exclusive` range alike.
    for (const std::string_view kind : {"side_effect", "exclusive"}) {
        const std::vector<std::string> warnings = warnings_of(one_device(
            point("p", "table: holding, register: 1"),
            "        read: { ranges: [ { kind: " + std::string(kind) +
                ", table: holding, first: 0, last: 1 } ] }\n"));
        ASSERT_EQ(warnings.size(), 1U) << joined(warnings);
        EXPECT_EQ(warnings.front(),
                  "drivers/modbus/c1.yaml:6:9: warning CW-609: device d1: no "
                  "request can probe it without reading a side_effect or "
                  "exclusive range; once demoted it is polled again only "
                  "after a reconnect or a restart (a reload that changes it, "
                  "or of the process)")
            << kind;
    }
}

TEST(Configure, ADeviceWithAReadablePointOutsideTheRangesHasNoCW609) {
    // Another point outside every range is the probe.
    EXPECT_FALSE(has_no_probe_warning(warnings_of(one_device(
        point("p", "table: holding, register: 1") +
            point("q", "table: holding, register: 20"),
        "        read: { ranges: [ { kind: side_effect, table: holding, "
        "first: 0, last: 1 } ] }\n"))));
    EXPECT_FALSE(has_no_probe_warning(
        warnings_of(one_device(point("p", "table: holding, register: 1")))));
}

TEST(Configure, AnIdentityCycleOutsideTheRangesHasNoCW609) {
    // D-147: the identity cycle probes, and never reads a range.
    EXPECT_FALSE(has_no_probe_warning(warnings_of(one_device(
        point("p", "table: holding, register: 1"),
        "        read: { ranges: [ { kind: side_effect, table: holding, "
        "first: 0, last: 1 } ] }\n"
        "        identify: [ { address: { table: holding, register: 50 }, "
        "equals: 7 } ]\n"))));
}

TEST(Configure, ADisabledDeviceHasNoCW609) {
    EXPECT_FALSE(has_no_probe_warning(warnings_of(one_device(
        point("p", "table: holding, register: 1"),
        "        enabled: false\n"
        "        read: { ranges: [ { kind: side_effect, table: holding, "
        "first: 0, last: 1 } ] }\n"))));
}

// --- CW-641: a device whose keep-alive cannot be served ----------------

bool has_no_keepalive_warning(const std::vector<std::string>& warnings) {
    return std::ranges::any_of(warnings, [](const std::string& warning) {
        return warning.find("CW-641") != std::string::npos;
    });
}

// One point p at register 1 that takes its quality from s at register 300,
// so the two are one cluster in two requests: a chain with no part that can
// be read alone (D-135 K1, E1).
std::string chained_points() {
    return point("s", "table: holding, register: 300") +
           "        - { name: p, address: { table: holding, register: 1 }, "
           "quality_from: [ { point: s, map: { 0: good, default: bad } } ] "
           "}\n";
}

TEST(Configure, ADeviceThatReadsOnlySideEffectsWithKeepaliveIsCW641) {
    // #136 D-8, D-383: given at stage 7 by the framework, at the device,
    // naming it; a device no request can probe gets CW-609 as well.
    const std::vector<std::string> warnings = warnings_of(one_device(
        point("p", "table: holding, register: 1"),
        "        keepalive: 10s\n"
        "        read: { ranges: [ { kind: side_effect, table: holding, "
        "first: 0, last: 1 } ] }\n"));
    ASSERT_EQ(warnings.size(), 2U) << joined(warnings);
    EXPECT_TRUE(std::ranges::find(
                    warnings,
                    "drivers/modbus/c1.yaml:6:9: warning CW-641: device d1: "
                    "keepalive cannot be served: every request reads a "
                    "side_effect or exclusive range or is part of a chain "
                    "that cannot be read alone; no keep-alive is sent") !=
                warnings.end())
        << joined(warnings);
    EXPECT_TRUE(has_no_probe_warning(warnings));
}

TEST(Configure, AChainWithNoPartReadAloneWithKeepaliveIsCW641) {
    // No side effect, so a whole poll cycle probes it (no CW-609), but no
    // request keeps it alive.
    const Compiled compiled =
        compile_ok(one_device(chained_points(), "        keepalive: 10s\n"));
    ASSERT_NE(first_device(compiled), nullptr);
    EXPECT_FALSE(first_device(compiled)->plan.keepalive.has_value());
    const std::vector<std::string> warnings =
        warnings_of(one_device(chained_points(), "        keepalive: 10s\n"));
    EXPECT_TRUE(has_no_keepalive_warning(warnings)) << joined(warnings);
    EXPECT_FALSE(has_no_probe_warning(warnings)) << joined(warnings);
}

TEST(Configure, AKeepaliveThatCanBeServedHasNoCW641) {
    // A point outside the ranges and every chain is the keep-alive.
    EXPECT_FALSE(has_no_keepalive_warning(warnings_of(one_device(
        point("p", "table: holding, register: 1") +
            point("q", "table: holding, register: 20"),
        "        keepalive: 10s\n"
        "        read: { ranges: [ { kind: side_effect, table: holding, "
        "first: 0, last: 1 } ] }\n"))));
    // A chain beside a point of its own: that point is the keep-alive.
    EXPECT_FALSE(has_no_keepalive_warning(warnings_of(one_device(
        chained_points() + point("q", "table: holding, register: 150"),
        "        keepalive: 10s\n"))));
}

TEST(Configure, KeepaliveOffOrADisabledDeviceHasNoCW641) {
    const std::string side_effect =
        "        read: { ranges: [ { kind: side_effect, table: holding, "
        "first: 0, last: 1 } ] }\n";
    EXPECT_FALSE(has_no_keepalive_warning(warnings_of(
        one_device(point("p", "table: holding, register: 1"), side_effect))));
    EXPECT_FALSE(has_no_keepalive_warning(
        warnings_of(one_device(point("p", "table: holding, register: 1"),
                               "        keepalive: off\n" + side_effect))));
    EXPECT_FALSE(has_no_keepalive_warning(warnings_of(one_device(
        point("p", "table: holding, register: 1"),
        "        enabled: false\n        keepalive: 10s\n" + side_effect))));
}

TEST(Configure, AnIdentityDeviceWithNoKeepAliveRequestIsCW641) {
    // Its identity request keeps it alive only while it identifies; once
    // RUNNING no request does (6.5).
    const std::vector<std::string> warnings = warnings_of(one_device(
        point("p", "table: holding, register: 1"),
        "        keepalive: 10s\n"
        "        read: { ranges: [ { kind: side_effect, table: holding, "
        "first: 0, last: 1 } ] }\n"
        "        identify: [ { address: { table: holding, register: 50 }, "
        "equals: 7 } ]\n"));
    EXPECT_TRUE(has_no_keepalive_warning(warnings)) << joined(warnings);
    EXPECT_FALSE(has_no_probe_warning(warnings)) << joined(warnings);
}

// --- CF-650 from the plan (A.6; #136 D-6, D-384) --------------------------

// The refusal lines of compiling `yaml`, which must be refused.
std::vector<std::string> refusals_of(std::string_view yaml) {
    const Compiled compiled = compile_modbus(yaml);
    EXPECT_FALSE(compiled.status.ok());
    return compiled.errors;
}

TEST(Configure, ASideEffectRangeWhosePointsOneRequestCannotReadIsCF650) {
    // Points 0 and 199 of one side_effect range are read in one request
    // (A.4), and 200 registers exceed max_registers (125).
    EXPECT_EQ(refusals_of(one_device(
                  point("p", "table: holding, register: 0") +
                      point("q", "table: holding, register: 199"),
                  "        read: { ranges: [ { kind: side_effect, table: "
                  "holding, first: 0, last: 199 } ] }\n")),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:6:9: error CF-650: device d1 cannot "
                  "be planned: points that must be read together exceed one "
                  "request"});
    // An exclusive range is read alone in the same way.
    EXPECT_EQ(refusals_of(one_device(
                  point("p", "table: holding, register: 0") +
                      point("q", "table: holding, register: 199"),
                  "        read: { ranges: [ { kind: exclusive, table: "
                  "holding, first: 0, last: 199 } ] }\n")),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:6:9: error CF-650: device d1 cannot "
                  "be planned: points that must be read together exceed one "
                  "request"});
}

TEST(Configure, AValueWhoseCompanionsReadTwoSideEffectsIsCF650) {
    // p at 1 and its quality companion s at 300 are one cluster in two
    // requests, each reading a side_effect range (D-135 D3).
    EXPECT_EQ(refusals_of(one_device(
                  point("s", "table: holding, register: 300") +
                      "        - { name: p, address: { table: holding, "
                      "register: 1 }, quality_from: [ { point: s, map: { 0: "
                      "good, default: bad } } ] }\n",
                  "        read: { ranges: [ { kind: side_effect, table: "
                  "holding, first: 0, last: 1 }, { kind: side_effect, table: "
                  "holding, first: 300, last: 300 } ] }\n")),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:6:9: error CF-650: device d1 cannot "
                  "be planned: a value and its companions read two "
                  "side-effect ranges in separate requests"});
}

TEST(Configure, ThePlansOtherRefusalsStayCF641) {
    // A point in a no_read range: the planner's own guard, behind stage
    // 5's CF-610, keeps the framework's code.
    const std::vector<std::string> refusals = refusals_of(one_device(
        point("p", "table: holding, register: 5"),
        "        read: { ranges: [ { kind: no_read, table: holding, first: "
        "5, last: 5 } ] }\n"));
    ASSERT_EQ(refusals.size(), 1U) << joined(refusals);
    EXPECT_NE(refusals.front().find("error CF-641: device d1 cannot be "
                                    "planned"),
              std::string::npos)
        << refusals.front();
}

}  // namespace
}  // namespace scada::drv_modbus::test
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
