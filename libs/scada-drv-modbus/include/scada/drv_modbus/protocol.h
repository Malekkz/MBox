#ifndef SCADA_DRV_MODBUS_PROTOCOL_H
#define SCADA_DRV_MODBUS_PROTOCOL_H

// The Modbus protocol as a frame protocol of `libscada-driver` (driver
// interface contract 2.2, annex A; decision D-242). The object holds no
// mutable state: one instance serves the loader thread, the main thread and
// every channel worker at once.

#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace scada::drv_modbus {

class ModbusProtocol final : public driver::FrameProtocol {
public:
    ModbusProtocol() noexcept = default;

    // Binds the keys of CS annex A (A.1 to A.4) into the protocol data of
    // each channel, device and point, and sets each point's raw kind and
    // width, each channel's transport and line, and each device's read
    // rules. Refuses, with file and line, what the binding cannot serve:
    // CF-641 a value outside its range or not allowed, CF-642 a missing
    // key, CF-650 a read that cannot be planned, CF-651 a function the
    // device excludes, CF-653 a side-effect range an identity check reads.
    // An allocation that fails is RESOURCE_EXHAUSTED, never a throw.
    [[nodiscard]] Status configure(
        const driver::DriverConfig& config, driver::CompiledConfig& out,
        driver::ConfigErrors& errors) const noexcept override;

    // A frame of at most 260 bytes on `tcp`, 256 on `rtu` and `rtu_over_tcp`
    // (annex A).
    [[nodiscard]] driver::DeviceCaps device_caps(
        const driver::CompiledDevice& device) const noexcept override;
    // The raw shape of a bit or a field of a register is not writable
    // whole (8.4; D-181).
    [[nodiscard]] driver::PointCaps point_caps(
        const driver::CompiledPoint& point) const noexcept override;
    // A table's name as CS `read:` and `address` name it: "coil",
    // "discrete", "input" or "holding" (a string literal); empty for a
    // space that is no table.
    [[nodiscard]] std::string_view space_name(
        std::uint32_t space) const noexcept override;

    // Plans with `plan_blocks`: a point and its companions form one
    // cluster, each table is a space. A point named twice in a request is
    // kept once. `plan_blocks`' status is returned as it is.
    [[nodiscard]] Status plan(const driver::CompiledDevice& device,
                              const driver::ReadRules& rules,
                              driver::ReadPlan& out) const noexcept override;
    // CF-650 (A.6; #136 D-6, D-384): points the planner cannot read within
    // max_registers, max_bits and the ranges.
    [[nodiscard]] std::uint16_t plan_refusal_code() const noexcept override;

    // A read of functions 1 to 4, or a write of 5, 6, 15 or 16, in the
    // attempt's framing: TCP with a new transaction id, or RTU (a serial
    // line, `rtu_over_tcp`) with its CRC. REFUSED for a unit id outside 1 to
    // 247 in RTU framing (CS A.1, 0.24; D-288), and for a write this build
    // does not send.
    SCADA_RT [[nodiscard]] driver::EncodeResult encode(
        const driver::CompiledDevice& device, driver::ChannelState& channel,
        const driver::Request& request, driver::Attempt& attempt,
        driver::TxBuffer& out) const noexcept override;

    // The frame checks of annex A in the attempt's framing
    // (`tcp_frame_state`, `rtu_frame_state`).
    SCADA_RT [[nodiscard]] driver::FrameState frame_state(
        const driver::Request& request, const driver::Attempt& attempt,
        std::span<const std::byte> received) const noexcept override;

    // A read's answer: the exception codes of annex A's table as decode
    // results, each with the code in `raw`, or a raw sample of every point
    // of the request (CS A.2: byte
    // and word order, bit, field, byte). A write's answer: its outcome
    // (8.8), ECHO_MISMATCH for another echo. BROKEN for a frame
    // `parse_read_answer` or `parse_write_answer` refuses.
    SCADA_RT [[nodiscard]] driver::DecodeResult decode(
        const driver::CompiledDevice& device, driver::DeviceState& state,
        const driver::Request& request, const driver::Attempt& attempt,
        std::span<const std::byte> frame,
        driver::SampleSink& out) const noexcept override;
};

}  // namespace scada::drv_modbus

#endif  // SCADA_DRV_MODBUS_PROTOCOL_H
