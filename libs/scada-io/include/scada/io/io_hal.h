#ifndef SCADA_IO_IO_HAL_H
#define SCADA_IO_IO_HAL_H

// The I/O HAL of `scada-io` (driver interface contract 13; #107, D-305):
// the one place of the code that knows a backend. `libscada-driver` sees
// only `driver::Hal`.
//
// `describe_channels` compiles the `io` keys of every backend
// (configuration schemas contract annex B, 0.26.1) and gives the codes of
// B.5: CW-660, CF-662, CF-663, CW-664, CF-665, CF-666, CF-667, CW-668, CF-669,
// CF-671 (in the check mode only), CF-672, and the framework's CF-641
// and CF-642 for a key's value and a missing key (DI 17.1). The calls of the
// cycle serve `backend: simulator` channels: from the shared state that
// `SCADA_IO_SIM_STATE` names (DI 14, D-307; `scada/io/sim_state.h`), or,
// without the variable, from the lines' private memory. A `gpio` channel's
// inputs are read through the GPIO character device (107-g), an `iio`
// channel's analog inputs through the system file system's IIO bus
// (107-h1, D-403); a channel whose backend is not in the build, or whose
// outputs no build serves yet, is compiled, checked and marked as not run
// (`CompiledChannel::not_run`, DI 11.3).

#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"
#include "scada/io/sim_state.h"

#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace scada::io {

namespace gpio {
class Kernel;
}  // namespace gpio
namespace iio {
class Sysfs;
}  // namespace iio
namespace detail {
struct GpioOpened;
}  // namespace detail

// The codes of configuration schemas contract B.5 (0.26.1) and the
// framework's second-line codes of DI 17.1 that the `io` compile gives.
inline constexpr std::uint16_t CF_VALUE = 641;
inline constexpr std::uint16_t CF_MISSING = 642;
inline constexpr std::uint16_t CW_EVERY_CYCLE = 660;
inline constexpr std::uint16_t CF_SHARED_LINE = 662;
inline constexpr std::uint16_t CF_UNTARGETED_OUTPUT = 663;
inline constexpr std::uint16_t CW_SIMULATED = 664;
// CS: a process needs more descriptors than its unit allows; given by the
// check mode against the limit this build installs (#107 107-e2b).
inline constexpr std::uint16_t CW_UNIT_LIMITS = 1015;
inline constexpr std::uint16_t CF_PROFILE = 665;
inline constexpr std::uint16_t CF_CHIP_NUMBER = 666;
inline constexpr std::uint16_t CF_NOT_READ_IN_TIME = 667;
inline constexpr std::uint16_t CW_MAY_NOT_BE_READ_IN_TIME = 668;
inline constexpr std::uint16_t CF_NAME_TOO_LONG = 669;
// CF-670 (D-405) is withdrawn: `filter` and `clamp` are applied (D-412),
// and the number is not used again.
// An output on an `iio` channel, on a `gpio` or simulator channel with
// `scan: helper`, or on a `gpio` channel where the build has no `gpio`
// backend, which this build does not serve: refused by the check mode only, so
// that such a tree is not committed; a run-time compile marks the channel not
// run (D-305, D-411).
inline constexpr std::uint16_t CF_OUTPUT_NOT_SERVED = 671;
// `invert: true` on a point of a scada-io channel, input or output: a
// line's inversion is `active_low`, which the kernel applies to reads,
// writes, `at_start` and the stop step alike; two inversions on one line
// could cancel each other unseen (#664, D-363 amended).
inline constexpr std::uint16_t CF_INVERT_ON_IO_LINE = 672;
// An output of a `gpio` channel with an explicit `scan: every_cycle`: off the
// platform bus a hung bus would stall the scan thread (D-411).
inline constexpr std::uint16_t CW_OUTPUT_MAY_STALL_SCAN = 673;

// The bytes of a GPIO chip label or line name field, the terminating NUL
// included: the kernel's GPIO_MAX_NAME_SIZE (<linux/gpio.h>), which the
// `gpio` backend checks at open (D-345). A name of this many bytes or more
// is refused at validation, CF-669 (B.1, B.2; D-387). A constant of its
// own, since the compile also builds where <linux/gpio.h> has no version 2.
inline constexpr std::size_t GPIO_NAME_BYTES = 32;

// The points of an `io` file with an output from which a generation change
// may not read the file within its 500 ms on a loaded unit, and the most it
// takes (driver interface contract 13.5; B.5, D-355): below a fifth of the
// bound on every machine measured, and where the slowest of them reaches the
// bound. Provisional until the target board is measured.
inline constexpr std::size_t POINTS_WARNED = 3'500;
inline constexpr std::size_t MAX_POINTS_WITH_OUTPUTS = 18'000;

// The call bounds of `IoHal::placement` (DI 13.5; D-359). A memory-mapped
// GPIO controller's ioctl takes microseconds; 10 ms leaves room for a
// preempted call. A simulator call waits at most the delay its tool set,
// `sim::MAX_DELAY_MS`, plus that same 10 ms. Both are under the cap.
inline constexpr std::int64_t GPIO_PLATFORM_CALL_BOUND_NS = 10'000'000;
inline constexpr std::int64_t SIM_CALL_BOUND_NS =
    static_cast<std::int64_t>(sim::MAX_DELAY_MS) * 1'000'000 +
    GPIO_PLATFORM_CALL_BOUND_NS;
static_assert(SIM_CALL_BOUND_NS <= driver::MAX_CALL_BOUND_NS);
// The call bound of a `gpio` chip off the platform bus (an I2C, SPI or USB
// expander, or one whose bus could not be read; DI 13.1, 13.5; D-407): the
// cap. User space cannot read what DI 13.5 derives a bus's bound from: an
// I2C adapter's timeout has no file of its own, and how many transfers one
// `get values` makes is the chip driver's; a table by bus would guess low
// and call a stall early (the systems reviewer's ruling). A smaller bound
// may replace it only once measured never to fall below what the kernel
// can take. A kernel call longer than this is called a stall early; its
// late result is still applied (D-359).
inline constexpr std::int64_t GPIO_OFF_PLATFORM_CALL_BOUND_NS =
    driver::MAX_CALL_BOUND_NS;
static_assert(GPIO_OFF_PLATFORM_CALL_BOUND_NS > 0 &&
              GPIO_OFF_PLATFORM_CALL_BOUND_NS <= driver::MAX_CALL_BOUND_NS);

// The call bound of an `iio` channel (DI 13.5; D-403, the SCADA reviewer's
// ruling on Q1 of the 107-h1 plan): one read of a `_raw` attribute waits for
// the converter's conversion, which a slow converter on I2C or SPI can take
// tens of milliseconds for. Fixed, with no key: a site whose converter is
// slower needs a per-channel key, which the configuration schemas contract
// will rule when one appears. Every `iio` channel is read on a helper.
inline constexpr std::int64_t IIO_CALL_BOUND_NS = 1'000'000'000;
static_assert(IIO_CALL_BOUND_NS <= driver::MAX_CALL_BOUND_NS);

class IoHal final : public driver::Hal {
public:
    // The environment variable that names the simulator's shared state.
    static constexpr const char* SIM_STATE_VARIABLE = "SCADA_IO_SIM_STATE";

    // `clock` gives the simulator's time (B.3) and the report's; `logger`,
    // if not null, gets the reason a simulator channel's open fails. Both
    // borrowed; they must outlive the HAL. `writer` is the process the
    // simulator's report names for each write attempt: `scada-io`, or its
    // stop step `scada-io-safe` (DI 13.4, 14). `gpio`, if not null, is the
    // kernel the `gpio` backend uses, borrowed (a test's); null is the
    // kernel itself. Ignored in a build without the backend. `iio`, if not
    // null, is the IIO bus the `iio` backend reads, borrowed (a test's);
    // null is the system file system's.
    explicit IoHal(const driver::Clock& clock, Logger* logger = nullptr,
                   sim::SimWriter writer = sim::SimWriter::IO,
                   const gpio::Kernel* gpio = nullptr,
                   const iio::Sysfs* iio = nullptr) noexcept;

    // The tag of the check mode's HAL.
    struct CheckMode {};
    static constexpr CheckMode CHECK{};

    // The HAL of `scada-io --check` (stage 7): as above with no logger, and
    // its `describe_channels` also refuses an output that this build does
    // not serve (CF-671): on a `gpio` or `iio` channel, or a simulator one
    // with `scan: helper`; a run-time compile only marks the channel not
    // run.
    IoHal(const driver::Clock& clock, CheckMode /*check*/) noexcept;

    // Main thread, loader thread or check mode. Compiles each channel's
    // and point's keys into their bindings, each output's `at_start` and
    // its list of one write of its target line; gives the codes above at
    // the place validation would (the device instance, with the template's
    // line in a note). RESOURCE_EXHAUSTED without memory; INVALID_ARGUMENT
    // when an error was given.
    [[nodiscard]] Status describe_channels(
        const driver::DriverConfig& config, driver::CompiledConfig& out,
        driver::ConfigErrors& errors) const noexcept override;

    // Main thread (driver::Hal::admit; #107 107-e2b). `next` is admitted when
    // the most descriptors the process holds while serving it, having
    // served `running` (estimate_files), fit RLIMIT_NOFILE's soft limit,
    // which `raise_files_limit` raised to the hard one before the first
    // call. Otherwise RESOURCE_EXHAUSTED, "io-files-short: ...", the reason
    // a refusal names, after the ERROR `io-files-short` with ESTIMATE and
    // LIMIT (DI 11.3). Without
    // memory for the estimate: admitted, with a WARNING, since memory is no
    // limit that a refusal would keep.
    [[nodiscard]] Status admit(
        const driver::CompiledConfig* running,
        const driver::CompiledConfig& next) const noexcept override;

    // For tests only (D-415): the limit `admit` compares with, in place of
    // RLIMIT_NOFILE. No production code calls it: the source check
    // `scada-io-test-only-seam` fails if a source outside a `tests/`
    // directory names it on any line but this declaration.
    void limit_files_for_test(std::uint64_t limit) noexcept {
        files_limit_ = limit;
    }

    // Main thread, outside the cycle. A simulator channel's lines at their
    // `at_start` level: `safe` at the output's safe state (in the shared
    // state, a write reported as SAFE), `hold` at the level last written
    // (in private memory, none at first: 0).
    //
    // With `SCADA_IO_SIM_STATE` set, the first open maps the state and
    // takes its lock (DI 14), which the HAL then holds until it is
    // destroyed; the channel is found by its name and each point's line by
    // its key (`line`'s offset or name, or the analog `channel`). FAILED,
    // with a record, if the state cannot be opened or locked, or names no
    // such channel or line; FAILED or ABSENT as the tool set the channel's
    // next opens. FAILED, with each refused attempt reported and no level
    // stored, if the tool set an output's line to refuse and the open of
    // `kind` requests the output at its safe level (driver::opens_at_safe:
    // `at_start: safe` at START, a safe value at REOPEN; D-351): the safe
    // level is part of the open (DI 13.5),
    // so the open did not happen. FAILED as well if the tool sets the line
    // to refuse while the open places the levels: each placement's own
    // result counts, no line is placed after a refused one, and a line
    // placed before it keeps its safe level (a real line request is one
    // call; the simulator places line by line). FAILED for a channel of another
    // backend (it is not run).
    //
    // A `gpio` channel (D-345, D-411): the chip found by its label and its
    // lines requested, those of disabled devices left out (3.5); each
    // output line in a request of its own, at its level by `kind` in the
    // request itself, or for `hold` kept at the level read. FAILED or ABSENT as
    // `gpio_backend.h` says, with one WARNING record of the reason ("gpio
    // channel not opened", CHANNEL and REASON) each time the reason changes,
    // not at every retry.
    //
    // An `iio` channel (analog inputs, D-403): the device found by its name
    // and each point's `<channel>_raw` attribute opened, those of disabled
    // devices left out (3.5). FAILED or ABSENT as `iio_backend.h` says, with
    // one WARNING record of the reason ("iio channel not opened", CHANNEL,
    // REASON and, when it concerns one, POINTS) each time the reason
    // changes, not at every retry.
    [[nodiscard]] driver::HalStatus open_channel(
        const driver::CompiledChannel& channel, driver::OpenKind kind,
        std::unique_ptr<driver::HalChannelState>& state)
        const noexcept override;

    // Main thread: releases the lines (frees the state's private memory
    // with it).
    void close_channel(const driver::CompiledChannel& channel,
                       driver::HalChannelState& state) const noexcept override;

    // Main thread, after an OK open (DI 13.1, 13.5; D-359). A `gpio`
    // channel: on the scan thread, as only a chip on the platform bus opens
    // in this build, bounded by GPIO_PLATFORM_CALL_BOUND_NS. A simulator
    // channel: on a helper for `scan: helper`, else on the scan thread,
    // bounded by SIM_CALL_BOUND_NS. An `iio` channel: on a helper, reason
    // IIO, bounded by IIO_CALL_BOUND_NS. No system call, no allocation.
    [[nodiscard]] driver::HalPlacement placement(
        const driver::CompiledChannel& channel,
        const driver::HalChannelState& state) const noexcept override;

    // Main thread, after an OK open or reconfigure (DI 13.5; D-411). A `gpio`
    // channel: the level read of each line requested for `hold`. A simulator
    // channel: the line's level in the shared state, or low in the process's
    // own memory, which starts so. An `iio` channel has no output:
    // NOT_KNOWN. No system call, no allocation.
    void found_levels(const driver::CompiledChannel& channel,
                      const driver::HalChannelState& state,
                      std::span<driver::LineLevel> out) const noexcept override;

    // Every backend's lines compared by their bindings (DI 13.5's
    // hand-over; D-404): `detail::classify_lines`.
    void classify_change(
        const driver::CompiledChannel& old, const driver::CompiledChannel& next,
        std::span<driver::LineChange> out) const noexcept override;

    // The two halves of a hand-over (DI 13.5; D-404). A simulator
    // channel: the first builds its lines' levels, shared-state lines and
    // debounce for `next` through the correspondence, aside in `state`: a
    // SAME or RECONFIGURE line keeps its level; a SAME input its debounce, a
    // RECONFIGURE one its state with the new duration. It releases nothing,
    // as a simulated line has no holder. FAILED, `state` unchanged: without
    // memory, for a line the shared state does not have, or for `changes`
    // not sized to `next`. The second places each REPLACE output by its
    // `at_start`, as a START open does (with the shared state, reported),
    // and takes the new lines. FAILED: without the first, a second time, or
    // when the shared state refuses a placement.
    //
    // A `gpio` channel (107-g3; `gpio_release` and `gpio_reconfigure` of
    // `gpio_backend.h`): the first finds the new channel's lines and builds
    // its requests, then closes the requests not kept; the second makes
    // them. FAILED with one WARNING record of the reason ("gpio channel not
    // handed over", CHANNEL, REASON and, when it concerns some, POINTS).
    //
    // Any other backend, or two backends: both FAILED (`reconfigures`).
    [[nodiscard]] driver::HalStatus release_lines(
        const driver::CompiledChannel& old, const driver::CompiledChannel& next,
        std::span<const driver::LineChange> changes,
        driver::HalChannelState& state) const noexcept override;
    [[nodiscard]] driver::HalStatus reconfigure_channel(
        const driver::CompiledChannel& old, const driver::CompiledChannel& next,
        std::span<const driver::LineChange> changes,
        driver::HalChannelState& state) const noexcept override;
    // True for two simulator channels and for two `gpio` channels; `iio`
    // does not reconfigure yet.
    [[nodiscard]] bool reconfigures(
        const driver::CompiledChannel& old,
        const driver::CompiledChannel& next) const noexcept override;

    // Scan thread. A `gpio` channel: one `get values` call per line
    // request, one sample per input line, a line whose debounce the kernel
    // refused debounced in the decode (D-350); FAILED, with no sample, if a
    // call fails.
    //
    // An `iio` channel: one read per point, as `iio_backend.h` says: GONE on
    // ENODEV, FAILED on another error, both with no sample; DEVICE_INVALID
    // for a value that is not one.
    //
    // A simulator channel: one sample per input: the value the tool set,
    // else its profile at the time since the channel's open; a digital
    // input with `debounce` gives its level debounced in the decode, as a
    // `gpio` line the kernel cannot debounce does (D-350). With the shared
    // state, FAILED if the tool made every call fail, and first the delay the
    // tool set, waited by reading the clock. Allocates nothing.
    SCADA_RT [[nodiscard]] driver::HalStatus read_inputs(
        const driver::CompiledChannel& channel, driver::HalChannelState& state,
        driver::SampleSink& out) const noexcept override;

    // Scan thread. A `gpio` channel: one `set values` call per write; GONE
    // when the chip was unplugged; another error is that write's result
    // alone, and FAILED if a line's level is then not known
    // (`gpio_backend.h`). An `iio` channel has no output: FAILED.
    //
    // A simulator channel: stores each write's level and, with the shared
    // state, reports it; REFUSED for a write that does not name an output line
    // of the channel, and REFUSED, reported as refused, for one whose line the
    // tool set to refuse. Failures and delays
    // as `read_inputs`. Allocates nothing.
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
    // The shared state, opened and locked at the first open that needs it;
    // empty without the variable or until then. Main thread only.
    [[nodiscard]] driver::HalStatus open_shared(
        const driver::CompiledChannel& channel, driver::OpenKind kind,
        std::unique_ptr<driver::HalChannelState>& state,
        const std::string& path) const noexcept;
    void refuse(const driver::CompiledChannel& channel,
                std::string_view why) const noexcept;
    [[nodiscard]] driver::HalStatus open_gpio(
        const driver::CompiledChannel& channel, driver::OpenKind kind,
        std::unique_ptr<driver::HalChannelState>& state) const noexcept;
    [[nodiscard]] driver::HalStatus open_iio(
        const driver::CompiledChannel& channel,
        std::unique_ptr<driver::HalChannelState>& state) const noexcept;
    // The WARNING of a failed open of a `gpio` or `iio` channel, once per
    // change of its reason and points; forgets the channel's last reason on
    // OK. May throw std::bad_alloc.
    void note_open(const driver::CompiledChannel& channel,
                   driver::HalStatus status, std::string_view backend,
                   const std::string& reason, const std::string& points) const;
    // Whether `now` is another reason than that of the channel's last refused
    // open or hand-over, and keeps it. May throw std::bad_alloc.
    [[nodiscard]] bool new_reason(const driver::CompiledChannel& channel,
                                  std::string now) const;
    // A `gpio` channel refused because of its outputs: the ERROR
    // `io-outputs-not-served`, once per change of the reason, whether the
    // open or a hand-over's first half met it (D-411). May throw
    // std::bad_alloc.
    void note_unserved(const driver::CompiledChannel& channel,
                       const detail::GpioOpened& refused) const;
    // After a `gpio` open that succeeded: the NOTICE of its lines debounced
    // in the decode, once per change (D-350). May throw std::bad_alloc.
    void note_decode(const driver::CompiledChannel& channel,
                     const detail::GpioOpened& opened) const;
    // A half of a `gpio` hand-over's status, OK or FAILED, with its records:
    // the WARNING of a failure, or the NOTICE of note_decode for the
    // requests made again.
    [[nodiscard]] driver::HalStatus note_hand_over(
        const driver::CompiledChannel& next,
        const detail::GpioOpened& outcome) const noexcept;

    const driver::Clock* clock_;
    Logger* logger_;
    sim::SimWriter writer_;
    mutable std::shared_ptr<sim::SimState> shared_;
    const gpio::Kernel* gpio_;
    const iio::Sysfs* iio_;
    // The check mode's: the compile is stage 7's (CF-671).
    bool checking_ = false;
    // A test's descriptor limit for `admit`; 0: RLIMIT_NOFILE's.
    std::uint64_t files_limit_ = 0;
    // The reason of each `gpio` or `iio` channel's last failed open, by
    // channel (names are unique): its record is written once per change.
    // Main thread only.
    mutable std::map<std::string, std::string> open_reasons_;
    // The reason and points of each `gpio` channel's debounce in the decode
    // at its last open, by channel: its NOTICE is written once per change,
    // not at every reopen (D-350). Main thread only.
    mutable std::map<std::string, std::string> gpio_decodes_;
};

}  // namespace scada::io

#endif  // SCADA_IO_IO_HAL_H
