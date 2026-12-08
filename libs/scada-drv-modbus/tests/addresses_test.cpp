// Unit tests of the Modbus address shapes of slice b-2 and of the write
// lists of CS A.5 (configuration schemas contract A.2, A.5, A.6 with the
// CS 0.19 erratum of CF-650; D-242), through the framework's compile step.

#include "compile_fixture.h"
#include "modbus_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/driver/raw_value.h"
#include "scada/drv_modbus/binding.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the addresses, widths and patterns are the test data, each beside the rule it checks
namespace scada::drv_modbus::test {
namespace {

using driver::RawKind;
using driver::WriteStep;
using driver::test::joined;

std::string point(std::string_view name, std::string_view address,
                  std::string_view keys = {}) {
    std::string text = "        - { name: " + std::string(name);
    if (!keys.empty()) {
        text += ", " + std::string(keys);
    }
    return text + ", address: { " + std::string(address) + " } }\n";
}

// --- parts -----------------------------------------------------------------

TEST(Parts, AValueOfTwoRegistersInTheirOrder) {
    const Compiled compiled = compile_ok(one_device(
        point("p",
              "table: holding, parts: [ { register: 31 }, { register: 30 } ], "
              "type: uint32")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    const ModbusPoint& binding = point_of(*device, 0);
    EXPECT_EQ(binding.parts, 2);
    EXPECT_EQ(binding.part_address[0], 31);
    EXPECT_EQ(binding.part_address[1], 30);
    ASSERT_EQ(device->plan.by_group.at(1).size(), 1U);
    const driver::Request& request =
        device->plan.requests.at(device->plan.by_group.at(1).front());
    EXPECT_EQ(request.first, 30U);
    EXPECT_EQ(request.count, 2U);
    EXPECT_EQ(request.points, (std::vector<std::uint32_t>{0}));
}

TEST(Parts, PartsThatOneRequestCannotReadAreCF650) {
    // 10 and 60: within 125 registers, but 49 registers between them that a
    // device with illegal gaps may refuse (the CS 0.19 erratum of CF-650).
    const Compiled compiled = compile_modbus(one_device(
        point("p",
              "table: holding, parts: [ { register: 60 }, { register: 10 } ], "
              "type: uint32")));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-650",
                          "range holding 10 to 60 of unit 1 cannot be read in "
                          "one request (point p)"))
        << joined(compiled.errors);
}

TEST(Parts, AGapTheDeviceAnswersMayLieBetweenParts) {
    const std::string parts =
        "table: holding, parts: [ { register: 14 }, { register: 10 } ], "
        "type: uint32";
    Compiled compiled = compile_modbus(
        one_device(point("p", parts),
                   "        read: { max_gap: 3, gap_policy: reads_zero }\n"));
    EXPECT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    compiled = compile_modbus(
        one_device(point("p", parts),
                   "        read: { max_gap: 2, gap_policy: reads_zero }\n"));
    EXPECT_TRUE(has_error(compiled, "CF-650", "(point p)"))
        << joined(compiled.errors);
}

TEST(Parts, ARangeBetweenPartsIsCF650) {
    const Compiled compiled = compile_modbus(one_device(
        point("p",
              "table: holding, parts: [ { register: 14 }, { register: "
              "10 } ], type: uint32"),
        "        read: { max_gap: 10, gap_policy: reads_zero, ranges: [ { "
        "kind: no_read, table: holding, first: 12, last: 12 } ] }\n"));
    EXPECT_TRUE(has_error(compiled, "CF-650", "(point p)"))
        << joined(compiled.errors);
}

TEST(Parts, AsManyPartsAsTheTypeTakes) {
    const Compiled compiled = compile_modbus(one_device(
        point("p",
              "table: holding, parts: [ { register: 2 }, { register: 1 } ], "
              "type: uint64")));
    EXPECT_TRUE(has_error(compiled, "CF-641", "parts"))
        << joined(compiled.errors);
}

// --- mod10k, epoch, datetime ----------------------------------------------

TEST(Types, AModuloTenThousandValueHasItsRegisters) {
    const Compiled compiled = compile_ok(one_device(
        point("e",
              "table: input, register: 0, type: mod10k, count: 3, word_order: "
              "little")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).type, RawType::MOD10K);
    EXPECT_EQ(point_of(*device, 0).count, 3);
    EXPECT_EQ(device->points[0].rules.raw_kind, RawKind::UNSIGNED);
    EXPECT_EQ(device->points[0].rules.raw_width, 48U);
    const Compiled missing = compile_modbus(
        one_device(point("e", "table: input, register: 0, type: mod10k")));
    EXPECT_TRUE(has_error(missing, "CF-642", "count is missing"))
        << joined(missing.errors);
}

TEST(Types, AnEpochHasItsWidthAndResolution) {
    struct Case {
        std::string keys;
        std::int64_t step;
        unsigned registers;
    };
    for (const Case& one : {Case{"width: 32, resolution: 1s", 1'000'000'000, 2},
                            Case{"width: 64, resolution: 1ms", 1'000'000, 4},
                            Case{"width: 64, resolution: 100ns", 100, 4}}) {
        const Compiled compiled = compile_ok(one_device(point(
            "t", "table: input, register: 40, type: epoch, " + one.keys)));
        const driver::CompiledDevice* device = first_device(compiled);
        ASSERT_NE(device, nullptr);
        EXPECT_EQ(point_of(*device, 0).resolution_ns, one.step) << one.keys;
        EXPECT_EQ(point_of(*device, 0).count, one.registers) << one.keys;
        EXPECT_EQ(device->points[0].rules.raw_kind, RawKind::TIME);
    }
}

TEST(Types, AnEpochOfAnotherWidthOrResolutionIsRefused) {
    for (const std::string keys :
         {"width: 16, resolution: 1s", "width: 32, resolution: 2s",
          "width: 32, resolution: 0ns", "width: 32, resolution: 1000000001ns",
          "width: 32"}) {
        const Compiled compiled = compile_modbus(one_device(
            point("t", "table: input, register: 40, type: epoch, " + keys)));
        EXPECT_FALSE(compiled.status.ok()) << keys;
    }
}

TEST(Types, ADatetimeHasAFieldPerRegister) {
    const Compiled compiled = compile_ok(one_device(
        point("t",
              "table: holding, register: 100, type: datetime, fields: [year2, "
              "month, day, hour, minute, second]")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).field_count, 6);
    EXPECT_EQ(point_of(*device, 0).count, 6);
    EXPECT_EQ(point_of(*device, 0).fields[0], DateField::YEAR2);
    EXPECT_EQ(device->points[0].rules.raw_kind, RawKind::TIME);
}

TEST(Types, ADatetimeWithoutADateOrWithAFieldTwiceIsRefused) {
    for (const std::string fields :
         {"[hour, minute, second]", "[year, month, day, day]",
          "[year, year2, month, day]", "[year, month, day, week]"}) {
        const Compiled compiled = compile_modbus(one_device(point(
            "t", "table: holding, register: 100, type: datetime, fields: " +
                     fields)));
        EXPECT_TRUE(has_error(compiled, "CF-641", "fields")) << fields;
    }
}

TEST(Types, AKeyOfAnotherTypeIsRefused) {
    const Compiled compiled = compile_modbus(one_device(
        point("p", "table: holding, register: 1, type: uint32, count: 2")));
    EXPECT_TRUE(has_error(compiled, "CF-641", "count: 2 is not allowed"))
        << joined(compiled.errors);
}

// `string` and `bytes` (CS A.2; D-256): `length` bytes in the registers
// they fill, a raw STRING; `ascii` by default.
TEST(Strings, ALengthTakesTheRegistersItFills) {
    const Compiled compiled = compile_ok(one_device(
        point("s", "table: holding, register: 10, type: string, length: 5") +
        point("b", "table: input, register: 0, type: bytes, length: 4") +
        point("l",
              "table: holding, register: 20, type: string, length: 2, "
              "encoding: latin1") +
        point("p",
              "table: holding, register: 30, type: string, length: 2, "
              "padding: space")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).count, 3);
    EXPECT_EQ(point_of(*device, 0).length, 5);
    EXPECT_EQ(point_of(*device, 0).type, RawType::STRING);
    EXPECT_EQ(point_of(*device, 0).encoding, Encoding::ASCII);
    EXPECT_EQ(device->points[0].rules.raw_kind, driver::RawKind::STRING);
    EXPECT_EQ(device->points[0].rules.tag_type, tag::TagType::STRING);
    EXPECT_EQ(point_of(*device, 1).type, RawType::BYTES);
    EXPECT_EQ(point_of(*device, 1).count, 2);
    EXPECT_EQ(point_of(*device, 2).encoding, Encoding::LATIN1);
    EXPECT_EQ(point_of(*device, 0).padding, Padding::NUL);
    EXPECT_EQ(point_of(*device, 3).padding, Padding::SPACE);
}

TEST(Strings, TheirKeysAreChecked) {
    for (const std::string_view address :
         {"table: holding, register: 0, type: string",
          "table: holding, register: 0, type: string, length: 0",
          "table: holding, register: 0, type: string, length: 257",
          "table: holding, register: 0, type: string, length: 2, encoding: "
          "utf16",
          "table: holding, register: 0, type: bytes, length: 2, encoding: "
          "ascii",
          "table: holding, register: 0, type: uint16, length: 2",
          "table: holding, register: 0, type: uint16, encoding: ascii",
          "table: holding, register: 0, type: string, length: 2, padding: tab",
          "table: holding, register: 0, type: bytes, length: 2, padding: nul",
          "table: holding, register: 0, type: uint16, padding: space",
          "table: coil, register: 0, length: 2",
          "table: holding, register: 0, type: string, length: 2, bit: 1",
          "table: holding, parts: [ { register: 1 } ], type: string, length: "
          "2"}) {
        const Compiled compiled =
            compile_modbus(one_device(point("s", address)));
        EXPECT_FALSE(compiled.status.ok()) << address;
        EXPECT_TRUE(has_error(compiled, "CF-641", "") ||
                    has_error(compiled, "CF-642", ""))
            << address << ": " << joined(compiled.errors);
    }
}

// A string is one value (CS A.4): one that no request of the device can
// read, 256 bytes in 128 registers against 125, is CF-650.
TEST(Strings, AStringNoRequestCanReadIsCf650) {
    const Compiled compiled = compile_modbus(one_device(
        point("s", "table: holding, register: 0, type: string, length: 256")));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-650", "point s"))
        << joined(compiled.errors);
}

// `parts` gives the order of its registers itself: a `word_order` beside
// it is refused, never ignored (the C++ review of PR 315).
TEST(Parts, AWordOrderBesideThemIsRefused) {
    const Compiled compiled = compile_modbus(one_device(
        point("p",
              "table: holding, parts: [ { register: 2 }, { register: 1 } ], "
              "type: uint32, word_order: little")));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_TRUE(has_error(compiled, "CF-641", "word_order"))
        << joined(compiled.errors);
}

// --- double points ---------------------------------------------------------

TEST(DoublePoint, TwoBitsOfARegister) {
    const Compiled compiled = compile_ok(
        one_device(point("cb",
                         "on: { table: holding, register: 60, bit: 4 }, off: { "
                         "table: holding, register: 60, bit: 5 }",
                         "kind: double_point"),
                   "        bit_order: lsb0\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    const ModbusPoint& binding = point_of(*device, 0);
    EXPECT_EQ(binding.places, 2);
    EXPECT_EQ(binding.place_bit[0], 4);
    EXPECT_EQ(binding.place_bit[1], 5);
    EXPECT_EQ(device->points[0].rules.raw_width, 2U);
}

TEST(DoublePoint, TwoDiscreteInputsAndAFault) {
    const Compiled compiled = compile_ok(one_device(
        point("cb",
              "on: { table: discrete, register: 20 }, off: { table: discrete, "
              "register: 21 }, fault: { table: discrete, register: 22 }",
              "kind: double_point")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(point_of(*device, 0).places, 3);
    EXPECT_EQ(point_of(*device, 0).table, Table::DISCRETE);
    EXPECT_EQ(device->plan.by_group.at(1).size(), 1U);
}

TEST(DoublePoint, PlacesInTwoTablesAreCF650) {
    const Compiled compiled = compile_modbus(one_device(
        point("cb",
              "on: { table: discrete, register: 20 }, off: { table: coil, "
              "register: 21 }",
              "kind: double_point")));
    EXPECT_TRUE(has_error(compiled, "CF-650", "another table"))
        << joined(compiled.errors);
}

// --- write lists -----------------------------------------------------------

// One device with `points` and the outputs given.
std::string with_outputs(const std::string& points, const std::string& outputs,
                         std::string_view device_keys = {}) {
    return one_device(points, device_keys) + "outputs:\n" + outputs;
}

std::string output(std::string_view name, std::string_view kind,
                   std::string_view target) {
    return "  - { name: " + std::string(name) +
           ", area: a, safe_state: hold, kind: " + std::string(kind) +
           ", target: d1." + std::string(target) + " }\n";
}

// A step's fields, to compare in one expectation.
using StepFields = std::tuple<std::uint32_t, std::uint64_t, std::uint64_t,
                              WriteStep::Carries, std::uint64_t, unsigned>;

StepFields fields_of(const WriteStep& step) {
    return {step.space,   step.first,   step.count,
            step.carries, step.pattern, step.width};
}

void expect_step(const driver::WriteList& list, Table table,
                 std::uint64_t first, std::uint64_t count,
                 WriteStep::Carries carries, std::uint64_t pattern,
                 unsigned width) {
    ASSERT_EQ(list.size, 1U);
    EXPECT_EQ(fields_of(list.steps[0]),
              StepFields(static_cast<std::uint32_t>(table), first, count,
                         carries, pattern, width));
}

const driver::CompiledOutput* first_output(const Compiled& compiled) {
    const driver::CompiledDevice* device = first_device(compiled);
    if (device == nullptr || device->outputs.empty()) {
        ADD_FAILURE() << "no output: " << joined(compiled.errors);
        return nullptr;
    }
    return &device->outputs.front();
}

constexpr std::string_view RW_KEYS = "access: rw, storage: volatile";

TEST(Writes, ASetpointWritesItsRegistersWithTheOrdersValue) {
    const Compiled compiled = compile_ok(with_outputs(
        point("sp", "table: holding, register: 100, type: int32", RW_KEYS),
        output("o", "setpoint", "sp")));
    const driver::CompiledOutput* out = first_output(compiled);
    ASSERT_NE(out, nullptr);
    expect_step(out->value, Table::HOLDING, 100, 2, WriteStep::Carries::VALUE,
                0, 32);
    EXPECT_EQ(out->on.size, 0U);
}

// Until #105's write slice every output is held (CompiledOutput::held; DI
// 0.15, D-257, D-258): its commands are refused NOT_SUPPORTED at check 3,
// and its write lists are still bound and checked.
TEST(Writes, EveryOutputIsHeldUntilTheWriteSlice) {
    const Compiled compiled = compile_ok(with_outputs(
        point("sp", "table: holding, register: 100, type: int32", RW_KEYS) +
            point("run", "table: coil, register: 12", RW_KEYS),
        output("o1", "setpoint", "sp") + output("o2", "single", "run")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    ASSERT_EQ(device->outputs.size(), 2U);
    EXPECT_TRUE(std::ranges::all_of(
        device->outputs, [](const driver::CompiledOutput& each) {
            return each.held == HELD_UNTIL_WRITES && each.value.size == 1;
        }));
    EXPECT_NE(HELD_UNTIL_WRITES.text().find("#105"), std::string_view::npos);
}

TEST(Writes, ACoilSingleWritesOneBit) {
    const Compiled compiled = compile_ok(
        with_outputs(point("run", "table: coil, register: 12", RW_KEYS),
                     output("o", "single", "run")));
    const driver::CompiledOutput* out = first_output(compiled);
    ASSERT_NE(out, nullptr);
    expect_step(out->value, Table::COIL, 12, 1, WriteStep::Carries::VALUE, 0,
                1);
}

TEST(Writes, AWriteTypeAndAQuantity) {
    const Compiled compiled = compile_ok(with_outputs(
        point("sp",
              "table: holding, register: 100, type: uint16, write: { "
              "type: int32, quantity: 3 }",
              RW_KEYS),
        output("o", "setpoint", "sp")));
    const driver::CompiledOutput* out = first_output(compiled);
    ASSERT_NE(out, nullptr);
    ASSERT_TRUE(out->write_type.has_value());
    const driver::WriteType written =
        out->write_type.value_or(driver::WriteType{});
    EXPECT_EQ(written.kind, RawKind::SIGNED);
    EXPECT_EQ(written.width, 32U);
    expect_step(out->value, Table::HOLDING, 100, 3, WriteStep::Carries::VALUE,
                0, 32);
}

TEST(Writes, ValuesGiveTheOnAndOffPatternsOfADouble) {
    const Compiled compiled = compile_ok(with_outputs(
        point("cb",
              "table: holding, register: 7, write: { values: { 1: "
              "0x0002, 2: 0x0001 } }",
              "access: rw, storage: volatile, kind: double_point, states: { "
              "1: 1, 2: 2 }"),
        output("o", "double", "cb")));
    const driver::CompiledOutput* out = first_output(compiled);
    ASSERT_NE(out, nullptr);
    expect_step(out->on, Table::HOLDING, 7, 1, WriteStep::Carries::FIXED, 1,
                16);
    expect_step(out->off, Table::HOLDING, 7, 1, WriteStep::Carries::FIXED, 2,
                16);
}

TEST(Writes, OnAndOffEncodingsAtRegistersOfTheirOwn) {
    const Compiled compiled = compile_ok(with_outputs(
        point("cb",
              "table: holding, register: 7, write: { on: { table: "
              "holding, register: 501, value: 0xFF00 }, off: { table: "
              "coil, register: 502, value: 1 } }",
              "access: rw, storage: volatile, kind: double_point, states: { "
              "1: 1, 2: 2 }"),
        output("o", "double", "cb")));
    const driver::CompiledOutput* out = first_output(compiled);
    ASSERT_NE(out, nullptr);
    expect_step(out->on, Table::HOLDING, 501, 1, WriteStep::Carries::FIXED,
                0xFF00, 16);
    expect_step(out->off, Table::COIL, 502, 1, WriteStep::Carries::FIXED, 1, 1);
}

TEST(Writes, AMaskIsOnOnly) {
    const Compiled compiled = compile_ok(
        with_outputs(point("reset",
                           "table: holding, register: 9, type: bool, write: { "
                           "function: 6, "
                           "mask: 0x0010 }",
                           RW_KEYS),
                     output("o", "single", "reset")));
    const driver::CompiledOutput* out = first_output(compiled);
    ASSERT_NE(out, nullptr);
    expect_step(out->on, Table::HOLDING, 9, 1, WriteStep::Carries::FIXED,
                0x0010, 16);
    EXPECT_EQ(out->off.size, 0U);
    EXPECT_TRUE(out->on_only);
    EXPECT_EQ(point_of(*first_device(compiled), 0).write_function, 6);
}

TEST(Writes, AFixedValueOfATrigger) {
    const Compiled compiled = compile_ok(
        with_outputs(point("ack",
                           "table: holding, register: 3, type: bool, write: { "
                           "value: 1 }",
                           RW_KEYS),
                     output("o", "trigger", "ack")));
    const driver::CompiledOutput* out = first_output(compiled);
    ASSERT_NE(out, nullptr);
    expect_step(out->on, Table::HOLDING, 3, 1, WriteStep::Carries::FIXED, 1,
                16);
}

TEST(Writes, AnEncodingThatDoesNotFitItsTableIsCF652) {
    Compiled compiled = compile_modbus(with_outputs(
        point("run", "table: coil, register: 1, write: { mask: 0x0010 }",
              RW_KEYS),
        output("o", "single", "run")));
    EXPECT_TRUE(has_error(compiled, "CF-652", "a mask writes one holding"))
        << joined(compiled.errors);
    compiled = compile_modbus(with_outputs(
        point("run", "table: holding, register: 1, write: { value: 0x10000 }",
              RW_KEYS),
        output("o", "trigger", "run")));
    EXPECT_TRUE(has_error(compiled, "CF-652", "is wider than its holding"))
        << joined(compiled.errors);
    compiled = compile_modbus(with_outputs(
        point("sp", "table: holding, register: 1, write: { function: 5 }",
              RW_KEYS),
        output("o", "setpoint", "sp")));
    EXPECT_TRUE(has_error(compiled, "CF-652", "function 5 does not write"))
        << joined(compiled.errors);
}

// A value this driver cannot write in one request, or of a raw type it
// cannot encode, is refused by the protocol with CF-652, not left to the
// framework (the C++ review of PR 315).
TEST(Writes, AValueOfSeveralPlacesOrOfATimeTypeIsCF652) {
    struct Case {
        std::string address;
        std::string kind;
        std::string keys;
        std::string reason;
    };
    const std::vector<Case> cases{
        {"table: holding, parts: [ { register: 2 }, { register: 1 } ], type: "
         "uint32",
         "setpoint", "", "a value of several places"},
        {"table: holding, register: 10, type: mod10k, count: 2", "setpoint", "",
         "a value of this raw type"},
        {"table: holding, register: 10, type: epoch, width: 32, resolution: "
         "1s",
         "setpoint", "", "a value of this raw type"},
        {"table: holding, register: 10, type: datetime, fields: [year, month, "
         "day]",
         "setpoint", "", "a value of this raw type"},
        {"table: holding, register: 10, type: string, length: 4", "setpoint",
         "", "a value of this raw type"},
        {"on: { table: holding, register: 60, bit: 4 }, off: { table: "
         "holding, register: 60, bit: 5 }",
         "double", "kind: double_point, ", "a double point of several places"},
    };
    for (const Case& one : cases) {
        const Compiled compiled = compile_modbus(with_outputs(
            point("x", one.address, one.keys + std::string(RW_KEYS)),
            output("o", one.kind, "x"), "        bit_order: lsb0\n"));
        EXPECT_FALSE(compiled.status.ok()) << one.address;
        EXPECT_TRUE(has_error(compiled, "CF-652", one.reason))
            << one.address << "\n"
            << joined(compiled.errors);
    }
}

TEST(Writes, AWriteFunctionTheDeviceLacksIsCF651) {
    Compiled compiled = compile_modbus(with_outputs(
        point("sp", "table: holding, register: 1, type: int32", RW_KEYS),
        output("o", "setpoint", "sp"), "        functions: [3, 6]\n"));
    EXPECT_TRUE(has_error(compiled, "CF-651", "point sp needs function 16"))
        << joined(compiled.errors);
    // 16 stands for 6 (CS A.1).
    compiled = compile_modbus(with_outputs(
        point("sp", "table: holding, register: 1", RW_KEYS),
        output("o", "setpoint", "sp"), "        functions: [3, 16]\n"));
    EXPECT_TRUE(compiled.status.ok()) << joined(compiled.errors);
}

}  // namespace
}  // namespace scada::drv_modbus::test
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
