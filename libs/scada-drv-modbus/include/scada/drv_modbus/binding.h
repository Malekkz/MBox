#ifndef SCADA_DRV_MODBUS_BINDING_H
#define SCADA_DRV_MODBUS_BINDING_H

// The Modbus protocol's compiled form of a channel, a device and a point
// (driver interface contract 3.1; configuration schemas contract annex A;
// decision D-242): what `configure` reads from the expanded file and the
// worker's calls read back. Built on the loader thread, read-only after.

#include "scada/driver/compiled.h"

#include <array>
#include <cstdint>
#include <string>

namespace scada::drv_modbus {

// The four tables (CS A.2), as the planner's address spaces. The value is
// the space number of a PlanPoint, a ReadRange and a Request.
enum class Table : std::uint8_t {
    COIL = 0,
    DISCRETE = 1,
    INPUT = 2,
    HOLDING = 3,
};

inline constexpr std::uint32_t TABLES = 4;

// True for the tables of single bits, false for those of 16-bit registers.
[[nodiscard]] constexpr bool bit_table(Table table) noexcept {
    return table == Table::COIL || table == Table::DISCRETE;
}

// A channel's `type` (CS A.1).
enum class ChannelType : std::uint8_t {
    TCP = 1,
    RTU,
    RTU_OVER_TCP,
};

// A serial line's parity (CS A.1).
enum class LineParity : std::uint8_t { NONE = 1, EVEN, ODD };

// The keys of a channel the transport needs (CS A.1).
struct ModbusChannel final : driver::ProtocolData {
    ChannelType type = ChannelType::TCP;
    // `tcp` and `rtu_over_tcp`: a literal IPv4 or IPv6 address, the port.
    std::string host;
    std::uint16_t port = 0;
    // `rtu`: the serial port and its character format.
    std::string device;
    std::uint32_t baud = 0;
    std::uint8_t data_bits = 0;
    LineParity parity = LineParity::NONE;
    std::uint8_t stop_bits = 0;
};

// How a device answers a register it does not map (CS A.4 `gap_policy`).
enum class GapPolicy : std::uint8_t { ILLEGAL = 1, READS_ZERO, READS_SENTINEL };

// How bits are numbered within a raw value (CS 4.6 `bit_order`); NONE when
// the device gives none, which is refused as soon as a point needs it.
enum class BitOrder : std::uint8_t { NONE = 0, LSB0, MSB0 };

// The keys of a device (CS A.1, A.4).
struct ModbusDevice final : driver::ProtocolData {
    std::uint8_t unit_id = 0;
    // Bit `f` set: function `f` (1 to 16) is supported. All eight when the
    // device gives no `functions`.
    std::uint32_t functions = 0;
    bool input_as_holding = false;
    GapPolicy gap_policy = GapPolicy::ILLEGAL;
    std::uint16_t max_registers = 0;
    std::uint16_t max_bits = 0;
    std::uint16_t max_gap = 0;
    std::uint16_t max_write_registers = 0;
    BitOrder bit_order = BitOrder::NONE;
};

// A point's raw type (CS A.2). The types of slice 105b-2 (strings, bytes,
// modulo-10,000 values, times, `parts`, the double-point shapes of several
// addresses) are bound there.
enum class RawType : std::uint8_t {
    BOOL = 1,
    INT8,
    UINT8,
    INT16,
    UINT16,
    INT32,
    UINT32,
    INT64,
    UINT64,
    FLOAT32,
    FLOAT64,
};

// Byte and register order (CS A.2): big is the protocol's own.
enum class Order : std::uint8_t { BIG = 1, LITTLE };

// Which byte of a register an 8-bit value is (CS A.2 `byte`).
enum class Byte : std::uint8_t { NONE = 0, HIGH, LOW };

// No bit or field.
inline constexpr std::uint8_t NO_BIT = 0xFF;

// The address of a point (CS A.2): the units it reads, and how its raw
// value is taken from them.
struct ModbusPoint final : driver::ProtocolData {
    Table table = Table::HOLDING;
    std::uint8_t unit_id = 0;
    // The protocol address of the first unit, `address_base` applied, and
    // the units the value takes: 1 for a bit table, 1 to 4 registers.
    std::uint16_t address = 0;
    std::uint16_t count = 1;
    RawType type = RawType::UINT16;
    Order byte_order = Order::BIG;
    Order word_order = Order::BIG;
    Byte byte = Byte::NONE;
    // One bit of the value, numbered from its least significant bit (the
    // device's `bit_order` already applied), or NO_BIT.
    std::uint8_t bit = NO_BIT;
    // A field of the value, `field_lo` to `field_hi` from its least
    // significant bit (`bit_order` applied), or NO_BIT for none.
    std::uint8_t field_lo = NO_BIT;
    std::uint8_t field_hi = NO_BIT;
};

}  // namespace scada::drv_modbus

#endif  // SCADA_DRV_MODBUS_BINDING_H
