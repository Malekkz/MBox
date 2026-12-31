// The Modbus protocol's calls other than `configure` (driver interface
// contract 2.2, annex A; decisions D-242 and D-257): the caps, the plan,
// and the worker's encode, frame test and decode of reads and writes over
// TCP.

#include "scada/drv_modbus/protocol.h"

#include "binder.h"
#include "scada/common/large_allocator.h"
#include "scada/common/status.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/identity_setup.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/drv_modbus/binding.h"
#include "scada/drv_modbus/frame.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace scada::drv_modbus {

namespace {

using driver::DecodeResult;
using driver::EncodeResult;
using driver::FrameState;
using driver::RawKind;
using driver::RawValue;
using driver::Request;

constexpr std::uint64_t MAX_ADDRESS_VALUE = TABLE_ADDRESSES - 1;
constexpr std::uint32_t UNIT_ID_MAX = 255;
// The most registers of one write (annex A, block planning).
constexpr std::uint64_t MAX_WRITE_REGISTERS = 123;
constexpr std::uint32_t TID_MASK = 0xFFFFU;
// The unit ids of a device in RTU framing (annex A): 0 is a broadcast.
constexpr std::uint32_t SERIAL_UNIT_MIN = 1;
constexpr std::uint32_t SERIAL_UNIT_MAX = 247;
constexpr unsigned BYTE_BITS = 8;
constexpr unsigned REGISTER_BITS = 16;
constexpr std::uint64_t BYTE_MASK = 0xFFU;
constexpr std::uint64_t REGISTER_MASK = 0xFFFFU;
constexpr std::uint64_t MOD10K_DIGIT_MAX = 9'999;
constexpr std::uint64_t MOD10K_BASE = 10'000;
constexpr std::int64_t INT64_MAX_NS = std::numeric_limits<std::int64_t>::max();
constexpr std::uint64_t DOUBLE_POINT_FAULT = 3;
constexpr std::size_t MAX_PATTERN_REGISTERS = 4;
constexpr std::int64_t CENTURY_2000 = 2000;
constexpr std::int64_t YEAR2_MAX = 99;
// The years int64 nanoseconds since 1970 hold whole (1678 to 2261).
constexpr std::int64_t YEAR_MIN = 1678;
constexpr std::int64_t YEAR_MAX = 2261;
constexpr std::int64_t MONTHS = 12;
constexpr std::int64_t HOUR_MAX = 23;
constexpr std::int64_t MINUTE_MAX = 59;
constexpr std::int64_t SECOND_MAX = 59;
constexpr std::int64_t MS_MAX = 999;
constexpr std::int64_t SECONDS_PER_DAY = 86'400;
constexpr std::int64_t SECONDS_PER_HOUR = 3'600;
constexpr std::int64_t SECONDS_PER_MINUTE = 60;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NS_PER_MS = 1'000'000;
// The days of a 400-year era of the Gregorian calendar, and from 0000-03-01
// to 1970-01-01 (days_from_civil).
constexpr std::int64_t DAYS_PER_ERA = 146'097;
constexpr std::int64_t DAYS_TO_1970 = 719'468;
constexpr std::byte ASCII_HIGH{0x80};
constexpr std::byte NUL{0};
constexpr std::byte SPACE{' '};
constexpr unsigned UTF8_LEAD = 0xC0U;
constexpr unsigned UTF8_CONTINUATION = 0x80U;
constexpr unsigned UTF8_SIX_BITS = 0x3FU;
constexpr unsigned UTF8_SHIFT = 6U;
constexpr unsigned NIBBLE_BITS = 4U;
constexpr unsigned NIBBLE_MASK = 0x0FU;
constexpr std::string_view HEX_DIGITS = "0123456789abcdef";
constexpr std::int64_t LEAP_FEBRUARY = 29;

// The frame of `framing`: TCP's on a stream, RTU's on a serial line and on
// `rtu_over_tcp`; nullopt for a framing this protocol does not know.
SCADA_RT std::optional<FrameKind> frame_kind(driver::Framing framing) noexcept {
    switch (framing) {
        case driver::Framing::STREAM:
            return FrameKind::TCP;
        case driver::Framing::SERIAL:
        case driver::Framing::SERIAL_OVER_STREAM:
            return FrameKind::RTU;
    }
    return std::nullopt;
}

// True when a request to `unit_id` can be sent in `framing`: any unit id of
// annex A on TCP, but 1 to 247 in an RTU frame, on a serial line or through
// a gateway to one, where 0 is a broadcast (CS A.1, 0.24; D-288).
SCADA_RT bool sendable_unit(driver::Framing framing,
                            std::uint32_t unit_id) noexcept {
    if (framing == driver::Framing::SERIAL ||
        framing == driver::Framing::SERIAL_OVER_STREAM) {
        return unit_id >= SERIAL_UNIT_MIN && unit_id <= SERIAL_UNIT_MAX;
    }
    return unit_id <= UNIT_ID_MAX;
}

// What `encode` records in the attempt for `frame_state` and `decode`
// (exchange.h: copied in and out as bytes): the function sent.
constexpr std::size_t FUNCTION_AT = 0;
// A write's: the value 5 and 6 echo, big-endian.
constexpr std::size_t ECHO_AT = 1;

// The exception codes of annex A's table.
constexpr std::uint8_t ILLEGAL_FUNCTION = 0x01;
constexpr std::uint8_t ILLEGAL_ADDRESS = 0x02;
constexpr std::uint8_t ILLEGAL_VALUE = 0x03;
constexpr std::uint8_t SERVER_FAILURE = 0x04;
constexpr std::uint8_t SERVER_BUSY = 0x06;
constexpr std::uint8_t GATEWAY_PATH = 0x0A;
constexpr std::uint8_t GATEWAY_TARGET = 0x0B;

// The 8.8 reasons of annex A's table for an exception answer to a write.
constexpr auto reason(driver::Reason reason) noexcept {
    return static_cast<std::uint16_t>(reason);
}

SCADA_RT bool has_function(const ModbusDevice& device,
                           Function function) noexcept {
    return (device.functions & (1U << static_cast<unsigned>(function))) != 0;
}

// The function a write of `count` units of `table` uses (CS A.5): the
// point's `write.function`, else `auto`: 5 for a coil (15 where the device
// lacks 5, as `configure` accepts it), 6 for one register (16 where the
// device lacks 6), 16 for more. nullopt for a function the device lacks
// with no substitution: the write is not sent.
SCADA_RT std::optional<Function> write_function_for(
    Table table, std::uint64_t count, const ModbusDevice& device,
    const ModbusPoint& point) noexcept {
    switch (point.write_function) {
        case static_cast<std::uint8_t>(Function::WRITE_COIL):
            return Function::WRITE_COIL;
        case static_cast<std::uint8_t>(Function::WRITE_REGISTER):
            return Function::WRITE_REGISTER;
        case static_cast<std::uint8_t>(Function::WRITE_COILS):
            return Function::WRITE_COILS;
        case static_cast<std::uint8_t>(Function::WRITE_REGISTERS):
            return Function::WRITE_REGISTERS;
        case 0:
            break;
        default:
            return std::nullopt;
    }
    if (table == Table::COIL) {
        if (has_function(device, Function::WRITE_COIL)) {
            return Function::WRITE_COIL;
        }
        if (has_function(device, Function::WRITE_COILS)) {
            return Function::WRITE_COILS;
        }
        return std::nullopt;
    }
    if (count == 1 && has_function(device, Function::WRITE_REGISTER)) {
        return Function::WRITE_REGISTER;
    }
    return Function::WRITE_REGISTERS;
}

// The registers of a write of `request`, `attempt.write_pattern` its value
// `attempt.write_width` bits wide, most significant register first, then
// 0 up to the request's count (`quantity`, CS A.5). At the point's own
// registers the value is laid out as a read takes it (CS A.2): its
// `word_order` and `byte_order` apply, so that a value read back is the
// value written; an `on` or `off` there as well, since a read of the point
// takes it so too (D-257, the SCADA review of PR 399). At another register
// (an `on` or `off` elsewhere) it is in the protocol's own order. False for
// a value that does not fit.
SCADA_RT bool write_registers(const Request& request,
                              const driver::Attempt& attempt,
                              const ModbusPoint& point,
                              WriteRequest& out) noexcept {
    const std::size_t width = attempt.write_width;
    const std::size_t used = (width + REGISTER_BITS - 1) / REGISTER_BITS;
    // The registers written; an index past them is refused, not read (no
    // `.at` in noexcept code, the C++ review of PR 399).
    const std::span<std::uint16_t> values(out.values);
    if (used == 0 || used > MAX_PATTERN_REGISTERS || used > request.count ||
        used > values.size()) {
        return false;
    }
    const bool own = point.table == Table::HOLDING && point.parts == 0 &&
                     request.space == static_cast<std::uint32_t>(point.table) &&
                     request.first == point.address;
    const bool words_reversed = own && point.word_order == Order::LITTLE;
    const bool bytes_swapped = own && point.byte_order == Order::LITTLE;
    for (std::size_t word = 0; word < used; ++word) {
        auto value = static_cast<std::uint16_t>(
            (attempt.write_pattern >> (REGISTER_BITS * (used - 1 - word))) &
            REGISTER_MASK);
        if (bytes_swapped) {
            value = static_cast<std::uint16_t>(
                ((value & BYTE_MASK) << BYTE_BITS) | (value >> BYTE_BITS));
        }
        values[words_reversed ? used - 1 - word : word] = value;
    }
    return true;
}

// The write frame's fields for `request`: the same on every call, so that
// encode, frame_state and decode agree. nullopt for a write this build
// does not send.
SCADA_RT std::optional<WriteRequest> write_request_for(
    const driver::CompiledDevice& device, const Request& request,
    const driver::Attempt& attempt) noexcept {
    if (!device.protocol || request.points.size() != 1 ||
        request.points[0] >= device.points.size() ||
        !device.points[request.points[0]].protocol || request.space >= TABLES ||
        request.first > MAX_ADDRESS_VALUE || request.count == 0 ||
        request.count > MAX_WRITE_QUANTITY || request.unit_id > UNIT_ID_MAX) {
        return std::nullopt;
    }
    const auto table = static_cast<Table>(request.space);
    const auto& binding = driver::protocol_data<ModbusDevice>(*device.protocol);
    const auto& point = driver::protocol_data<ModbusPoint>(
        *device.points[request.points[0]].protocol);
    const std::optional<Function> function =
        write_function_for(table, request.count, binding, point);
    if (!function) {
        return std::nullopt;
    }
    const bool coil_function =
        *function == Function::WRITE_COIL || *function == Function::WRITE_COILS;
    if ((table == Table::COIL) != coil_function) {
        return std::nullopt;
    }
    const std::optional<FrameKind> kind = frame_kind(attempt.framing);
    if (!kind) {
        return std::nullopt;
    }
    WriteRequest write{.framing = *kind,
                       .transaction_id = static_cast<std::uint16_t>(
                           attempt.transaction_id & TID_MASK),
                       .unit_id = static_cast<std::uint8_t>(request.unit_id),
                       .function = *function,
                       .address = static_cast<std::uint16_t>(request.first),
                       .quantity = static_cast<std::uint16_t>(request.count),
                       .values = {}};
    if (table == Table::COIL) {
        if (attempt.write_width != 1 || request.count != 1) {
            return std::nullopt;
        }
        // One coil: function 15 carries it as bit 0 (a write of several
        // coils waits for the ruling on CS A.1's substitution).
        const bool coil_on = (attempt.write_pattern & 1U) != 0;
        if (*function == Function::WRITE_COILS) {
            write.values[0] = coil_on ? 1U : 0U;
        } else {
            write.values[0] = coil_on ? COIL_ON : 0U;
        }
    } else if (table != Table::HOLDING ||
               !write_registers(request, attempt, point, write)) {
        return std::nullopt;
    }
    if (!valid_write(write)) {
        return std::nullopt;
    }
    return write;
}

// The decode result of an exception answer to a write (annex A's table),
// the code in `raw`. 0A and 0B have kinds of their own (R-19, D-182); a
// code the table does not name is a refusal with no reason a device gives,
// DEVICE_ERROR DEVICE_FAULT (D-180).
SCADA_RT DecodeResult write_exception(std::uint8_t code) noexcept {
    DecodeResult result{.kind = DecodeResult::Kind::REFUSED,
                        .reason = reason(driver::Reason::DEVICE_FAULT),
                        .raw = code};
    switch (code) {
        case ILLEGAL_FUNCTION:
            result.reason = reason(driver::Reason::NOT_SUPPORTED);
            break;
        case ILLEGAL_ADDRESS:
        case ILLEGAL_VALUE:
            result.reason = reason(driver::Reason::INVALID_VALUE);
            break;
        case SERVER_FAILURE:
            result.reason = reason(driver::Reason::REJECTED_MODE);
            break;
        case SERVER_BUSY:
            result = {
                .kind = DecodeResult::Kind::BUSY, .reason = 0, .raw = code};
            break;
        case GATEWAY_PATH:
            result = {.kind = DecodeResult::Kind::UNREACHABLE,
                      .reason = 0,
                      .raw = code};
            break;
        case GATEWAY_TARGET:
            result = {.kind = DecodeResult::Kind::TARGET_SILENT,
                      .reason = 0,
                      .raw = code};
            break;
        default:
            break;
    }
    return result;
}

// Encodes the write `request`, on TCP with a new transaction id (annex A);
// an empty result, nothing sent, for a write this build does not send or to
// a unit id the framing cannot address.
SCADA_RT EncodeResult encode_write_request(const driver::CompiledDevice& device,
                                           driver::ChannelState& channel,
                                           const Request& request,
                                           driver::Attempt& attempt,
                                           driver::TxBuffer& out) noexcept {
    if (!sendable_unit(attempt.framing, request.unit_id) ||
        !write_request_for(device, request, attempt)) {
        return EncodeResult{};
    }
    // RTU frames carry no transaction id.
    attempt.transaction_id = attempt.framing == driver::Framing::STREAM
                                 ? channel.take_transaction_id() & TID_MASK
                                 : 0;
    const std::optional<WriteRequest> write =
        write_request_for(device, request, attempt);
    if (!write) {
        return EncodeResult{};
    }
    const std::size_t length = encode_write(*write, out.bytes);
    if (length == 0) {
        return EncodeResult{};
    }
    // What the answer echoes beyond the request's own fields: the value of
    // 5 and 6 (15 and 16 echo the request's count).
    attempt.protocol[FUNCTION_AT] = static_cast<std::byte>(write->function);
    attempt.protocol[ECHO_AT] =
        static_cast<std::byte>(write->values[0] >> BYTE_BITS);
    attempt.protocol[ECHO_AT + 1] =
        static_cast<std::byte>(write->values[0] & BYTE_MASK);
    return EncodeResult{.kind = EncodeResult::Kind::OK,
                        .length = length,
                        .expected_max = write_answer_bytes(write->framing)};
}

// The answer the write `request` expects, from what `encode` recorded in
// `attempt`; not `valid` for a write that cannot have been sent.
SCADA_RT ExpectedAnswer expected_write(
    const Request& request, const driver::Attempt& attempt) noexcept {
    const std::optional<FrameKind> kind = frame_kind(attempt.framing);
    if (!kind || request.first > MAX_ADDRESS_VALUE || request.count == 0 ||
        request.count > MAX_WRITE_QUANTITY || request.unit_id > UNIT_ID_MAX) {
        return ExpectedAnswer{};
    }
    WriteRequest write{
        .framing = *kind,
        .transaction_id =
            static_cast<std::uint16_t>(attempt.transaction_id & TID_MASK),
        .unit_id = static_cast<std::uint8_t>(request.unit_id),
        .function = static_cast<Function>(
            std::to_integer<std::uint8_t>(attempt.protocol[FUNCTION_AT])),
        .address = static_cast<std::uint16_t>(request.first),
        .quantity = static_cast<std::uint16_t>(request.count),
        .values = {}};
    write.values[0] = static_cast<std::uint16_t>(
        (std::to_integer<unsigned>(attempt.protocol[ECHO_AT]) << BYTE_BITS) |
        std::to_integer<unsigned>(attempt.protocol[ECHO_AT + 1]));
    return expected_answer(write);
}

// What a write of `expected` sent and its answer `answer` echoed (DI 0.20,
// D-285): the address, the value of 5 and 6 (0 for 15 and 16, which echo
// none) and the units (1 for 5 and 6, the quantity echoed for 15 and 16).
SCADA_RT driver::WriteEcho echo_of(const ExpectedAnswer& expected,
                                   const WriteAnswer& answer) noexcept {
    const bool many =
        expected.function == static_cast<std::uint8_t>(Function::WRITE_COILS) ||
        expected.function ==
            static_cast<std::uint8_t>(Function::WRITE_REGISTERS);
    return driver::WriteEcho{.sent_address = expected.echo_address,
                             .sent_value = many ? 0U : expected.echo_value,
                             .sent_quantity = many ? expected.echo_value : 1U,
                             .echo_address = answer.echo_address,
                             .echo_value = many ? 0U : answer.echo_field,
                             .echo_quantity = many ? answer.echo_field : 1U};
}

// The decode result of the answer to a write. An echo that does not match
// is ECHO_MISMATCH, its fields in `state` (the owner's ruling, D-257,
// D-285): the framework treats it as a broken answer and logs it.
SCADA_RT DecodeResult decode_write(const ExpectedAnswer& expected,
                                   driver::DeviceState& state,
                                   std::span<const std::byte> frame) noexcept {
    const WriteAnswer answer = parse_write_answer(expected, frame);
    switch (answer.kind) {
        case WriteAnswer::Kind::ACCEPTED:
            return DecodeResult{.kind = DecodeResult::Kind::WRITE_OK};
        case WriteAnswer::Kind::EXCEPTION:
            return write_exception(answer.exception);
        case WriteAnswer::Kind::MISMATCH:
            state.echo = echo_of(expected, answer);
            return DecodeResult{.kind = DecodeResult::Kind::ECHO_MISMATCH};
        case WriteAnswer::Kind::BROKEN:
            break;
    }
    return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
}

// The function a read of `table` uses on `device`: the table's own, or 3
// for 4 where the device's tables are the same (CS A.1).
SCADA_RT Function function_for(Table table,
                               const ModbusDevice& device) noexcept {
    switch (table) {
        case Table::COIL:
            return Function::READ_COILS;
        case Table::DISCRETE:
            return Function::READ_DISCRETE_INPUTS;
        case Table::INPUT:
            if ((device.functions & (1U << 4U)) == 0 &&
                device.input_as_holding) {
                return Function::READ_HOLDING_REGISTERS;
            }
            return Function::READ_INPUT_REGISTERS;
        case Table::HOLDING:
            break;
    }
    return Function::READ_HOLDING_REGISTERS;
}

// The answer `request` expects, with the function `attempt` recorded; not
// `valid` for a request that cannot have been sent (`expected_answer`).
SCADA_RT ExpectedAnswer expected_for(const Request& request,
                                     const driver::Attempt& attempt) noexcept {
    const std::optional<FrameKind> kind = frame_kind(attempt.framing);
    if (!kind || request.first > MAX_ADDRESS_VALUE ||
        request.count > MAX_READ_BITS || request.unit_id > UNIT_ID_MAX) {
        return ExpectedAnswer{};
    }
    return expected_answer(ReadRequest{
        .framing = *kind,
        .transaction_id =
            static_cast<std::uint16_t>(attempt.transaction_id & TID_MASK),
        .unit_id = static_cast<std::uint8_t>(request.unit_id),
        .function = static_cast<Function>(
            std::to_integer<std::uint8_t>(attempt.protocol[FUNCTION_AT])),
        .address = static_cast<std::uint16_t>(request.first),
        .quantity = static_cast<std::uint16_t>(request.count)});
}

// The decode result of an exception answer to a read (annex A), with the
// exception code in `raw` on every result, so that 04 and the codes the
// table does not name stay apart after decode (D-242). 04 alone is marked
// as a refusal of service (2.2, DI 0.19; D-278): a full poll period of it
// makes the device REFUSING.
SCADA_RT DecodeResult read_exception(std::uint8_t code) noexcept {
    DecodeResult result{
        .kind = DecodeResult::Kind::DEVICE_INVALID, .reason = 0, .raw = code};
    switch (code) {
        case ILLEGAL_FUNCTION:
        case ILLEGAL_VALUE:
            result.kind = DecodeResult::Kind::ABSENT;
            break;
        case ILLEGAL_ADDRESS:
            result.kind = DecodeResult::Kind::SPLIT;
            break;
        case SERVER_BUSY:
            result.kind = DecodeResult::Kind::BUSY;
            break;
        case GATEWAY_PATH:
            result.kind = DecodeResult::Kind::UNREACHABLE;
            break;
        case GATEWAY_TARGET:
            result.kind = DecodeResult::Kind::TARGET_SILENT;
            break;
        case SERVER_FAILURE:
            result.reason = driver::REFUSES_SERVICE;
            break;
        default:
            break;
    }
    return result;
}

// The register at protocol address `address` of an answer whose data
// starts at `first`, its bytes in the point's `byte_order` (CS A.2).
SCADA_RT std::uint64_t unit_at(std::span<const std::byte> data,
                               std::uint64_t first, std::uint64_t address,
                               const ModbusPoint& point) noexcept {
    std::uint64_t unit = register_at(data, address - first);
    if (point.byte_order == Order::LITTLE) {
        unit = ((unit & BYTE_MASK) << BYTE_BITS) | (unit >> BYTE_BITS);
    }
    return unit & REGISTER_MASK;
}

// The point's registers as one big-endian pattern, most significant
// first: its `parts` in their order, or `count` registers from its address
// in `word_order` (CS A.2).
SCADA_RT std::uint64_t register_pattern(std::span<const std::byte> data,
                                        std::uint64_t first,
                                        const ModbusPoint& point) noexcept {
    std::uint64_t pattern = 0;
    if (point.parts > 0) {
        for (std::size_t part = 0; part < point.parts; ++part) {
            pattern = (pattern << REGISTER_BITS) |
                      unit_at(data, first, point.part_address.at(part), point);
        }
        return pattern;
    }
    for (std::size_t part = 0; part < point.count; ++part) {
        const std::size_t slot =
            point.word_order == Order::LITTLE ? point.count - 1 - part : part;
        pattern =
            (pattern << REGISTER_BITS) |
            unit_at(data, first, std::uint64_t{point.address} + slot, point);
    }
    return pattern;
}

// `pattern`'s low `width` bits read as a two's-complement number.
SCADA_RT std::int64_t sign_extended(std::uint64_t pattern,
                                    unsigned width) noexcept {
    if (width == 0 || width >= driver::RAW_MAX_WIDTH) {
        return std::bit_cast<std::int64_t>(pattern);
    }
    const std::uint64_t sign = std::uint64_t{1} << (width - 1);
    return std::bit_cast<std::int64_t>((pattern ^ sign) - sign);
}

SCADA_RT driver::RawSample value(const RawValue& raw) noexcept {
    return driver::RawSample{.outcome = driver::Outcome::VALUE, .raw = raw};
}

// A value the device sent that its raw type cannot hold: a register of a
// modulo-10,000 value above 9,999, a time out of range (CS A.2): BAD with
// OUT_OF_RANGE (DI 5.2, row 4).
SCADA_RT driver::RawSample out_of_range() noexcept {
    return driver::RawSample{
        .outcome = driver::Outcome::DEVICE_INVALID,
        .raw = {},
        .mark = driver::QualityMark{
            .quality = tag::Quality::BAD,
            .flags = tag::to_raw(tag::QualityFlag::OUT_OF_RANGE)}};
}

// A plain register value: a bit, a byte or a field of it, or its type's
// number.
SCADA_RT driver::RawSample plain_value(
    std::span<const std::byte> data, std::uint64_t first,
    const ModbusPoint& point, const driver::PointRules& rules) noexcept {
    std::uint64_t pattern = register_pattern(data, first, point);
    if (point.bit != NO_BIT) {
        return value(driver::raw_bool(((pattern >> point.bit) & 1U) != 0));
    }
    unsigned width =
        REGISTER_BITS * (point.parts > 0 ? point.parts : point.count);
    if (point.byte != Byte::NONE) {
        // The byte of the register as the protocol carries it, whatever
        // `byte_order` says (D-242).
        const std::uint64_t unit = register_at(data, point.address - first);
        pattern =
            point.byte == Byte::HIGH ? unit >> BYTE_BITS : unit & BYTE_MASK;
        width = BYTE_BITS;
    }
    if (point.field_lo != NO_BIT) {
        width = static_cast<unsigned>(point.field_hi - point.field_lo + 1);
        pattern = (pattern >> point.field_lo) & driver::width_mask(width);
    }
    RawValue raw{.kind = rules.raw_kind,
                 .width = static_cast<std::uint8_t>(width),
                 .pattern = pattern};
    switch (rules.raw_kind) {
        case RawKind::BOOL:
            raw.number_u = pattern != 0 ? 1U : 0U;
            break;
        case RawKind::SIGNED:
            raw.number_i = sign_extended(pattern, width);
            break;
        case RawKind::FLOAT:
            raw.number_f = width == 2 * REGISTER_BITS
                               ? static_cast<double>(std::bit_cast<float>(
                                     static_cast<std::uint32_t>(pattern)))
                               : std::bit_cast<double>(pattern);
            break;
        case RawKind::UNSIGNED:
        case RawKind::STRING:
        case RawKind::TIME:
            raw.number_u = pattern;
            break;
    }
    return value(raw);
}

// `mod10k`: each register 0 to 9,999, the most significant first after
// `word_order` (CS A.2).
SCADA_RT driver::RawSample mod10k_value(std::span<const std::byte> data,
                                        std::uint64_t first,
                                        const ModbusPoint& point) noexcept {
    const std::uint64_t pattern = register_pattern(data, first, point);
    std::uint64_t number = 0;
    for (std::size_t part = 0; part < point.count; ++part) {
        const std::uint64_t digit =
            (pattern >> (REGISTER_BITS * (point.count - 1 - part))) &
            REGISTER_MASK;
        if (digit > MOD10K_DIGIT_MAX) {
            return out_of_range();
        }
        number = (number * MOD10K_BASE) + digit;
    }
    return value(RawValue{
        .kind = RawKind::UNSIGNED,
        .width = static_cast<std::uint8_t>(REGISTER_BITS * point.count),
        .pattern = pattern,
        .number_u = number});
}

// `epoch`: an unsigned count of `resolution` steps since 1970-01-01, as
// nanoseconds on the device's clock (CS A.2); one that int64 nanoseconds
// cannot hold is out of range.
SCADA_RT driver::RawSample epoch_value(std::span<const std::byte> data,
                                       std::uint64_t first,
                                       const ModbusPoint& point) noexcept {
    const std::uint64_t pattern = register_pattern(data, first, point);
    const auto step = static_cast<std::uint64_t>(point.resolution_ns);
    if (step == 0 ||
        pattern > static_cast<std::uint64_t>(INT64_MAX_NS) / step) {
        return out_of_range();
    }
    return value(RawValue{
        .kind = RawKind::TIME,
        .width = static_cast<std::uint8_t>(REGISTER_BITS * point.count),
        .pattern = pattern,
        .number_i = static_cast<std::int64_t>(pattern * step)});
}

// Days from 1970-01-01 to a date of the proleptic Gregorian calendar (the
// public algorithm of H. Hinnant, "days_from_civil").
SCADA_RT constexpr std::int64_t days_from_civil(std::int64_t year,
                                                std::int64_t month,
                                                std::int64_t day) noexcept {
    year -= month <= 2 ? 1 : 0;
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const std::int64_t of_era = year - (era * 400);
    const std::int64_t of_year =
        ((153 * (month + (month > 2 ? -3 : 9))) + 2) / 5 + day - 1;
    const std::int64_t of_cycle =
        (of_era * 365) + (of_era / 4) - (of_era / 100) + of_year;
    return (era * DAYS_PER_ERA) + of_cycle - DAYS_TO_1970;
}

SCADA_RT constexpr std::int64_t days_in_month(std::int64_t year,
                                              std::int64_t month) noexcept {
    constexpr std::array<std::int64_t, 12> DAYS{31, 28, 31, 30, 31, 30,
                                                31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return month == 2 && leap ? LEAP_FEBRUARY
                              : DAYS.at(static_cast<std::size_t>(month - 1));
}

// `datetime`: one field per register from the point's address (CS A.2),
// each checked against its range, as nanoseconds on the device's clock.
SCADA_RT driver::RawSample datetime_value(std::span<const std::byte> data,
                                          std::uint64_t first,
                                          const ModbusPoint& point) noexcept {
    std::array<std::int64_t, MAX_DATE_FIELDS + 1> field{};
    std::uint64_t pattern = 0;
    for (std::size_t index = 0; index < point.field_count; ++index) {
        const std::uint64_t unit =
            unit_at(data, first, std::uint64_t{point.address} + index, point);
        if (index < MAX_PATTERN_REGISTERS) {
            pattern = (pattern << REGISTER_BITS) | unit;
        }
        field.at(static_cast<std::size_t>(point.fields.at(index))) =
            static_cast<std::int64_t>(unit);
    }
    const auto field_of = [&field](DateField which) {
        return field.at(static_cast<std::size_t>(which));
    };
    const bool two_digits =
        std::find(point.fields.begin(),
                  point.fields.begin() + point.field_count,
                  DateField::YEAR2) != point.fields.begin() + point.field_count;
    const std::int64_t year = two_digits
                                  ? CENTURY_2000 + field_of(DateField::YEAR2)
                                  : field_of(DateField::YEAR);
    const std::int64_t month = field_of(DateField::MONTH);
    const std::int64_t day = field_of(DateField::DAY);
    if ((two_digits && field_of(DateField::YEAR2) > YEAR2_MAX) ||
        year < YEAR_MIN || year > YEAR_MAX || month < 1 || month > MONTHS ||
        day < 1 || day > days_in_month(year, month) ||
        field_of(DateField::HOUR) > HOUR_MAX ||
        field_of(DateField::MINUTE) > MINUTE_MAX ||
        field_of(DateField::SECOND) > SECOND_MAX ||
        field_of(DateField::MS) > MS_MAX) {
        return out_of_range();
    }
    const std::int64_t seconds =
        (days_from_civil(year, month, day) * SECONDS_PER_DAY) +
        (field_of(DateField::HOUR) * SECONDS_PER_HOUR) +
        (field_of(DateField::MINUTE) * SECONDS_PER_MINUTE) +
        field_of(DateField::SECOND);
    return value(RawValue{
        .kind = RawKind::TIME,
        .width = static_cast<std::uint8_t>(driver::RAW_MAX_WIDTH),
        .pattern = pattern,
        .number_i =
            (seconds * NS_PER_S) + (field_of(DateField::MS) * NS_PER_MS)});
}

// --- string and bytes (CS A.2; D-256) --------------------------------------

// True when a string's registers are not in the protocol's order, so its
// bytes are no view of the answer.
SCADA_RT constexpr bool reordered(const ModbusPoint& point) noexcept {
    return point.byte_order == Order::LITTLE ||
           (point.word_order == Order::LITTLE && point.count > 1);
}

// The value's `length` bytes: a view of the answer's data when its
// registers are in the protocol's order, else copied into `room` in
// `word_order` and `byte_order`.
SCADA_RT std::span<const std::byte> string_bytes(
    std::span<const std::byte> data, std::uint64_t first,
    const ModbusPoint& point,
    std::span<std::byte, MAX_STRING_BYTES + 1> room) noexcept {
    const std::size_t offset = 2 * (point.address - first);
    if (!reordered(point)) {
        return data.subspan(offset, point.length);
    }
    for (std::size_t part = 0; part < point.count; ++part) {
        const std::size_t slot =
            point.word_order == Order::LITTLE ? point.count - 1 - part : part;
        const std::uint64_t unit =
            unit_at(data, first, std::uint64_t{point.address} + slot, point);
        room[2 * part] = static_cast<std::byte>(unit >> BYTE_BITS);
        room[(2 * part) + 1] = static_cast<std::byte>(unit & BYTE_MASK);
    }
    return std::span<const std::byte>(room).first(point.length);
}

// A string's text: its `padding`, NUL (also without the key) or space,
// stripped from its end (CS A.2; D-256).
SCADA_RT std::span<const std::byte> unpadded(std::span<const std::byte> bytes,
                                             Padding padding) noexcept {
    const std::byte pad = padding == Padding::NUL ? NUL : SPACE;
    std::size_t end = bytes.size();
    while (end > 0 && bytes[end - 1] == pad) {
        --end;
    }
    return bytes.first(end);
}

// `text` into the sink's text buffer (DI 2.2), as is or, with `latin1`,
// converted to UTF-8; nothing when the buffer has no room for it.
SCADA_RT std::optional<std::span<const std::byte>> into_buffer(
    std::span<const std::byte> text, bool latin1,
    driver::SampleSink& out) noexcept {
    const std::span<std::byte> room = out.text_buffer();
    std::size_t used = 0;
    for (const std::byte each : text) {
        const bool high = latin1 && (each & ASCII_HIGH) != std::byte{0};
        if (used + (high ? 2 : 1) > room.size()) {
            return std::nullopt;
        }
        if (high) {
            const auto code = std::to_integer<unsigned>(each);
            room[used++] =
                static_cast<std::byte>(UTF8_LEAD | (code >> UTF8_SHIFT));
            room[used++] = static_cast<std::byte>(UTF8_CONTINUATION |
                                                  (code & UTF8_SIX_BITS));
        } else {
            room[used++] = each;
        }
    }
    out.text_used(used);
    return std::span<const std::byte>(room).first(used);
}

// `bytes` as lower-case hex, two digits a byte, in the text buffer.
SCADA_RT std::optional<std::span<const std::byte>> as_hex(
    std::span<const std::byte> bytes, driver::SampleSink& out) noexcept {
    const std::span<std::byte> room = out.text_buffer();
    if (room.size() < 2 * bytes.size()) {
        return std::nullopt;
    }
    std::size_t used = 0;
    for (const std::byte each : bytes) {
        const auto code = std::to_integer<unsigned>(each);
        room[used++] = static_cast<std::byte>(HEX_DIGITS[code >> NIBBLE_BITS]);
        room[used++] = static_cast<std::byte>(HEX_DIGITS[code & NIBBLE_MASK]);
    }
    out.text_used(used);
    return std::span<const std::byte>(room).first(used);
}

// The sample of a `string` or `bytes` point (CS A.2; D-256). Its text is a
// view of the answer when it needs no change, else written into the text
// buffer (DI 2.2). An `ascii` byte above 127, or text the buffer cannot
// hold, is DEVICE_INVALID with OUT_OF_RANGE; `utf8` is checked by the
// framework.
SCADA_RT driver::RawSample string_value(std::span<const std::byte> data,
                                        std::uint64_t first,
                                        const ModbusPoint& point,
                                        driver::SampleSink& out) noexcept {
    std::array<std::byte, MAX_STRING_BYTES + 1> room{};
    const std::span<const std::byte> bytes =
        string_bytes(data, first, point, room);
    std::optional<std::span<const std::byte>> text;
    if (point.type == RawType::BYTES) {
        text = as_hex(bytes, out);
    } else {
        const std::span<const std::byte> unpadded_text =
            unpadded(bytes, point.padding);
        if (point.encoding == Encoding::ASCII &&
            std::ranges::any_of(unpadded_text, [](std::byte each) {
                return (each & ASCII_HIGH) != std::byte{0};
            })) {
            return out_of_range();
        }
        text = point.encoding == Encoding::LATIN1 || reordered(point)
                   ? into_buffer(unpadded_text,
                                 point.encoding == Encoding::LATIN1, out)
                   : std::optional(unpadded_text);
    }
    if (!text) {
        return out_of_range();
    }
    return value(driver::raw_string(*text));
}

// A double point of places (CS A.2): on × 2 + off, 3 when the fault is set.
SCADA_RT driver::RawSample double_point_value(
    std::span<const std::byte> data, std::uint64_t first,
    const ModbusPoint& point) noexcept {
    std::array<std::uint64_t, MAX_PLACES> bits{};
    for (std::size_t index = 0; index < point.places; ++index) {
        const std::uint64_t offset = point.place_address.at(index) - first;
        if (point.place_bit.at(index) == NO_BIT) {
            bits.at(index) = bit_at(data, offset) ? 1U : 0U;
        } else {
            bits.at(index) = (std::uint64_t{register_at(data, offset)} >>
                              point.place_bit.at(index)) &
                             1U;
        }
    }
    std::uint64_t code = (bits[0] << 1U) | bits[1];
    if (point.places > 2 && bits[2] != 0) {
        code = DOUBLE_POINT_FAULT;
    }
    return value(RawValue{.kind = RawKind::UNSIGNED,
                          .width = 2,
                          .pattern = code,
                          .number_u = code});
}

// The sample of a point whose places all lie in the answer's data.
SCADA_RT driver::RawSample sample_of(std::span<const std::byte> data,
                                     std::uint64_t first,
                                     const ModbusPoint& point,
                                     const driver::PointRules& rules,
                                     driver::SampleSink& out) noexcept {
    if (point.places > 0) {
        return double_point_value(data, first, point);
    }
    if (bit_table(point.table)) {
        return value(driver::raw_bool(bit_at(data, point.address - first)));
    }
    switch (point.type) {
        case RawType::STRING:
        case RawType::BYTES:
            return string_value(data, first, point, out);
        case RawType::MOD10K:
            return mod10k_value(data, first, point);
        case RawType::EPOCH:
            return epoch_value(data, first, point);
        case RawType::DATETIME:
            return datetime_value(data, first, point);
        default:
            return plain_value(data, first, point, rules);
    }
}

// True when every unit `point` reads lies within the request (and so
// within the answer's data, whose size the parse checked against the
// request: the review of PR 300).
SCADA_RT bool inside(const Request& request,
                     const ModbusPoint& point) noexcept {
    const auto within = [&request](std::uint64_t first, std::uint64_t count) {
        return first >= request.first &&
               first + count <= request.first + request.count;
    };
    for (std::size_t index = 0; index < point.parts; ++index) {
        if (!within(point.part_address.at(index), 1)) {
            return false;
        }
    }
    for (std::size_t index = 0; index < point.places; ++index) {
        if (!within(point.place_address.at(index), 1)) {
            return false;
        }
    }
    return point.parts > 0 || point.places > 0 ||
           within(point.address, point.count);
}

// Delivers a sample of every point of `request` from a normal answer's
// data; BROKEN when a point lies outside the request.
SCADA_RT DecodeResult deliver(const driver::CompiledDevice& device,
                              const Request& request,
                              std::span<const std::byte> data,
                              driver::SampleSink& out) noexcept {
    const std::size_t units = bit_table(static_cast<Table>(request.space))
                                  ? BYTE_BITS * data.size()
                                  : data.size() / 2;
    if (units < request.count) {
        return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
    }
    for (const std::uint32_t index : request.points) {
        if (index >= device.points.size() || !device.points[index].protocol) {
            return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
        }
        const driver::CompiledPoint& compiled = device.points[index];
        const auto& point =
            driver::protocol_data<ModbusPoint>(*compiled.protocol);
        if (!inside(request, point)) {
            return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
        }
        (void)out.add(
            index, sample_of(data, request.first, point, compiled.rules, out));
    }
    return DecodeResult{.kind = DecodeResult::Kind::SAMPLES};
}

// The points of each request once each, in their order (a point may be
// planned as several spans in one request).
void keep_once(std::vector<std::uint32_t>& points) {
    std::vector<std::uint32_t> seen;
    seen.reserve(points.size());
    std::erase_if(points, [&seen](std::uint32_t point) {
        if (std::find(seen.begin(), seen.end(), point) != seen.end()) {
            return true;
        }
        seen.push_back(point);
        return false;
    });
}

// Clusters: a point and every companion it names share one, the lowest
// index of the group (union of the companion relation). `cluster[i]` leads
// towards the root of point i's cluster.
Status clusters_of(const driver::CompiledDevice& device,
                   LargeVector<std::uint32_t>& cluster) {
    cluster.resize(device.points.size());
    std::iota(cluster.begin(), cluster.end(), 0U);
    const auto root = [&cluster](std::uint32_t index) {
        while (cluster[index] != index) {
            index = cluster[index];
        }
        return index;
    };
    for (std::uint32_t index = 0; index < device.points.size(); ++index) {
        for (const std::uint32_t companion :
             device.points[index].rules.companions) {
            if (companion >= device.points.size()) {
                return {StatusCode::INVALID_ARGUMENT, "companion out of range"};
            }
            const std::uint32_t one = root(index);
            const std::uint32_t other = root(companion);
            cluster[std::max(one, other)] = std::min(one, other);
        }
    }
    return {};
}

Status plan_points(const driver::CompiledDevice& device,
                   const driver::ReadRules& rules, driver::ReadPlan& out) {
    // Large containers, one entry per point, mapped (D-240): a device of
    // 65,536 points would otherwise take and free megabytes of heap.
    LargeVector<std::uint32_t> cluster;
    if (const Status found = clusters_of(device, cluster); !found.ok()) {
        return found;
    }
    const auto root = [&cluster](std::uint32_t index) {
        while (cluster[index] != index) {
            index = cluster[index];
        }
        return index;
    };
    const auto groups = static_cast<std::uint32_t>(out.by_group.size());
    LargeVector<driver::PlanPoint> points;
    points.reserve(device.points.size());
    for (std::uint32_t index = 0; index < device.points.size(); ++index) {
        const driver::CompiledPoint& point = device.points[index];
        // A point of an identity check is read even in no poll group, by
        // the identity cycle (D-147).
        const bool identity = driver::reads_identity(device, index);
        if ((!point.poll_group.has_value() && !identity) ||
            point.access == driver::Access::WO || !point.protocol) {
            continue;
        }
        const auto& binding =
            driver::protocol_data<ModbusPoint>(*point.protocol);
        const driver::PlanPoint base{
            .point = index,
            .poll_group = point.poll_group.value_or(driver::NO_POLL_GROUP),
            .cluster = root(index),
            .space = static_cast<std::uint32_t>(binding.table),
            .unit_id = binding.unit_id,
            .first = binding.address,
            .count = binding.count,
            .identity = identity};
        // A value of several places is planned as one span per place, in
        // one cluster: read in one request when they fit (CS A.4: a
        // multi-register value is atomic).
        const std::size_t places =
            std::max<std::size_t>(binding.parts, binding.places);
        if (places == 0) {
            points.push_back(base);
        }
        for (std::size_t place = 0; place < places; ++place) {
            driver::PlanPoint part = base;
            part.first = binding.parts > 0 ? binding.part_address.at(place)
                                           : binding.place_address.at(place);
            part.count = 1;
            points.push_back(part);
        }
    }
    const Status planned = driver::plan_blocks(points, rules, groups, out);
    if (!planned.ok()) {
        return planned;
    }
    for (Request& request : out.requests) {
        keep_once(request.points);
        // `configure` refuses places that one request cannot read
        // (CF-650); a plan that splits them anyway is refused here, so
        // that decode never sees part of a value.
        for (const std::uint32_t index : request.points) {
            const auto& binding = driver::protocol_data<ModbusPoint>(
                *device.points[index].protocol);
            if (!inside(request, binding)) {
                return {StatusCode::INVALID_ARGUMENT,
                        "the places of a value fall in separate requests"};
            }
        }
    }
    return {};
}

}  // namespace

driver::DeviceCaps ModbusProtocol::device_caps(
    const driver::CompiledDevice& device) const noexcept {
    std::uint64_t units = MAX_READ_REGISTERS;
    FrameKind kind = FrameKind::TCP;
    if (device.protocol) {
        const auto& binding =
            driver::protocol_data<ModbusDevice>(*device.protocol);
        units =
            std::max<std::uint64_t>(binding.max_registers, binding.max_bits);
        kind = binding.rtu ? FrameKind::RTU : FrameKind::TCP;
    }
    // Text that is no view of the frame (`latin1`, `bytes` as hex, a
    // string in another order) takes at most two bytes a byte of the
    // answer: such a device declares twice its frame, so its channel has a
    // decode text buffer (DI 2.2, 2.8; D-256).
    const bool converts = std::ranges::any_of(
        device.points, [](const driver::CompiledPoint& point) {
            const auto* binding =
                dynamic_cast<const ModbusPoint*>(point.protocol.get());
            return binding != nullptr &&
                   (binding->type == RawType::BYTES ||
                    (binding->type == RawType::STRING &&
                     (binding->encoding == Encoding::LATIN1 ||
                      reordered(*binding))));
        });
    const std::size_t frame = max_frame_bytes(kind);
    return driver::DeviceCaps{
        .max_read_units = units,
        .max_write_units = MAX_WRITE_REGISTERS,
        .max_frame_bytes = frame,
        .max_decoded_text_bytes = converts ? 2 * frame : 0};
}

std::string_view ModbusProtocol::space_name(
    std::uint32_t space) const noexcept {
    for (const detail::Named& table : detail::TABLE_NAMES) {
        if (table.value == space) {
            return table.name;
        }
    }
    return {};
}

driver::PointCaps ModbusProtocol::point_caps(
    const driver::CompiledPoint& point) const noexcept {
    const auto* binding =
        dynamic_cast<const ModbusPoint*>(point.protocol.get());
    return driver::PointCaps{.writable_shape =
                                 binding != nullptr && binding->bit == NO_BIT &&
                                 binding->field_lo == NO_BIT &&
                                 binding->byte == Byte::NONE &&
                                 binding->table != Table::DISCRETE &&
                                 binding->table != Table::INPUT};
}

std::uint16_t ModbusProtocol::plan_refusal_code() const noexcept {
    return detail::CF_PLAN;
}

Status ModbusProtocol::plan(const driver::CompiledDevice& device,
                            const driver::ReadRules& rules,
                            driver::ReadPlan& out) const noexcept {
    try {
        return plan_points(device, rules, out);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED,
                "out of memory planning a modbus device"};
    } catch (...) {
        return {StatusCode::INTERNAL, "unexpected failure planning a device"};
    }
}

EncodeResult ModbusProtocol::encode(const driver::CompiledDevice& device,
                                    driver::ChannelState& channel,
                                    const Request& request,
                                    driver::Attempt& attempt,
                                    driver::TxBuffer& out) const noexcept {
    if (request.kind == Request::Kind::WRITE) {
        return encode_write_request(device, channel, request, attempt, out);
    }
    const std::optional<FrameKind> kind = frame_kind(attempt.framing);
    if (request.kind != Request::Kind::READ || !kind || !device.protocol ||
        request.space >= TABLES || request.first > MAX_ADDRESS_VALUE ||
        request.count > MAX_READ_BITS ||
        !sendable_unit(attempt.framing, request.unit_id)) {
        return EncodeResult{};
    }
    const auto& binding = driver::protocol_data<ModbusDevice>(*device.protocol);
    const ReadRequest read{
        .framing = *kind,
        .transaction_id = 0,
        .unit_id = static_cast<std::uint8_t>(request.unit_id),
        .function = function_for(static_cast<Table>(request.space), binding),
        .address = static_cast<std::uint16_t>(request.first),
        .quantity = static_cast<std::uint16_t>(request.count)};
    if (!valid_read(read) || out.bytes.size() < read_request_bytes(*kind)) {
        return EncodeResult{};
    }
    // RTU frames carry no transaction id.
    attempt.transaction_id =
        *kind == FrameKind::TCP ? channel.take_transaction_id() & TID_MASK : 0;
    ReadRequest sent = read;
    sent.transaction_id = static_cast<std::uint16_t>(attempt.transaction_id);
    attempt.protocol[FUNCTION_AT] = static_cast<std::byte>(read.function);
    const std::size_t length = encode_read(sent, out.bytes);
    return EncodeResult{
        .kind = EncodeResult::Kind::OK,
        .length = length,
        .expected_max = read_answer_bytes(read.function, read.quantity, *kind)};
}

FrameState ModbusProtocol::frame_state(
    const Request& request, const driver::Attempt& attempt,
    std::span<const std::byte> received) const noexcept {
    if (request.kind == Request::Kind::WRITE) {
        return answer_frame_state(expected_write(request, attempt), received);
    }
    if (request.kind != Request::Kind::READ) {
        return FrameState{.kind = FrameState::Kind::BROKEN};
    }
    return answer_frame_state(expected_for(request, attempt), received);
}

DecodeResult ModbusProtocol::decode(const driver::CompiledDevice& device,
                                    driver::DeviceState& state,
                                    const Request& request,
                                    const driver::Attempt& attempt,
                                    std::span<const std::byte> frame,
                                    driver::SampleSink& out) const noexcept {
    if (request.kind == Request::Kind::WRITE) {
        return decode_write(expected_write(request, attempt), state, frame);
    }
    if (request.kind != Request::Kind::READ) {
        return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
    }
    const ReadAnswer answer =
        parse_read_answer(expected_for(request, attempt), frame);
    switch (answer.kind) {
        case ReadAnswer::Kind::EXCEPTION:
            return read_exception(answer.exception);
        case ReadAnswer::Kind::DATA:
            return deliver(device, request, answer.data, out);
        case ReadAnswer::Kind::BROKEN:
            break;
    }
    return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
}

}  // namespace scada::drv_modbus
