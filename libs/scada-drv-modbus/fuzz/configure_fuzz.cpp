// Fuzz target of the Modbus protocol's `configure` and `plan` (driver
// interface conformance test 33: "each protocol's `configure` over
// generated bindings"; D-242). The input is an expanded file of
// `drv-modbus` (CS 13.3), loaded with scada-conf's reader and compiled by
// the framework's compile step with the Modbus protocol, as the driver and
// its check mode compile it. The seeds are the corpus's pinned Modbus files.
// Aborts when a compile that succeeds leaves a point without its binding,
// a raw width outside 1 to 64, a binding outside the bounds decode's shifts
// and indexes rely on (1 unit of a bit table; 1 to 4 registers, or one per
// field of a `datetime`, at most 8; `parts` one per register, at most 4; at
// most 3 places; every `bit` 0 to 15; a `field` within the value's bits),
// or a planned read beyond its table's limits or the table's addresses.

#include "scada/common/large_allocator.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/zone_table.h"
#include "scada/drv_modbus/binding.h"
#include "scada/drv_modbus/frame.h"
#include "scada/drv_modbus/protocol.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>

namespace {

namespace conf = scada::conf;
namespace driver = scada::driver;
namespace modbus = scada::drv_modbus;

// The largest unit id (CS A.1).
constexpr std::uint32_t MAX_UNIT_ID = 255;

// No zone: a device with a local time is refused; nothing is read from disk.
class NoZones final : public driver::ZoneSource {
public:
    [[nodiscard]] scada::Result<driver::ZoneTable> zone(
        std::string_view /*name*/) const noexcept override {
        return scada::Status(scada::StatusCode::NOT_FOUND, "no zone");
    }
};

constexpr std::uint16_t MAX_VALUE_REGISTERS = 4;
constexpr unsigned REGISTER_BITS = 16;

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

// The bounds of a point's binding that decode's shifts and indexes rely
// on.
void check_binding(const modbus::ModbusPoint& point) {
    const bool bits = point.table == modbus::Table::COIL ||
                      point.table == modbus::Table::DISCRETE;
    if (bits) {
        require(point.count == 1);
    } else if (point.type == modbus::RawType::DATETIME) {
        require(point.field_count >= 1 &&
                point.field_count <= modbus::MAX_DATE_FIELDS &&
                point.count == point.field_count);
    } else if (point.type == modbus::RawType::STRING ||
               point.type == modbus::RawType::BYTES) {
        // `length` bytes in the registers they fill, no bit, field or
        // parts (D-256): decode reads exactly `count` registers.
        require(point.length >= 1 && point.length <= modbus::MAX_STRING_BYTES &&
                point.count == (point.length + 1) / 2 && point.parts == 0 &&
                point.bit == modbus::NO_BIT &&
                point.field_lo == modbus::NO_BIT);
    } else {
        require(point.count >= 1 && point.count <= MAX_VALUE_REGISTERS);
    }
    require(point.parts == 0 ||
            (point.parts <= modbus::MAX_PARTS && point.parts == point.count));
    require(point.places <= modbus::MAX_PLACES);
    for (std::size_t place = 0; place < point.places; ++place) {
        const std::uint8_t bit = point.place_bit.at(place);
        require(bit == modbus::NO_BIT || bit < REGISTER_BITS);
    }
    require(point.bit == modbus::NO_BIT || point.bit < REGISTER_BITS);
    const bool no_field =
        point.field_lo == modbus::NO_BIT && point.field_hi == modbus::NO_BIT;
    require(no_field ||
            (point.field_lo <= point.field_hi &&
             point.field_hi < REGISTER_BITS * unsigned{point.count}));
}

void check_device(const driver::CompiledDevice& device) {
    require(device.protocol != nullptr);
    const auto& binding =
        driver::protocol_data<modbus::ModbusDevice>(*device.protocol);
    for (const driver::CompiledPoint& point : device.points) {
        require(point.protocol != nullptr);
        check_binding(
            driver::protocol_data<modbus::ModbusPoint>(*point.protocol));
        if (point.access != driver::Access::WO &&
            point.rules.raw_kind != driver::RawKind::STRING) {
            require(point.rules.raw_width >= 1 &&
                    point.rules.raw_width <= driver::RAW_MAX_WIDTH);
        }
    }
    for (const scada::LargeVector<std::uint32_t>& group :
         device.plan.by_group) {
        for (const std::uint32_t index : group) {
            require(index < device.plan.requests.size());
            const driver::Request& request = device.plan.requests[index];
            require(request.space < modbus::TABLES);
            const bool bits =
                modbus::bit_table(static_cast<modbus::Table>(request.space));
            require(request.count >= 1 &&
                    request.count <=
                        (bits ? binding.max_bits : binding.max_registers));
            require(request.first + request.count <= modbus::TABLE_ADDRESSES);
            require(request.unit_id <= MAX_UNIT_ID);
        }
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    std::string text;
    text.reserve(size);
    for (const std::uint8_t byte : std::span(data, size)) {
        text.push_back(static_cast<char>(byte));
    }
    scada::Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(text, "drv-modbus");
    if (!file.ok()) {
        return 0;
    }
    const NoZones zones;
    const modbus::ModbusProtocol protocol;
    driver::CompiledConfig compiled;
    conf::Diagnostics errors;
    const scada::Status status = driver::compile_config(
        driver::CompileSource{.file = &file.value(), .zones = &zones}, protocol,
        compiled, errors);
    if (!status.ok()) {
        return 0;
    }
    for (const driver::CompiledChannel& channel : compiled.channels) {
        require(channel.protocol != nullptr);
        for (const driver::CompiledDevice& device : channel.devices) {
            check_device(device);
        }
    }
    return 0;
}
