// The Modbus protocol's calls other than `configure` (driver interface
// contract 2.2, annex A; decision D-242): the caps, the plan, and the
// worker's encode, frame test and decode of the read path over TCP.

#include "scada/drv_modbus/protocol.h"

#include "scada/common/large_allocator.h"
#include "scada/common/status.h"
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

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <numeric>
#include <span>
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
constexpr unsigned BYTE_BITS = 8;
constexpr unsigned REGISTER_BITS = 16;
constexpr std::uint64_t BYTE_MASK = 0xFFU;
constexpr std::uint64_t REGISTER_MASK = 0xFFFFU;

// What `encode` records in the attempt for `frame_state` and `decode`
// (exchange.h: copied in and out as bytes): the function sent.
constexpr std::size_t FUNCTION_AT = 0;

// The exception codes of annex A's table.
constexpr std::uint8_t ILLEGAL_FUNCTION = 0x01;
constexpr std::uint8_t ILLEGAL_ADDRESS = 0x02;
constexpr std::uint8_t ILLEGAL_VALUE = 0x03;
constexpr std::uint8_t SERVER_FAILURE = 0x04;
constexpr std::uint8_t SERVER_BUSY = 0x06;
constexpr std::uint8_t GATEWAY_PATH = 0x0A;
constexpr std::uint8_t GATEWAY_TARGET = 0x0B;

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
    if (request.first > MAX_ADDRESS_VALUE || request.count > MAX_READ_BITS ||
        request.unit_id > UNIT_ID_MAX) {
        return ExpectedAnswer{};
    }
    return expected_answer(ReadRequest{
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
// table does not name stay apart after decode (D-242).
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
        default:
            break;
    }
    return result;
}

// The value of `count` registers from `index` of `data`, after the byte
// order within each register and the order of the registers (CS A.2), as
// one big-endian pattern.
SCADA_RT std::uint64_t register_pattern(std::span<const std::byte> data,
                                        std::size_t index,
                                        const ModbusPoint& point) noexcept {
    std::uint64_t pattern = 0;
    for (std::size_t part = 0; part < point.count; ++part) {
        const std::size_t slot = point.word_order == Order::LITTLE
                                     ? index + point.count - 1 - part
                                     : index + part;
        std::uint64_t unit = register_at(data, slot);
        if (point.byte_order == Order::LITTLE) {
            unit = ((unit & BYTE_MASK) << BYTE_BITS) | (unit >> BYTE_BITS);
        }
        pattern = (pattern << REGISTER_BITS) | (unit & REGISTER_MASK);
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

// The raw value of a register point whose registers are at `index` of the
// answer's data.
SCADA_RT RawValue register_value(std::span<const std::byte> data,
                                 std::size_t index, const ModbusPoint& point,
                                 const driver::PointRules& rules) noexcept {
    std::uint64_t pattern = register_pattern(data, index, point);
    if (point.bit != NO_BIT) {
        return driver::raw_bool(((pattern >> point.bit) & 1U) != 0);
    }
    unsigned width = REGISTER_BITS * point.count;
    if (point.byte != Byte::NONE) {
        // The byte of the register as the protocol carries it, whatever
        // `byte_order` says (D-242).
        const std::uint64_t unit = register_at(data, index);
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
    return raw;
}

// Delivers a sample of every point of `request` from a normal answer's
// data; BROKEN when a point lies outside the request.
SCADA_RT DecodeResult deliver(const driver::CompiledDevice& device,
                              const Request& request,
                              std::span<const std::byte> data,
                              driver::SampleSink& out) noexcept {
    for (const std::uint32_t index : request.points) {
        if (index >= device.points.size() || !device.points[index].protocol) {
            return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
        }
        const driver::CompiledPoint& compiled = device.points[index];
        const auto& point =
            driver::protocol_data<ModbusPoint>(*compiled.protocol);
        if (point.address < request.first ||
            std::uint64_t{point.address} + point.count >
                request.first + request.count) {
            return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
        }
        // Indexed from the data's own size, which the parse checked
        // against the request (the review of PR 300).
        const std::size_t offset = point.address - request.first;
        const bool inside =
            bit_table(point.table)
                ? offset < BYTE_BITS * data.size()
                : (offset + std::size_t{point.count}) * 2 <= data.size();
        if (!inside) {
            return DecodeResult{.kind = DecodeResult::Kind::BROKEN};
        }
        const RawValue raw =
            bit_table(point.table)
                ? driver::raw_bool(bit_at(data, offset))
                : register_value(data, offset, point, compiled.rules);
        (void)out.add(
            index,
            driver::RawSample{.outcome = driver::Outcome::VALUE, .raw = raw});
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

Status plan_points(const driver::CompiledDevice& device,
                   const driver::ReadRules& rules, driver::ReadPlan& out) {
    // Clusters: a point and every companion it names share one, the lowest
    // index of the group (union of the companion relation).
    // Large containers, one entry per point, mapped (D-240): a device of
    // 65,536 points would otherwise take and free megabytes of heap.
    LargeVector<std::uint32_t> cluster(device.points.size());
    std::iota(cluster.begin(), cluster.end(), 0U);
    auto root = [&cluster](std::uint32_t index) {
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
        points.push_back(driver::PlanPoint{
            .point = index,
            .poll_group = point.poll_group.value_or(driver::NO_POLL_GROUP),
            .cluster = root(index),
            .space = static_cast<std::uint32_t>(binding.table),
            .unit_id = binding.unit_id,
            .first = binding.address,
            .count = binding.count,
            .identity = identity});
    }
    const Status planned = driver::plan_blocks(points, rules, groups, out);
    if (!planned.ok()) {
        return planned;
    }
    for (Request& request : out.requests) {
        keep_once(request.points);
    }
    return {};
}

}  // namespace

driver::DeviceCaps ModbusProtocol::device_caps(
    const driver::CompiledDevice& device) const noexcept {
    std::uint64_t units = MAX_READ_REGISTERS;
    if (device.protocol) {
        const auto& binding =
            driver::protocol_data<ModbusDevice>(*device.protocol);
        units =
            std::max<std::uint64_t>(binding.max_registers, binding.max_bits);
    }
    return driver::DeviceCaps{.max_read_units = units,
                              .max_write_units = MAX_WRITE_REGISTERS,
                              .max_frame_bytes = MAX_TCP_FRAME_BYTES,
                              .max_decoded_text_bytes = 0};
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
    if (request.kind != Request::Kind::READ ||
        attempt.framing != driver::Framing::STREAM || !device.protocol ||
        request.space >= TABLES || request.first > MAX_ADDRESS_VALUE ||
        request.count > MAX_READ_BITS || request.unit_id > UNIT_ID_MAX) {
        return EncodeResult{};
    }
    const auto& binding = driver::protocol_data<ModbusDevice>(*device.protocol);
    const ReadRequest read{
        .transaction_id = 0,
        .unit_id = static_cast<std::uint8_t>(request.unit_id),
        .function = function_for(static_cast<Table>(request.space), binding),
        .address = static_cast<std::uint16_t>(request.first),
        .quantity = static_cast<std::uint16_t>(request.count)};
    if (!valid_read(read) || out.bytes.size() < READ_REQUEST_BYTES) {
        return EncodeResult{};
    }
    attempt.transaction_id = channel.take_transaction_id() & TID_MASK;
    ReadRequest sent = read;
    sent.transaction_id = static_cast<std::uint16_t>(attempt.transaction_id);
    attempt.protocol[FUNCTION_AT] = static_cast<std::byte>(read.function);
    const std::size_t length = encode_read(sent, out.bytes);
    return EncodeResult{
        .kind = EncodeResult::Kind::OK,
        .length = length,
        .expected_max = read_answer_bytes(read.function, read.quantity)};
}

FrameState ModbusProtocol::frame_state(
    const Request& request, const driver::Attempt& attempt,
    std::span<const std::byte> received) const noexcept {
    if (request.kind != Request::Kind::READ ||
        attempt.framing != driver::Framing::STREAM) {
        return FrameState{.kind = FrameState::Kind::BROKEN};
    }
    return tcp_frame_state(expected_for(request, attempt), received);
}

DecodeResult ModbusProtocol::decode(const driver::CompiledDevice& device,
                                    driver::DeviceState& /*state*/,
                                    const Request& request,
                                    const driver::Attempt& attempt,
                                    std::span<const std::byte> frame,
                                    driver::SampleSink& out) const noexcept {
    if (request.kind != Request::Kind::READ ||
        attempt.framing != driver::Framing::STREAM) {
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
