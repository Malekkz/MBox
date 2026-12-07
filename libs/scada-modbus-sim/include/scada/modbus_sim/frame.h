#ifndef SCADA_MODBUS_SIM_FRAME_H
#define SCADA_MODBUS_SIM_FRAME_H

// The server side of the Modbus TCP frame, for the simulator (driver
// interface contract 14; decision D-243): the parse of a request a driver
// sends, and the answers the simulator writes. Written apart from the
// driver's own frame code (libscada-drv-modbus), so that a mistake in one
// is not mirrored in the other.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace scada::modbus_sim {

// The header: transaction id (2), protocol id (2), length (2), unit id (1).
inline constexpr std::size_t MBAP_BYTES = 7;
// The largest legal Modbus TCP frame.
inline constexpr std::size_t MAX_FRAME_BYTES = 260;
// The exception codes the simulator gives (the Modbus protocol).
inline constexpr std::uint8_t ILLEGAL_FUNCTION = 0x01;
inline constexpr std::uint8_t ILLEGAL_ADDRESS = 0x02;
inline constexpr std::uint8_t ILLEGAL_VALUE = 0x03;
inline constexpr std::uint8_t SERVER_BUSY = 0x06;

// A read request of functions 1 to 4.
struct Request {
    std::uint16_t transaction_id = 0;
    std::uint8_t unit_id = 0;
    std::uint8_t function = 0;
    std::uint16_t address = 0;
    std::uint16_t quantity = 0;
};

// What the bytes received on a connection start with.
struct Parsed {
    enum class Kind : std::uint8_t {
        NEED_MORE,    // not a whole frame yet
        READ,         // a read of functions 1 to 4: `request`
        UNSUPPORTED,  // a whole frame of another function, or a read whose
                      // PDU is not 5 bytes: answered "illegal function"
                      // with `request`'s transaction id, unit and function
        BROKEN,       // not a Modbus TCP frame: the connection is closed
    };
    Kind kind = Kind::NEED_MORE;
    std::size_t length = 0;  // the frame's bytes, for READ and UNSUPPORTED
    Request request{};
};

// Parses the frame at the start of `bytes`: a protocol id other than 0, or
// a length outside 2 to 254, is BROKEN. Reads only `bytes`.
[[nodiscard]] Parsed parse_request(std::span<const std::byte> bytes) noexcept;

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
