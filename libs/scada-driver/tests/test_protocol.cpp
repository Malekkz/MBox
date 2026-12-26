#include "test_protocol.h"

#include "scada/common/large_allocator.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/identity_setup.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/timing.h"
#include "scada/driver/write_conversion.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <vector>

namespace scada::driver::test {

namespace {

constexpr unsigned BYTE_BITS = 8;
constexpr std::uint64_t BYTE_MASK = 0xFFU;
constexpr unsigned UNIT_BITS = 16;
constexpr std::uint64_t UNIT_MASK = 0xFFFFU;
constexpr std::uint8_t READ = 'R';
constexpr std::uint8_t WRITE = 'W';
constexpr std::uint16_t REJECTED_FIRST = 10;  // UNKNOWN_TARGET (8.8)
constexpr std::uint16_t REJECTED_LAST = 28;   // SELECTED (8.8)
constexpr std::uint16_t DEVICE_FAULT = 31;    // 8.8
constexpr std::uint32_t TID_MASK = 0xFFFFU;
constexpr std::size_t TID_AT = 0;
constexpr std::size_t UNIT_AT = 2;
constexpr std::size_t KIND_AT = 3;
constexpr std::size_t SPACE_AT = 4;
constexpr std::size_t FIRST_AT = 5;
constexpr std::size_t COUNT_AT = 9;
constexpr std::size_t STATUS_AT = 3;
constexpr std::size_t ANSWER_COUNT_AT = 4;

void put(std::span<std::byte> out, std::size_t offset, std::uint64_t value,
         std::size_t width) noexcept {
    for (std::size_t index = 0; index < width; ++index) {
        out[offset + index] = static_cast<std::byte>(
            (value >> (BYTE_BITS * (width - 1 - index))) & BYTE_MASK);
    }
}

std::uint64_t get(std::span<const std::byte> bytes, std::size_t offset,
                  std::size_t width) noexcept {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < width; ++index) {
        value = (value << BYTE_BITS) |
                std::to_integer<std::uint64_t>(bytes[offset + index]);
    }
    return value;
}

// A write: the request and the units of its value, high unit first.
EncodeResult encode_write(const TestDevice& unit, ChannelState& channel,
                          const Request& request, Attempt& attempt,
                          TxBuffer& out) noexcept {
    const std::size_t length = REQUEST_BYTES + (2 * request.count);
    // A value wider than the step's units cannot be written whole (the
    // review of PR 210): the unit's size is the protocol's to know.
    if (request.count == 0 || request.count > MAX_POINT_UNITS ||
        out.bytes.size() < length ||
        attempt.write_width > UNIT_BITS * request.count) {
        return EncodeResult{};
    }
    attempt.transaction_id = channel.take_transaction_id() & TID_MASK;
    put(out.bytes, TID_AT, attempt.transaction_id, 2);
    put(out.bytes, UNIT_AT, unit.unit_id, 1);
    put(out.bytes, KIND_AT, WRITE, 1);
    put(out.bytes, SPACE_AT, request.space, 1);
    put(out.bytes, FIRST_AT, request.first, 4);
    put(out.bytes, COUNT_AT, request.count, 2);
    for (std::uint64_t index = 0; index < request.count; ++index) {
        const std::uint64_t shift = UNIT_BITS * (request.count - 1 - index);
        put(out.bytes, REQUEST_BYTES + (2 * index),
            (attempt.write_pattern >> shift) & UNIT_MASK, 2);
    }
    return EncodeResult{.kind = EncodeResult::Kind::OK,
                        .length = length,
                        .expected_max = ANSWER_HEADER_BYTES};
}

// The outcome of a write from its answer. An OK that echoes another count
// than the request's is ECHO_MISMATCH, its fields in `state` (D-285): the
// test protocol echoes only the count, so the address and value echoed are
// the ones sent.
DecodeResult decode_write(DeviceState& state, const Request& request,
                          const Attempt& attempt,
                          std::span<const std::byte> frame) noexcept {
    using Kind = DecodeResult::Kind;
    if (frame.size() != ANSWER_HEADER_BYTES) {
        return DecodeResult{.kind = Kind::BROKEN};
    }
    const auto code =
        static_cast<std::uint16_t>(get(frame, ANSWER_COUNT_AT, 2));
    switch (static_cast<AnswerStatus>(get(frame, STATUS_AT, 1))) {
        case AnswerStatus::OK: {
            if (code == request.count) {
                return DecodeResult{.kind = Kind::WRITE_OK};
            }
            const auto address = static_cast<std::uint32_t>(request.first);
            const auto value =
                static_cast<std::uint32_t>(attempt.write_pattern & UNIT_MASK);
            state.echo = WriteEcho{
                .sent_address = address,
                .sent_value = value,
                .sent_quantity = static_cast<std::uint32_t>(request.count),
                .echo_address = address,
                .echo_value = value,
                .echo_quantity = code};
            return DecodeResult{.kind = Kind::ECHO_MISMATCH};
        }
        case AnswerStatus::BUSY:
            return DecodeResult{
                .kind = Kind::BUSY, .reason = 0, .raw = BUSY_CODE};
        case AnswerStatus::UNREACHABLE:
            return DecodeResult{.kind = Kind::UNREACHABLE,
                                .reason = 0,
                                .raw = UNREACHABLE_CODE};
        case AnswerStatus::TARGET_SILENT:
            return DecodeResult{.kind = Kind::TARGET_SILENT,
                                .reason = 0,
                                .raw = TARGET_SILENT_CODE};
        case AnswerStatus::REFUSED:
            return DecodeResult{
                .kind = Kind::REFUSED,
                .reason = code >= REJECTED_FIRST && code <= REJECTED_LAST
                              ? code
                              : DEVICE_FAULT,
                .raw = code};
        default:
            return DecodeResult{.kind = Kind::BROKEN};
    }
}

// The protocol's own memory, where an OUTSIDE sample points (5.1).
constexpr std::array<std::byte, 4> OWN_TEXT{std::byte{'o'}, std::byte{'w'},
                                            std::byte{'n'}, std::byte{'!'}};

constexpr std::byte LATIN1_HIGH{0x80};
constexpr unsigned UTF8_LEAD = 0xC0U;
constexpr unsigned UTF8_CONTINUATION = 0x80U;
constexpr unsigned UTF8_SIX_BITS = 0x3FU;
constexpr unsigned UTF8_SHIFT = 6U;

// `bytes` as Latin-1 converted to UTF-8 into `room`: its length, or
// nothing when it does not fit.
SCADA_RT std::optional<std::size_t> latin1_to_utf8(
    std::span<const std::byte> bytes, std::span<std::byte> room) noexcept {
    std::size_t length = 0;
    for (const std::byte each : bytes) {
        const bool high = (each & LATIN1_HIGH) != std::byte{0};
        if (length + (high ? 2 : 1) > room.size()) {
            return std::nullopt;
        }
        const auto code = std::to_integer<unsigned>(each);
        if (high) {
            room[length++] =
                static_cast<std::byte>(UTF8_LEAD | (code >> UTF8_SHIFT));
            room[length++] = static_cast<std::byte>(UTF8_CONTINUATION |
                                                    (code & UTF8_SIX_BITS));
        } else {
            room[length++] = each;
        }
    }
    return length;
}

// The sample of a STRING point whose units hold `bytes`, in its text form
// (DI 2.2, 5.1).
SCADA_RT RawSample string_sample(const TestPoint& binding, Outcome outcome,
                                 std::span<const std::byte> bytes,
                                 SampleSink& out) noexcept {
    switch (binding.text) {
        case TextForm::FRAME:
            // A view of the frame, which outlives its processing.
            return RawSample{.outcome = outcome, .raw = raw_string(bytes)};
        case TextForm::OUTSIDE:
            return RawSample{.outcome = outcome, .raw = raw_string(OWN_TEXT)};
        case TextForm::PAST_FRAME:
            // The frame is a view of the engine's receive buffer, larger
            // than one short answer: the 2 bytes after it are memory, but
            // no part of the answer.
            return RawSample{.outcome = outcome,
                             .raw = raw_string(std::span<const std::byte>(
                                 bytes.data(), bytes.size() + 2))};
        case TextForm::LATIN1:
        case TextForm::PAST_FREE:
        case TextForm::PAST_USED:
            break;
    }
    const std::span<std::byte> room = out.text_buffer();
    const std::optional<std::size_t> length = latin1_to_utf8(bytes, room);
    if (!length) {
        return RawSample{.outcome = Outcome::DEVICE_INVALID,
                         .mark = {.quality = tag::Quality::BAD,
                                  .flags = static_cast<std::uint16_t>(
                                      tag::QualityFlag::OUT_OF_RANGE)}};
    }
    out.text_used(binding.text == TextForm::PAST_FREE ? room.size() + 1
                                                      : *length);
    const std::size_t viewed =
        binding.text == TextForm::PAST_USED ? *length + 2 : *length;
    return RawSample{
        .outcome = outcome,
        .raw = raw_string(std::span<const std::byte>(room).first(viewed))};
}

// The units `value` of a numeric point decoded to its raw type, as a
// protocol does (DI 5.1), or to the binding's `sent_kind`: a sample of
// another kind is a protocol fault the processing refuses (D-376). An
// epoch counts seconds.
SCADA_RT RawValue decoded(const TestPoint& binding, const PointRules& rules,
                          std::uint64_t value) noexcept {
    const RawKind kind = binding.sent_kind.value_or(rules.raw_kind);
    switch (kind) {
        case RawKind::BOOL:
            return raw_bool(binding.bit ? ((value >> binding.bit_index) & 1U) != 0
                                        : value != 0);
        case RawKind::TIME:
            return raw_time(static_cast<std::int64_t>(value) * NS_PER_SECOND);
        case RawKind::SIGNED:
        case RawKind::UNSIGNED:
        case RawKind::FLOAT:
        case RawKind::STRING:
            break;
    }
    // The units' width where the rules give none (rules built in code).
    const auto units = static_cast<std::uint8_t>(UNIT_BITS * binding.count);
    const std::uint8_t width = rules.raw_width != 0 ? rules.raw_width : units;
    return raw_from_pattern(kind, width, value & width_mask(width))
        .value_or(raw_unsigned(value, units));
}

}  // namespace

std::size_t request_length(std::span<const std::byte> header) noexcept {
    if (header.size() < REQUEST_BYTES || header[KIND_AT] != WRITE_KIND) {
        return REQUEST_BYTES;
    }
    return REQUEST_BYTES + (2 * get(header, COUNT_AT, 2));
}

DeviceCaps TestProtocol::device_caps(
    const CompiledDevice& device) const noexcept {
    const auto* binding =
        dynamic_cast<const TestDevice*>(device.protocol.get());
    return DeviceCaps{
        .max_read_units = MAX_UNITS,
        .max_write_units = 1,
        .max_frame_bytes = ANSWER_HEADER_BYTES + (2 * MAX_UNITS),
        .max_decoded_text_bytes = binding != nullptr ? binding->text_bound : 0};
}

PointCaps TestProtocol::point_caps(const CompiledPoint& point) const noexcept {
    const auto* binding = dynamic_cast<const TestPoint*>(point.protocol.get());
    return PointCaps{.writable_shape = !unwritable_shapes_ &&
                                       binding != nullptr && !binding->bit};
}

namespace {

// One firing of a fault counted in `left`: always with no count.
bool take_one(const std::shared_ptr<std::atomic<std::uint32_t>>& left) {
    if (left == nullptr) {
        return true;
    }
    std::uint32_t now = left->load();
    while (now > 0 && !left->compare_exchange_weak(now, now - 1)) {
    }
    return now > 0;
}

}  // namespace

void allocate_what_no_system_grants() {
    LargeVector<std::byte> block;
    block.reserve(static_cast<std::size_t>(
        std::numeric_limits<std::ptrdiff_t>::max() / 2));
}

Status TestProtocol::plan(const CompiledDevice& device,
                          const ReadRules& read_rules,
                          ReadPlan& out) const noexcept {
    try {
        return plan_throwing(device, read_rules, out);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory while planning"};
    }
}

Status TestProtocol::plan_throwing(const CompiledDevice& device,
                                   const ReadRules& read_rules,
                                   ReadPlan& out) const {
    const auto& unit = protocol_data<TestDevice>(*device.protocol);
    if (faults_.plan_unit == unit.unit_id && take_one(faults_.plan_left)) {
        allocate_what_no_system_grants();
    }
    // Clusters: a point and every companion it names share one, the lowest
    // index of the group (union of the companion relation).
    LargeVector<std::uint32_t> cluster(device.points.size());
    std::iota(cluster.begin(), cluster.end(), 0U);
    auto root = [&](std::uint32_t index) {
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
    // The framework sizes `out.by_group` for the channel's poll groups.
    const auto groups = static_cast<std::uint32_t>(out.by_group.size());
    // A large container, reserved whole (D-240).
    LargeVector<PlanPoint> points;
    points.reserve(device.points.size());
    for (std::uint32_t index = 0; index < device.points.size(); ++index) {
        const CompiledPoint& point = device.points[index];
        // A point of an identity check or restart rule is read even in no
        // poll group, by the identity cycle (D-147).
        const bool identity = reads_identity(device, index);
        if ((!point.poll_group.has_value() && !identity) ||
            point.access == Access::WO) {
            continue;
        }
        const auto& binding = protocol_data<TestPoint>(*point.protocol);
        points.push_back(
            PlanPoint{.point = index,
                      .poll_group = point.poll_group.value_or(NO_POLL_GROUP),
                      .cluster = root(index),
                      .space = binding.space,
                      .unit_id = unit.unit_id,
                      .first = binding.first,
                      .count = binding.count,
                      .identity = identity});
    }
    const Status planned = plan_blocks(points, read_rules, groups, out);
    // At most two requests a segment and the keep-alive's (#484, D-240); a
    // segment is one or more points, so counting points, as here, is looser
    // than D-240's bound on segments; the PlanAllocation tests in
    // pending_room_alloc_test.cpp pin the exact sizes. Every test that plans
    // with this protocol checks it.
    if (planned.ok() && out.requests.size() > (2 * points.size()) + 1) {
        return {StatusCode::INTERNAL, "more requests than the plan's bound"};
    }
    return planned;
}

EncodeResult TestProtocol::encode(const CompiledDevice& device,
                                  ChannelState& channel, const Request& request,
                                  Attempt& attempt,
                                  TxBuffer& out) const noexcept {
    const auto& unit = protocol_data<TestDevice>(*device.protocol);
    if (request.kind == Request::Kind::WRITE) {
        return encode_write(unit, channel, request, attempt, out);
    }
    if (out.bytes.size() < REQUEST_BYTES || request.count == 0 ||
        request.count > MAX_UNITS) {
        return EncodeResult{};
    }
    attempt.transaction_id = channel.take_transaction_id() & TID_MASK;
    put(out.bytes, TID_AT, attempt.transaction_id, 2);
    put(out.bytes, UNIT_AT, unit.unit_id, 1);
    put(out.bytes, KIND_AT, READ, 1);
    put(out.bytes, SPACE_AT, request.space, 1);
    put(out.bytes, FIRST_AT, request.first, 4);
    put(out.bytes, COUNT_AT, request.count, 2);
    return EncodeResult{
        .kind = EncodeResult::Kind::OK,
        .length = REQUEST_BYTES,
        .expected_max = ANSWER_HEADER_BYTES + (2 * request.count)};
}

FrameState TestProtocol::frame_state(
    const Request& request, const Attempt& attempt,
    std::span<const std::byte> received) const noexcept {
    if (received.size() < ANSWER_HEADER_BYTES) {
        return FrameState{.kind = FrameState::Kind::NEED_MORE,
                          .need = ANSWER_HEADER_BYTES - received.size()};
    }
    const std::uint64_t status = get(received, STATUS_AT, 1);
    const std::uint64_t count = get(received, ANSWER_COUNT_AT, 2);
    const bool answered =
        status == static_cast<std::uint8_t>(AnswerStatus::OK) ||
        status == static_cast<std::uint8_t>(AnswerStatus::NO_VALUE) ||
        status == static_cast<std::uint8_t>(AnswerStatus::VALUES_INVALID);
    const bool write = request.kind == Request::Kind::WRITE;
    const bool refused =
        status == static_cast<std::uint8_t>(AnswerStatus::REFUSED);
    if (count > MAX_UNITS && !(write && refused)) {
        return FrameState{.kind = FrameState::Kind::BROKEN};
    }
    // A write's answer carries no data; a refusal's count is its code.
    const std::size_t length = write || refused
                                   ? ANSWER_HEADER_BYTES
                                   : ANSWER_HEADER_BYTES + (2 * count);
    // Another unit's frame, or an earlier request's: stale, dropped, and the
    // request waits on (the lead's ruling on D-12).
    const std::uint64_t unit = get(received, UNIT_AT, 1);
    const bool other_unit = unit != request.unit_id;
    const bool other = other_unit || get(received, TID_AT, 2) !=
                                         (attempt.transaction_id & TID_MASK);
    // A write's echoed count is compared by decode (ECHO_MISMATCH, D-285),
    // as a protocol compares its echo; a read's count here.
    if (!other && (refused ? !write
                           : (answered && !write && count != request.count) ||
                                 (!answered && count != 0))) {
        return FrameState{.kind = FrameState::Kind::BROKEN};
    }
    if (received.size() < length) {
        return FrameState{.kind = FrameState::Kind::NEED_MORE,
                          .need = length - received.size()};
    }
    if (other) {
        // The unit it carries when it is another unit's; none for an
        // earlier request of this unit, as a TCP transaction (DI 0.26).
        FrameState stale{.kind = FrameState::Kind::STALE, .length = length};
        if (other_unit) {
            stale.received_unit = static_cast<std::uint32_t>(unit);
        }
        return stale;
    }
    return FrameState{.kind = FrameState::Kind::COMPLETE, .length = length};
}

DecodeResult TestProtocol::decode(const CompiledDevice& device,
                                  DeviceState& state, const Request& request,
                                  const Attempt& attempt,
                                  std::span<const std::byte> frame,
                                  SampleSink& out) const noexcept {
    using Kind = DecodeResult::Kind;
    if (frame.size() < ANSWER_HEADER_BYTES) {
        return DecodeResult{.kind = Kind::BROKEN};
    }
    if (request.kind == Request::Kind::WRITE) {
        return decode_write(state, request, attempt, frame);
    }
    Outcome outcome = Outcome::VALUE;
    switch (static_cast<AnswerStatus>(get(frame, STATUS_AT, 1))) {
        case AnswerStatus::OK:
            break;
        case AnswerStatus::NO_VALUE:
            outcome = Outcome::NO_VALUE;
            break;
        case AnswerStatus::VALUES_INVALID:
            outcome = Outcome::DEVICE_INVALID;
            break;
        case AnswerStatus::ILLEGAL_ADDRESS:
            return DecodeResult{.kind = Kind::SPLIT};
        case AnswerStatus::BUSY:
            return DecodeResult{
                .kind = Kind::BUSY, .reason = 0, .raw = BUSY_CODE};
        case AnswerStatus::DEVICE_INVALID:
            return DecodeResult{.kind = Kind::DEVICE_INVALID};
        case AnswerStatus::REFUSES_SERVICE:
            return DecodeResult{.kind = Kind::DEVICE_INVALID,
                                .reason = REFUSES_SERVICE};
        case AnswerStatus::ABSENT:
            return DecodeResult{.kind = Kind::ABSENT};
        case AnswerStatus::UNREACHABLE:
            return DecodeResult{.kind = Kind::UNREACHABLE,
                                .reason = 0,
                                .raw = UNREACHABLE_CODE};
        case AnswerStatus::TARGET_SILENT:
            return DecodeResult{.kind = Kind::TARGET_SILENT,
                                .reason = 0,
                                .raw = TARGET_SILENT_CODE};
        case AnswerStatus::ECHO_MISMATCH:
            return DecodeResult{.kind = Kind::ECHO_MISMATCH};
        case AnswerStatus::REFUSED:
        default:
            return DecodeResult{.kind = Kind::BROKEN};
    }
    if (frame.size() != ANSWER_HEADER_BYTES + (2 * request.count)) {
        return DecodeResult{.kind = Kind::BROKEN};
    }
    for (const std::uint32_t index : request.points) {
        const auto& binding =
            protocol_data<TestPoint>(*device.points[index].protocol);
        if (binding.first < request.first ||
            binding.first + binding.count > request.first + request.count) {
            return DecodeResult{.kind = Kind::BROKEN};
        }
        const std::size_t first =
            ANSWER_HEADER_BYTES + (2 * (binding.first - request.first));
        if (device.points[index].rules.raw_kind == RawKind::STRING) {
            (void)out.add(
                index,
                string_sample(
                    binding, outcome,
                    frame.subspan(first, std::size_t{2} * binding.count), out));
            continue;
        }
        std::uint64_t value = 0;
        for (std::uint64_t unit = 0; unit < binding.count; ++unit) {
            const std::size_t offset =
                ANSWER_HEADER_BYTES +
                (2 * (binding.first - request.first + unit));
            value = (value << UNIT_BITS) | get(frame, offset, 2);
        }
        (void)out.add(index,
                      RawSample{.outcome = outcome,
                                .raw = decoded(binding,
                                               device.points[index].rules,
                                               value)});
    }
    return DecodeResult{.kind = Kind::SAMPLES};
}

}  // namespace scada::driver::test
