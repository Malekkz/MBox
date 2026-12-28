#ifndef SCADA_IO_SRC_GPIO_BACKEND_H
#define SCADA_IO_SRC_GPIO_BACKEND_H

// The `gpio` backend of the I/O HAL (driver interface contract 13;
// configuration schemas contract annex B; #107 slices 107-g, D-345, and
// 107-g3, D-411). Internal to libscada-io: `IoHal` calls it for a channel of
// `backend: gpio`. Only in a build with the GPIO character device's
// version 2 (`scada/io/gpio_kernel.h`).

#if SCADA_IO_GPIO_V2

#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/transport.h"
#include "scada/io/gpio_kernel.h"

#include <memory>
#include <span>
#include <string>

namespace scada::io::detail {

// The outcome of an open, and why it was not OK, for the record that
// `IoHal` writes once per change (D-345): the reason, short enough for one
// field of a record (96 bytes), and the points it concerns, if any.
struct GpioOpened {
    driver::HalStatus status = driver::HalStatus::FAILED;
    std::string reason;
    std::string points;
    // On OK, the lines debounced in the decode because the kernel refused
    // their debounce (DI 13.1, D-350), for the NOTICE record
    // `io-gpio-debounce-in-decode`; all empty when the kernel debounces
    // every line that asks for it. `decode_reason`: the kernel's errno, and
    // what the retry asked for; `decode_periods`: the durations, one value
    // when they are all the same, else each point's; `decode_below_scan`:
    // a duration is shorter than the channel's scan period.
    std::string decode_points;
    std::string decode_reason;
    std::string decode_periods;
    bool decode_below_scan = false;
};

// Main thread, outside the cycle (DI 13.5). Finds the chip by its label,
// checks that the kernel has what the backend needs, and requests the
// input lines of the channel's enabled devices (3.5): one request per at
// most 64 lines and 10 attribute sets, with `active_low`, `bias` and
// `debounce` in the request (D-345). A request whose debounce the kernel
// refuses (EINVAL, or ENXIO) is made once more with a debounce of 0 on
// those lines, which clears a debounce the kernel may have set on the
// controller before refusing; on EINVAL to that, once more with no debounce
// attribute. If the request is then granted, its debounced lines are
// debounced in the decode (D-350); if not, the open fails with that retry's
// own reason. Then the output lines, each in a request of its own (DI 13.5,
// D-411): at the level an open of `kind` gives it in the request itself, or
// for `hold` as it is, its level read and the line made an output at that
// level, which `gpio_found` then gives. An output whose `at_start` is
// NOT_REQUESTED is left out, its line not looked for. The lines whose level an
// open sets come last, so that a line refused moves none of them where it can
// be known before. On OK sets `state`; on FAILED or ABSENT every line it
// requested is released and `state` stays empty. FAILED for a channel that
// needs a helper thread (13.1), which this build has not. Allocates.
[[nodiscard]] GpioOpened gpio_open(
    const gpio::Kernel& kernel, const driver::CompiledChannel& channel,
    driver::OpenKind kind,
    std::unique_ptr<driver::HalChannelState>& state) noexcept;

// Main thread, after an OK `gpio_open`: by the point's index, the level read
// of each output line held as it was (DI 13.5, D-411), NOT_KNOWN for every
// other point; empty for a state of another backend. Valid with `state`.
[[nodiscard]] std::span<const driver::LineLevel> gpio_found(
    const driver::HalChannelState& state) noexcept;

// Main thread: releases the lines of a state `gpio_open` set.
void gpio_close(driver::HalChannelState& state) noexcept;

// Scan thread. One `get values` call per line request, then one sample per
// input line, by the point's index within the channel; a line debounced in
// the decode gives its debounced level (D-350), with one read of `clock`
// per call, and only on a channel that has such a line. FAILED, with no
// sample, if a call fails: the decode debounce then starts again as at the
// open. Allocates nothing.
SCADA_RT [[nodiscard]] driver::HalStatus gpio_read(
    driver::HalChannelState& state, const driver::Clock& clock,
    driver::SampleSink& out) noexcept;

// Scan thread, and the stop step. Both writes of the HAL: one `set values`
// call per write, in their order, each on the output's own line request.
// `results[i]` is REFUSED for a write that names no output line held. GONE
// when a call answers ENODEV: the writes before it keep their results, it
// and the rest are NOT_WRITTEN (DI 13.5, D-351). Any other error is its
// write's result alone, and the writes after it still go: REFUSED for one
// that says the line was not touched (EPERM, EINVAL, EBUSY), else UNKNOWN.
// FAILED if any write is UNKNOWN, else OK (D-411). An OK is the kernel's:
// see gpio::Kernel::set_values. Allocates nothing.
SCADA_RT [[nodiscard]] driver::HalStatus gpio_write(
    driver::HalChannelState& state, std::span<const driver::HalWrite> writes,
    std::span<driver::HalWriteResult> results) noexcept;

}  // namespace scada::io::detail

#endif  // SCADA_IO_GPIO_V2

#endif  // SCADA_IO_SRC_GPIO_BACKEND_H
