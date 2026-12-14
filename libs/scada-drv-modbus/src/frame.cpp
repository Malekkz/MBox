#include "scada/drv_modbus/frame.h"

#include "scada/common/panic.h"

#include "scada/driver/protocol.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace scada::drv_modbus {

namespace {

using driver::FrameState;

constexpr unsigned BYTE_BITS = 8;
constexpr std::uint16_t BYTE_MASK = 0xFFU;
// The MBAP header's fields (TCP).
constexpr std::size_t TID_AT = 0;
constexpr std::size_t PROTOCOL_AT = 2;
constexpr std::size_t LENGTH_AT = 4;
// The fields from the unit id on, counted from the unit id: they are at
// these offsets plus the bytes before the unit id (6 on TCP, 0 on RTU).
constexpr std::size_t UNIT = 0;
constexpr std::size_t FUNCTION = 1;
constexpr std::size_t ADDRESS = 2;
constexpr std::size_t QUANTITY = 4;
constexpr std::size_t BYTE_COUNT = 2;
constexpr std::size_t DATA = 3;
constexpr std::size_t EXCEPTION_CODE = 2;
// A write: the value of 5 and 6, or the quantity of 15 and 16, then their
// byte count and values.
constexpr std::size_t VALUE = 4;
constexpr std::size_t WRITE_BYTE_COUNT = 6;
constexpr std::size_t WRITE_VALUES = 7;
// TCP's absolute offsets of the fields its frame state reads.
constexpr std::size_t UNIT_AT = TCP_EXTRA_BYTES + UNIT;
constexpr std::size_t FUNCTION_AT = TCP_EXTRA_BYTES + FUNCTION;
constexpr std::size_t BYTE_COUNT_AT = TCP_EXTRA_BYTES + BYTE_COUNT;
// The unit id, the function and the byte count of a read's answer.
constexpr std::size_t READ_ANSWER_CORE = DATA;
// An RTU exception answer: unit id, function + 0x80, code, CRC.
constexpr std::size_t RTU_EXCEPTION_BYTES = EXCEPTION_CODE + 1 + CRC_BYTES;

// The bytes before the unit id in `kind`: the MBAP header up to it (TCP),
// none (RTU).
SCADA_RT constexpr std::size_t head(FrameKind kind) noexcept {
    return kind == FrameKind::RTU ? 0 : TCP_EXTRA_BYTES;
}

// The table of the CRC-16, one entry per byte value, built at compile time
// from the reflected polynomial 0xA001.
constexpr std::uint16_t CRC_POLYNOMIAL = 0xA001;
constexpr std::uint16_t CRC_INITIAL = 0xFFFF;
constexpr std::size_t CRC_TABLE_SIZE = 256;

consteval std::array<std::uint16_t, CRC_TABLE_SIZE> crc_table() {
    std::array<std::uint16_t, CRC_TABLE_SIZE> table{};
    for (std::size_t index = 0; index < CRC_TABLE_SIZE; ++index) {
        auto crc = static_cast<std::uint16_t>(index);
        for (unsigned bit = 0; bit < BYTE_BITS; ++bit) {
            crc = (crc & 1U) != 0
                      ? static_cast<std::uint16_t>((crc >> 1U) ^ CRC_POLYNOMIAL)
                      : static_cast<std::uint16_t>(crc >> 1U);
        }
        table.at(index) = crc;
    }
    return table;
}

constexpr std::array<std::uint16_t, CRC_TABLE_SIZE> CRC_TABLE = crc_table();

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

// Writes the CRC of the `length - CRC_BYTES` bytes before it into the last
// two bytes of the frame of `length` at the front of `out`, low byte first.
SCADA_RT void put_crc(std::span<std::byte> out, std::size_t length) noexcept {
    const std::uint16_t crc =
        crc16(std::span<const std::byte>(out).first(length - CRC_BYTES));
    out[length - CRC_BYTES] = static_cast<std::byte>(crc & BYTE_MASK);
    out[length - 1] = static_cast<std::byte>(crc >> BYTE_BITS);
}

// True when the last two bytes of `frame` are the CRC of the rest.
SCADA_RT bool crc_matches(std::span<const std::byte> frame) noexcept {
    if (frame.size() < CRC_BYTES) {
        return false;
    }
    const std::size_t body = frame.size() - CRC_BYTES;
    const std::uint16_t crc = crc16(frame.first(body));
    return get8(frame, body) == (crc & BYTE_MASK) &&
           get8(frame, body + 1) == (crc >> BYTE_BITS);
}

// Writes the frame's framing around the unit id and PDU already at
// `head(kind)` in `out`: the MBAP header (TCP) or the CRC (RTU).
SCADA_RT void frame_up(FrameKind kind, std::uint16_t transaction_id,
                       std::span<std::byte> out, std::size_t length) noexcept {
    if (kind == FrameKind::RTU) {
        put_crc(out, length);
        return;
    }
    put16(out, TID_AT, transaction_id);
    put16(out, PROTOCOL_AT, 0);
    // The length counts the unit id and the PDU.
    put16(out, LENGTH_AT, static_cast<std::uint16_t>(length - MBAP_LENGTH_END));
}

// True for a known framing.
SCADA_RT bool known(FrameKind kind) noexcept {
    return kind == FrameKind::TCP || kind == FrameKind::RTU;
}

}  // namespace

std::uint16_t crc16(std::span<const std::byte> bytes) noexcept {
    std::uint16_t crc = CRC_INITIAL;
    for (const std::byte byte : bytes) {
        const auto index = static_cast<std::size_t>(
            (crc ^ std::to_integer<unsigned>(byte)) & BYTE_MASK);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): index is masked to 0..255, the table's size
        crc = static_cast<std::uint16_t>((crc >> BYTE_BITS) ^ CRC_TABLE[index]);
    }
    return crc;
}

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

std::size_t read_answer_bytes(Function function, std::uint16_t quantity,
                              FrameKind kind) noexcept {
    return READ_ANSWER_CORE + read_data_bytes(function, quantity) +
           extra_bytes(kind);
}

std::size_t encode_read(const ReadRequest& request,
                        std::span<std::byte> out) noexcept {
    const std::size_t length = read_request_bytes(request.framing);
    if (!known(request.framing) || !valid_read(request) ||
        out.size() < length) {
        return 0;
    }
    const std::size_t base = head(request.framing);
    out[base + UNIT] = std::byte{request.unit_id};
    out[base + FUNCTION] = static_cast<std::byte>(request.function);
    put16(out, base + ADDRESS, request.address);
    put16(out, base + QUANTITY, request.quantity);
    frame_up(request.framing, request.transaction_id, out, length);
    return length;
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
    const std::size_t tcp = writes_many(request.function)
                                ? WRITE_MANY_HEAD + write_data_bytes(request)
                                : WRITE_ONE_BYTES;
    return tcp - TCP_EXTRA_BYTES + extra_bytes(request.framing);
}

std::size_t encode_write(const WriteRequest& request,
                         std::span<std::byte> out) noexcept {
    if (!known(request.framing) || !valid_write(request)) {
        return 0;
    }
    const std::size_t length = write_request_bytes(request);
    if (out.size() < length) {
        return 0;
    }
    const std::size_t base = head(request.framing);
    out[base + UNIT] = std::byte{request.unit_id};
    out[base + FUNCTION] = static_cast<std::byte>(request.function);
    put16(out, base + ADDRESS, request.address);
    if (!writes_many(request.function)) {
        put16(out, base + VALUE, request.values[0]);
        frame_up(request.framing, request.transaction_id, out, length);
        return length;
    }
    put16(out, base + QUANTITY, request.quantity);
    const std::size_t data = write_data_bytes(request);
    out[base + WRITE_BYTE_COUNT] = static_cast<std::byte>(data);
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
            out[base + WRITE_VALUES + index] = static_cast<std::byte>(
                (word >> (BYTE_BITS * (index % 2))) & BYTE_MASK);
        }
        // The bits past the last coil are sent 0.
        const unsigned tail = request.quantity % BYTE_BITS;
        if (tail != 0) {
            out[base + WRITE_VALUES + data - 1] &=
                static_cast<std::byte>((1U << tail) - 1U);
        }
        frame_up(request.framing, request.transaction_id, out, length);
        return length;
    }
    const auto values = std::span(request.values).first(request.quantity);
    std::size_t offset = base + WRITE_VALUES;
    for (const std::uint16_t value : values) {
        put16(out, offset, value);
        offset += 2;
    }
    frame_up(request.framing, request.transaction_id, out, length);
    return length;
}

ExpectedAnswer expected_answer(const WriteRequest& request) noexcept {
    if (!known(request.framing) || !valid_write(request)) {
        return ExpectedAnswer{};
    }
    return ExpectedAnswer{
        .valid = true,
        .framing = request.framing,
        .transaction_id = request.transaction_id,
        .unit_id = request.unit_id,
        .function = static_cast<std::uint8_t>(request.function),
        .answer_bytes = write_answer_bytes(request.framing),
        .data_bytes = 0,
        .write = true,
        .echo_address = request.address,
        .echo_value = writes_many(request.function) ? request.quantity
                                                    : request.values[0]};
}

ExpectedAnswer expected_answer(const ReadRequest& request) noexcept {
    if (!known(request.framing) || !valid_read(request)) {
        return ExpectedAnswer{};
    }
    return ExpectedAnswer{
        .valid = true,
        .framing = request.framing,
        .transaction_id = request.transaction_id,
        .unit_id = request.unit_id,
        .function = static_cast<std::uint8_t>(request.function),
        .answer_bytes = read_answer_bytes(request.function, request.quantity,
                                          request.framing),
        .data_bytes = read_data_bytes(request.function, request.quantity)};
}

FrameState tcp_frame_state(const ExpectedAnswer& expected,
                           std::span<const std::byte> received) noexcept {
    if (!expected.valid || expected.framing != FrameKind::TCP) {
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

namespace {

// The length of an RTU answer from another unit than the request's, from
// its own function code and (a read's) byte count, once the bytes received
// hold them; 0 while they do not; nullopt for a function whose answer's
// length is not known.
SCADA_RT std::optional<std::size_t> other_unit_length(
    std::span<const std::byte> received) noexcept {
    if (received.size() <= FUNCTION) {
        return 0;
    }
    const std::uint8_t function = get8(received, FUNCTION);
    if ((function & EXCEPTION_BIT) != 0) {
        const auto normal =
            static_cast<std::uint8_t>(function & ~EXCEPTION_BIT);
        if (normal < static_cast<std::uint8_t>(Function::READ_COILS) ||
            (normal > static_cast<std::uint8_t>(Function::WRITE_REGISTER) &&
             normal != static_cast<std::uint8_t>(Function::WRITE_COILS) &&
             normal != static_cast<std::uint8_t>(Function::WRITE_REGISTERS))) {
            return std::nullopt;
        }
        return RTU_EXCEPTION_BYTES;
    }
    switch (static_cast<Function>(function)) {
        case Function::READ_COILS:
        case Function::READ_DISCRETE_INPUTS:
        case Function::READ_HOLDING_REGISTERS:
        case Function::READ_INPUT_REGISTERS:
            if (received.size() <= BYTE_COUNT) {
                return 0;
            }
            return READ_ANSWER_CORE + get8(received, BYTE_COUNT) + CRC_BYTES;
        case Function::WRITE_COIL:
        case Function::WRITE_REGISTER:
        case Function::WRITE_COILS:
        case Function::WRITE_REGISTERS:
            return write_answer_bytes(FrameKind::RTU);
    }
    return std::nullopt;
}

// The state of a frame from another unit (DI 7.2): dropped once whole, with
// its CRC right at its own length, while the wait goes on; anything else
// from it is noise.
SCADA_RT FrameState
other_unit_state(std::span<const std::byte> received) noexcept {
    const std::optional<std::size_t> total = other_unit_length(received);
    if (!total || *total > MAX_RTU_FRAME_BYTES) {
        return broken();
    }
    if (*total == 0) {
        return need(received.size() + 1, received.size());
    }
    if (received.size() < *total) {
        return need(*total, received.size());
    }
    if (!crc_matches(received.first(*total))) {
        return broken();
    }
    // The unit it carries, for the `driver-stale-frame` record (DI 0.26).
    return FrameState{.kind = FrameState::Kind::STALE,
                      .length = *total,
                      .received_unit = get8(received, UNIT)};
}

}  // namespace

FrameState rtu_frame_state(const ExpectedAnswer& expected,
                           std::span<const std::byte> received) noexcept {
    if (!expected.valid || expected.framing != FrameKind::RTU) {
        return broken();
    }
    if (received.empty()) {
        return need(1, 0);
    }
    if (get8(received, UNIT) != expected.unit_id) {
        return other_unit_state(received);
    }
    if (received.size() <= FUNCTION) {
        return need(FUNCTION + 1, received.size());
    }
    const std::uint8_t function = get8(received, FUNCTION);
    std::size_t total = 0;
    if (function ==
        static_cast<std::uint8_t>(expected.function | EXCEPTION_BIT)) {
        total = RTU_EXCEPTION_BYTES;
    } else if (function == expected.function) {
        total = expected.answer_bytes;
        if (!expected.write) {
            if (received.size() <= BYTE_COUNT) {
                return need(BYTE_COUNT + 1, received.size());
            }
            if (get8(received, BYTE_COUNT) != expected.data_bytes) {
                return broken();
            }
        }
    } else {
        return broken();
    }
    if (received.size() < total) {
        return need(total, received.size());
    }
    if (!crc_matches(received.first(total))) {
        return broken();
    }
    return FrameState{.kind = FrameState::Kind::COMPLETE, .length = total};
}

FrameState answer_frame_state(const ExpectedAnswer& expected,
                              std::span<const std::byte> received) noexcept {
    if (expected.framing == FrameKind::RTU) {
        return rtu_frame_state(expected, received);
    }
    return tcp_frame_state(expected, received);
}

ReadAnswer parse_read_answer(const ExpectedAnswer& expected,
                             std::span<const std::byte> frame) noexcept {
    const FrameState state = answer_frame_state(expected, frame);
    if (expected.write || state.kind != FrameState::Kind::COMPLETE ||
        state.length != frame.size()) {
        return ReadAnswer{};
    }
    const std::size_t base = head(expected.framing);
    if (get8(frame, base + FUNCTION) != expected.function) {
        return ReadAnswer{.kind = ReadAnswer::Kind::EXCEPTION,
                          .exception = get8(frame, base + EXCEPTION_CODE),
                          .data = {}};
    }
    return ReadAnswer{.kind = ReadAnswer::Kind::DATA,
                      .exception = 0,
                      .data = frame.subspan(base + DATA, expected.data_bytes)};
}

WriteAnswer parse_write_answer(const ExpectedAnswer& expected,
                               std::span<const std::byte> frame) noexcept {
    const FrameState state = answer_frame_state(expected, frame);
    if (!expected.write || state.kind != FrameState::Kind::COMPLETE ||
        state.length != frame.size()) {
        return WriteAnswer{};
    }
    const std::size_t base = head(expected.framing);
    if (get8(frame, base + FUNCTION) != expected.function) {
        return WriteAnswer{.kind = WriteAnswer::Kind::EXCEPTION,
                           .exception = get8(frame, base + EXCEPTION_CODE),
                           .echo_address = 0,
                           .echo_field = 0};
    }
    const std::uint16_t address = get16(frame, base + ADDRESS);
    const std::uint16_t field = get16(frame, base + VALUE);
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
