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
#include "scada/io/binding.h"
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
    // Set when the channel is refused because it serves outputs and needs a
    // helper thread, which serves none (DI 13.1, D-411): its first output,
    // for the ERROR record `io-outputs-not-served`.
    std::string unserved_output;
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
// requested is released and `state` stays empty. FAILED, with `unserved_output`
// set, for a channel that serves outputs (`driver::serves_outputs`) and needs a
// helper thread (13.1, D-411): its outputs need the scan thread. Any other
// channel opens wherever it runs; the chip's bus is looked up for every
// `scan`, and the placement kept with the state for `gpio_placement`
// (D-407). Allocates.
[[nodiscard]] GpioOpened gpio_open(
    const gpio::Kernel& kernel, const driver::CompiledChannel& channel,
    driver::OpenKind kind,
    std::unique_ptr<driver::HalChannelState>& state) noexcept;

// Where a `gpio` channel's calls run and how long one may take (DI 13.1,
// 13.5; D-407): the thread from `scan` (`every_cycle` the scan thread,
// `helper` a helper, `auto` a helper unless the chip is on the platform
// bus), the call bound from the chip's bus (10 ms on the platform bus,
// GPIO_OFF_PLATFORM_CALL_BOUND_NS on any other) whichever thread runs the
// calls, and that bus for the record. A chip whose bus is UNKNOWN counts
// as off the platform. Pure.
[[nodiscard]] driver::HalPlacement gpio_placement_of(Scan scan,
                                                     gpio::Bus chip) noexcept;

// Main thread, after an OK `gpio_open`: the placement its open found, from
// the state, with no system call and no allocation (13.5). Fixed until the
// channel is opened again. A state `gpio_open` did not set answers as a
// chip off the platform under `auto`.
[[nodiscard]] driver::HalPlacement gpio_placement(
    const driver::HalChannelState& state) noexcept;

// Main thread, after an OK `gpio_open`: by the point's index, the level read
// of each output line held as it was (DI 13.5, D-411), NOT_KNOWN for every
// other point; empty for a state of another backend. Valid with `state`.
[[nodiscard]] std::span<const driver::LineLevel> gpio_found(
    const driver::HalChannelState& state) noexcept;

// Main thread, after the joins: the first half of a hand-over (DI 13.5,
// D-404) of a state of `gpio_open` to `next`, `changes` as classify_change
// gave them. Finds the chip and every line of `next` and builds its
// requests; then releases each output line that is REPLACE or gone, and
// each input request but those whose lines are all SAME and are one request
// of `next` too, which keep their kernel's debounce. The state is changed in
// place, and refers to neither configuration. Not OK, with nothing released:
// what `gpio_open` refuses before its requests; an output that is
// RECONFIGURE and whose level is not known, its last write's result being
// UNKNOWN; `changes` that do not fit; a second call before gpio_reconfigure.
[[nodiscard]] GpioOpened gpio_release(
    const driver::CompiledChannel& next,
    std::span<const driver::LineChange> changes,
    driver::HalChannelState& state) noexcept;

// Main thread, once after an OK `gpio_release`: the second half. Each
// RECONFIGURE output configured in its request at the level it was written
// last; then the output lines released or new, as `gpio_open` requests them
// at a START; the input requests last, as there, debounces refused included:
// a line then debounced in the decode goes on from what the decode knew of
// it. On OK the state is `next`'s, and `gpio_found` has the lines requested
// here for `hold`. Not OK: the state is good for `gpio_close` only, which
// releases every line it holds.
[[nodiscard]] GpioOpened gpio_reconfigure(
    driver::HalChannelState& state) noexcept;

// Main thread: releases the lines of a state `gpio_open` set.
void gpio_close(driver::HalChannelState& state) noexcept;

// The descriptors an open of `channel` holds at once, from its bindings
// alone (no chip is opened; #107 107-e2b): one for each input line request
// `gpio_open` would make (the same packing: at most 64 lines and 10
// attributes each, D-345), one for each output line it would request
// (never shared, D-411), and the chip's, held while the open or a
// hand-over runs. A channel `gpio_open` would not open has none.
struct GpioDescriptors {
    std::size_t input_requests = 0;
    std::size_t output_lines = 0;
    std::size_t chip = 0;
};
[[nodiscard]] GpioDescriptors gpio_descriptors(
    const driver::CompiledChannel& channel);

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
