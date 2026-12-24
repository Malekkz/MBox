#ifndef SCADA_IO_SRC_GPIO_BACKEND_H
#define SCADA_IO_SRC_GPIO_BACKEND_H

// The `gpio` backend of the I/O HAL, inputs only (driver interface
// contract 13; configuration schemas contract annex B; #107 slice 107-g,
// D-345). Internal to libscada-io: `IoHal` calls it for a channel of
// `backend: gpio`. Only in a build with the GPIO character device's
// version 2 (`scada/io/gpio_kernel.h`).

#if SCADA_IO_GPIO_V2

#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/io/gpio_kernel.h"

#include <memory>
#include <string>

namespace scada::io::detail {

// The outcome of an open, and why it was not OK, for the record that
// `IoHal` writes once per change (D-345): the reason, short enough for one
// field of a record (96 bytes), and the points it concerns, if any.
struct GpioOpened {
    driver::HalStatus status = driver::HalStatus::FAILED;
    std::string reason;
    std::string points;
};

// Main thread, outside the cycle (DI 13.5). Finds the chip by its label,
// checks that the kernel has what the backend needs, and requests the
// input lines of the channel's enabled devices (3.5): one request per at
// most 64 lines and 10 attribute sets, with `active_low`, `bias` and
// `debounce` in the request (D-345). On OK sets `state`; on FAILED or
// ABSENT every line it requested is released and `state` stays empty.
// FAILED for a channel that needs a helper thread (13.1), which this build
// has not. Allocates.
[[nodiscard]] GpioOpened gpio_open(
    const gpio::Kernel& kernel, const driver::CompiledChannel& channel,
    std::unique_ptr<driver::HalChannelState>& state) noexcept;

// Main thread: releases the lines of a state `gpio_open` set.
void gpio_close(driver::HalChannelState& state) noexcept;

// Scan thread. One `get values` call per line request, then one sample per
// input line, by the point's index within the channel. FAILED, with no
// sample, if a call fails. Allocates nothing.
SCADA_RT [[nodiscard]] driver::HalStatus gpio_read(
    driver::HalChannelState& state, driver::SampleSink& out) noexcept;

}  // namespace scada::io::detail

#endif  // SCADA_IO_GPIO_V2

#endif  // SCADA_IO_SRC_GPIO_BACKEND_H
