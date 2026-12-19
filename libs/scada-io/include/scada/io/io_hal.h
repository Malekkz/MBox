#ifndef SCADA_IO_IO_HAL_H
#define SCADA_IO_IO_HAL_H

// The I/O HAL of `scada-io` (driver interface contract 13; #107, D-305):
// the one place of the code that knows a backend. `libscada-driver` sees
// only `driver::Hal`.
//
// `describe_channels` compiles the `io` keys of every backend
// (configuration schemas contract annex B, 0.26.1) and gives the codes of
// B.5: CW-660, CF-662, CF-663, CW-664, CF-665, CF-666, and the framework's
// CF-641 and CF-642 for a key's value and a missing key (DI 17.1). The calls of
// the cycle serve `backend: simulator` channels, from the lines' private
// memory (DI 14; the shared state of D-307 comes with slice 107-b2). A
// `gpio` or `iio` channel is compiled and checked, and marked as not run
// (`CompiledChannel::not_run`, DI 11.3) until its backend is built (107-g,
// 107-h).

#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"

#include <cstdint>
#include <memory>
#include <span>

namespace scada::io {

// The codes of configuration schemas contract B.5 (0.26.1) and the
// framework's second-line codes of DI 17.1 that the `io` compile gives.
inline constexpr std::uint16_t CF_VALUE = 641;
inline constexpr std::uint16_t CF_MISSING = 642;
inline constexpr std::uint16_t CW_EVERY_CYCLE = 660;
inline constexpr std::uint16_t CF_SHARED_LINE = 662;
inline constexpr std::uint16_t CF_UNTARGETED_OUTPUT = 663;
inline constexpr std::uint16_t CW_SIMULATED = 664;
inline constexpr std::uint16_t CF_PROFILE = 665;
inline constexpr std::uint16_t CF_CHIP_NUMBER = 666;

class IoHal final : public driver::Hal {
public:
    // `clock` gives the simulator's time (B.3); borrowed, it must outlive
    // the HAL.
    explicit IoHal(const driver::Clock& clock) noexcept : clock_(&clock) {}

    // Main thread, loader thread or check mode. Compiles each channel's
    // and point's keys into their bindings, each output's `at_start` and
    // its list of one write of its target line; gives the codes above at
    // the place validation would (the device instance, with the template's
    // line in a note). RESOURCE_EXHAUSTED without memory; INVALID_ARGUMENT
    // when an error was given.
    [[nodiscard]] Status describe_channels(
        const driver::DriverConfig& config, driver::CompiledConfig& out,
        driver::ConfigErrors& errors) const noexcept override;

    // Main thread, outside the cycle. A simulator channel's lines, in
    // private memory, at their `at_start` level: `safe` at the output's
    // safe state, `hold` at the level last written, none at first (0).
    // FAILED for a channel of another backend (it is not run).
    [[nodiscard]] driver::HalStatus open_channel(
        const driver::CompiledChannel& channel,
        std::unique_ptr<driver::HalChannelState>& state)
        const noexcept override;

    // Main thread: releases the lines (frees the state's private memory
    // with it).
    void close_channel(const driver::CompiledChannel& channel,
                       driver::HalChannelState& state) const noexcept override;

    // Scan thread. One sample per input: its profile at the time since the
    // channel's open. Allocates nothing.
    SCADA_RT [[nodiscard]] driver::HalStatus read_inputs(
        const driver::CompiledChannel& channel, driver::HalChannelState& state,
        driver::SampleSink& out) const noexcept override;

    // Scan thread. Stores each write's level; REFUSED for a write that does
    // not name an output line of the channel. Allocates nothing.
    SCADA_RT [[nodiscard]] driver::HalStatus write_outputs(
        const driver::CompiledChannel& channel, driver::HalChannelState& state,
        std::span<const driver::HalWrite> writes,
        std::span<driver::HalWriteResult> results) const noexcept override;

    // As write_outputs, for the fail-safe writes (8.13, 13.4).
    SCADA_RT [[nodiscard]] driver::HalStatus set_safe_state(
        const driver::CompiledChannel& channel, driver::HalChannelState& state,
        std::span<const driver::HalWrite> writes,
        std::span<driver::HalWriteResult> results) const noexcept override;

private:
    const driver::Clock* clock_;
};

}  // namespace scada::io

#endif  // SCADA_IO_IO_HAL_H
