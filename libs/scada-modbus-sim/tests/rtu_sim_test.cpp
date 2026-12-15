// Unit tests of the simulator's RTU framing (driver interface contract 14;
// D-288): the request parse split by length and CRC, the re-framing of
// answers, each fault on the RTU wire, the delivery faults `noise` and
// `split`, and the command line of RTU listeners and pseudo-terminals. The
// expected frames are written out byte by byte, their CRCs computed apart
// from the simulator's code.

#include "scada/modbus_sim/command.h"
#include "scada/modbus_sim/device.h"
#include "scada/modbus_sim/frame.h"
#include "scada/modbus_sim/options.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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

// True when every proper prefix of `frame` needs more.
::testing::AssertionResult every_prefix_needs_more(
    std::span<const std::byte> frame) {
    for (std::size_t have = 0; have < frame.size(); ++have) {
        if (parse_rtu_request(frame.first(have)).kind !=
            Parsed::Kind::NEED_MORE) {
            return ::testing::AssertionFailure() << "at " << have << " bytes";
        }
    }
    return ::testing::AssertionSuccess();
}

Request holding(std::uint16_t address, std::uint16_t quantity) {
    return Request{
        .unit_id = 1, .function = 3, .address = address, .quantity = quantity};
}

// A device of unit 1 with holding registers 100 and 101 set.
Device device_with_values() {
    Device device;
    const std::vector<std::uint16_t> values{0x1234, 0x5678};
    device.set(Table::HOLDING, 100, values);
    return device;
}

Fault fault_of(Fault::Kind kind, std::uint32_t value = 0) {
    Fault fault;
    fault.kind = kind;
    fault.value = value;
    fault.times = 1;
    return fault;
}

// What `device` puts on the RTU wire for a read of 100 and 101.
std::vector<std::byte> rtu_wire(Device& device) {
    const Request request = holding(100, 2);
    return wire_bytes(device.reply(request, 1, 0), request, Framing::RTU);
}

DeviceCommand device_command(std::string_view line) {
    const Command parsed = parse_command(line);
    const auto* command = std::get_if<DeviceCommand>(&parsed);
    EXPECT_NE(command, nullptr) << line;
    return command != nullptr ? *command : DeviceCommand{};
}

// --- the CRC and the request parse -----------------------------------------

TEST(SimRtuFrame, TheCrcIsTheCheckValueAndTheSpecificationsExample) {
    const std::string_view check = "123456789";
    EXPECT_EQ(rtu_crc(std::as_bytes(std::span(check.data(), check.size()))),
              0x4B37U);
    // The read of the Modbus serial line specification's example: CRC 0x8776,
    // sent 76 87.
    EXPECT_EQ(rtu_crc(bytes({0x11, 0x03, 0x00, 0x6B, 0x00, 0x03})), 0x8776U);
}

TEST(SimRtuFrame, AReadParsesWholeOnlyWithItsCrc) {
    const std::vector<std::byte> read =
        bytes({0x11, 0x03, 0x00, 0x6B, 0x00, 0x03, 0x76, 0x87});
    EXPECT_TRUE(every_prefix_needs_more(read));
    std::vector<std::byte> more = read;
    more.push_back(std::byte{0x11});  // the next frame's first byte
    const Parsed parsed = parse_rtu_request(more);
    ASSERT_EQ(parsed.kind, Parsed::Kind::READ);
    EXPECT_EQ(parsed.length, 8U);
    EXPECT_EQ(parsed.request.unit_id, 0x11);
    EXPECT_EQ(parsed.request.function, 3);
    EXPECT_EQ(parsed.request.address, 0x6B);
    EXPECT_EQ(parsed.request.quantity, 3);
    EXPECT_EQ(parsed.request.transaction_id, 0);
}

TEST(SimRtuFrame, AReadWithAByteChangedIsBroken) {
    const std::vector<std::byte> read =
        bytes({0x11, 0x03, 0x00, 0x6B, 0x00, 0x03, 0x76, 0x87});
    for (const std::size_t place :
         {std::size_t{4}, std::size_t{6}, std::size_t{7}}) {
        std::vector<std::byte> damaged = read;
        damaged[place] ^= std::byte{0x01};
        EXPECT_EQ(parse_rtu_request(damaged).kind, Parsed::Kind::BROKEN)
            << place;
    }
}

TEST(SimRtuFrame, EachWriteParsesByItsLength) {
    const std::vector<std::byte> single =
        bytes({0x01, 0x06, 0x00, 0x01, 0x00, 0x03, 0x98, 0x0B});
    EXPECT_TRUE(every_prefix_needs_more(single));
    const Parsed one = parse_rtu_request(single);
    ASSERT_EQ(one.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(one.length, 8U);
    EXPECT_EQ(one.request.address, 1);
    EXPECT_EQ(one.request.value, 3);
    const Parsed coil = parse_rtu_request(
        bytes({0x01, 0x05, 0x00, 0x07, 0xFF, 0x00, 0x3D, 0xFB}));
    ASSERT_EQ(coil.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(write_values(coil.request), std::vector<std::uint16_t>{1});
    const std::vector<std::byte> many =
        bytes({0x01, 0x10, 0x00, 0x64, 0x00, 0x02, 0x04, 0x12, 0x34, 0x56, 0x78,
               0x8F, 0x40});
    EXPECT_TRUE(every_prefix_needs_more(many));
    const Parsed registers = parse_rtu_request(many);
    ASSERT_EQ(registers.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(registers.length, 13U);
    EXPECT_EQ(write_values(registers.request),
              (std::vector<std::uint16_t>{0x1234, 0x5678}));
    const Parsed coils = parse_rtu_request(
        bytes({0x01, 0x0F, 0x00, 0x07, 0x00, 0x03, 0x01, 0x05, 0xFA, 0x94}));
    ASSERT_EQ(coils.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(write_values(coils.request),
              (std::vector<std::uint16_t>{1, 0, 1}));
}

TEST(SimRtuFrame, AByteCountThatMakesTheFrameLongerThan256IsBroken) {
    // 9 bytes and 248 of data: 257. Known at the byte count, the 7th byte.
    EXPECT_EQ(
        parse_rtu_request(bytes({0x01, 0x10, 0x00, 0x00, 0x00, 0x7C, 0xF8}))
            .kind,
        Parsed::Kind::BROKEN);
    // 247 of data: 256, still a frame; waited for.
    EXPECT_EQ(
        parse_rtu_request(bytes({0x01, 0x10, 0x00, 0x00, 0x00, 0x7B, 0xF7}))
            .kind,
        Parsed::Kind::NEED_MORE);
}

TEST(SimRtuFrame, AnotherFunctionIsUnsupportedAtTheFirstCrcThatFits) {
    // Function 43 (encapsulated interface), CRC 70 77.
    const std::vector<std::byte> other =
        bytes({0x01, 0x2B, 0x0E, 0x01, 0x00, 0x70, 0x77});
    EXPECT_TRUE(every_prefix_needs_more(other));
    const Parsed parsed = parse_rtu_request(other);
    ASSERT_EQ(parsed.kind, Parsed::Kind::UNSUPPORTED);
    EXPECT_EQ(parsed.length, 7U);
    EXPECT_EQ(parsed.request.function, 0x2B);
    // No CRC that fits within 256 bytes: not a frame.
    std::vector<std::byte> noise(256, std::byte{0x2B});
    EXPECT_EQ(parse_rtu_request(noise).kind, Parsed::Kind::BROKEN);
}

TEST(SimRtuFrame, TheParseOfAFramingIsThatFramings) {
    const std::vector<std::byte> read =
        bytes({0x01, 0x03, 0x00, 0x64, 0x00, 0x02, 0x85, 0xD4});
    EXPECT_EQ(parse_request(Framing::RTU, read).kind, Parsed::Kind::READ);
    // As Modbus TCP its protocol id is 0x0064: not a frame.
    EXPECT_EQ(parse_request(Framing::TCP, read).kind, Parsed::Kind::BROKEN);
}

// --- answers on the RTU wire ------------------------------------------------

TEST(SimRtuWire, AnAnswerIsItsUnitAndPduAndTheirCrc) {
    // The specification's answer of three registers.
    EXPECT_EQ(to_rtu(bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x11, 0x03,
                            0x06, 0xAE, 0x41, 0x56, 0x52, 0x43, 0x40}),
                     false),
              bytes({0x11, 0x03, 0x06, 0xAE, 0x41, 0x56, 0x52, 0x43, 0x40, 0x49,
                     0xAD}));
    Device device = device_with_values();
    EXPECT_EQ(rtu_wire(device),
              bytes({0x01, 0x03, 0x04, 0x12, 0x34, 0x56, 0x78, 0x81, 0x07}));
    // An exception: illegal address (02) for a register not mapped.
    const Request unmapped = holding(7, 1);
    EXPECT_EQ(wire_bytes(device.reply(unmapped, 1, 0), unmapped, Framing::RTU),
              bytes({0x01, 0x83, 0x02, 0xC0, 0xF1}));
    EXPECT_TRUE(to_rtu(bytes({0, 0, 0, 0, 0, 2, 1}), false).empty());
}

TEST(SimRtuWire, AWriteIsEchoedInRtu) {
    Device device = device_with_values();
    const Parsed write =
        parse_rtu_request(bytes({0x01, 0x10, 0x00, 0x64, 0x00, 0x02, 0x04, 0x12,
                                 0x34, 0x56, 0x78, 0x8F, 0x40}));
    ASSERT_EQ(write.kind, Parsed::Kind::WRITE);
    const Reply reply = device.reply(write.request, 1, 0);
    EXPECT_EQ(wire_bytes(reply, write.request, Framing::RTU),
              bytes({0x01, 0x10, 0x00, 0x64, 0x00, 0x02, 0x00, 0x17}));
}

TEST(SimRtuWire, ABrokenFaultInvertsTheCrc) {
    Device device = device_with_values();
    device.add_fault(fault_of(Fault::Kind::BROKEN));
    // The busy exception `01 83 06`, whose CRC is C1 32, with both CRC
    // bytes inverted: the frame is whole, and its CRC wrong.
    EXPECT_EQ(rtu_wire(device), bytes({0x01, 0x83, 0x06, 0x3E, 0xCD}));
}

TEST(SimRtuWire, AnOversizeFaultIs300BytesWithAByteCountOf255) {
    Device device = device_with_values();
    device.add_fault(fault_of(Fault::Kind::OVERSIZE));
    const std::vector<std::byte> wire = rtu_wire(device);
    ASSERT_EQ(wire.size(), 300U);
    EXPECT_EQ(wire[0], std::byte{0x01});
    EXPECT_EQ(wire[1], std::byte{0x03});
    EXPECT_EQ(wire[2], std::byte{0xFF});
}

TEST(SimRtuWire, AnotherUnitAndAShortAnswerKeepTheirCrcRight) {
    Device device = device_with_values();
    device.add_fault(fault_of(Fault::Kind::OTHER_UNIT));
    EXPECT_EQ(rtu_wire(device),
              bytes({0x02, 0x03, 0x04, 0x12, 0x34, 0x56, 0x78, 0xB2, 0x07}));
    // One data byte short, its byte count lowered to match: a frame whole in
    // itself, of the wrong size for its request.
    device.add_fault(fault_of(Fault::Kind::SHORT));
    const std::vector<std::byte> wire = rtu_wire(device);
    ASSERT_EQ(wire.size(), 8U);
    EXPECT_EQ(wire[2], std::byte{0x03});
    const std::uint16_t crc = rtu_crc(std::span(wire).first(6));
    EXPECT_EQ(std::to_integer<unsigned>(wire[6]), crc & 0xFFU);
    EXPECT_EQ(std::to_integer<unsigned>(wire[7]), crc >> 8U);
}

TEST(SimRtuWire, NoiseComesBeforeTheAnswerInEitherFraming) {
    Device device = device_with_values();
    device.add_fault(fault_of(Fault::Kind::NOISE, 3));
    EXPECT_EQ(rtu_wire(device), bytes({0x00, 0x00, 0x00, 0x01, 0x03, 0x04, 0x12,
                                       0x34, 0x56, 0x78, 0x81, 0x07}));
    device.add_fault(fault_of(Fault::Kind::NOISE, 2));
    const Request request = holding(100, 2);
    const std::vector<std::byte> tcp =
        wire_bytes(device.reply(request, 1, 0), request, Framing::TCP);
    ASSERT_EQ(tcp.size(), 2U + 13U);
    EXPECT_EQ(tcp[0], std::byte{0x00});
    EXPECT_EQ(tcp[1], std::byte{0x00});
    EXPECT_EQ(tcp[2 + 6], std::byte{0x01});  // the unit id after the noise
}

// `noise BYTES VALUE` writes VALUE: the requested unit's id before its
// answer reads as that unit with a wrong function (#106, r-3b).
TEST(SimRtuWire, NoiseOfAGivenByteWritesThatByte) {
    Device device = device_with_values();
    Fault noise = fault_of(Fault::Kind::NOISE, 1);
    noise.noise_byte = 0x01;
    device.add_fault(noise);
    EXPECT_EQ(rtu_wire(device), bytes({0x01, 0x01, 0x03, 0x04, 0x12, 0x34, 0x56,
                                       0x78, 0x81, 0x07}));
}

TEST(SimRtuWire, ASplitFaultSetsThePiecesAndLeavesTheFrame) {
    Device device = device_with_values();
    Fault split = fault_of(Fault::Kind::SPLIT, 20);
    split.piece = 3;
    device.add_fault(split);
    const Request request = holding(100, 2);
    const Reply reply = device.reply(request, 1, 0);
    EXPECT_EQ(reply.piece, 3U);
    EXPECT_EQ(reply.piece_gap_ms, 20U);
    EXPECT_EQ(wire_bytes(reply, request, Framing::RTU),
              bytes({0x01, 0x03, 0x04, 0x12, 0x34, 0x56, 0x78, 0x81, 0x07}));
    // And on a write.
    device.add_fault(split);
    const Parsed write = parse_rtu_request(
        bytes({0x01, 0x06, 0x00, 0x64, 0x00, 0x03, 0x88, 0x14}));
    ASSERT_EQ(write.kind, Parsed::Kind::WRITE);
    EXPECT_EQ(device.reply(write.request, 1, 0).piece, 3U);
}

// --- commands and the command line -----------------------------------------

TEST(SimRtuCommand, NoiseAndSplitParse) {
    const DeviceCommand noise = device_command("fault bus 1 noise 4 times 2");
    EXPECT_EQ(noise.fault.kind, Fault::Kind::NOISE);
    EXPECT_EQ(noise.fault.value, 4U);
    EXPECT_EQ(noise.fault.times, 2U);
    EXPECT_EQ(noise.fault.noise_byte, 0U);
    const DeviceCommand valued =
        device_command("fault bus 1 noise 1 7 function 3");
    EXPECT_EQ(valued.fault.value, 1U);
    EXPECT_EQ(valued.fault.noise_byte, 7U);
    EXPECT_EQ(valued.fault.function, 3U);
    const DeviceCommand split = device_command("fault bus 1 split 3 20");
    EXPECT_EQ(split.fault.kind, Fault::Kind::SPLIT);
    EXPECT_EQ(split.fault.piece, 3U);
    EXPECT_EQ(split.fault.value, 20U);
}

TEST(SimRtuCommand, NoiseOrSplitOfTheWrongShapeSaysWhy) {
    for (const std::string_view line :
         {"fault bus 1 noise", "fault bus 1 noise 257",
          "fault bus 1 noise 1 256", "fault bus 1 split 3",
          "fault bus 1 split 0 20", "fault bus 1 split 257 20",
          "fault bus 1 split 3 60001"}) {
        const Command parsed = parse_command(line);
        EXPECT_NE(std::get_if<CommandError>(&parsed), nullptr) << line;
    }
}

TEST(SimRtuOptions, RtuListenersAndPseudoTerminals) {
    std::string why;
    const std::vector<std::string_view> arguments{
        "--listen", "gw", "--listen-rtu", "gwr:1502", "--pty", "bus"};
    const std::optional<Options> options = parse_options(arguments, why);
    ASSERT_TRUE(options.has_value()) << why;
    const Options parsed = options.value_or(Options{});
    EXPECT_EQ(parsed.server.listeners, (std::vector<std::string>{"gw", "gwr"}));
    EXPECT_EQ(parsed.server.ports, (std::vector<std::uint16_t>{0, 1502}));
    EXPECT_EQ(parsed.server.framings,
              (std::vector<Framing>{Framing::TCP, Framing::RTU}));
    EXPECT_EQ(parsed.server.ptys, (std::vector<std::string>{"bus"}));
    // A pty alone is enough.
    const std::vector<std::string_view> pty_only{"--pty", "bus"};
    EXPECT_TRUE(parse_options(pty_only, why).has_value()) << why;
}

TEST(SimRtuOptions, ANameIsUsedOnceAcrossListenersAndPtys) {
    std::string why;
    for (const std::vector<std::string_view>& bad :
         {std::vector<std::string_view>{"--pty", "a", "--listen", "a"},
          std::vector<std::string_view>{"--listen-rtu", "a", "--pty", "a"},
          std::vector<std::string_view>{"--pty", "a", "--pty", "a"},
          std::vector<std::string_view>{"--pty", "a b"},
          std::vector<std::string_view>{"--pty"},
          std::vector<std::string_view>{"--listen-rtu", "a:70000"}}) {
        EXPECT_FALSE(parse_options(bad, why).has_value()) << bad.size();
    }
}

// `--pty-owner UID` (#106, r-3c): a user id from 0 to 2^32 - 2, given
// once, with at least one --pty.
TEST(SimRtuOptions, APtyOwnerIsAUserIdWithAPty) {
    std::string why;
    const std::vector<std::string_view> owned{"--pty", "bus", "--pty-owner",
                                              "65534"};
    const std::optional<Options> options = parse_options(owned, why);
    ASSERT_TRUE(options.has_value()) << why;
    EXPECT_EQ(options.value_or(Options{}).server.pty_owner,
              std::optional<std::uint32_t>{65534});
    const std::vector<std::string_view> highest{"--pty", "bus", "--pty-owner",
                                                "4294967294"};
    EXPECT_TRUE(parse_options(highest, why).has_value()) << why;
    const std::vector<std::string_view> unowned{"--pty", "bus"};
    EXPECT_FALSE(
        parse_options(unowned, why).value_or(Options{}).server.pty_owner);
}

// `arguments` are refused with the reason `reason`.
::testing::AssertionResult refused_with(
    const std::vector<std::string_view>& arguments, const std::string& reason) {
    std::string why;
    if (parse_options(arguments, why).has_value()) {
        return ::testing::AssertionFailure() << "accepted: " << reason;
    }
    if (why != reason) {
        return ::testing::AssertionFailure() << why << ", not " << reason;
    }
    return ::testing::AssertionSuccess();
}

// Each refusal of `--pty-owner` in the form of the other options: the
// option and its value, then the reason.
TEST(SimRtuOptions, APtyOwnerIsRefusedWithItsReason) {
    EXPECT_TRUE(refused_with({"--pty", "a", "--pty-owner", "4294967295"},
                             "--pty-owner 4294967295: not a user id"));
    EXPECT_TRUE(refused_with({"--pty", "a", "--pty-owner", "-1"},
                             "--pty-owner -1: not a user id"));
    EXPECT_TRUE(refused_with({"--pty", "a", "--pty-owner", "x"},
                             "--pty-owner x: not a user id"));
    EXPECT_TRUE(refused_with({"--pty", "a", "--pty-owner", ""},
                             "--pty-owner : not a user id"));
    EXPECT_TRUE(refused_with({"--pty", "a", "--pty-owner"},
                             "--pty-owner: no value after it"));
    EXPECT_TRUE(
        refused_with({"--pty", "a", "--pty-owner", "1", "--pty-owner", "2"},
                     "--pty-owner 2: --pty-owner given twice"));
    EXPECT_TRUE(refused_with({"--listen", "a", "--pty-owner", "1"},
                             "--pty-owner without a --pty"));
}

}  // namespace
}  // namespace scada::modbus_sim
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
