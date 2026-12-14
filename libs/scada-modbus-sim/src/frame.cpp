#include "scada/modbus_sim/frame.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace scada::modbus_sim {

namespace {

constexpr unsigned BYTE_BITS = 8;
constexpr unsigned BYTE_MASK = 0xFFU;
constexpr std::size_t LENGTH_END = 6;
constexpr std::size_t UNIT_AT = 6;
constexpr std::size_t FUNCTION_AT = 7;
constexpr std::uint16_t MIN_LENGTH = 2;
constexpr std::uint16_t MAX_LENGTH = 254;
constexpr std::uint16_t READ_LENGTH = 6;  // unit id and a PDU of 5 bytes
constexpr std::uint8_t LAST_READ = 4;
constexpr std::uint16_t MAX_BITS = 2000;
constexpr std::uint16_t MAX_REGISTERS = 125;
constexpr std::uint32_t TABLE_ADDRESSES = 65'536;
constexpr std::uint8_t EXCEPTION_BIT = 0x80;
// Functions 5 and 6: unit id, function, address and value.
constexpr std::uint16_t SINGLE_WRITE_LENGTH = 6;
// Functions 15 and 16 before their data: unit id, function, address,
// quantity and byte count.
constexpr std::uint16_t MULTIPLE_WRITE_HEAD = 7;
// The byte count of functions 15 and 16, from the function code.
constexpr std::size_t BYTE_COUNT_OFFSET = 5;
// RTU: unit id, function code and CRC, the least a frame has.
constexpr std::size_t RTU_SHORTEST = 4;
constexpr std::size_t RTU_FUNCTION_AT = 1;
// RTU: a read (functions 1 to 4) or a write of 5 or 6, CRC included.
constexpr std::size_t RTU_FIXED_BYTES = 8;
// RTU: functions 15 and 16, CRC included, before their data.
constexpr std::size_t RTU_MULTIPLE_HEAD = 9;
constexpr std::uint16_t CRC_INITIAL = 0xFFFF;
constexpr std::uint16_t CRC_POLYNOMIAL = 0xA001;
constexpr std::uint16_t MAX_WRITE_BITS = 1968;
constexpr std::uint16_t MAX_WRITE_REGISTERS = 123;
constexpr std::uint16_t COIL_ON = 0xFF00;

std::uint16_t get16(std::span<const std::byte> bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(
        (std::to_integer<unsigned>(bytes[offset]) << BYTE_BITS) |
        std::to_integer<unsigned>(bytes[offset + 1]));
}

void put16(std::vector<std::byte>& out, unsigned value) {
    out.push_back(static_cast<std::byte>((value >> BYTE_BITS) & BYTE_MASK));
    out.push_back(static_cast<std::byte>(value & BYTE_MASK));
}

void put_header(std::vector<std::byte>& out, const Request& request,
                std::size_t pdu_bytes) {
    put16(out, request.transaction_id);
    put16(out, 0);
    put16(out, static_cast<unsigned>(pdu_bytes + 1));
    out.push_back(std::byte{request.unit_id});
}

// The write of `request`, from the bytes of a whole frame whose function
// code is at `function_at`, and whose unit id and PDU are `length` bytes.
void parse_write(std::span<const std::byte> bytes, std::size_t function_at,
                 std::size_t length, Request& request) {
    const bool single =
        request.function == WRITE_COIL || request.function == WRITE_REGISTER;
    if (single) {
        if (length != SINGLE_WRITE_LENGTH) {
            request.malformed = true;
            return;
        }
        request.address = get16(bytes, function_at + 1);
        request.value = get16(bytes, function_at + 3);
        request.quantity = 1;
        return;
    }
    if (length < MULTIPLE_WRITE_HEAD) {
        request.malformed = true;
        return;
    }
    request.address = get16(bytes, function_at + 1);
    request.quantity = get16(bytes, function_at + 3);
    const std::size_t count_at = function_at + BYTE_COUNT_OFFSET;
    request.byte_count = std::to_integer<std::uint8_t>(bytes[count_at]);
    if (length != MULTIPLE_WRITE_HEAD + std::size_t{request.byte_count} ||
        request.byte_count > MAX_WRITE_DATA) {
        request.malformed = true;
        return;
    }
    std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(count_at + 1),
                request.byte_count, request.data.begin());
}

// True when the last two of `frame`'s bytes are the CRC of the rest, low
// byte first.
bool crc_right(std::span<const std::byte> frame) noexcept {
    const std::size_t body = frame.size() - RTU_CRC_BYTES;
    const std::uint16_t crc = rtu_crc(frame.first(body));
    return std::to_integer<unsigned>(frame[body]) == (crc & BYTE_MASK) &&
           std::to_integer<unsigned>(frame[body + 1]) == (crc >> BYTE_BITS);
}

// The length of an RTU frame of a function the simulator does not serve:
// the shortest run whose last two bytes are the CRC of the rest; 0 while
// none is whole, nothing past 256 bytes.
std::optional<std::size_t> unknown_length(
    std::span<const std::byte> bytes) noexcept {
    const std::size_t most = std::min(bytes.size(), MAX_RTU_FRAME_BYTES);
    for (std::size_t length = RTU_SHORTEST; length <= most; ++length) {
        if (crc_right(bytes.first(length))) {
            return length;
        }
    }
    if (bytes.size() >= MAX_RTU_FRAME_BYTES) {
        return std::nullopt;
    }
    return 0;
}

}  // namespace

Parsed parse_request(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() < LENGTH_END) {
        return Parsed{};
    }
    const std::uint16_t length = get16(bytes, 4);
    if (get16(bytes, 2) != 0 || length < MIN_LENGTH || length > MAX_LENGTH) {
        return Parsed{.kind = Parsed::Kind::BROKEN};
    }
    const std::size_t total = LENGTH_END + length;
    if (bytes.size() < total) {
        return Parsed{};
    }
    Request request{
        .transaction_id = get16(bytes, 0),
        .unit_id = std::to_integer<std::uint8_t>(bytes[UNIT_AT]),
        .function = std::to_integer<std::uint8_t>(bytes[FUNCTION_AT])};
    if (is_write(request.function)) {
        parse_write(bytes, FUNCTION_AT, length, request);
        return Parsed{
            .kind = Parsed::Kind::WRITE, .length = total, .request = request};
    }
    if (request.function == 0 || request.function > LAST_READ ||
        length != READ_LENGTH) {
        return Parsed{.kind = Parsed::Kind::UNSUPPORTED,
                      .length = total,
                      .request = request};
    }
    request.address = get16(bytes, MBAP_BYTES + 1);
    request.quantity = get16(bytes, MBAP_BYTES + 3);
    return Parsed{
        .kind = Parsed::Kind::READ, .length = total, .request = request};
}

std::uint16_t rtu_crc(std::span<const std::byte> bytes) noexcept {
    std::uint16_t crc = CRC_INITIAL;
    for (const std::byte byte : bytes) {
        crc ^= std::to_integer<std::uint16_t>(byte);
        for (unsigned bit = 0; bit < BYTE_BITS; ++bit) {
            const bool carry = (crc & 1U) != 0;
            crc = static_cast<std::uint16_t>(crc >> 1U);
            if (carry) {
                crc ^= CRC_POLYNOMIAL;
            }
        }
    }
    return crc;
}

Parsed parse_rtu_request(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() <= RTU_FUNCTION_AT) {
        return Parsed{};
    }
    Request request{
        .unit_id = std::to_integer<std::uint8_t>(bytes[0]),
        .function = std::to_integer<std::uint8_t>(bytes[RTU_FUNCTION_AT])};
    std::size_t total = RTU_FIXED_BYTES;
    if (request.function == WRITE_COILS ||
        request.function == WRITE_REGISTERS) {
        const std::size_t count_at = RTU_FUNCTION_AT + BYTE_COUNT_OFFSET;
        if (bytes.size() <= count_at) {
            return Parsed{};
        }
        total =
            RTU_MULTIPLE_HEAD + std::to_integer<std::size_t>(bytes[count_at]);
    } else if (request.function == 0 ||
               (request.function > LAST_READ && !is_write(request.function))) {
        const std::optional<std::size_t> length = unknown_length(bytes);
        if (!length) {
            return Parsed{.kind = Parsed::Kind::BROKEN};
        }
        if (*length == 0) {
            return Parsed{};
        }
        return Parsed{.kind = Parsed::Kind::UNSUPPORTED,
                      .length = *length,
                      .request = request};
    }
    if (total > MAX_RTU_FRAME_BYTES) {
        return Parsed{.kind = Parsed::Kind::BROKEN};
    }
    if (bytes.size() < total) {
        return Parsed{};
    }
    if (!crc_right(bytes.first(total))) {
        return Parsed{.kind = Parsed::Kind::BROKEN};
    }
    if (is_write(request.function)) {
        parse_write(bytes, RTU_FUNCTION_AT, total - RTU_CRC_BYTES, request);
        return Parsed{
            .kind = Parsed::Kind::WRITE, .length = total, .request = request};
    }
    request.address = get16(bytes, RTU_FUNCTION_AT + 1);
    request.quantity = get16(bytes, RTU_FUNCTION_AT + 3);
    return Parsed{
        .kind = Parsed::Kind::READ, .length = total, .request = request};
}

Parsed parse_request(Framing framing,
                     std::span<const std::byte> bytes) noexcept {
    return framing == Framing::RTU ? parse_rtu_request(bytes)
                                   : parse_request(bytes);
}

std::vector<std::byte> to_rtu(std::span<const std::byte> tcp_frame,
                              bool bad_crc) {
    if (tcp_frame.size() <= MBAP_BYTES) {
        return {};
    }
    const std::span<const std::byte> body = tcp_frame.subspan(UNIT_AT);
    std::vector<std::byte> out(body.begin(), body.end());
    std::uint16_t crc = rtu_crc(body);
    if (bad_crc) {
        crc = static_cast<std::uint16_t>(~crc);
    }
    out.push_back(static_cast<std::byte>(crc & BYTE_MASK));
    out.push_back(static_cast<std::byte>(crc >> BYTE_BITS));
    return out;
}

bool quantity_allowed(const Request& request) noexcept {
    const std::uint16_t most = request.function <= 2 ? MAX_BITS : MAX_REGISTERS;
    return request.quantity >= 1 && request.quantity <= most &&
           std::uint32_t{request.address} + request.quantity <= TABLE_ADDRESSES;
}

void append_read_answer(std::vector<std::byte>& out, const Request& request,
                        std::span<const std::uint16_t> values) {
    const bool bits = request.function <= 2;
    const std::size_t data =
        bits ? (values.size() + BYTE_BITS - 1) / BYTE_BITS : 2 * values.size();
    put_header(out, request, 2 + data);
    out.push_back(std::byte{request.function});
    out.push_back(static_cast<std::byte>(data));
    if (!bits) {
        for (const std::uint16_t value : values) {
            put16(out, value);
        }
        return;
    }
    for (std::size_t first = 0; first < values.size(); first += BYTE_BITS) {
        unsigned byte = 0;
        for (std::size_t bit = 0;
             bit < BYTE_BITS && first + bit < values.size(); ++bit) {
            if (values[first + bit] != 0) {
                byte |= 1U << bit;
            }
        }
        out.push_back(static_cast<std::byte>(byte));
    }
}

std::optional<std::vector<std::uint16_t>> write_values(const Request& request) {
    if (request.malformed || !is_write(request.function)) {
        return std::nullopt;
    }
    std::vector<std::uint16_t> values;
    if (request.function == WRITE_COIL) {
        if (request.value != COIL_ON && request.value != 0) {
            return std::nullopt;
        }
        values.push_back(request.value == COIL_ON ? 1 : 0);
        return values;
    }
    if (request.function == WRITE_REGISTER) {
        values.push_back(request.value);
        return values;
    }
    const bool bits = request.function == WRITE_COILS;
    const std::uint16_t most = bits ? MAX_WRITE_BITS : MAX_WRITE_REGISTERS;
    const std::size_t bytes =
        bits ? (std::size_t{request.quantity} + BYTE_BITS - 1) / BYTE_BITS
             : 2 * std::size_t{request.quantity};
    if (request.quantity < 1 || request.quantity > most ||
        std::uint32_t{request.address} + request.quantity > TABLE_ADDRESSES ||
        request.byte_count != bytes) {
        return std::nullopt;
    }
    const std::span<const std::byte> data(request.data.data(),
                                          request.byte_count);
    values.reserve(request.quantity);
    for (std::size_t index = 0; index < request.quantity; ++index) {
        if (bits) {
            const auto byte =
                std::to_integer<unsigned>(data[index / BYTE_BITS]);
            values.push_back(
                static_cast<std::uint16_t>((byte >> (index % BYTE_BITS)) & 1U));
        } else {
            values.push_back(get16(data, 2 * index));
        }
    }
    return values;
}

void append_write_answer(std::vector<std::byte>& out, const Request& request) {
    constexpr std::size_t ECHO_PDU = 5;
    put_header(out, request, ECHO_PDU);
    out.push_back(std::byte{request.function});
    put16(out, request.address);
    const bool single =
        request.function == WRITE_COIL || request.function == WRITE_REGISTER;
    put16(out, single ? request.value : request.quantity);
}

void append_exception(std::vector<std::byte>& out, const Request& request,
                      std::uint8_t code) {
    put_header(out, request, 2);
    out.push_back(static_cast<std::byte>(request.function | EXCEPTION_BIT));
    out.push_back(std::byte{code});
}

}  // namespace scada::modbus_sim
