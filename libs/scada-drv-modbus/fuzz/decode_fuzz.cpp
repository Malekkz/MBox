// Fuzz target of the Modbus protocol's `frame_state` and `decode` (driver
// interface conformance test 33: "each protocol's `frame_state` and
// `decode`"; D-242, D-257, D-288). Two devices are built in code, one of
// registers with a point of every address shape, one of coils; the first
// input byte chooses the request, a read or (top bit) a write, and the
// framing, TCP or (bit 6) RTU on a serial line; the rest is what was
// received. Aborts when:
// - `decode` takes a frame `frame_state` did not call COMPLETE, or refuses
//   one it did, other than by an exception's result;
// - a sample names a point not in the request, is neither VALUE nor
//   DEVICE_INVALID, or a VALUE has another kind than its point or a width
//   outside 1 to 64;
// - more samples are delivered than the request has points;
// - a write's decode delivers a sample, has a result a write cannot have,
//   or takes a frame `frame_state` did not call COMPLETE.

#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/drv_modbus/binding.h"
#include "scada/drv_modbus/frame.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace driver = scada::driver;
namespace modbus = scada::drv_modbus;

using driver::RawKind;
using modbus::ModbusPoint;
using modbus::Order;
using modbus::RawType;
using modbus::Table;

constexpr std::uint8_t UNIT = 1;
constexpr std::uint16_t REGISTERS = 40;
constexpr std::uint16_t COILS = 20;
constexpr std::size_t SINKS = 64;
constexpr std::uint32_t WRITE_BIT = 0x80U;
constexpr std::uint32_t RTU_BIT = 0x40U;
// The bits left to the transaction ids skipped: of a write, bits 3 to 5;
// of a read, bits 1 to 5.
constexpr std::uint32_t SKIP_MASK = 0x07U;
constexpr std::uint32_t READ_SKIP_MASK = 0x1FU;

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

// Adds a point of `count` units at `address`; returns its binding, for the
// fields of its shape.
ModbusPoint& add(driver::CompiledDevice& device, Table table,
                 std::uint16_t address, std::uint16_t count, RawType type,
                 RawKind kind, std::uint8_t width) {
    driver::CompiledPoint point;
    point.name = "p" + std::to_string(device.points.size());
    point.poll_group = 0;
    point.rules.raw_kind = kind;
    point.rules.raw_width = width;
    auto binding = std::make_unique<ModbusPoint>();
    binding->table = table;
    binding->unit_id = UNIT;
    binding->address = address;
    binding->count = count;
    binding->type = type;
    ModbusPoint& made = *binding;
    point.protocol = std::move(binding);
    device.points.push_back(std::move(point));
    return made;
}

driver::CompiledDevice with_unit() {
    driver::CompiledDevice device;
    auto binding = std::make_unique<modbus::ModbusDevice>();
    binding->unit_id = UNIT;
    binding->functions = ~0U;
    device.protocol = std::move(binding);
    return device;
}

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the layout of the test device, register by register
// Registers 0 to 31: every shape of CS A.2 the protocol decodes.
driver::CompiledDevice registers() {
    constexpr Table HOLDING = Table::HOLDING;
    driver::CompiledDevice device = with_unit();
    (void)add(device, HOLDING, 0, 1, RawType::UINT16, RawKind::UNSIGNED, 16);
    (void)add(device, HOLDING, 1, 1, RawType::INT16, RawKind::SIGNED, 16);
    ModbusPoint& swapped =
        add(device, HOLDING, 2, 2, RawType::FLOAT32, RawKind::FLOAT, 32);
    swapped.word_order = Order::LITTLE;
    swapped.byte_order = Order::LITTLE;
    (void)add(device, HOLDING, 4, 4, RawType::FLOAT64, RawKind::FLOAT, 64);
    (void)add(device, HOLDING, 8, 4, RawType::INT64, RawKind::SIGNED, 64);
    add(device, HOLDING, 12, 1, RawType::UINT16, RawKind::BOOL, 1).bit = 15;
    ModbusPoint& field =
        add(device, HOLDING, 13, 1, RawType::INT16, RawKind::SIGNED, 7);
    field.field_lo = 3;
    field.field_hi = 9;
    add(device, HOLDING, 14, 1, RawType::INT8, RawKind::SIGNED, 8).byte =
        modbus::Byte::HIGH;
    ModbusPoint& parts =
        add(device, HOLDING, 16, 2, RawType::UINT32, RawKind::UNSIGNED, 32);
    parts.parts = 2;
    parts.part_address = {16, 15, 0, 0};
    (void)add(device, HOLDING, 17, 3, RawType::MOD10K, RawKind::UNSIGNED, 48);
    add(device, HOLDING, 20, 4, RawType::EPOCH, RawKind::TIME, 64)
        .resolution_ns = 1'000'000;
    ModbusPoint& date =
        add(device, HOLDING, 24, 7, RawType::DATETIME, RawKind::TIME, 64);
    date.fields = {modbus::DateField::YEAR,   modbus::DateField::MONTH,
                   modbus::DateField::DAY,    modbus::DateField::HOUR,
                   modbus::DateField::MINUTE, modbus::DateField::SECOND,
                   modbus::DateField::MS,     modbus::DateField::YEAR2};
    date.field_count = 7;
    ModbusPoint& places =
        add(device, HOLDING, 31, 1, RawType::UINT16, RawKind::UNSIGNED, 2);
    places.places = 3;
    places.place_address = {31, 31, 31};
    places.place_bit = {0, 1, 2};
    // Registers 32 to 39: a string of each form (D-256), its text a view
    // of the frame or in the text buffer.
    ModbusPoint& ascii =
        add(device, HOLDING, 32, 2, RawType::STRING, RawKind::STRING, 0);
    ascii.length = 4;
    ascii.padding = modbus::Padding::NUL;
    ModbusPoint& latin1 =
        add(device, HOLDING, 34, 2, RawType::STRING, RawKind::STRING, 0);
    latin1.length = 3;
    latin1.encoding = modbus::Encoding::LATIN1;
    add(device, HOLDING, 36, 1, RawType::BYTES, RawKind::STRING, 0).length = 2;
    ModbusPoint& reversed =
        add(device, HOLDING, 37, 3, RawType::STRING, RawKind::STRING, 0);
    reversed.length = 6;
    reversed.encoding = modbus::Encoding::UTF8;
    reversed.byte_order = Order::LITTLE;
    reversed.word_order = Order::LITTLE;
    return device;
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

// Coils 0 to 19: single coils and a double point of two coils.
driver::CompiledDevice coils() {
    driver::CompiledDevice device = with_unit();
    for (std::uint16_t coil = 0; coil < COILS - 2; ++coil) {
        (void)add(device, Table::COIL, coil, 1, RawType::BOOL, RawKind::BOOL,
                  1);
    }
    ModbusPoint& places = add(device, Table::COIL, COILS - 2, 1,
                              RawType::UINT16, RawKind::UNSIGNED, 2);
    places.places = 2;
    places.place_address = {COILS - 2, COILS - 1, 0};
    return device;
}

// One coil on a device with functions 1 and 15 only: its write goes out as
// function 15 of one coil (CS A.5, D-257).
driver::CompiledDevice coil_without_5() {
    driver::CompiledDevice device = with_unit();
    auto& binding = dynamic_cast<modbus::ModbusDevice&>(*device.protocol);
    binding.functions =
        (1U << static_cast<unsigned>(modbus::Function::READ_COILS)) |
        (1U << static_cast<unsigned>(modbus::Function::WRITE_COILS));
    (void)add(device, Table::COIL, 0, 1, RawType::BOOL, RawKind::BOOL, 1);
    return device;
}

driver::Request request_of(const driver::CompiledDevice& device, Table table,
                           std::uint16_t count) {
    driver::Request request;
    request.kind = driver::Request::Kind::READ;
    request.space = static_cast<std::uint32_t>(table);
    request.unit_id = UNIT;
    request.first = 0;
    request.count = count;
    for (std::uint32_t index = 0; index < device.points.size(); ++index) {
        request.points.push_back(index);
    }
    return request;
}

// A write of `point` of `device` (functions 5, 6 and 16), as the engine
// builds it from a step.
driver::Request write_of(const driver::CompiledDevice& device,
                         std::uint32_t point, Table table,
                         std::uint16_t count) {
    driver::Request request;
    request.kind = driver::Request::Kind::WRITE;
    request.space = static_cast<std::uint32_t>(table);
    request.unit_id = UNIT;
    request.first =
        dynamic_cast<const ModbusPoint&>(*device.points.at(point).protocol)
            .address;
    request.count = count;
    request.points.push_back(point);
    return request;
}

// 10^(4 × count), the bound of a `mod10k` value of `count` registers.
std::uint64_t mod10k_bound(std::uint16_t count) {
    constexpr std::uint64_t BASE = 10'000;
    std::uint64_t bound = 1;
    for (std::uint16_t part = 0; part < count; ++part) {
        bound *= BASE;
    }
    return bound;
}

// One delivered sample of `point`: a DEVICE_INVALID one is BAD with
// OUT_OF_RANGE (DI 5.2); a VALUE one has the point's kind and width, and
// a `mod10k` one is below 10^(4 × count) (the C++ review of PR 319).
void check_sample(const driver::CompiledPoint& point,
                  const driver::RawSample& sample) {
    if (sample.outcome == driver::Outcome::DEVICE_INVALID) {
        require(sample.mark.quality == scada::tag::Quality::BAD);
        require(sample.mark.flags ==
                scada::tag::to_raw(scada::tag::QualityFlag::OUT_OF_RANGE));
        return;
    }
    require(sample.outcome == driver::Outcome::VALUE);
    require(sample.raw.kind == point.rules.raw_kind);
    require(sample.raw.width == point.rules.raw_width);
    const auto* binding =
        dynamic_cast<const ModbusPoint*>(point.protocol.get());
    require(binding != nullptr);
    if (binding->type == RawType::MOD10K) {
        require(sample.raw.number_u < mod10k_bound(binding->count));
    }
}

bool write_result(driver::DecodeResult::Kind kind) {
    using Kind = driver::DecodeResult::Kind;
    return kind == Kind::WRITE_OK || kind == Kind::REFUSED ||
           kind == Kind::BUSY || kind == Kind::UNREACHABLE ||
           kind == Kind::TARGET_SILENT || kind == Kind::BROKEN ||
           kind == Kind::ECHO_MISMATCH;
}

void check(const driver::CompiledDevice& device, const driver::Request& request,
           std::span<const std::byte> received, std::uint32_t skip,
           driver::Framing framing, std::uint8_t width = 0) {
    const modbus::ModbusProtocol protocol;
    driver::ChannelState channel;
    for (std::uint32_t index = 0; index < skip; ++index) {
        (void)channel.take_transaction_id();
    }
    driver::Attempt attempt;
    attempt.framing = framing;
    attempt.write_pattern = skip;
    attempt.write_width = width;
    std::array<std::byte, modbus::MAX_TCP_FRAME_BYTES> sent{};
    driver::TxBuffer buffer{.bytes = sent};
    require(protocol.encode(device, channel, request, attempt, buffer).kind ==
            driver::EncodeResult::Kind::OK);
    const driver::FrameState state =
        protocol.frame_state(request, attempt, received);
    const bool complete = state.kind == driver::FrameState::Kind::COMPLETE;
    const std::span<const std::byte> frame =
        complete ? received.first(state.length) : received;
    std::array<driver::DeliveredSample, SINKS> storage{};
    // The decode text buffer of a device that converts text (DI 2.2).
    std::array<std::byte, 2 * modbus::MAX_TCP_FRAME_BYTES> text{};
    driver::SampleSink sink(storage, text);
    driver::DeviceState device_state;
    const driver::DecodeResult result =
        protocol.decode(device, device_state, request, attempt, frame, sink);
    if (!complete) {
        require(result.kind == driver::DecodeResult::Kind::BROKEN);
        require(sink.samples().empty());
        return;
    }
    if (request.kind == driver::Request::Kind::WRITE) {
        require(write_result(result.kind));
        require(sink.samples().empty());
        return;
    }
    require(result.kind != driver::DecodeResult::Kind::BROKEN);
    require(sink.dropped() == 0);
    require(sink.samples().size() <= request.points.size());
    for (const driver::DeliveredSample& sample : sink.samples()) {
        require(std::find(request.points.begin(), request.points.end(),
                          sample.point) != request.points.end());
        check_sample(device.points.at(sample.point), sample.sample);
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    static const driver::CompiledDevice REGISTER_DEVICE = registers();
    static const driver::CompiledDevice COIL_DEVICE = coils();
    static const driver::CompiledDevice COIL_15_DEVICE = coil_without_5();
    static const driver::Request REGISTER_READ =
        request_of(REGISTER_DEVICE, Table::HOLDING, REGISTERS);
    static const driver::Request COIL_READ =
        request_of(COIL_DEVICE, Table::COIL, COILS);
    const std::span<const std::byte> bytes =
        std::as_bytes(std::span(data, size));
    if (bytes.empty()) {
        return 0;
    }
    const auto choice = std::to_integer<std::uint32_t>(bytes[0]);
    const driver::Framing framing = (choice & RTU_BIT) != 0
                                        ? driver::Framing::SERIAL
                                        : driver::Framing::STREAM;
    // A write: the next two bits choose it (function 6, 16 of two
    // registers in both orders, 5, 15 of one coil), the rest the
    // transaction id taken and the value.
    if ((choice & WRITE_BIT) != 0) {
        static const std::array<driver::Request, 4> WRITES{
            write_of(REGISTER_DEVICE, 0, Table::HOLDING, 1),
            write_of(REGISTER_DEVICE, 2, Table::HOLDING, 2),
            write_of(COIL_DEVICE, 0, Table::COIL, 1),
            write_of(COIL_15_DEVICE, 0, Table::COIL, 1)};
        static const std::array<const driver::CompiledDevice*, 4> DEVICES{
            &REGISTER_DEVICE, &REGISTER_DEVICE, &COIL_DEVICE, &COIL_15_DEVICE};
        constexpr std::array<std::uint8_t, 4> WIDTHS{16, 32, 1, 1};
        const std::uint32_t which = (choice >> 1U) % WRITES.size();
        check(*DEVICES.at(which), WRITES.at(which), bytes.subspan(1),
              (choice >> 3U) & SKIP_MASK, framing, WIDTHS.at(which));
        return 0;
    }
    // The low bit chooses the device, the rest the transaction id taken.
    const std::uint32_t skip = (choice >> 1U) & READ_SKIP_MASK;
    if ((choice & 1U) == 0) {
        check(REGISTER_DEVICE, REGISTER_READ, bytes.subspan(1), skip, framing);
    } else {
        check(COIL_DEVICE, COIL_READ, bytes.subspan(1), skip, framing);
    }
    return 0;
}
