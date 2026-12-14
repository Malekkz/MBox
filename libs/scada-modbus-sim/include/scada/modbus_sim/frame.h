#ifndef SCADA_MODBUS_SIM_FRAME_H
#define SCADA_MODBUS_SIM_FRAME_H

// The server side of the Modbus frames, for the simulator (driver interface
// contract 14; decisions D-243, D-288): the parse of a request a driver
// sends, in Modbus TCP or RTU framing, and the answers the simulator
// writes. Written apart from the driver's own frame code
// (libscada-drv-modbus), so that a mistake in one is not mirrored in the
// other: the CRC here is computed bit by bit, the driver's from a table.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace scada::modbus_sim {

// The header: transaction id (2), protocol id (2), length (2), unit id (1).
inline constexpr std::size_t MBAP_BYTES = 7;
// The largest legal Modbus TCP frame.
inline constexpr std::size_t MAX_FRAME_BYTES = 260;
// The largest legal RTU frame: unit id, a PDU of at most 253 bytes, CRC.
inline constexpr std::size_t MAX_RTU_FRAME_BYTES = 256;
inline constexpr std::size_t RTU_CRC_BYTES = 2;

// What a listener speaks (D-288): Modbus TCP, or RTU (unit id, PDU, CRC
// low byte first) on a pseudo-terminal or over TCP (`rtu_over_tcp`).
enum class Framing : std::uint8_t { TCP, RTU };
// The exception codes the simulator gives (the Modbus protocol).
inline constexpr std::uint8_t ILLEGAL_FUNCTION = 0x01;
inline constexpr std::uint8_t ILLEGAL_ADDRESS = 0x02;
inline constexpr std::uint8_t ILLEGAL_VALUE = 0x03;
inline constexpr std::uint8_t SERVER_BUSY = 0x06;

// The most data bytes of a write of functions 15 and 16: 123 registers or
// 1,968 bits (annex A).
inline constexpr std::size_t MAX_WRITE_DATA = 246;

// A read request of functions 1 to 4, or a write of functions 5, 6, 15
// and 16.
struct Request {
    std::uint16_t transaction_id = 0;
    std::uint8_t unit_id = 0;
    std::uint8_t function = 0;
    std::uint16_t address = 0;
    std::uint16_t quantity = 0;  // 1 for functions 5 and 6
    // A write: the value of functions 5 and 6, and the data of 15 and 16.
    std::uint16_t value = 0;
    std::uint8_t byte_count = 0;
    std::array<std::byte, MAX_WRITE_DATA> data{};
    // A write whose PDU length or byte count does not fit its function:
    // answered "illegal value" (03).
    bool malformed = false;
};

// What the bytes received on a connection start with.
struct Parsed {
    enum class Kind : std::uint8_t {
        NEED_MORE,    // not a whole frame yet
        READ,         // a read of functions 1 to 4: `request`
        WRITE,        // a write of functions 5, 6, 15 or 16: `request`
        UNSUPPORTED,  // a whole frame of another function, or a read whose
                      // PDU is not 5 bytes: answered "illegal function"
                      // with `request`'s transaction id, unit and function
        BROKEN,       // TCP: not a Modbus TCP frame, the connection is
                      // closed. RTU: a CRC that does not match, or a
                      // frame longer than 256 bytes: every byte received
                      // is dropped, and nothing answered
    };
    Kind kind = Kind::NEED_MORE;
    std::size_t length = 0;  // the frame's bytes, for READ and UNSUPPORTED
    Request request{};
};

// Parses the frame at the start of `bytes`: a protocol id other than 0, or
// a length outside 2 to 254, is BROKEN. Reads only `bytes`.
[[nodiscard]] Parsed parse_request(std::span<const std::byte> bytes) noexcept;

// The CRC-16 of an RTU frame's bytes before its CRC (polynomial 0xA001
// reflected, initial value 0xFFFF).
[[nodiscard]] std::uint16_t rtu_crc(std::span<const std::byte> bytes) noexcept;

// Parses the RTU frame at the start of `bytes`, split by length and CRC as
// the driver splits its answers, not by silences. A read of functions 1 to
// 4 and a write of 5 or 6 are 8 bytes; a write of 15 or 16 is 9 bytes and
// its byte count. Another function has no length the simulator knows: the
// frame is the shortest run of at least 4 bytes whose last two are the CRC
// of the rest, UNSUPPORTED. A CRC that does not match, or no such run
// within 256 bytes, is BROKEN. The request's transaction id is 0. Reads
// only `bytes`.
[[nodiscard]] Parsed parse_rtu_request(
    std::span<const std::byte> bytes) noexcept;

// The parse of `framing`.
[[nodiscard]] Parsed parse_request(Framing framing,
                                   std::span<const std::byte> bytes) noexcept;

// The RTU frame of the Modbus TCP frame `tcp_frame`: its unit id and PDU,
// then their CRC; with `bad_crc`, both CRC bytes inverted. Nothing when
// `tcp_frame` is shorter than its header and a function code.
[[nodiscard]] std::vector<std::byte> to_rtu(
    std::span<const std::byte> tcp_frame, bool bad_crc);

// The write functions.
inline constexpr std::uint8_t WRITE_COIL = 5;
inline constexpr std::uint8_t WRITE_REGISTER = 6;
inline constexpr std::uint8_t WRITE_COILS = 15;
inline constexpr std::uint8_t WRITE_REGISTERS = 16;

// True for the write functions 5, 6, 15 and 16.
[[nodiscard]] constexpr bool is_write(std::uint8_t function) noexcept {
    return function == WRITE_COIL || function == WRITE_REGISTER ||
           function == WRITE_COILS || function == WRITE_REGISTERS;
}

// The values a well-formed write carries, one per coil (0 or 1) or
// register, from its first address on; none when it is malformed, its
// quantity is outside its function's limits (1 to 1,968 bits, 1 to 123
// registers) or past the table's end, its byte count does not match its
// quantity, or a function 5 value is neither 0xFF00 nor 0x0000.
[[nodiscard]] std::optional<std::vector<std::uint16_t>> write_values(
    const Request& request);

// Appends the normal answer to a write: its function and address, and the
// value (5, 6) or the quantity (15, 16) it received.
void append_write_answer(std::vector<std::byte>& out, const Request& request);

// True when a read's quantity is within its function's limits (1 to 2,000
// bits, 1 to 125 registers) and its range ends within the table.
[[nodiscard]] bool quantity_allowed(const Request& request) noexcept;

// Appends the normal answer to `request`, whose data is `values`: one 0 or
// 1 per bit of functions 1 and 2, one register per value of 3 and 4.
void append_read_answer(std::vector<std::byte>& out, const Request& request,
                        std::span<const std::uint16_t> values);

// Appends an exception answer to `request` with `code`.
void append_exception(std::vector<std::byte>& out, const Request& request,
                      std::uint8_t code);

}  // namespace scada::modbus_sim

#endif  // SCADA_MODBUS_SIM_FRAME_H
