#ifndef SCADA_DRV_MODBUS_TESTS_CRC_REFERENCE_H
#define SCADA_DRV_MODBUS_TESTS_CRC_REFERENCE_H

// The CRC-16 of the Modbus serial line computed bit by bit, as the Modbus
// serial line specification describes it: the reference the table-driven
// `crc16` is checked against, in the unit tests and the fuzz target
// (D-288).

#include <cstddef>
#include <cstdint>
#include <span>

namespace scada::drv_modbus::test {

[[nodiscard]] inline std::uint16_t crc16_bitwise(
    std::span<const std::byte> bytes) noexcept {
    constexpr std::uint16_t POLYNOMIAL = 0xA001;
    constexpr unsigned BYTE_BITS = 8;
    constexpr std::uint16_t INITIAL = 0xFFFF;
    std::uint16_t crc = INITIAL;
    for (const std::byte byte : bytes) {
        crc ^= std::to_integer<std::uint16_t>(byte);
        for (unsigned bit = 0; bit < BYTE_BITS; ++bit) {
            const bool low = (crc & 1U) != 0;
            crc = static_cast<std::uint16_t>(crc >> 1U);
            if (low) {
                crc ^= POLYNOMIAL;
            }
        }
    }
    return crc;
}

}  // namespace scada::drv_modbus::test

#endif  // SCADA_DRV_MODBUS_TESTS_CRC_REFERENCE_H
