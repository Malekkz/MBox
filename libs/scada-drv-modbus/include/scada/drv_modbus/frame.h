#ifndef SCADA_DRV_MODBUS_FRAME_H
#define SCADA_DRV_MODBUS_FRAME_H

// The Modbus TCP and RTU frames (driver interface contract annex A, "Frame
// checks"; decisions D-241, D-257 and D-288): the encoding of a read request
// of functions 1 to 4 and of a write of functions 5, 6, 15 and 16, the test
// of the bytes received so far that `frame_state` makes, and the parse of a
// complete answer that `decode` makes. Pure functions over spans: no
// allocation, no system call, no state.
//
// A Modbus TCP frame is a 7-byte header (MBAP: transaction id, protocol id,
// length, unit id) and a PDU (function code and data). Every number is
// big-endian. The length counts the unit id and the PDU.
//
// A Modbus RTU frame (on a serial line, and on `rtu_over_tcp`) is the unit
// id, the PDU and a CRC-16 sent low byte first: no transaction id, no
// length. Its size follows from the function code and, for a read's answer,
// the byte count.

#include "scada/common/realtime.h"
#include "scada/driver/protocol.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace scada::drv_modbus {

// The header: transaction id (2), protocol id (2), length (2), unit id (1).
inline constexpr std::size_t MBAP_BYTES = 7;
// The bytes before the length field ends: what is needed to know a frame's
// size.
inline constexpr std::size_t MBAP_LENGTH_END = 6;
// The largest Modbus TCP frame (annex A: "nothing beyond 260 bytes").
inline constexpr std::size_t MAX_TCP_FRAME_BYTES = 260;
// The length field's bounds (annex A: 2 to 254): the unit id and at least
// a function code, at most the unit id and a PDU of 253 bytes.
inline constexpr std::uint16_t MIN_MBAP_LENGTH = 2;
inline constexpr std::uint16_t MAX_MBAP_LENGTH = 254;
// The request of a read: the header, the function, address and quantity.
inline constexpr std::size_t READ_REQUEST_BYTES = MBAP_BYTES + 5;
// The answer that reports an exception: the header, function + 0x80, code.
inline constexpr std::size_t EXCEPTION_ANSWER_BYTES = MBAP_BYTES + 2;
// The bit set in the function code of an exception answer.
inline constexpr std::uint8_t EXCEPTION_BIT = 0x80;
// The largest quantity of one read (the Modbus protocol; annex A, block
// planning).
inline constexpr std::uint16_t MAX_READ_BITS = 2000;
inline constexpr std::uint16_t MAX_READ_REGISTERS = 125;
// The largest quantity of one write of registers or coils (annex A, block
// planning).
inline constexpr std::uint16_t MAX_WRITE_QUANTITY = 123;
inline constexpr std::uint16_t MAX_WRITE_BITS = 1968;
// The request of a write of one coil or register (functions 5 and 6): the
// header, the function, the address and the value. Its normal answer is
// the same frame echoed; the normal answer of functions 15 and 16 has its
// length too, with the quantity in place of the value.
inline constexpr std::size_t WRITE_ONE_BYTES = MBAP_BYTES + 5;
inline constexpr std::size_t WRITE_ANSWER_BYTES = WRITE_ONE_BYTES;
// The bytes of a function 15 or 16 request before its values: the header,
// the function, the address, the quantity and the byte count.
inline constexpr std::size_t WRITE_MANY_HEAD = MBAP_BYTES + 6;
// The value of function 5 that turns a coil on; 0x0000 turns it off.
inline constexpr std::uint16_t COIL_ON = 0xFF00;
// The number of addresses of a table: 0 to 65,535.
inline constexpr std::uint32_t TABLE_ADDRESSES = 65'536;

// The framing of a frame: TCP's header, or RTU's unit id and CRC.
enum class FrameKind : std::uint8_t { TCP = 1, RTU };

// The largest Modbus RTU frame (annex A: "nothing beyond 256 bytes").
inline constexpr std::size_t MAX_RTU_FRAME_BYTES = 256;
// The bytes an RTU frame adds to its unit id and PDU: the CRC.
inline constexpr std::size_t CRC_BYTES = 2;
// The bytes a TCP frame adds to its unit id and PDU: the MBAP header before
// the unit id.
inline constexpr std::size_t TCP_EXTRA_BYTES = MBAP_LENGTH_END;

// The bytes `kind` adds to a frame's unit id and PDU.
SCADA_RT [[nodiscard]] constexpr std::size_t extra_bytes(
    FrameKind kind) noexcept {
    return kind == FrameKind::RTU ? CRC_BYTES : TCP_EXTRA_BYTES;
}

// The largest frame of `kind`.
SCADA_RT [[nodiscard]] constexpr std::size_t max_frame_bytes(
    FrameKind kind) noexcept {
    return kind == FrameKind::RTU ? MAX_RTU_FRAME_BYTES : MAX_TCP_FRAME_BYTES;
}

// The CRC-16 of the Modbus serial line (polynomial 0xA001 reflected,
// initial value 0xFFFF) over `bytes`, from a table built at compile time.
// An RTU frame carries it low byte first.
SCADA_RT [[nodiscard]] std::uint16_t crc16(
    std::span<const std::byte> bytes) noexcept;

// The functions of annex A this build sends. Function 15 is sent for one
// coil only (D-257, choice 1); the frame layer encodes any quantity.
enum class Function : std::uint8_t {
    READ_COILS = 1,
    READ_DISCRETE_INPUTS = 2,
    READ_HOLDING_REGISTERS = 3,
    READ_INPUT_REGISTERS = 4,
    WRITE_COIL = 5,
    WRITE_REGISTER = 6,
    WRITE_COILS = 15,
    WRITE_REGISTERS = 16,
};

// True for a function whose answer carries bits (coils, discrete inputs),
// false for one that carries 16-bit registers.
[[nodiscard]] constexpr bool reads_bits(Function function) noexcept {
    return function == Function::READ_COILS ||
           function == Function::READ_DISCRETE_INPUTS;
}

// One read request: the frame's fields. On RTU the transaction id is not
// sent.
struct ReadRequest {
    FrameKind framing = FrameKind::TCP;
    std::uint16_t transaction_id = 0;
    std::uint8_t unit_id = 0;
    Function function = Function::READ_HOLDING_REGISTERS;
    std::uint16_t address = 0;   // protocol address, after `address_base`
    std::uint16_t quantity = 0;  // bits or registers
};

// True when `request` can be sent: a function of the read path, a quantity
// of 1 to MAX_READ_BITS (functions 1 and 2) or 1 to MAX_READ_REGISTERS
// (functions 3 and 4), and an address range that ends within the table.
SCADA_RT [[nodiscard]] bool valid_read(const ReadRequest& request) noexcept;

// The bytes of data the normal answer to a valid read carries: one bit per
// coil or input rounded up to whole bytes, or two bytes per register.
SCADA_RT [[nodiscard]] std::size_t read_data_bytes(
    Function function, std::uint16_t quantity) noexcept;

// The length of the normal answer to a valid read in `kind`: the header,
// the function, the byte count and the data (TCP), or the unit id, the
// function, the byte count, the data and the CRC (RTU). At most 255 bytes.
SCADA_RT [[nodiscard]] std::size_t read_answer_bytes(
    Function function, std::uint16_t quantity,
    FrameKind kind = FrameKind::TCP) noexcept;

// The length of a read request in `kind`: READ_REQUEST_BYTES on TCP, 8 on
// RTU.
SCADA_RT [[nodiscard]] constexpr std::size_t read_request_bytes(
    FrameKind kind) noexcept {
    return READ_REQUEST_BYTES - TCP_EXTRA_BYTES + extra_bytes(kind);
}

// The length of the normal answer to a write in `kind`:
// WRITE_ANSWER_BYTES on TCP, 8 on RTU.
SCADA_RT [[nodiscard]] constexpr std::size_t write_answer_bytes(
    FrameKind kind) noexcept {
    return WRITE_ANSWER_BYTES - TCP_EXTRA_BYTES + extra_bytes(kind);
}

// Writes the frame of `request` into the front of `out`, in its framing.
// Returns its length (`read_request_bytes`), or 0 when the request is not
// valid (`valid_read`) or `out` is shorter than the frame; on 0, `out` is
// not written.
SCADA_RT [[nodiscard]] std::size_t encode_read(
    const ReadRequest& request, std::span<std::byte> out) noexcept;

// One write request: the frame's fields. `values` holds the registers
// written, `quantity` of them; for function 5, `values[0]` is COIL_ON or 0;
// for function 15, coil `i` is bit `i % 16` of `values[i / 16]`.
struct WriteRequest {
    FrameKind framing = FrameKind::TCP;
    std::uint16_t transaction_id = 0;
    std::uint8_t unit_id = 0;
    Function function = Function::WRITE_REGISTER;
    std::uint16_t address = 0;   // protocol address, after `address_base`
    std::uint16_t quantity = 1;  // 1 for functions 5 and 6
    std::array<std::uint16_t, MAX_WRITE_QUANTITY> values{};
};

// True when `request` can be sent: function 5 with a quantity of 1 and a
// value of COIL_ON or 0, function 6 with a quantity of 1, function 15 with
// 1 to MAX_WRITE_BITS, or function 16 with 1 to MAX_WRITE_QUANTITY; and an
// address range that ends within the table.
SCADA_RT [[nodiscard]] bool valid_write(const WriteRequest& request) noexcept;

// The length of the frame of a valid write: WRITE_ONE_BYTES for functions 5
// and 6, WRITE_MANY_HEAD and one byte per eight coils for 15 or two bytes
// per register for 16, on TCP; on RTU, 4 bytes fewer. At most 259.
SCADA_RT [[nodiscard]] std::size_t write_request_bytes(
    const WriteRequest& request) noexcept;

// Writes the frame of `request` into the front of `out`. Returns its length
// (`write_request_bytes`), or 0 when the request is not valid
// (`valid_write`) or `out` is shorter than the frame; on 0, `out` is not
// written.
SCADA_RT [[nodiscard]] std::size_t encode_write(
    const WriteRequest& request, std::span<std::byte> out) noexcept;

// What a frame answering `request` must hold, beyond the header's own
// rules: the transaction id, the unit id and function echoed, and the
// normal answer's length and byte count. `valid` is false for a request
// that cannot be sent: no frame answers it.
struct ExpectedAnswer {
    bool valid = false;
    FrameKind framing = FrameKind::TCP;
    std::uint16_t transaction_id = 0;  // TCP only
    std::uint8_t unit_id = 0;
    std::uint8_t function = 0;
    std::size_t answer_bytes = 0;  // the normal answer's frame length
    std::size_t data_bytes = 0;    // its byte count field (a read's)
    // A write's answer has no byte count; it echoes the request's address
    // and its value (5, 6) or quantity (15, 16), which `parse_write_answer`
    // compares (annex A).
    bool write = false;
    std::uint16_t echo_address = 0;
    std::uint16_t echo_value = 0;
};

// The answer `request` expects; not `valid` when the request is not
// (`valid_read`), so that nothing is taken for the answer to a request
// that was never sent.
SCADA_RT [[nodiscard]] ExpectedAnswer expected_answer(
    const ReadRequest& request) noexcept;

// The answer a write `request` expects; not `valid` when the request is not
// (`valid_write`).
SCADA_RT [[nodiscard]] ExpectedAnswer expected_answer(
    const WriteRequest& request) noexcept;

// Says what the bytes received so far are, for `frame_state` (annex A):
//
// - NEED_MORE until the header's length is known, then until the whole frame
//   is there (`need` is the bytes still missing);
// - BROKEN at once when `expected` is not `valid` or not TCP; for a
//   protocol id other
//   than 0, a length outside 2 to 254, or, in
//   a frame with the expected transaction id, another unit id, another
//   function than the request's or its exception form, a length or (on a
//   read) byte count other than the request implies, or an exception answer
//   of another length than 3;
// - STALE (with `length`) for a whole frame with valid header fields and
//   another transaction id: an answer to an earlier request, to be dropped;
// - COMPLETE (with `length`) for a whole frame that answers the request,
//   normally or with an exception.
//
// Reads only `received`, and of it at most the frame's length: bytes after a
// complete frame are left to the caller. Linear in the bytes it reads.
SCADA_RT [[nodiscard]] driver::FrameState tcp_frame_state(
    const ExpectedAnswer& expected,
    std::span<const std::byte> received) noexcept;

// Says what the bytes received so far are on RTU (annex A, DI 7.2;
// D-288). The unit id is checked first:
//
// - from the expected unit: BROKEN at once for another function than the
//   request's or its exception form, or (a read) a byte count other than
//   the request implies, at its third byte; NEED_MORE until the frame's
//   length (5 for an exception, 8 for a write's answer, the byte count's
//   for a read's) is there; then COMPLETE (with `length`) when its CRC is
//   right, else BROKEN;
// - from another unit: NEED_MORE until the length its own function code
//   and byte count imply (functions 1 to 6, 15 and 16, and their exception
//   form) is there, then STALE (with `length`) when its CRC is right, to be
//   dropped and counted while the wait goes on; BROKEN for a function whose
//   length is not known, a length past 256 bytes, or a wrong CRC.
//
// BROKEN at once when `expected` is not `valid` or not RTU. Reads only
// `received`, and of it at most the frame's length. A damaged frame whose
// CRC matches by chance (1 in 65,536) is taken: the residual risk D-288
// records.
SCADA_RT [[nodiscard]] driver::FrameState rtu_frame_state(
    const ExpectedAnswer& expected,
    std::span<const std::byte> received) noexcept;

// `tcp_frame_state` or `rtu_frame_state`, by `expected.framing`.
SCADA_RT [[nodiscard]] driver::FrameState answer_frame_state(
    const ExpectedAnswer& expected,
    std::span<const std::byte> received) noexcept;

// A complete answer to a read, parsed.
struct ReadAnswer {
    enum class Kind : std::uint8_t {
        DATA,       // the normal answer: `data` holds the bits or registers
        EXCEPTION,  // an exception answer: `exception` holds its code
        BROKEN,     // not a valid answer to the request
    };
    Kind kind = Kind::BROKEN;
    std::uint8_t exception = 0;
    // A view into the frame passed to `parse_read_answer`, valid while it
    // is: the answer's data, without the byte count.
    std::span<const std::byte> data;
};

// Parses `frame`, which must be exactly one frame, as the answer to
// `expected`. Makes every check of `answer_frame_state` again, so that it
// never trusts its caller: a frame that it calls COMPLETE parses as
// DATA or EXCEPTION, and anything else as BROKEN. The padding bits after the
// last coil or input are not checked (D-241).
SCADA_RT [[nodiscard]] ReadAnswer parse_read_answer(
    const ExpectedAnswer& expected, std::span<const std::byte> frame) noexcept;

// A complete answer to a write, parsed.
struct WriteAnswer {
    enum class Kind : std::uint8_t {
        ACCEPTED,   // the normal answer, its echo equal to the request's
        EXCEPTION,  // an exception answer: `exception` holds its code
        MISMATCH,   // the normal answer's form, with another address, value
                    // or quantity echoed
        BROKEN,     // not a valid answer to the request
    };
    Kind kind = Kind::BROKEN;
    std::uint8_t exception = 0;
    // ACCEPTED and MISMATCH: the address echoed, and the value (5, 6) or
    // quantity (15, 16) echoed.
    std::uint16_t echo_address = 0;
    std::uint16_t echo_field = 0;
};

// Parses `frame`, which must be exactly one frame, as the answer to the
// write `expected`. Makes every check of `answer_frame_state` again, as
// `parse_read_answer` does, then compares the echo.
SCADA_RT [[nodiscard]] WriteAnswer parse_write_answer(
    const ExpectedAnswer& expected, std::span<const std::byte> frame) noexcept;

// The register at `index` of a register answer's data (big-endian). An
// `index` from `data.size() / 2` on is a broken invariant of the caller,
// which indexes from the data's checked size: the process ends (`panic`).
SCADA_RT [[nodiscard]] std::uint16_t register_at(
    std::span<const std::byte> data, std::size_t index) noexcept;

// The bit at `index` of a coil or input answer's data: bit 0 is the least
// significant bit of the first byte (the Modbus protocol). An `index` from
// `8 * data.size()` on is a broken invariant of the caller: the process
// ends (`panic`).
SCADA_RT [[nodiscard]] bool bit_at(std::span<const std::byte> data,
                                   std::size_t index) noexcept;

}  // namespace scada::drv_modbus

#endif  // SCADA_DRV_MODBUS_FRAME_H
