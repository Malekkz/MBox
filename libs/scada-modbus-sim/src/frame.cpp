#include "scada/modbus_sim/frame.h"

#include <cstddef>
#include <cstdint>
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

void append_exception(std::vector<std::byte>& out, const Request& request,
                      std::uint8_t code) {
    put_header(out, request, 2);
    out.push_back(static_cast<std::byte>(request.function | EXCEPTION_BIT));
    out.push_back(std::byte{code});
}

}  // namespace scada::modbus_sim
