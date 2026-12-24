// Unit tests of the Modbus simulator's parts (driver interface contract 14;
// D-243): the request parse and answers, the command parser, the device
// model with its ranges and faults, and the command line.

#include "scada/modbus_sim/command.h"
#include "scada/modbus_sim/device.h"
#include "scada/modbus_sim/frame.h"
#include "scada/modbus_sim/options.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the frames, addresses and values are the test data, each beside the rule it checks
namespace scada::modbus_sim {
namespace {

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const unsigned value : values) {
        out.push_back(static_cast<std::byte>(value));
    }
    return out;
}

Request holding(std::uint16_t address, std::uint16_t quantity) {
    return Request{.transaction_id = 7,
                   .unit_id = 1,
                   .function = 3,
                   .address = address,
                   .quantity = quantity};
}

// --- frame -------------------------------------------------------------------

void expect_prefixes_need_more(std::span<const std::byte> frame) {
    for (std::size_t have = 0; have < frame.size(); ++have) {
        EXPECT_EQ(parse_request(frame.first(have)).kind,
                  Parsed::Kind::NEED_MORE)
            << have;
    }
}

TEST(SimFrame, AReadRequestParsesWhole) {
    const std::vector<std::byte> frame =
        bytes({0x12, 0x34, 0, 0, 0, 6, 17, 3, 0x00, 0x6B, 0x00, 0x03});
    expect_prefixes_need_more(frame);
    const Parsed parsed = parse_request(frame);
    ASSERT_EQ(parsed.kind, Parsed::Kind::READ);
    EXPECT_EQ(parsed.length, frame.size());
    EXPECT_EQ(parsed.request.transaction_id, 0x1234);
    EXPECT_EQ(parsed.request.unit_id, 17);
    EXPECT_EQ(parsed.request.address, 107);
    EXPECT_EQ(parsed.request.quantity, 3);
}

TEST(SimFrame, AnotherFunctionIsUnsupportedAndABadHeaderBroken) {
    // Function 8 (diagnostics) is no function the simulator serves.
    const std::vector<std::byte> other =
        bytes({0, 1, 0, 0, 0, 6, 1, 8, 0, 1, 0, 3});
    EXPECT_EQ(parse_request(other).kind, Parsed::Kind::UNSUPPORTED);
    EXPECT_EQ(parse_request(other).length, other.size());
    EXPECT_EQ(parse_request(bytes({0, 1, 0, 1, 0, 6})).kind,
              Parsed::Kind::BROKEN);
    EXPECT_EQ(parse_request(bytes({0, 1, 0, 0, 0, 1})).kind,
              Parsed::Kind::BROKEN);
    EXPECT_EQ(parse_request(bytes({0, 1, 0, 0, 0xFF, 0xFF})).kind,
              Parsed::Kind::BROKEN);
}

TEST(SimFrame, AnswersOfBitsRegistersAndExceptions) {
    std::vector<std::byte> out;
    const std::array<std::uint16_t, 3> registers{0x022B, 0, 0x64};
    append_read_answer(out, holding(107, 3), registers);
    EXPECT_EQ(out,
              bytes({0, 7, 0, 0, 0, 9, 1, 3, 6, 0x02, 0x2B, 0, 0, 0, 0x64}));
    out.clear();
    const std::array<std::uint16_t, 10> bits{1, 0, 1, 1, 0, 0, 1, 1, 0, 1};
    Request coils = holding(0, 10);
    coils.function = 1;
    append_read_answer(out, coils, bits);
    EXPECT_EQ(out, bytes({0, 7, 0, 0, 0, 5, 1, 1, 2, 0xCD, 0x02}));
    out.clear();
    append_exception(out, holding(0, 1), ILLEGAL_ADDRESS);
    EXPECT_EQ(out, bytes({0, 7, 0, 0, 0, 3, 1, 0x83, 0x02}));
}

// The last address is 65,535: a read past it is a quantity the request
// cannot have (03), however few units it asks for.
// The four write functions parse whole, their values as written (DI 14,
// item 8; the Modbus protocol's frames).
TEST(SimFrame, AWriteOfEachFunctionParses) {
    const std::vector<std::byte> coil =
        bytes({0, 2, 0, 0, 0, 6, 1, 5, 0x00, 0x13, 0xFF, 0x00});
    expect_prefixes_need_more(coil);
    Parsed parsed = parse_request(coil);
    ASSERT_EQ(parsed.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(parsed.request.address, 0x13);
    EXPECT_EQ(write_values(parsed.request), (std::vector<std::uint16_t>{1}));
    parsed = parse_request(bytes({0, 3, 0, 0, 0, 6, 1, 6, 0, 1, 0x12, 0x34}));
    ASSERT_EQ(parsed.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(write_values(parsed.request),
              (std::vector<std::uint16_t>{0x1234}));
    // Ten coils from 19: 0xCD 0x01 is on, off, on, on, off, off, on, on, on,
    // off.
    const std::vector<std::byte> coils =
        bytes({0, 4, 0, 0, 0, 9, 1, 15, 0x00, 0x13, 0x00, 0x0A, 2, 0xCD, 0x01});
    expect_prefixes_need_more(coils);
    parsed = parse_request(coils);
    ASSERT_EQ(parsed.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(parsed.length, coils.size());
    EXPECT_EQ(write_values(parsed.request),
              (std::vector<std::uint16_t>{1, 0, 1, 1, 0, 0, 1, 1, 1, 0}));
    parsed = parse_request(bytes(
        {0, 5, 0, 0, 0, 11, 1, 16, 0, 1, 0, 2, 4, 0x00, 0x0A, 0x01, 0x02}));
    ASSERT_EQ(parsed.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(parsed.request.quantity, 2);
    EXPECT_EQ(write_values(parsed.request),
              (std::vector<std::uint16_t>{0x000A, 0x0102}));
}

// A write whose shape does not fit its function has no values: the device
// answers it "illegal value".
TEST(SimFrame, AWriteOfTheWrongShapeHasNoValues) {
    // Function 6 with a PDU of 7 bytes.
    Parsed parsed =
        parse_request(bytes({0, 1, 0, 0, 0, 8, 1, 6, 0, 1, 0, 3, 0, 0}));
    ASSERT_EQ(parsed.kind, Parsed::Kind::WRITE);
    EXPECT_TRUE(parsed.request.malformed);
    EXPECT_FALSE(write_values(parsed.request).has_value());
    // Function 16 whose byte count is not twice its quantity.
    parsed = parse_request(
        bytes({0, 1, 0, 0, 0, 9, 1, 16, 0, 1, 0, 2, 2, 0x00, 0x0A}));
    ASSERT_EQ(parsed.kind, Parsed::Kind::WRITE);
    EXPECT_FALSE(write_values(parsed.request).has_value());
    // Function 5 with a value other than 0xFF00 and 0x0000.
    parsed = parse_request(bytes({0, 1, 0, 0, 0, 6, 1, 5, 0, 1, 0x12, 0x34}));
    EXPECT_FALSE(write_values(parsed.request).has_value());
    // Function 16 of no register, and past the table's end.
    const Request none{.function = 16, .address = 1, .quantity = 0};
    EXPECT_FALSE(write_values(none).has_value());
    const Request past{
        .function = 16, .address = 0xFFFF, .quantity = 2, .byte_count = 4};
    EXPECT_FALSE(write_values(past).has_value());
}

// The answer to a write echoes its address and its value (5, 6) or its
// quantity (15, 16).
TEST(SimFrame, AWriteAnswerEchoes) {
    std::vector<std::byte> out;
    append_write_answer(out, Request{.transaction_id = 9,
                                     .unit_id = 1,
                                     .function = 6,
                                     .address = 1,
                                     .quantity = 1,
                                     .value = 0x1234});
    EXPECT_EQ(out, bytes({0, 9, 0, 0, 0, 6, 1, 6, 0, 1, 0x12, 0x34}));
    out.clear();
    append_write_answer(out, Request{.transaction_id = 9,
                                     .unit_id = 1,
                                     .function = 16,
                                     .address = 1,
                                     .quantity = 2,
                                     .value = 0});
    EXPECT_EQ(out, bytes({0, 9, 0, 0, 0, 6, 1, 16, 0, 1, 0, 2}));
}

TEST(SimFrame, AReadPastTheLastAddressIsIllegal) {
    EXPECT_TRUE(quantity_allowed(holding(65535, 1)));
    EXPECT_FALSE(quantity_allowed(holding(65535, 2)));
    EXPECT_FALSE(quantity_allowed(holding(65534, 3)));
    Request coils = holding(65535, 2);
    coils.function = 1;
    EXPECT_FALSE(quantity_allowed(coils));
}

// --- commands ----------------------------------------------------------------

TEST(SimCommand, EachCommandParses) {
    const Command fault = parse_command(
        "fault gw 3 exception 0x0B function 3 addresses 10 20 times 2");
    const auto* device = std::get_if<DeviceCommand>(&fault);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(device->listener, "gw");
    EXPECT_EQ(device->unit, 3);
    EXPECT_EQ(device->fault.kind, Fault::Kind::EXCEPTION);
    EXPECT_EQ(device->fault.value, 0x0BU);
    EXPECT_EQ(device->fault.function, 3);
    ASSERT_TRUE(device->fault.addresses.has_value());
    EXPECT_EQ(device->fault.times, 2U);
    const Command shortened = parse_command("fault gw 3 short");
    ASSERT_NE(std::get_if<DeviceCommand>(&shortened), nullptr);
    EXPECT_EQ(std::get<DeviceCommand>(shortened).fault.kind,
              Fault::Kind::SHORT);
    const Command set = parse_command("set gw 3 holding 100 1 2 0xFFFF");
    ASSERT_NE(std::get_if<DeviceCommand>(&set), nullptr);
    EXPECT_EQ(std::get<DeviceCommand>(set).values,
              (std::vector<std::uint16_t>{1, 2, 0xFFFF}));
    const Command stop = parse_command("listener gw stop_reading 2500");
    ASSERT_NE(std::get_if<ListenerCommand>(&stop), nullptr);
    EXPECT_EQ(std::get<ListenerCommand>(stop).kind,
              ListenerCommand::Kind::STOP_READING);
    EXPECT_EQ(std::get<ListenerCommand>(stop).number, 2500U);
}

// The device command `line`, which must parse; a default one if not.
DeviceCommand device_command(std::string_view line) {
    const Command parsed = parse_command(line);
    const auto* device = std::get_if<DeviceCommand>(&parsed);
    if (device == nullptr) {
        ADD_FAILURE() << line;
        return {};
    }
    return *device;
}

// The write faults and the `writes` query (DI 14, item 8).
TEST(SimCommand, WriteFaultsAndTheWritesQueryParse) {
    const DeviceCommand clamp =
        device_command("fault gw 1 clamp 10 100 function 16");
    EXPECT_EQ(clamp.fault.kind, Fault::Kind::CLAMP);
    EXPECT_EQ(clamp.fault.low, 10U);
    EXPECT_EQ(clamp.fault.value, 100U);
    EXPECT_EQ(clamp.fault.function, 16);
    const DeviceCommand late = device_command("fault gw 1 apply_late 250");
    EXPECT_EQ(late.fault.kind, Fault::Kind::APPLY_LATE);
    EXPECT_EQ(late.fault.value, 250U);
    const DeviceCommand ignore =
        device_command("fault gw 1 ignore after 2 times 1");
    EXPECT_EQ(ignore.fault.kind, Fault::Kind::IGNORE);
    EXPECT_EQ(ignore.fault.after, 2U);
    EXPECT_EQ(device_command("fault gw 1 echo_address").fault.kind,
              Fault::Kind::ECHO_ADDRESS);
    EXPECT_EQ(device_command("fault gw 1 echo_value function 6").fault.kind,
              Fault::Kind::ECHO_VALUE);
    const DeviceCommand writes = device_command("writes gw 1 coil 7");
    EXPECT_EQ(writes.kind, DeviceCommand::Kind::WRITES);
    EXPECT_EQ(writes.table, Table::COIL);
    EXPECT_EQ(writes.address, 7);
}

// An exception answered late, as a gateway answers 0x0B for a unit that is
// gone after its own time-out (#108).
TEST(SimCommand, ALateExceptionParses) {
    const DeviceCommand late =
        device_command("fault gw 1 exception 11 late 150 times 2");
    EXPECT_EQ(late.fault.kind, Fault::Kind::EXCEPTION);
    EXPECT_EQ(late.fault.value, 11U);
    EXPECT_EQ(late.fault.late_ms, 150U);
    EXPECT_EQ(late.fault.times, 2U);
    EXPECT_EQ(device_command("fault gw 1 exception 11").fault.late_ms, 0U);
}

TEST(SimCommand, ALateOfTheWrongShapeSaysWhy) {
    for (const std::string_view line :
         {"fault gw 1 delay 100 late 50", "fault gw 1 silent late 50",
          "fault gw 1 exception 11 late", "fault gw 1 exception 11 late x"}) {
        const Command parsed = parse_command(line);
        EXPECT_NE(std::get_if<CommandError>(&parsed), nullptr) << line;
    }
}

TEST(SimCommand, AWriteFaultOrQueryOfTheWrongShapeSaysWhy) {
    for (const std::string_view line :
         {"fault gw 1 clamp 100 10", "fault gw 1 clamp 10 65536",
          "fault gw 1 clamp 10", "fault gw 1 ignore after",
          "writes gw 1 holding", "writes gw 1 holding 1 2"}) {
        const Command parsed = parse_command(line);
        EXPECT_NE(std::get_if<CommandError>(&parsed), nullptr) << line;
    }
}

TEST(SimCommand, WhatIsNotACommandSaysWhy) {
    for (const std::string_view line :
         {"", "set gw 256 holding 1 1", "set gw 1 holding 1 65536",
          "set gw 1 holding 65535 1 2", "fault gw 1 nothing",
          "fault gw 1 exception 256", "range gw 1 atomic holding 5 4",
          "listener gw stop_reading", "listener gw dance", "device gw 1 gap",
          "fault gw 1 silent times 0", "ramp gw 1 holding 1 1 0"}) {
        const Command command = parse_command(line);
        EXPECT_NE(std::get_if<CommandError>(&command), nullptr) << line;
    }
    const Command long_line = parse_command(std::string(5000, 'x'));
    EXPECT_NE(std::get_if<CommandError>(&long_line), nullptr);
}

// --- device ------------------------------------------------------------------

// A fault of `kind` with every member set.
Fault fault(Fault::Kind kind, std::uint32_t value = 0,
            std::optional<std::uint32_t> times = std::nullopt) {
    return Fault{.kind = kind,
                 .value = value,
                 .function = 0,
                 .addresses = std::nullopt,
                 .times = times};
}

std::vector<std::byte> answer_of(Device& device, const Request& request,
                                 std::uint64_t client = 1,
                                 std::int64_t now_ms = 0) {
    return device.reply(request, client, now_ms).frame;
}

TEST(SimDevice, ValuesAndTheGapPolicy) {
    Device device;
    const std::array<std::uint16_t, 2> values{10, 11};
    device.set(Table::HOLDING, 100, values);
    EXPECT_EQ(answer_of(device, holding(100, 2)),
              bytes({0, 7, 0, 0, 0, 7, 1, 3, 4, 0, 10, 0, 11}));
    // Unmapped 102: illegal by default, then zero, then a sentinel.
    EXPECT_EQ(answer_of(device, holding(100, 3)),
              bytes({0, 7, 0, 0, 0, 3, 1, 0x83, 0x02}));
    device.set_gap(Gap::ZERO, 0);
    EXPECT_EQ(answer_of(device, holding(102, 1)),
              bytes({0, 7, 0, 0, 0, 5, 1, 3, 2, 0, 0}));
    device.set_gap(Gap::SENTINEL, 0x8000);
    EXPECT_EQ(answer_of(device, holding(102, 1)),
              bytes({0, 7, 0, 0, 0, 5, 1, 3, 2, 0x80, 0}));
}

TEST(SimDevice, ARangeSplitsWriteOnlyAndSideEffects) {
    Device device;
    device.set_gap(Gap::ZERO, 0);
    device.add_range(Range{.kind = Range::Kind::ATOMIC,
                           .table = Table::HOLDING,
                           .first = 10,
                           .last = 11});
    device.add_range(Range{.kind = Range::Kind::WRITE_ONLY,
                           .table = Table::HOLDING,
                           .first = 20,
                           .last = 20});
    device.add_range(Range{.kind = Range::Kind::SIDE_EFFECT,
                           .table = Table::HOLDING,
                           .first = 30,
                           .last = 30});
    const std::array<std::uint16_t, 1> latch{5};
    device.set(Table::HOLDING, 30, latch);
    // A read of 11 alone splits the value 10..11.
    EXPECT_EQ(answer_of(device, holding(11, 1)).back(), std::byte{0x03});
    EXPECT_EQ(answer_of(device, holding(9, 4)).size(), 17U);
    EXPECT_EQ(answer_of(device, holding(20, 1)).back(), std::byte{0x02});
    // Read once per client, then 0 for that client; another client reads it.
    EXPECT_EQ(answer_of(device, holding(30, 1), 1).back(), std::byte{5});
    EXPECT_EQ(answer_of(device, holding(30, 1), 1).back(), std::byte{0});
    EXPECT_EQ(answer_of(device, holding(30, 1), 2).back(), std::byte{5});
    device.set(Table::HOLDING, 30, latch);
    EXPECT_EQ(answer_of(device, holding(30, 1), 1).back(), std::byte{5});
}

TEST(SimDevice, FaultsApplyInOrderAndCountTheirTimes) {
    Device device;
    device.set_gap(Gap::ZERO, 0);
    Fault refused = fault(Fault::Kind::EXCEPTION, 0x04, 1);
    refused.addresses = std::pair<std::uint16_t, std::uint16_t>{50, 60};
    device.add_fault(refused);
    device.add_fault(fault(Fault::Kind::DELAY, 200));
    EXPECT_EQ(answer_of(device, holding(0, 1)).size(), 11U);
    EXPECT_EQ(device.reply(holding(0, 1), 1, 0).delay_ms, 200U);
    EXPECT_EQ(answer_of(device, holding(55, 1)).back(), std::byte{0x04});
    // The exception was for one request only.
    EXPECT_EQ(device.reply(holding(55, 1), 1, 0).delay_ms, 200U);
    device.clear_faults();
    device.add_fault(fault(Fault::Kind::SILENT, 0, 1));
    EXPECT_EQ(device.reply(holding(0, 1), 1, 0).kind, Reply::Kind::SILENT);
    EXPECT_EQ(device.reply(holding(0, 1), 1, 0).kind, Reply::Kind::ANSWER);
}

TEST(SimDevice, FramesThatAreWrongOnPurpose) {
    Device device;
    device.set_gap(Gap::ZERO, 0);
    device.add_fault(fault(Fault::Kind::OTHER_TID, 0, 1));
    EXPECT_EQ(answer_of(device, holding(0, 1))[1], std::byte{8});
    device.add_fault(fault(Fault::Kind::OTHER_UNIT, 0, 1));
    EXPECT_EQ(answer_of(device, holding(0, 1))[6], std::byte{2});
    device.add_fault(fault(Fault::Kind::BROKEN, 0, 1));
    EXPECT_EQ(answer_of(device, holding(0, 1))[3], std::byte{1});
    // One data byte short, its byte count and length lowered to match: whole
    // as a frame, the wrong size for its request.
    device.add_fault(fault(Fault::Kind::SHORT, 0, 1));
    EXPECT_EQ(answer_of(device, holding(0, 2)),
              bytes({0, 7, 0, 0, 0, 6, 1, 3, 3, 0, 0, 0}));
    device.add_fault(fault(Fault::Kind::OVERSIZE, 0, 1));
    EXPECT_EQ(answer_of(device, holding(0, 1)).size(), 300U);
    device.add_fault(fault(Fault::Kind::CLOSE, 0, 1));
    EXPECT_EQ(device.reply(holding(0, 1), 1, 0).kind, Reply::Kind::CLOSE);
}

TEST(SimDevice, PacingAndValuesPerRequest) {
    Device device;
    device.set_gap(Gap::ZERO, 0);
    device.add_fault(fault(Fault::Kind::MAX_QUANTITY, 10));
    device.add_fault(fault(Fault::Kind::MIN_INTERVAL, 100));
    EXPECT_EQ(answer_of(device, holding(0, 11), 1, 0).back(), std::byte{0x03});
    EXPECT_EQ(answer_of(device, holding(0, 10), 1, 50).back(), std::byte{0x06});
    EXPECT_EQ(answer_of(device, holding(0, 10), 1, 200).size(), 29U);
}

TEST(SimDevice, ARestartIsSilentThenAnswersTheFirstValues) {
    Device device;
    const std::array<std::uint16_t, 1> first{1};
    const std::array<std::uint16_t, 1> later{2};
    device.set(Table::HOLDING, 0, first);
    device.set(Table::HOLDING, 0, later);
    device.restart(1000, 500);
    EXPECT_EQ(device.reply(holding(0, 1), 1, 1200).kind, Reply::Kind::SILENT);
    EXPECT_EQ(answer_of(device, holding(0, 1), 1, 1500).back(), std::byte{1});
}

TEST(SimDevice, ARampCountsWithTheClock) {
    Device device;
    device.ramp(Table::INPUT, 5, 3, 100);
    Request input = holding(5, 1);
    input.function = 4;
    EXPECT_EQ(answer_of(device, input, 1, 0).back(), std::byte{0});
    EXPECT_EQ(answer_of(device, input, 1, 250).back(), std::byte{6});
}

TEST(SimDevice, AReadPastTheLastAddressIsAnsweredIllegalValue) {
    Device device;
    device.set_gap(Gap::ZERO, 0);
    EXPECT_EQ(answer_of(device, holding(65535, 1)),
              bytes({0, 7, 0, 0, 0, 5, 1, 3, 2, 0, 0}));
    EXPECT_EQ(answer_of(device, holding(65535, 2)),
              bytes({0, 7, 0, 0, 0, 3, 1, 0x83, 0x03}));
}

TEST(SimDevice, AnUnsupportedFunctionIsIllegal) {
    const Device device;
    Request write = holding(0, 1);
    write.function = 6;
    EXPECT_EQ(device.unsupported(write, 0).frame,
              bytes({0, 7, 0, 0, 0, 3, 1, 0x86, 0x01}));
}

// --- options -----------------------------------------------------------------

// A function 16 write of `values` from `address`, or function 6 of one.
Request write_of(std::uint16_t address,
                 std::initializer_list<std::uint16_t> values,
                 std::uint8_t function = 16) {
    Request request{.transaction_id = 3,
                    .unit_id = 1,
                    .function = function,
                    .address = address,
                    .quantity = static_cast<std::uint16_t>(values.size())};
    if (function == 6) {
        request.value = *values.begin();
        return request;
    }
    std::size_t next = 0;
    for (const std::uint16_t value : values) {
        request.data.at(next++) = static_cast<std::byte>(value >> 8U);
        request.data.at(next++) = static_cast<std::byte>(value & 0xFFU);
    }
    request.byte_count = static_cast<std::uint8_t>(next);
    return request;
}

// The values the device holds from `address`, `count` registers.
std::vector<std::byte> read_of(Device& device, std::uint16_t address,
                               std::uint16_t count, std::int64_t now_ms = 0) {
    return answer_of(device, holding(address, count), 1, now_ms);
}

// A write is applied, answered with its echo and counted per register;
// a coil write sets the coil.
TEST(SimDevice, AWriteIsAppliedAnsweredAndCounted) {
    Device device;
    device.set_gap(Gap::ZERO, 0);
    const std::vector<std::byte> answer =
        answer_of(device, write_of(1, {0x000A, 0x0102}));
    EXPECT_EQ(answer, bytes({0, 3, 0, 0, 0, 6, 1, 16, 0, 1, 0, 2}));
    EXPECT_EQ(read_of(device, 1, 2),
              bytes({0, 7, 0, 0, 0, 7, 1, 3, 4, 0x00, 0x0A, 0x01, 0x02}));
    (void)answer_of(device, write_of(1, {7}, 6));
    EXPECT_EQ(device.writes(Table::HOLDING, 1), 2U);
    EXPECT_EQ(device.writes(Table::HOLDING, 2), 1U);
    EXPECT_EQ(device.writes(Table::HOLDING, 3), 0U);
    const Request coil{.transaction_id = 4,
                       .unit_id = 1,
                       .function = 5,
                       .address = 4,
                       .quantity = 1,
                       .value = 0xFF00};
    (void)answer_of(device, coil);
    const Request read_coil{.transaction_id = 5,
                            .unit_id = 1,
                            .function = 1,
                            .address = 4,
                            .quantity = 1};
    EXPECT_EQ(answer_of(device, read_coil).back(), std::byte{1});
}

// Where a write is refused: an address the device does not have (02), part
// of an atomic range (03, the wrong quantity), a malformed write (03). A
// write-only range is written, and never read.
TEST(SimDevice, AWriteIsRefusedWhereTheDeviceHasNoPlaceForIt) {
    Device device;
    const std::array<std::uint16_t, 4> values{0, 0, 0, 0};
    device.set(Table::HOLDING, 10, values);
    EXPECT_EQ(answer_of(device, write_of(20, {1})).back(), std::byte{0x02});
    device.add_range(Range{.kind = Range::Kind::ATOMIC,
                           .table = Table::HOLDING,
                           .first = 11,
                           .last = 12});
    EXPECT_EQ(answer_of(device, write_of(12, {1, 2})).back(), std::byte{0x03});
    EXPECT_EQ(answer_of(device, write_of(11, {1, 2})).size(), 12U);
    Request malformed = write_of(10, {1});
    malformed.malformed = true;
    EXPECT_EQ(answer_of(device, malformed).back(), std::byte{0x03});
    device.add_range(Range{.kind = Range::Kind::WRITE_ONLY,
                           .table = Table::HOLDING,
                           .first = 30,
                           .last = 30});
    EXPECT_EQ(answer_of(device, write_of(30, {5})).size(), 12U);
    EXPECT_EQ(read_of(device, 30, 1).back(), std::byte{0x02});
}

// The write faults of DI 14, item 8: ignore, clamp, apply late, refuse,
// busy, and a list applied in part (`after`).
TEST(SimDevice, WriteFaults) {
    Device device;
    device.set_gap(Gap::ZERO, 0);
    device.add_fault(fault(Fault::Kind::IGNORE, 0, 1));
    EXPECT_EQ(answer_of(device, write_of(1, {9})).size(), 12U);
    EXPECT_EQ(read_of(device, 1, 1).back(), std::byte{0});
    EXPECT_EQ(device.writes(Table::HOLDING, 1), 1U);  // counted all the same
    Fault clamp = fault(Fault::Kind::CLAMP, 100, 1);
    clamp.low = 10;
    device.add_fault(clamp);
    (void)answer_of(device, write_of(1, {500, 3}));
    EXPECT_EQ(read_of(device, 1, 2),
              bytes({0, 7, 0, 0, 0, 7, 1, 3, 4, 0, 100, 0, 10}));
    device.add_fault(fault(Fault::Kind::APPLY_LATE, 50, 1));
    (void)answer_of(device, write_of(1, {77}), 1, 1000);
    EXPECT_EQ(read_of(device, 1, 1, 1049).back(), std::byte{100});
    EXPECT_EQ(read_of(device, 1, 1, 1050).back(), std::byte{77});
    device.add_fault(fault(Fault::Kind::EXCEPTION, 0x04, 1));
    EXPECT_EQ(answer_of(device, write_of(1, {1})).back(), std::byte{0x04});
    Fault silent_after = fault(Fault::Kind::SILENT);
    silent_after.function = 16;
    silent_after.after = 1;
    device.add_fault(silent_after);
    EXPECT_EQ(device.reply(write_of(2, {2}), 1, 0).kind, Reply::Kind::ANSWER);
    EXPECT_EQ(device.reply(write_of(3, {3}), 1, 0).kind, Reply::Kind::SILENT);
    // A read is no write: the fault of function 16 leaves it alone.
    EXPECT_EQ(device.reply(holding(2, 1), 1, 0).kind, Reply::Kind::ANSWER);
}

// An echo of another address, or another value or quantity, than the
// request's (D-285): the write is applied all the same.
TEST(SimDevice, AnEchoOfAnotherAddressOrValue) {
    Device device;
    device.set_gap(Gap::ZERO, 0);
    device.add_fault(fault(Fault::Kind::ECHO_ADDRESS, 0, 1));
    EXPECT_EQ(answer_of(device, write_of(1, {9}, 6)),
              bytes({0, 3, 0, 0, 0, 6, 1, 6, 0, 2, 0, 9}));
    EXPECT_EQ(read_of(device, 1, 1).back(), std::byte{9});
    device.add_fault(fault(Fault::Kind::ECHO_VALUE, 0, 1));
    EXPECT_EQ(answer_of(device, write_of(1, {9}, 6)),
              bytes({0, 3, 0, 0, 0, 6, 1, 6, 0, 1, 0, 10}));
    device.add_fault(fault(Fault::Kind::ECHO_VALUE, 0, 1));
    EXPECT_EQ(answer_of(device, write_of(1, {4, 5})),
              bytes({0, 3, 0, 0, 0, 6, 1, 16, 0, 1, 0, 3}));
    EXPECT_EQ(read_of(device, 1, 2),
              bytes({0, 7, 0, 0, 0, 7, 1, 3, 4, 0, 4, 0, 5}));
}

// A restart drops the writes still to be applied late.
TEST(SimDevice, ARestartDropsALateWrite) {
    Device device;
    const std::array<std::uint16_t, 1> first{5};
    device.set(Table::HOLDING, 1, first);
    device.add_fault(fault(Fault::Kind::APPLY_LATE, 100));
    (void)answer_of(device, write_of(1, {9}), 1, 0);
    device.restart(10, 0);
    EXPECT_EQ(read_of(device, 1, 1, 200).back(), std::byte{5});
}

TEST(SimOptions, ListenersControlAndMap) {
    std::string why;
    const std::vector<std::string_view> arguments{
        "--listen",     "a",
        "--listen",     "b:1502",
        "--listen",     "c:192.0.2.10:502",
        "--listen-rtu", "d:192.0.2.11:0",
        "--control",    "/tmp/c",
        "--map",        "m.txt"};
    const std::optional<Options> options = parse_options(arguments, why);
    ASSERT_TRUE(options.has_value()) << why;
    const Options parsed = options.value_or(Options{});
    EXPECT_EQ(parsed.server.listeners,
              (std::vector<std::string>{"a", "b", "c", "d"}));
    EXPECT_EQ(parsed.server.ports,
              (std::vector<std::uint16_t>{0, 1502, 502, 0}));
    // Host order; 127.0.0.1 unless given (D-293).
    EXPECT_EQ(parsed.server.addresses,
              (std::vector<std::uint32_t>{0x7F00'0001U, 0x7F00'0001U,
                                          0xC000'020AU, 0xC000'020BU}));
    EXPECT_EQ(parsed.server.framings,
              (std::vector<Framing>{Framing::TCP, Framing::TCP, Framing::TCP,
                                    Framing::RTU}));
    EXPECT_EQ(parsed.server.control_path, "/tmp/c");
    EXPECT_EQ(parsed.map_file, "m.txt");
}

TEST(SimOptions, WhatIsNotAValidCommandLine) {
    std::string why;
    for (const std::vector<std::string_view>& bad :
         {std::vector<std::string_view>{},
          std::vector<std::string_view>{"--listen", "a", "--listen", "a"},
          std::vector<std::string_view>{"--listen", "a:70000"},
          std::vector<std::string_view>{"--listen", "a:192.0.2:502"},
          std::vector<std::string_view>{"--listen", "a:192.0.2.256:502"},
          std::vector<std::string_view>{"--listen", "a::502"},
          std::vector<std::string_view>{"--listen", "a:192.0.2.10:"},
          std::vector<std::string_view>{"--listen", "a:192.0.2.10:x"},
          std::vector<std::string_view>{"--listen", "a:::1:502"},
          std::vector<std::string_view>{"--listen-rtu", "a:host:502"},
          std::vector<std::string_view>{"--listen", "a b"},
          std::vector<std::string_view>{"--listen"},
          std::vector<std::string_view>{"--listen", "a", "--frobnicate"}}) {
        EXPECT_FALSE(parse_options(bad, why).has_value());
    }
}

// Every refusal of an option starts with the option and its value, the
// older ones included; a missing value names the option, and an unknown
// option is named.
TEST(SimOptions, ARefusalNamesTheOptionAndItsValue) {
    struct Refused {
        std::vector<std::string_view> arguments;
        std::string_view reason;
    };
    for (const Refused& bad : {
             Refused{{"--listen", "a b"},
                     "--listen a b: not a listener name: a b"},
             Refused{{"--listen-rtu", "a b:502"},
                     "--listen-rtu a b:502: not a listener name: a b"},
             Refused{{"--pty", "a b"}, "--pty a b: not a listener name: a b"},
             Refused{{"--listen", "a", "--listen", "a:502"},
                     "--listen a:502: listener a given twice"},
             Refused{{"--listen", "a", "--pty", "a"},
                     "--pty a: listener a given twice"},
             Refused{{"--listen"}, "--listen: no value after it"},
             Refused{{"--listen", "a", "--listen-rtu"},
                     "--listen-rtu: no value after it"},
             Refused{{"--listen", "a", "--pty"}, "--pty: no value after it"},
             Refused{{"--listen", "a", "--control"},
                     "--control: no value after it"},
             Refused{{"--listen", "a", "--map"}, "--map: no value after it"},
             Refused{{"--listen", "a", "--frobnicate"},
                     "unknown option: --frobnicate"},
         }) {
        std::string why;
        EXPECT_FALSE(parse_options(bad.arguments, why).has_value())
            << bad.reason;
        EXPECT_EQ(why, bad.reason);
    }
}

// A `--listen`-style option the parser must refuse, and the part of the
// reason that says why.
struct BadListen {
    std::string_view option;
    std::string_view value;
    std::string_view reason;
};

// Expects `bad` to be refused with its reason, naming the value.
void expect_refused(const BadListen& bad) {
    std::string why;
    const std::vector<std::string_view> arguments{bad.option, bad.value};
    EXPECT_FALSE(parse_options(arguments, why).has_value()) << bad.value;
    EXPECT_NE(why.find(bad.reason), std::string::npos)
        << bad.value << ": " << why;
    EXPECT_NE(why.find(bad.value), std::string::npos)
        << bad.value << ": " << why;
}

// `--listen NAME:ADDRESS:PORT` is read one way only (D-293): NAME up to the
// first colon, PORT after the last, IPv4 between; each malformed form is
// refused with a reason that says what is wrong.
TEST(SimOptions, AListenAddressIsParsedOneWayOnly) {
    for (const BadListen& bad : {
             // A missing port.
             BadListen{"--listen",
                       "a:192.0.2.10:", "no port after the address"},
             BadListen{"--listen", "a:192.0.2.10", "an address needs a port"},
             BadListen{"--listen", "a:", "not a port"},
             // A bad address, or one that is not IPv4.
             BadListen{"--listen", "a:192.0.2:502",
                       "not an IPv4 address: 192.0.2"},
             BadListen{"--listen", "a:192.0.2.256:502", "not an IPv4 address"},
             BadListen{"--listen", "a::502", "not an IPv4 address"},
             BadListen{"--listen", "a:::1:502", "not an IPv4 address: ::1"},
             BadListen{"--listen-rtu", "a:host:502",
                       "not an IPv4 address: host"},
             // A port out of range, or not a number.
             BadListen{"--listen", "a:192.0.2.10:65536",
                       "not a port (0 to 65,535)"},
             BadListen{"--listen", "a:192.0.2.10:-1", "not a port"},
             BadListen{"--listen", "a:192.0.2.10:5x", "not a port"},
             // An empty name.
             BadListen{"--listen", ":192.0.2.10:502", "no listener name"},
             BadListen{"--listen", ":502", "no listener name"},
             // A NUL in the host, which would end the text inet_pton
             // reads at 192.0.2.10.
             BadListen{"--listen", std::string_view("a:192.0.2.10\0x:502", 18),
                       "not an IPv4 address"},
         }) {
        expect_refused(bad);
    }
    // The edges that are taken.
    std::string why;
    const std::vector<std::string_view> edges{"--listen", "a:0.0.0.0:0",
                                              "--listen", "b:192.0.2.11:65535"};
    const std::optional<Options> taken = parse_options(edges, why);
    ASSERT_TRUE(taken.has_value()) << why;
    EXPECT_EQ(taken.value_or(Options{}).server.ports,
              (std::vector<std::uint16_t>{0, 65535}));
}

}  // namespace
}  // namespace scada::modbus_sim
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
