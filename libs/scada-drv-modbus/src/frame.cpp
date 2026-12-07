#include "scada/drv_modbus/frame.h"

#include "scada/common/panic.h"

#include "scada/driver/protocol.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace scada::drv_modbus {

namespace {

using driver::FrameState;

constexpr unsigned BYTE_BITS = 8;
constexpr std::uint16_t BYTE_MASK = 0xFFU;
constexpr std::size_t TID_AT = 0;
constexpr std::size_t PROTOCOL_AT = 2;
constexpr std::size_t LENGTH_AT = 4;
constexpr std::size_t UNIT_AT = 6;
constexpr std::size_t FUNCTION_AT = 7;
constexpr std::size_t ADDRESS_AT = 8;
constexpr std::size_t QUANTITY_AT = 10;
constexpr std::size_t BYTE_COUNT_AT = 8;
constexpr std::size_t DATA_AT = 9;
constexpr std::size_t EXCEPTION_CODE_AT = 8;
// The bytes of a read answer before its data: header, function, byte count.
constexpr std::size_t READ_ANSWER_HEAD = DATA_AT;

SCADA_RT std::uint16_t get16(std::span<const std::byte> bytes,
                             std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(
        (std::to_integer<unsigned>(bytes[offset]) << BYTE_BITS) |
        std::to_integer<unsigned>(bytes[offset + 1]));
}

SCADA_RT void put16(std::span<std::byte> out, std::size_t offset,
                    std::uint16_t value) noexcept {
    out[offset] = static_cast<std::byte>((value >> BYTE_BITS) & BYTE_MASK);
    out[offset + 1] = static_cast<std::byte>(value & BYTE_MASK);
}

SCADA_RT std::uint8_t get8(std::span<const std::byte> bytes,
                           std::size_t offset) noexcept {
    return std::to_integer<std::uint8_t>(bytes[offset]);
}

SCADA_RT FrameState need(std::size_t total, std::size_t have) noexcept {
    return FrameState{.kind = FrameState::Kind::NEED_MORE,
                      .need = total - have};
}

SCADA_RT FrameState broken() noexcept {
    return FrameState{.kind = FrameState::Kind::BROKEN};
}

}  // namespace

bool valid_read(const ReadRequest& request) noexcept {
    std::uint16_t most = 0;
    switch (request.function) {
        case Function::READ_COILS:
        case Function::READ_DISCRETE_INPUTS:
            most = MAX_READ_BITS;
            break;
        case Function::READ_HOLDING_REGISTERS:
        case Function::READ_INPUT_REGISTERS:
            most = MAX_READ_REGISTERS;
            break;
        default:
            return false;
    }
    return request.quantity >= 1 && request.quantity <= most &&
           std::uint32_t{request.address} + request.quantity <= TABLE_ADDRESSES;
}

std::size_t read_data_bytes(Function function,
                            std::uint16_t quantity) noexcept {
    if (reads_bits(function)) {
        return (std::size_t{quantity} + BYTE_BITS - 1) / BYTE_BITS;
    }
    return std::size_t{2} * quantity;
}

std::size_t read_answer_bytes(Function function,
                              std::uint16_t quantity) noexcept {
    return READ_ANSWER_HEAD + read_data_bytes(function, quantity);
}

std::size_t encode_read(const ReadRequest& request,
                        std::span<std::byte> out) noexcept {
    if (!valid_read(request) || out.size() < READ_REQUEST_BYTES) {
        return 0;
    }
    put16(out, TID_AT, request.transaction_id);
    put16(out, PROTOCOL_AT, 0);
    // The unit id, the function, the address and the quantity.
    put16(out, LENGTH_AT,
          static_cast<std::uint16_t>(READ_REQUEST_BYTES - MBAP_LENGTH_END));
    out[UNIT_AT] = std::byte{request.unit_id};
    out[FUNCTION_AT] = static_cast<std::byte>(request.function);
    put16(out, ADDRESS_AT, request.address);
    put16(out, QUANTITY_AT, request.quantity);
    return READ_REQUEST_BYTES;
}

ExpectedAnswer expected_answer(const ReadRequest& request) noexcept {
    if (!valid_read(request)) {
        return ExpectedAnswer{};
    }
    return ExpectedAnswer{
        .valid = true,
        .transaction_id = request.transaction_id,
        .unit_id = request.unit_id,
        .function = static_cast<std::uint8_t>(request.function),
        .answer_bytes = read_answer_bytes(request.function, request.quantity),
        .data_bytes = read_data_bytes(request.function, request.quantity)};
}

FrameState tcp_frame_state(const ExpectedAnswer& expected,
                           std::span<const std::byte> received) noexcept {
    if (!expected.valid) {
        return broken();
    }
    if (received.size() < MBAP_LENGTH_END) {
        return need(MBAP_LENGTH_END, received.size());
    }
    const std::uint16_t length = get16(received, LENGTH_AT);
    if (get16(received, PROTOCOL_AT) != 0 || length < MIN_MBAP_LENGTH ||
        length > MAX_MBAP_LENGTH) {
        return broken();
    }
    const std::size_t total = MBAP_LENGTH_END + length;
    if (get16(received, TID_AT) != expected.transaction_id) {
        // An answer to an earlier request (annex A): dropped once whole, so
        // that its bytes are not read as the start of the next frame.
        if (received.size() < total) {
            return need(total, received.size());
        }
        return FrameState{.kind = FrameState::Kind::STALE, .length = total};
    }
    if (received.size() < MBAP_BYTES + 1) {
        return need(MBAP_BYTES + 1, received.size());
    }
    if (get8(received, UNIT_AT) != expected.unit_id) {
        return broken();
    }
    const std::uint8_t function = get8(received, FUNCTION_AT);
    if (function ==
        static_cast<std::uint8_t>(expected.function | EXCEPTION_BIT)) {
        if (total != EXCEPTION_ANSWER_BYTES) {
            return broken();
        }
    } else if (function == expected.function) {
        if (total != expected.answer_bytes) {
            return broken();
        }
        if (received.size() > BYTE_COUNT_AT &&
            get8(received, BYTE_COUNT_AT) != expected.data_bytes) {
            return broken();
        }
    } else {
        return broken();
    }
    if (received.size() < total) {
        return need(total, received.size());
    }
    return FrameState{.kind = FrameState::Kind::COMPLETE, .length = total};
}

ReadAnswer parse_read_answer(const ExpectedAnswer& expected,
                             std::span<const std::byte> frame) noexcept {
    const FrameState state = tcp_frame_state(expected, frame);
    if (state.kind != FrameState::Kind::COMPLETE ||
        state.length != frame.size()) {
        return ReadAnswer{};
    }
    if (get8(frame, FUNCTION_AT) != expected.function) {
        return ReadAnswer{.kind = ReadAnswer::Kind::EXCEPTION,
                          .exception = get8(frame, EXCEPTION_CODE_AT),
                          .data = {}};
    }
    return ReadAnswer{.kind = ReadAnswer::Kind::DATA,
                      .exception = 0,
                      .data = frame.subspan(DATA_AT)};
}

std::uint16_t register_at(std::span<const std::byte> data,
                          std::size_t index) noexcept {
    if (index >= data.size() / 2) {
        panic("modbus: a register beyond the answer's data");
    }
    return get16(data, 2 * index);
}

bool bit_at(std::span<const std::byte> data, std::size_t index) noexcept {
    if (index / BYTE_BITS >= data.size()) {
        panic("modbus: a bit beyond the answer's data");
    }
    const unsigned byte = get8(data, index / BYTE_BITS);
    return ((byte >> (index % BYTE_BITS)) & 1U) != 0;
}

}  // namespace scada::drv_modbus
