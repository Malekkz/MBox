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
#include <span>

namespace scada::drv_modbus {

// Why `configure` holds every output (CompiledOutput::held; DI 8.2 check
// 3, 0.15; D-258, D-257): this build sends no Modbus write until #105's
// write slice, so commands to an output are refused NOT_SUPPORTED at
// check 3, before any SELECT, and the start log lists the outputs.
inline constexpr driver::HeldReason HELD_UNTIL_WRITES =
    "Modbus writes are not supported by this build until #105's write slice";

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

    // A Modbus TCP frame of at most 260 bytes (RTU's 256 come with #106).
    [[nodiscard]] driver::DeviceCaps device_caps(
        const driver::CompiledDevice& device) const noexcept override;
    // The raw shape of a bit or a field of a register is not writable
    // whole (8.4; D-181).
    [[nodiscard]] driver::PointCaps point_caps(
        const driver::CompiledPoint& point) const noexcept override;

    // Plans with `plan_blocks`: a point and its companions form one
    // cluster, each table is a space. A point named twice in a request is
    // kept once. `plan_blocks`' status is returned as it is.
    [[nodiscard]] Status plan(const driver::CompiledDevice& device,
                              const driver::ReadRules& rules,
                              driver::ReadPlan& out) const noexcept override;

    // A read of functions 1 to 4 over TCP. REFUSED for a write, and for the
    // serial framings (RTU, #106).
    SCADA_RT [[nodiscard]] driver::EncodeResult encode(
        const driver::CompiledDevice& device, driver::ChannelState& channel,
        const driver::Request& request, driver::Attempt& attempt,
        driver::TxBuffer& out) const noexcept override;

    // The frame checks of annex A over TCP (`tcp_frame_state`); BROKEN on
    // the serial framings until #106.
    SCADA_RT [[nodiscard]] driver::FrameState frame_state(
        const driver::Request& request, const driver::Attempt& attempt,
        std::span<const std::byte> received) const noexcept override;

    // A read's answer: the exception codes of annex A's table as decode
    // results, each with the code in `raw`, or a raw sample of every point
    // of the request (CS A.2: byte
    // and word order, bit, field, byte). BROKEN for a frame
    // `parse_read_answer` refuses, and for writes and serial framings.
    SCADA_RT [[nodiscard]] driver::DecodeResult decode(
        const driver::CompiledDevice& device, driver::DeviceState& state,
        const driver::Request& request, const driver::Attempt& attempt,
        std::span<const std::byte> frame,
        driver::SampleSink& out) const noexcept override;
};

}  // namespace scada::drv_modbus

#endif  // SCADA_DRV_MODBUS_PROTOCOL_H
