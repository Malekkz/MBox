// Unit tests of the Modbus TCP frame (driver interface contract annex A,
// "Frame checks"; D-241). The byte vectors follow the PDU examples of the
// public Modbus application protocol specification, wrapped in a TCP header.

#include "scada/drv_modbus/frame.h"
#include "scada/driver/protocol.h"

#include <gtest/gtest.h>

#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the frames, addresses and quantities are the test data, each written out byte by byte beside the rule it checks
namespace scada::drv_modbus {
namespace {

using driver::FrameState;
using Kind = FrameState::Kind;

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const unsigned value : values) {
        out.push_back(static_cast<std::byte>(value));
    }
    return out;
}

// Holding registers 108 to 110 of unit 17, transaction 0x1234.
constexpr ReadRequest HOLDING{.transaction_id = 0x1234,
                              .unit_id = 17,
                              .function = Function::READ_HOLDING_REGISTERS,
                              .address = 107,
                              .quantity = 3};

// Its answer: 0x022B, 0x0000, 0x0064.
std::vector<std::byte> holding_answer() {
    return bytes({0x12, 0x34, 0x00, 0x00, 0x00, 0x09, 17, 0x03, 0x06, 0x02,
                  0x2B, 0x00, 0x00, 0x00, 0x64});
}

TEST(Frame, AReadRequestIsTheHeaderAndTheFiveBytesOfItsPdu) {
    std::array<std::byte, READ_REQUEST_BYTES> out{};
    ASSERT_EQ(encode_read(HOLDING, out), READ_REQUEST_BYTES);
    EXPECT_EQ(std::vector<std::byte>(out.begin(), out.end()),
              bytes({0x12, 0x34, 0x00, 0x00, 0x00, 0x06, 17, 0x03, 0x00, 0x6B,
                     0x00, 0x03}));
}

TEST(Frame, EachReadFunctionGoesOnTheWireAsItsCode) {
    for (const Function function :
         {Function::READ_COILS, Function::READ_DISCRETE_INPUTS,
          Function::READ_HOLDING_REGISTERS, Function::READ_INPUT_REGISTERS}) {
        ReadRequest request = HOLDING;
        request.function = function;
        std::array<std::byte, READ_REQUEST_BYTES> out{};
        ASSERT_EQ(encode_read(request, out), READ_REQUEST_BYTES);
        EXPECT_EQ(std::to_integer<unsigned>(out[7]),
                  static_cast<unsigned>(function));
    }
}

TEST(Frame, AQuantityOutsideTheFunctionsLimitsIsNotEncoded) {
    std::array<std::byte, READ_REQUEST_BYTES> out{};
    const std::array<std::byte, READ_REQUEST_BYTES> untouched{};
    struct Case {
        Function function;
        std::uint16_t quantity;
        bool valid;
    };
    for (const Case& one : {Case{Function::READ_COILS, 0, false},
                            Case{Function::READ_COILS, 1, true},
                            Case{Function::READ_COILS, 2000, true},
                            Case{Function::READ_COILS, 2001, false},
                            Case{Function::READ_DISCRETE_INPUTS, 2000, true},
                            Case{Function::READ_DISCRETE_INPUTS, 2001, false},
                            Case{Function::READ_HOLDING_REGISTERS, 0, false},
                            Case{Function::READ_HOLDING_REGISTERS, 125, true},
                            Case{Function::READ_HOLDING_REGISTERS, 126, false},
                            Case{Function::READ_INPUT_REGISTERS, 125, true},
                            Case{Function::READ_INPUT_REGISTERS, 126, false}}) {
        ReadRequest request = HOLDING;
        request.address = 0;
        request.function = one.function;
        request.quantity = one.quantity;
        EXPECT_EQ(valid_read(request), one.valid) << one.quantity;
        EXPECT_EQ(encode_read(request, out),
                  one.valid ? READ_REQUEST_BYTES : 0U);
        if (!one.valid) {
            EXPECT_EQ(out, untouched);
        }
        out = {};
    }
}

TEST(Frame, ARangeThatEndsBeyondTheTableIsNotEncoded) {
    ReadRequest request = HOLDING;
    request.address = 65'535;
    request.quantity = 1;
    EXPECT_TRUE(valid_read(request));
    request.quantity = 2;
    EXPECT_FALSE(valid_read(request));
    request.address = 65'411;
    request.quantity = 125;
    EXPECT_TRUE(valid_read(request));
    request.address = 65'412;
    EXPECT_FALSE(valid_read(request));
}

TEST(Frame, AnUnknownFunctionIsNotEncoded) {
    ReadRequest request = HOLDING;
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): a value outside the enumeration is what the guard is for
    request.function = static_cast<Function>(5);
    std::array<std::byte, READ_REQUEST_BYTES> out{};
    EXPECT_EQ(encode_read(request, out), 0U);
}

TEST(Frame, AShortBufferIsNotWritten) {
    std::array<std::byte, READ_REQUEST_BYTES - 1> out{};
    EXPECT_EQ(encode_read(HOLDING, out), 0U);
    EXPECT_EQ(out, (std::array<std::byte, READ_REQUEST_BYTES - 1>{}));
}

TEST(Frame, TheAnswerLengthFollowsTheQuantity) {
    EXPECT_EQ(read_data_bytes(Function::READ_COILS, 1), 1U);
    EXPECT_EQ(read_data_bytes(Function::READ_COILS, 8), 1U);
    EXPECT_EQ(read_data_bytes(Function::READ_COILS, 9), 2U);
    EXPECT_EQ(read_data_bytes(Function::READ_DISCRETE_INPUTS, 2000), 250U);
    EXPECT_EQ(read_data_bytes(Function::READ_HOLDING_REGISTERS, 125), 250U);
    EXPECT_EQ(read_answer_bytes(Function::READ_INPUT_REGISTERS, 125), 259U);
    EXPECT_EQ(read_answer_bytes(Function::READ_COILS, 2000), 259U);
}

// Every prefix of `frame` needs more, and never more than the frame holds.
void expect_prefixes_need_more(const ExpectedAnswer& expected,
                               std::span<const std::byte> frame) {
    for (std::size_t have = 0; have < frame.size(); ++have) {
        const FrameState part = tcp_frame_state(expected, frame.first(have));
        EXPECT_EQ(part.kind, Kind::NEED_MORE) << have;
        EXPECT_GE(part.need, 1U);
        EXPECT_LE(have + part.need, frame.size()) << have;
    }
}

TEST(Frame, AWholeAnswerIsCompleteAndEveryPrefixNeedsMore) {
    const std::vector<std::byte> frame = holding_answer();
    const ExpectedAnswer expected = expected_answer(HOLDING);
    const FrameState whole = tcp_frame_state(expected, frame);
    EXPECT_EQ(whole.kind, Kind::COMPLETE);
    EXPECT_EQ(whole.length, frame.size());
    expect_prefixes_need_more(expected, frame);
}

TEST(Frame, BytesAfterTheFrameAreNotPartOfIt) {
    std::vector<std::byte> frame = holding_answer();
    const std::size_t length = frame.size();
    frame.push_back(std::byte{0x12});
    frame.push_back(std::byte{0x34});
    const FrameState state = tcp_frame_state(expected_answer(HOLDING), frame);
    EXPECT_EQ(state.kind, Kind::COMPLETE);
    EXPECT_EQ(state.length, length);
}

TEST(Frame, ARegisterAnswerParsesToItsData) {
    const std::vector<std::byte> frame = holding_answer();
    const ReadAnswer answer =
        parse_read_answer(expected_answer(HOLDING), frame);
    ASSERT_EQ(answer.kind, ReadAnswer::Kind::DATA);
    ASSERT_EQ(answer.data.size(), 6U);
    EXPECT_EQ(register_at(answer.data, 0), 0x022B);
    EXPECT_EQ(register_at(answer.data, 1), 0x0000);
    EXPECT_EQ(register_at(answer.data, 2), 0x0064);
}

TEST(Frame, ACoilAnswerParsesToItsBitsLeastSignificantFirst) {
    // Coils 20 to 38 of the specification's example: CD 6B 05.
    const ReadRequest coils{.transaction_id = 1,
                            .unit_id = 1,
                            .function = Function::READ_COILS,
                            .address = 19,
                            .quantity = 19};
    const std::vector<std::byte> frame = bytes(
        {0x00, 0x01, 0x00, 0x00, 0x00, 0x06, 1, 0x01, 0x03, 0xCD, 0x6B, 0x05});
    const ReadAnswer answer = parse_read_answer(expected_answer(coils), frame);
    ASSERT_EQ(answer.kind, ReadAnswer::Kind::DATA);
    const std::array<bool, 19> expected{
        true,  false, true,  true, false, false, true, true,  true, true,
        false, true,  false, true, true,  false, true, false, true};
    for (std::size_t index = 0; index < expected.size(); ++index) {
        EXPECT_EQ(bit_at(answer.data, index), expected.at(index)) << index;
    }
}

TEST(Frame, AnExceptionAnswerIsCompleteAndParsesToItsCode) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    for (const unsigned code : {0x01U, 0x02U, 0x03U, 0x04U, 0x06U, 0x0AU, 0x0BU,
                                0x00U, 0x7FU, 0xFFU}) {
        const std::vector<std::byte> frame =
            bytes({0x12, 0x34, 0x00, 0x00, 0x00, 0x03, 17, 0x83, code});
        const FrameState state = tcp_frame_state(expected, frame);
        EXPECT_EQ(state.kind, Kind::COMPLETE) << code;
        EXPECT_EQ(state.length, EXCEPTION_ANSWER_BYTES);
        const ReadAnswer answer = parse_read_answer(expected, frame);
        ASSERT_EQ(answer.kind, ReadAnswer::Kind::EXCEPTION);
        EXPECT_EQ(answer.exception, code);
    }
}

TEST(Frame, AnotherTransactionIdIsStaleOnceWhole) {
    std::vector<std::byte> frame = holding_answer();
    frame[1] = std::byte{0x33};  // transaction 0x1233: the request before
    const ExpectedAnswer expected = expected_answer(HOLDING);
    EXPECT_EQ(tcp_frame_state(expected, std::span(frame).first(10)).kind,
              Kind::NEED_MORE);
    const FrameState state = tcp_frame_state(expected, frame);
    EXPECT_EQ(state.kind, Kind::STALE);
    EXPECT_EQ(state.length, frame.size());
    // No unit for the record (DI 0.26): a TCP frame's unit names no device.
    EXPECT_FALSE(state.received_unit.has_value());
    EXPECT_EQ(parse_read_answer(expected, frame).kind,
              ReadAnswer::Kind::BROKEN);
}

TEST(Frame, AStaleFrameOfAnotherShapeIsStaleToo) {
    // An earlier request's exception answer, for another unit and function.
    const std::vector<std::byte> frame =
        bytes({0x12, 0x30, 0x00, 0x00, 0x00, 0x03, 9, 0x81, 0x02});
    const FrameState state = tcp_frame_state(expected_answer(HOLDING), frame);
    EXPECT_EQ(state.kind, Kind::STALE);
    EXPECT_EQ(state.length, frame.size());
}

TEST(Frame, AHeaderOutsideItsRulesIsBroken) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    std::vector<std::byte> frame = holding_answer();
    frame[3] = std::byte{0x01};  // protocol id 1
    EXPECT_EQ(tcp_frame_state(expected, std::span(frame).first(6)).kind,
              Kind::BROKEN);
    for (const unsigned length : {0U, 1U, 255U, 0xFFFFU}) {
        frame = holding_answer();
        frame[4] = static_cast<std::byte>(length >> 8U);
        frame[5] = static_cast<std::byte>(length & 0xFFU);
        EXPECT_EQ(tcp_frame_state(expected, frame).kind, Kind::BROKEN)
            << length;
        // Also for a frame of another transaction: no stale frame of an
        // impossible size is waited for.
        frame[1] = std::byte{0x00};
        EXPECT_EQ(tcp_frame_state(expected, frame).kind, Kind::BROKEN)
            << length;
    }
}

TEST(Frame, TheLongestLegalFrameIsAccepted) {
    const ReadRequest request{.transaction_id = 7,
                              .unit_id = 255,
                              .function = Function::READ_INPUT_REGISTERS,
                              .address = 0,
                              .quantity = MAX_READ_REGISTERS};
    std::vector<std::byte> frame =
        bytes({0x00, 0x07, 0x00, 0x00, 0x00, 253, 255, 0x04, 250});
    frame.resize(read_answer_bytes(request.function, request.quantity));
    ASSERT_LE(frame.size(), MAX_TCP_FRAME_BYTES);
    const ExpectedAnswer expected = expected_answer(request);
    EXPECT_EQ(tcp_frame_state(expected, frame).kind, Kind::COMPLETE);
    // A stale frame of the longest length the header allows: 260 bytes.
    std::vector<std::byte> stale = bytes({0x00, 0x06, 0x00, 0x00, 0x00, 254});
    stale.resize(MAX_TCP_FRAME_BYTES);
    const FrameState state = tcp_frame_state(expected, stale);
    EXPECT_EQ(state.kind, Kind::STALE);
    EXPECT_EQ(state.length, MAX_TCP_FRAME_BYTES);
}

TEST(Frame, AnotherUnitWithTheSameTransactionIsBroken) {
    std::vector<std::byte> frame = holding_answer();
    frame[6] = std::byte{18};
    EXPECT_EQ(tcp_frame_state(expected_answer(HOLDING), frame).kind,
              Kind::BROKEN);
}

TEST(Frame, AnotherFunctionIsBroken) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    for (const unsigned function :
         {0x04U, 0x84U, 0x00U, 0x80U, 0x03U | 0x40U}) {
        std::vector<std::byte> frame = holding_answer();
        frame[7] = static_cast<std::byte>(function);
        EXPECT_EQ(tcp_frame_state(expected, frame).kind, Kind::BROKEN)
            << function;
        EXPECT_EQ(parse_read_answer(expected, frame).kind,
                  ReadAnswer::Kind::BROKEN);
    }
}

TEST(Frame, ALengthOrByteCountOtherThanTheRequestImpliesIsBroken) {
    const ExpectedAnswer expected = expected_answer(HOLDING);
    std::vector<std::byte> frame = holding_answer();
    frame[8] = std::byte{0x04};  // byte count 4, length still 9
    EXPECT_EQ(tcp_frame_state(expected, std::span(frame).first(9)).kind,
              Kind::BROKEN);
    // Two registers, consistently: a well-formed answer to another request.
    frame = bytes({0x12, 0x34, 0x00, 0x00, 0x00, 0x07, 17, 0x03, 0x04, 0x02,
                   0x2B, 0x00, 0x00});
    EXPECT_EQ(tcp_frame_state(expected, std::span(frame).first(8)).kind,
              Kind::BROKEN);
    // An exception answer with a byte too many.
    frame = bytes({0x12, 0x34, 0x00, 0x00, 0x00, 0x04, 17, 0x83, 0x02, 0x00});
    EXPECT_EQ(tcp_frame_state(expected, frame).kind, Kind::BROKEN);
}

TEST(Frame, AParseOfAFrameWithBytesAfterItIsBroken) {
    std::vector<std::byte> frame = holding_answer();
    frame.push_back(std::byte{0});
    EXPECT_EQ(parse_read_answer(expected_answer(HOLDING), frame).kind,
              ReadAnswer::Kind::BROKEN);
    frame.pop_back();
    frame.pop_back();
    EXPECT_EQ(parse_read_answer(expected_answer(HOLDING), frame).kind,
              ReadAnswer::Kind::BROKEN);
}

TEST(Frame, NoFrameAnswersARequestThatCannotBeSent) {
    ReadRequest request = HOLDING;
    request.quantity = 0;
    const ExpectedAnswer expected = expected_answer(request);
    EXPECT_FALSE(expected.valid);
    // A well-formed answer with byte count 0, as quantity 0 would imply.
    const std::vector<std::byte> frame =
        bytes({0x12, 0x34, 0x00, 0x00, 0x00, 0x03, 17, 0x03, 0x00});
    EXPECT_EQ(tcp_frame_state(expected, frame).kind, Kind::BROKEN);
    EXPECT_EQ(tcp_frame_state(expected, {}).kind, Kind::BROKEN);
    EXPECT_EQ(parse_read_answer(expected, frame).kind,
              ReadAnswer::Kind::BROKEN);
    const std::vector<std::byte> refused =
        bytes({0x12, 0x34, 0x00, 0x00, 0x00, 0x03, 17, 0x83, 0x02});
    EXPECT_EQ(tcp_frame_state(expected, refused).kind, Kind::BROKEN);
    // An answer built by hand without `valid` answers nothing either.
    EXPECT_EQ(tcp_frame_state(ExpectedAnswer{}, holding_answer()).kind,
              Kind::BROKEN);
    EXPECT_TRUE(expected_answer(HOLDING).valid);
}

TEST(FrameDeathTest, AnIndexBeyondTheDataEndsTheProcess) {
    const std::vector<std::byte> data = bytes({0x01, 0x02, 0x03});
    EXPECT_EQ(register_at(data, 0), 0x0102);
    EXPECT_TRUE(bit_at(data, 16));
    // NOLINTNEXTLINE(scada-banned): the goto is inside the framework's death-test macro
    EXPECT_EXIT(static_cast<void>(register_at(data, 1)),
                testing::KilledBySignal(SIGABRT), "a register beyond");
    // NOLINTNEXTLINE(scada-banned): the goto is inside the framework's death-test macro
    EXPECT_EXIT(static_cast<void>(bit_at(data, 24)),
                testing::KilledBySignal(SIGABRT), "a bit beyond");
}

TEST(Frame, TheLowBitsOfTheTransactionIdAreCompared) {
    ReadRequest request = HOLDING;
    request.transaction_id = 0xFFFF;
    std::vector<std::byte> frame = holding_answer();
    frame[0] = std::byte{0xFF};
    frame[1] = std::byte{0xFF};
    EXPECT_EQ(tcp_frame_state(expected_answer(request), frame).kind,
              Kind::COMPLETE);
    request.transaction_id = 0;
    EXPECT_EQ(tcp_frame_state(expected_answer(request), frame).kind,
              Kind::STALE);
}

// --- writes (D-257) ---------------------------------------------------------

// Write register 2 of unit 17 to 0x0003, transaction 7 (the specification's
// function 6 example).
constexpr WriteRequest ONE_REGISTER{.transaction_id = 7,
                                    .unit_id = 17,
                                    .function = Function::WRITE_REGISTER,
                                    .address = 1,
                                    .quantity = 1,
                                    .values = {0x0003}};

TEST(FrameWrite, Functions5And6AreTheHeaderAndFiveBytes) {
    std::array<std::byte, MAX_TCP_FRAME_BYTES> out{};
    ASSERT_EQ(encode_write(ONE_REGISTER, out), WRITE_ONE_BYTES);
    EXPECT_EQ(std::vector<std::byte>(out.begin(), out.begin() + 12),
              bytes({0x00, 0x07, 0x00, 0x00, 0x00, 0x06, 17, 0x06, 0x00, 0x01,
                     0x00, 0x03}));
    WriteRequest coil = ONE_REGISTER;
    coil.function = Function::WRITE_COIL;
    coil.address = 172;
    coil.values[0] = COIL_ON;
    ASSERT_EQ(encode_write(coil, out), WRITE_ONE_BYTES);
    EXPECT_EQ(std::vector<std::byte>(out.begin(), out.begin() + 12),
              bytes({0x00, 0x07, 0x00, 0x00, 0x00, 0x06, 17, 0x05, 0x00, 0xAC,
                     0xFF, 0x00}));
}

TEST(FrameWrite, Function16CarriesItsQuantityByteCountAndValues) {
    WriteRequest request = ONE_REGISTER;
    request.function = Function::WRITE_REGISTERS;
    request.quantity = 2;
    request.values[0] = 0x000A;
    request.values[1] = 0x0102;
    std::array<std::byte, MAX_TCP_FRAME_BYTES> out{};
    ASSERT_EQ(encode_write(request, out), 17U);
    EXPECT_EQ(std::vector<std::byte>(out.begin(), out.begin() + 17),
              bytes({0x00, 0x07, 0x00, 0x00, 0x00, 0x0B, 17, 0x10, 0x00, 0x01,
                     0x00, 0x02, 0x04, 0x00, 0x0A, 0x01, 0x02}));
    request.quantity = MAX_WRITE_QUANTITY;
    EXPECT_EQ(encode_write(request, out), 259U);
}

// The specification's function 15 example: ten coils from 20, 0xCD 0x01.
TEST(FrameWrite, Function15CarriesItsCoilsLeastSignificantFirst) {
    WriteRequest request = ONE_REGISTER;
    request.function = Function::WRITE_COILS;
    request.address = 19;
    request.quantity = 10;
    request.values[0] = 0x01CD;
    std::array<std::byte, MAX_TCP_FRAME_BYTES> out{};
    ASSERT_EQ(encode_write(request, out), 15U);
    EXPECT_EQ(std::vector<std::byte>(out.begin(), out.begin() + 15),
              bytes({0x00, 0x07, 0x00, 0x00, 0x00, 0x09, 17, 0x0F, 0x00, 0x13,
                     0x00, 0x0A, 0x02, 0xCD, 0x01}));
    // The bits past the last coil go out 0, whatever `values` holds.
    request.values[0] = 0xFFFF;
    ASSERT_EQ(encode_write(request, out), 15U);
    EXPECT_EQ(out[14], std::byte{0x03});
    request.quantity = MAX_WRITE_BITS;
    EXPECT_EQ(encode_write(request, out), 259U);
    request.quantity = MAX_WRITE_BITS + 1;
    EXPECT_EQ(encode_write(request, out), 0U);
    // The answer echoes the address and the quantity.
    request.quantity = 10;
    const std::vector<std::byte> echo = bytes(
        {0x00, 0x07, 0x00, 0x00, 0x00, 0x06, 17, 0x0F, 0x00, 0x13, 0x00, 0x0A});
    EXPECT_EQ(parse_write_answer(expected_answer(request), echo).kind,
              WriteAnswer::Kind::ACCEPTED);
}

TEST(FrameWrite, AWriteOutsideItsLimitsIsNotEncoded) {
    std::array<std::byte, MAX_TCP_FRAME_BYTES> out{};
    WriteRequest request = ONE_REGISTER;
    request.quantity = 2;  // function 6 writes one register
    EXPECT_EQ(encode_write(request, out), 0U);
    request.function = Function::WRITE_REGISTERS;
    request.quantity = 0;
    EXPECT_EQ(encode_write(request, out), 0U);
    request.quantity = MAX_WRITE_QUANTITY + 1;
    EXPECT_EQ(encode_write(request, out), 0U);
    request.quantity = 2;
    request.address = 0xFFFF;  // ends beyond the table
    EXPECT_EQ(encode_write(request, out), 0U);
    WriteRequest coil = ONE_REGISTER;
    coil.function = Function::WRITE_COIL;
    coil.values[0] = 0x0001;  // neither FF00 nor 0000
    EXPECT_EQ(encode_write(coil, out), 0U);
    request.function = Function::READ_COILS;
    EXPECT_EQ(encode_write(request, out), 0U);
    std::array<std::byte, WRITE_ONE_BYTES - 1> short_out{};
    EXPECT_EQ(encode_write(ONE_REGISTER, short_out), 0U);
}

TEST(FrameWrite, TheEchoIsAcceptedAndAnotherIsAMismatch) {
    const ExpectedAnswer expected = expected_answer(ONE_REGISTER);
    const std::vector<std::byte> echo = bytes(
        {0x00, 0x07, 0x00, 0x00, 0x00, 0x06, 17, 0x06, 0x00, 0x01, 0x00, 0x03});
    EXPECT_EQ(tcp_frame_state(expected, echo).kind, Kind::COMPLETE);
    EXPECT_EQ(parse_write_answer(expected, echo).kind,
              WriteAnswer::Kind::ACCEPTED);
    std::vector<std::byte> other_value = echo;
    other_value[11] = std::byte{0x04};
    EXPECT_EQ(tcp_frame_state(expected, other_value).kind, Kind::COMPLETE);
    EXPECT_EQ(parse_write_answer(expected, other_value).kind,
              WriteAnswer::Kind::MISMATCH);
    std::vector<std::byte> other_address = echo;
    other_address[9] = std::byte{0x02};
    EXPECT_EQ(parse_write_answer(expected, other_address).kind,
              WriteAnswer::Kind::MISMATCH);
    // A write's answer is never a read's, nor the reverse.
    EXPECT_EQ(parse_read_answer(expected, echo).kind, ReadAnswer::Kind::BROKEN);
    EXPECT_EQ(
        parse_write_answer(expected_answer(HOLDING), holding_answer()).kind,
        WriteAnswer::Kind::BROKEN);
}

TEST(FrameWrite, Function16EchoesItsQuantity) {
    WriteRequest request = ONE_REGISTER;
    request.function = Function::WRITE_REGISTERS;
    request.quantity = 2;
    const ExpectedAnswer expected = expected_answer(request);
    const std::vector<std::byte> echo = bytes(
        {0x00, 0x07, 0x00, 0x00, 0x00, 0x06, 17, 0x10, 0x00, 0x01, 0x00, 0x02});
    EXPECT_EQ(parse_write_answer(expected, echo).kind,
              WriteAnswer::Kind::ACCEPTED);
    std::vector<std::byte> one = echo;
    one[11] = std::byte{0x01};
    EXPECT_EQ(parse_write_answer(expected, one).kind,
              WriteAnswer::Kind::MISMATCH);
}

TEST(FrameWrite, AnExceptionAndABrokenAnswer) {
    const ExpectedAnswer expected = expected_answer(ONE_REGISTER);
    const std::vector<std::byte> exception =
        bytes({0x00, 0x07, 0x00, 0x00, 0x00, 0x03, 17, 0x86, 0x02});
    EXPECT_EQ(tcp_frame_state(expected, exception).kind, Kind::COMPLETE);
    const WriteAnswer answer = parse_write_answer(expected, exception);
    EXPECT_EQ(answer.kind, WriteAnswer::Kind::EXCEPTION);
    EXPECT_EQ(answer.exception, 0x02);
    // A normal answer of another length than 12 bytes.
    const std::vector<std::byte> longer =
        bytes({0x00, 0x07, 0x00, 0x00, 0x00, 0x07, 17, 0x06, 0x00, 0x01, 0x00,
               0x03, 0x00});
    EXPECT_EQ(tcp_frame_state(expected, longer).kind, Kind::BROKEN);
    EXPECT_EQ(parse_write_answer(expected, longer).kind,
              WriteAnswer::Kind::BROKEN);
    // Not valid: no frame answers it.
    WriteRequest invalid = ONE_REGISTER;
    invalid.quantity = 0;
    EXPECT_FALSE(expected_answer(invalid).valid);
}

}  // namespace
}  // namespace scada::drv_modbus
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
