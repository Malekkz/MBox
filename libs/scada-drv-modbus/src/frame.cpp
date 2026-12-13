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
// A write: the value of 5 and 6, or the quantity of 16, then 16's byte
// count and values.
constexpr std::size_t VALUE_AT = 10;
constexpr std::size_t WRITE_BYTE_COUNT_AT = 12;
constexpr std::size_t WRITE_VALUES_AT = 13;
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

bool valid_write(const WriteRequest& request) noexcept {
    switch (request.function) {
        case Function::WRITE_COIL:
            if (request.quantity != 1 ||
                (request.values[0] != COIL_ON && request.values[0] != 0)) {
                return false;
            }
            break;
        case Function::WRITE_REGISTER:
            if (request.quantity != 1) {
                return false;
            }
            break;
        case Function::WRITE_COILS:
            if (request.quantity < 1 || request.quantity > MAX_WRITE_BITS) {
                return false;
            }
            break;
        case Function::WRITE_REGISTERS:
            if (request.quantity < 1 || request.quantity > MAX_WRITE_QUANTITY) {
                return false;
            }
            break;
        default:
            return false;
    }
    return std::uint32_t{request.address} + request.quantity <= TABLE_ADDRESSES;
}

namespace {

// The values' bytes of a function 15 or 16 request.
SCADA_RT std::size_t write_data_bytes(const WriteRequest& request) noexcept {
    if (request.function == Function::WRITE_COILS) {
        return (std::size_t{request.quantity} + BYTE_BITS - 1) / BYTE_BITS;
    }
    return std::size_t{2} * request.quantity;
}

// True for a write of several units: 15 and 16.
SCADA_RT bool writes_many(Function function) noexcept {
    return function == Function::WRITE_COILS ||
           function == Function::WRITE_REGISTERS;
}

}  // namespace

std::size_t write_request_bytes(const WriteRequest& request) noexcept {
    if (writes_many(request.function)) {
        return WRITE_MANY_HEAD + write_data_bytes(request);
    }
    return WRITE_ONE_BYTES;
}

std::size_t encode_write(const WriteRequest& request,
                         std::span<std::byte> out) noexcept {
    if (!valid_write(request)) {
        return 0;
    }
    const std::size_t length = write_request_bytes(request);
    if (out.size() < length) {
        return 0;
    }
    put16(out, TID_AT, request.transaction_id);
    put16(out, PROTOCOL_AT, 0);
    put16(out, LENGTH_AT, static_cast<std::uint16_t>(length - MBAP_LENGTH_END));
    out[UNIT_AT] = std::byte{request.unit_id};
    out[FUNCTION_AT] = static_cast<std::byte>(request.function);
    put16(out, ADDRESS_AT, request.address);
    if (!writes_many(request.function)) {
        put16(out, VALUE_AT, request.values[0]);
        return length;
    }
    put16(out, QUANTITY_AT, request.quantity);
    const std::size_t data = write_data_bytes(request);
    out[WRITE_BYTE_COUNT_AT] = static_cast<std::byte>(data);
    if (request.function == Function::WRITE_COILS) {
        // Coil 0 in the least significant bit of the first byte. Two bytes
        // a word; `valid_write` bounds the quantity so that they fit, and an
        // index past `values` is refused rather than read (no `.at` in
        // noexcept code, the C++ review of PR 399).
        const std::span<const std::uint16_t> words(request.values);
        if ((data + 1) / 2 > words.size()) {
            return 0;
        }
        for (std::size_t index = 0; index < data; ++index) {
            const std::uint16_t word = words[index / 2];
            out[WRITE_VALUES_AT + index] = static_cast<std::byte>(
                (word >> (BYTE_BITS * (index % 2))) & BYTE_MASK);
        }
        // The bits past the last coil are sent 0.
        const unsigned tail = request.quantity % BYTE_BITS;
        if (tail != 0) {
            out[WRITE_VALUES_AT + data - 1] &=
                static_cast<std::byte>((1U << tail) - 1U);
        }
        return length;
    }
    const auto values = std::span(request.values).first(request.quantity);
    std::size_t offset = WRITE_VALUES_AT;
    for (const std::uint16_t value : values) {
        put16(out, offset, value);
        offset += 2;
    }
    return length;
}

ExpectedAnswer expected_answer(const WriteRequest& request) noexcept {
    if (!valid_write(request)) {
        return ExpectedAnswer{};
    }
    return ExpectedAnswer{
        .valid = true,
        .transaction_id = request.transaction_id,
        .unit_id = request.unit_id,
        .function = static_cast<std::uint8_t>(request.function),
        .answer_bytes = WRITE_ANSWER_BYTES,
        .data_bytes = 0,
        .write = true,
        .echo_address = request.address,
        .echo_value = writes_many(request.function) ? request.quantity
                                                    : request.values[0]};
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
        if (!expected.write && received.size() > BYTE_COUNT_AT &&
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
    if (expected.write || state.kind != FrameState::Kind::COMPLETE ||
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

WriteAnswer parse_write_answer(const ExpectedAnswer& expected,
                               std::span<const std::byte> frame) noexcept {
    const FrameState state = tcp_frame_state(expected, frame);
    if (!expected.write || state.kind != FrameState::Kind::COMPLETE ||
        state.length != frame.size()) {
        return WriteAnswer{};
    }
    if (get8(frame, FUNCTION_AT) != expected.function) {
        return WriteAnswer{.kind = WriteAnswer::Kind::EXCEPTION,
                           .exception = get8(frame, EXCEPTION_CODE_AT),
                           .echo_address = 0,
                           .echo_field = 0};
    }
    const std::uint16_t address = get16(frame, ADDRESS_AT);
    const std::uint16_t field = get16(frame, VALUE_AT);
    const bool same =
        address == expected.echo_address && field == expected.echo_value;
    return WriteAnswer{.kind = same ? WriteAnswer::Kind::ACCEPTED
                                    : WriteAnswer::Kind::MISMATCH,
                       .exception = 0,
                       .echo_address = address,
                       .echo_field = field};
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
