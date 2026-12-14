// Unit tests of the Modbus RTU frame (driver interface contract annex A,
// "Frame checks", and 7.2; D-288). The byte vectors are the request and
// answer examples of the public Modbus application protocol specification
// (unit 0x11), framed as RTU, with the CRC values the bitwise reference
// computes for them.

#include "crc_reference.h"
#include "scada/driver/protocol.h"
#include "scada/drv_modbus/frame.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the frames, addresses and quantities are the test data, each written out byte by byte beside the rule it checks
namespace scada::drv_modbus {
namespace {

using driver::FrameState;
using Kind = FrameState::Kind;
using test::crc16_bitwise;

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const unsigned value : values) {
        out.push_back(static_cast<std::byte>(value));
    }
    return out;
}

std::vector<std::byte> text(std::string_view chars) {
    std::vector<std::byte> out;
    for (const char one : chars) {
        out.push_back(static_cast<std::byte>(one));
    }
    return out;
}

// Holding registers 108 to 110 of unit 0x11.
constexpr ReadRequest HOLDING{.framing = FrameKind::RTU,
                              .transaction_id = 0,
                              .unit_id = 0x11,
                              .function = Function::READ_HOLDING_REGISTERS,
                              .address = 107,
                              .quantity = 3};

// Its answer: 0xAE41, 0x5652, 0x4340, and the CRC.
std::vector<std::byte> holding_answer() {
    return bytes(
        {0x11, 0x03, 0x06, 0xAE, 0x41, 0x56, 0x52, 0x43, 0x40, 0x49, 0xAD});
}

// `frame` with its CRC appended by the bitwise reference, low byte first.
std::vector<std::byte> with_crc(std::vector<std::byte> frame) {
    const std::uint16_t crc = crc16_bitwise(frame);
    frame.push_back(static_cast<std::byte>(crc & 0xFFU));
    frame.push_back(static_cast<std::byte>(crc >> 8U));
    return frame;
}

// True when every proper prefix of `frame` needs more, and never asks for
// bytes past the frame's length.
::testing::AssertionResult every_prefix_needs_more(
    const ExpectedAnswer& expected, std::span<const std::byte> frame) {
    for (std::size_t length = 0; length < frame.size(); ++length) {
        const FrameState state = rtu_frame_state(expected, frame.first(length));
        if (state.kind != Kind::NEED_MORE || state.need < 1 ||
            length + state.need > frame.size()) {
            return ::testing::AssertionFailure() << "at length " << length;
        }
    }
    return ::testing::AssertionSuccess();
}

TEST(RtuCrc, TheCheckValueAndTheSpecificationsFramesMatch) {
    // The catalogued check value of CRC-16/MODBUS.
    EXPECT_EQ(crc16(text("123456789")), 0x4B37U);
    EXPECT_EQ(crc16(bytes({0x02, 0x07})), 0x1241U);
    EXPECT_EQ(crc16(bytes({0x11, 0x03, 0x00, 0x6B, 0x00, 0x03})), 0x8776U);
    EXPECT_EQ(crc16({}), 0xFFFFU);
}

TEST(RtuCrc, TheTableGivesWhatTheBitwiseFormGives) {
    // Every byte value alone, and every prefix of a frame of every value.
    std::vector<std::byte> all;
    for (unsigned value = 0; value < 256; ++value) {
        const std::array<std::byte, 1> one{static_cast<std::byte>(value)};
        ASSERT_EQ(crc16(one), crc16_bitwise(one)) << value;
        all.push_back(static_cast<std::byte>(value));
    }
    for (std::size_t length = 0; length <= all.size(); ++length) {
        const auto prefix = std::span<const std::byte>(all).first(length);
        ASSERT_EQ(crc16(prefix), crc16_bitwise(prefix)) << length;
    }
}

TEST(RtuFrame, AReadRequestIsTheUnitThePduAndTheCrcLowByteFirst) {
    std::array<std::byte, 8> out{};
    ASSERT_EQ(read_request_bytes(FrameKind::RTU), 8U);
    ASSERT_EQ(encode_read(HOLDING, out), 8U);
    EXPECT_EQ(std::vector<std::byte>(out.begin(), out.end()),
              bytes({0x11, 0x03, 0x00, 0x6B, 0x00, 0x03, 0x76, 0x87}));
}

TEST(RtuFrame, ARequestIsNotWrittenIntoTooSmallABuffer) {
    std::array<std::byte, 7> out{};
    EXPECT_EQ(encode_read(HOLDING, out), 0U);
    EXPECT_EQ(out, (std::array<std::byte, 7>{}));
}

TEST(RtuFrame, EachWriteFunctionIsFramedWithItsCrc) {
    struct Case {
        WriteRequest request;
        std::vector<std::byte> frame;
    };
    WriteRequest coil{.framing = FrameKind::RTU,
                      .unit_id = 0x11,
                      .function = Function::WRITE_COIL,
                      .address = 0xAC,
                      .quantity = 1};
    coil.values[0] = COIL_ON;
    WriteRequest one{.framing = FrameKind::RTU,
                     .unit_id = 0x11,
                     .function = Function::WRITE_REGISTER,
                     .address = 1,
                     .quantity = 1};
    one.values[0] = 3;
    WriteRequest many{.framing = FrameKind::RTU,
                      .unit_id = 0x11,
                      .function = Function::WRITE_REGISTERS,
                      .address = 1,
                      .quantity = 2};
    many.values[0] = 0x000A;
    many.values[1] = 0x0102;
    const std::vector<Case> cases{
        {coil, bytes({0x11, 0x05, 0x00, 0xAC, 0xFF, 0x00, 0x4E, 0x8B})},
        {one, bytes({0x11, 0x06, 0x00, 0x01, 0x00, 0x03, 0x9A, 0x9B})},
        {many, bytes({0x11, 0x10, 0x00, 0x01, 0x00, 0x02, 0x04, 0x00, 0x0A,
                      0x01, 0x02, 0xC6, 0xF0})}};
    for (const Case& each : cases) {
        std::array<std::byte, MAX_RTU_FRAME_BYTES> out{};
        const std::size_t length = encode_write(each.request, out);
        ASSERT_EQ(length, each.frame.size());
        ASSERT_EQ(length, write_request_bytes(each.request));
        EXPECT_EQ(std::vector<std::byte>(out.begin(), out.begin() + length),
                  each.frame);
    }
}

TEST(RtuFrame, TheLargestRequestsAndAnswersFitIn256Bytes) {
    const WriteRequest many{.framing = FrameKind::RTU,
                            .unit_id = 1,
                            .function = Function::WRITE_REGISTERS,
                            .address = 0,
                            .quantity = MAX_WRITE_QUANTITY};
    EXPECT_EQ(write_request_bytes(many), 255U);
    EXPECT_EQ(read_answer_bytes(Function::READ_HOLDING_REGISTERS,
                                MAX_READ_REGISTERS, FrameKind::RTU),
              255U);
    EXPECT_EQ(
        read_answer_bytes(Function::READ_COILS, MAX_READ_BITS, FrameKind::RTU),
        255U);
    EXPECT_EQ(max_frame_bytes(FrameKind::RTU), 256U);
}

TEST(RtuFrameState, TheAnswerIsCompleteOnlyWhenWholeWithItsCrc) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    const std::vector<std::byte> answer = holding_answer();
    EXPECT_TRUE(every_prefix_needs_more(expected, answer));
    const FrameState whole = rtu_frame_state(expected, answer);
    EXPECT_EQ(whole.kind, Kind::COMPLETE);
    EXPECT_EQ(whole.length, answer.size());
    // Bytes after it are left to the caller.
    std::vector<std::byte> more = answer;
    more.push_back(std::byte{0x11});
    EXPECT_EQ(rtu_frame_state(expected, more).length, answer.size());
}

TEST(RtuFrameState, TheWholeAnswerParsesToItsData) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    // Held here: the parsed data is a view of it.
    const std::vector<std::byte> answer = holding_answer();
    const ReadAnswer parsed = parse_read_answer(expected, answer);
    ASSERT_EQ(parsed.kind, ReadAnswer::Kind::DATA);
    ASSERT_EQ(parsed.data.size(), 6U);
    EXPECT_EQ(register_at(parsed.data, 0), 0xAE41U);
    EXPECT_EQ(register_at(parsed.data, 2), 0x4340U);
}

TEST(RtuFrameState, AWrongCrcIsBrokenEitherByte) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    for (const std::size_t place : {std::size_t{9}, std::size_t{10}}) {
        std::vector<std::byte> answer = holding_answer();
        answer[place] ^= std::byte{0x01};
        EXPECT_EQ(rtu_frame_state(expected, answer).kind, Kind::BROKEN)
            << place;
        EXPECT_EQ(parse_read_answer(expected, answer).kind,
                  ReadAnswer::Kind::BROKEN);
    }
    // A data byte changed under the same CRC.
    std::vector<std::byte> answer = holding_answer();
    answer[4] ^= std::byte{0x80};
    EXPECT_EQ(rtu_frame_state(expected, answer).kind, Kind::BROKEN);
}

TEST(RtuFrameState, AnotherFunctionFromTheUnitIsBrokenAtItsSecondByte) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    // Function 4, and a noise byte, where 3 is expected.
    EXPECT_EQ(rtu_frame_state(expected, bytes({0x11, 0x04})).kind,
              Kind::BROKEN);
    EXPECT_EQ(rtu_frame_state(expected, bytes({0x11, 0x00})).kind,
              Kind::BROKEN);
    // Another exception form than the request's.
    EXPECT_EQ(rtu_frame_state(expected, bytes({0x11, 0x84})).kind,
              Kind::BROKEN);
}

TEST(RtuFrameState, AByteCountTheRequestDoesNotImplyIsBrokenAtItsThirdByte) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    EXPECT_EQ(rtu_frame_state(expected, bytes({0x11, 0x03})).kind,
              Kind::NEED_MORE);
    for (const unsigned count : {0U, 4U, 7U, 0xFFU}) {
        EXPECT_EQ(rtu_frame_state(expected, bytes({0x11, 0x03, count})).kind,
                  Kind::BROKEN)
            << count;
    }
}

TEST(RtuFrameState, AnExceptionIsFiveBytes) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    const std::vector<std::byte> exception =
        bytes({0x11, 0x83, 0x02, 0xC1, 0x34});
    EXPECT_EQ(rtu_frame_state(expected, std::span(exception).first(4)).kind,
              Kind::NEED_MORE);
    const FrameState state = rtu_frame_state(expected, exception);
    EXPECT_EQ(state.kind, Kind::COMPLETE);
    EXPECT_EQ(state.length, 5U);
    const ReadAnswer parsed = parse_read_answer(expected, exception);
    EXPECT_EQ(parsed.kind, ReadAnswer::Kind::EXCEPTION);
    EXPECT_EQ(parsed.exception, 2U);
}

TEST(RtuFrameState, AnotherUnitsFrameIsStaleOnlyWithItsCrcAtItsLength) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    // Unit 0x12's answer of one register (7): its own length, 7 bytes.
    const std::vector<std::byte> other =
        bytes({0x12, 0x03, 0x02, 0x00, 0x07, 0x7C, 0x45});
    EXPECT_TRUE(every_prefix_needs_more(expected, other));
    const FrameState stale = rtu_frame_state(expected, other);
    EXPECT_EQ(stale.kind, Kind::STALE);
    EXPECT_EQ(stale.length, 7U);
    // Its unit, for the `driver-stale-frame` record (DI 0.26).
    ASSERT_TRUE(stale.received_unit.has_value());
    EXPECT_EQ(*stale.received_unit, 0x12U);
    // With its CRC wrong it is noise.
    std::vector<std::byte> damaged = other;
    damaged[6] ^= std::byte{0x01};
    EXPECT_EQ(rtu_frame_state(expected, damaged).kind, Kind::BROKEN);
}

TEST(RtuFrameState, AnotherUnitsExceptionAndEchoAreStaleAtTheirFixedLengths) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    const std::vector<std::byte> exception =
        with_crc(bytes({0x12, 0x83, 0x02}));
    const FrameState state = rtu_frame_state(expected, exception);
    EXPECT_EQ(state.kind, Kind::STALE);
    EXPECT_EQ(state.length, 5U);
    EXPECT_EQ(state.received_unit, std::optional<std::uint32_t>{0x12});
    const std::vector<std::byte> echo =
        with_crc(bytes({0x12, 0x06, 0x00, 0x01, 0x00, 0x03}));
    EXPECT_EQ(rtu_frame_state(expected, echo).kind, Kind::STALE);
    EXPECT_EQ(rtu_frame_state(expected, echo).length, 8U);
}

// Another unit's read answer whose byte count implies more than 256 bytes
// is noise, known at its third byte; at exactly 256 it is waited for.
TEST(RtuFrameState, AnotherUnitsFrameLongerThan256BytesIsBroken) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    // 3 + 252 + 2 = 257 bytes.
    EXPECT_EQ(rtu_frame_state(expected, bytes({0x12, 0x03, 252})).kind,
              Kind::BROKEN);
    EXPECT_EQ(rtu_frame_state(expected, bytes({0x12, 0x03, 0xFF})).kind,
              Kind::BROKEN);
    // 3 + 251 + 2 = 256 bytes.
    const FrameState longest =
        rtu_frame_state(expected, bytes({0x12, 0x03, 251}));
    EXPECT_EQ(longest.kind, Kind::NEED_MORE);
    EXPECT_EQ(longest.need, 253U);  // the rest of the 256
}

TEST(RtuFrameState, AnotherUnitsFunctionOfNoKnownLengthIsBroken) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    for (const unsigned function : {0x00U, 0x07U, 0x2BU, 0x80U, 0x87U}) {
        EXPECT_EQ(rtu_frame_state(expected, bytes({0x12, function})).kind,
                  Kind::BROKEN)
            << function;
    }
}

TEST(RtuFrameState, AWritesAnswerIsItsEightByteEchoAndChecked) {
    WriteRequest one{.framing = FrameKind::RTU,
                     .unit_id = 0x11,
                     .function = Function::WRITE_REGISTER,
                     .address = 1,
                     .quantity = 1};
    one.values[0] = 3;
    const ExpectedAnswer expected = expected_answer(one);
    const std::vector<std::byte> echo =
        bytes({0x11, 0x06, 0x00, 0x01, 0x00, 0x03, 0x9A, 0x9B});
    EXPECT_TRUE(every_prefix_needs_more(expected, echo));
    EXPECT_EQ(rtu_frame_state(expected, echo).kind, Kind::COMPLETE);
    EXPECT_EQ(parse_write_answer(expected, echo).kind,
              WriteAnswer::Kind::ACCEPTED);
    // Another address echoed, with its CRC right: a late answer of another
    // write, not this one's.
    const std::vector<std::byte> other =
        with_crc(bytes({0x11, 0x06, 0x00, 0x02, 0x00, 0x03}));
    const WriteAnswer mismatch = parse_write_answer(expected, other);
    EXPECT_EQ(mismatch.kind, WriteAnswer::Kind::MISMATCH);
    EXPECT_EQ(mismatch.echo_address, 2U);
    // A read's parse refuses it.
    EXPECT_EQ(parse_read_answer(expected, echo).kind, ReadAnswer::Kind::BROKEN);
}

TEST(RtuFrameState, AnExpectationOfAnotherFramingIsBroken) {
    ReadRequest tcp = HOLDING;
    tcp.framing = FrameKind::TCP;
    EXPECT_EQ(rtu_frame_state(expected_answer(tcp), holding_answer()).kind,
              Kind::BROKEN);
    EXPECT_EQ(tcp_frame_state(expected_answer(HOLDING), holding_answer()).kind,
              Kind::BROKEN);
    EXPECT_EQ(rtu_frame_state(ExpectedAnswer{}, holding_answer()).kind,
              Kind::BROKEN);
    // The dispatch takes the expectation's framing.
    EXPECT_EQ(
        answer_frame_state(expected_answer(HOLDING), holding_answer()).kind,
        Kind::COMPLETE);
}

}  // namespace
}  // namespace scada::drv_modbus
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
