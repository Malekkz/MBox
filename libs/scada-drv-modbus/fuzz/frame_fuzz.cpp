// Fuzz target for the Modbus TCP frame (driver interface contract annex A
// and conformance test 33; D-241). Bytes received from a device are outside
// input. The first 7 bytes of the input choose the request (a read or, with
// the first byte's top bit, a write; function, transaction id, unit id,
// quantity), the rest is what was received. Aborts when `tcp_frame_state`
// and `parse_read_answer` or `parse_write_answer` disagree, or when an
// answer breaks the rules they promise:
//
// - a whole frame (COMPLETE or STALE) has a length within the bytes given
//   and at most 260 bytes, and every prefix of it NEEDs MORE, never past
//   its length;
// - COMPLETE parses as DATA, with exactly the request's data bytes, or as
//   an EXCEPTION, and anything else parses as BROKEN; for a write, COMPLETE
//   parses as ACCEPTED, EXCEPTION or MISMATCH, never as a read's answer.

#include "scada/driver/protocol.h"
#include "scada/drv_modbus/frame.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace {

using scada::driver::FrameState;
using scada::drv_modbus::ExpectedAnswer;
using scada::drv_modbus::Function;
using scada::drv_modbus::ReadAnswer;
using scada::drv_modbus::ReadRequest;
using scada::drv_modbus::WriteAnswer;
using scada::drv_modbus::WriteRequest;

constexpr std::size_t HEADER = 7;
constexpr unsigned BYTE_BITS = 8;
constexpr unsigned READ_FUNCTIONS = 4;
constexpr unsigned WRITE_BIT = 0x80U;
// The last byte of the header: a write's quantity, coil state or (with the
// byte before it) register value.
constexpr std::size_t LAST_AT = HEADER - 1;
constexpr std::array<Function, 4> WRITE_FUNCTIONS{
    Function::WRITE_COIL, Function::WRITE_REGISTER, Function::WRITE_COILS,
    Function::WRITE_REGISTERS};

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

std::uint16_t get16(std::span<const std::byte> bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(
        (std::to_integer<unsigned>(bytes[offset]) << BYTE_BITS) |
        std::to_integer<unsigned>(bytes[offset + 1]));
}

void check(const ExpectedAnswer& expected,
           std::span<const std::byte> received) {
    const FrameState state =
        scada::drv_modbus::tcp_frame_state(expected, received);
    const bool whole = state.kind == FrameState::Kind::COMPLETE ||
                       state.kind == FrameState::Kind::STALE;
    if (state.kind == FrameState::Kind::NEED_MORE) {
        require(state.need >= 1);
        require(received.size() + state.need <=
                scada::drv_modbus::MAX_TCP_FRAME_BYTES);
    }
    if (whole) {
        require(state.length >= scada::drv_modbus::MBAP_BYTES + 1);
        require(state.length <= received.size());
        require(state.length <= scada::drv_modbus::MAX_TCP_FRAME_BYTES);
        for (std::size_t have = 0; have < state.length; ++have) {
            const FrameState part = scada::drv_modbus::tcp_frame_state(
                expected, received.first(have));
            require(part.kind == FrameState::Kind::NEED_MORE);
            require(have + part.need <= state.length);
        }
    }
    const std::span<const std::byte> frame =
        whole ? received.first(state.length) : received;
    if (expected.write) {
        const WriteAnswer answer =
            scada::drv_modbus::parse_write_answer(expected, frame);
        require((state.kind == FrameState::Kind::COMPLETE) ==
                (answer.kind != WriteAnswer::Kind::BROKEN));
        require(scada::drv_modbus::parse_read_answer(expected, frame).kind ==
                ReadAnswer::Kind::BROKEN);
        return;
    }
    require(scada::drv_modbus::parse_write_answer(expected, frame).kind ==
            WriteAnswer::Kind::BROKEN);
    const ReadAnswer answer =
        scada::drv_modbus::parse_read_answer(expected, frame);
    if (state.kind != FrameState::Kind::COMPLETE) {
        require(answer.kind == ReadAnswer::Kind::BROKEN);
        return;
    }
    require(answer.kind != ReadAnswer::Kind::BROKEN);
    if (answer.kind == ReadAnswer::Kind::DATA) {
        require(answer.data.size() == expected.data_bytes);
    }
    // The parse never accepts the frame with bytes after it.
    if (state.length < received.size()) {
        require(scada::drv_modbus::parse_read_answer(
                    expected, received.first(state.length + 1))
                    .kind == ReadAnswer::Kind::BROKEN);
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::byte> input =
        std::as_bytes(std::span(data, size));
    if (input.size() < HEADER) {
        return 0;
    }
    const auto choice = std::to_integer<unsigned>(input[0]);
    if ((choice & WRITE_BIT) != 0) {
        WriteRequest write{
            .transaction_id = get16(input, 1),
            .unit_id = std::to_integer<std::uint8_t>(input[3]),
            .function = WRITE_FUNCTIONS.at(choice % WRITE_FUNCTIONS.size()),
            .address = get16(input, 4),
            .quantity = 1,
            .values = {}};
        if (write.function == Function::WRITE_REGISTERS) {
            write.quantity = std::to_integer<std::uint8_t>(input[LAST_AT]);
        } else if (write.function == Function::WRITE_COILS) {
            // Up to 255 coils, their bits from the byte before.
            write.quantity = std::to_integer<std::uint8_t>(input[LAST_AT]);
            write.values[0] = std::to_integer<std::uint8_t>(input[LAST_AT - 1]);
        } else if (write.function == Function::WRITE_COIL) {
            write.values[0] =
                (std::to_integer<unsigned>(input[LAST_AT]) & 1U) != 0
                    ? scada::drv_modbus::COIL_ON
                    : 0;
        } else {
            write.values[0] = get16(input, LAST_AT - 1);
        }
        if (!scada::drv_modbus::valid_write(write)) {
            return 0;
        }
        std::array<std::byte, scada::drv_modbus::MAX_TCP_FRAME_BYTES> sent{};
        require(scada::drv_modbus::encode_write(write, sent) ==
                scada::drv_modbus::write_request_bytes(write));
        require(scada::drv_modbus::write_request_bytes(write) <=
                scada::drv_modbus::MAX_TCP_FRAME_BYTES);
        check(scada::drv_modbus::expected_answer(write), input.subspan(HEADER));
        return 0;
    }
    const ReadRequest request{
        .transaction_id = get16(input, 1),
        .unit_id = std::to_integer<std::uint8_t>(input[3]),
        .function = static_cast<Function>(
            1 + (std::to_integer<unsigned>(input[0]) % READ_FUNCTIONS)),
        .address = get16(input, 4),
        .quantity = static_cast<std::uint16_t>(
            std::to_integer<unsigned>(input[6]) *
            ((std::to_integer<unsigned>(input[0]) >> 2U) % 16U + 1U))};
    if (!scada::drv_modbus::valid_read(request)) {
        return 0;
    }
    std::array<std::byte, scada::drv_modbus::READ_REQUEST_BYTES> sent{};
    require(scada::drv_modbus::encode_read(request, sent) ==
            scada::drv_modbus::READ_REQUEST_BYTES);
    check(scada::drv_modbus::expected_answer(request), input.subspan(HEADER));
    return 0;
}
