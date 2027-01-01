#ifndef SCADA_DRIVER_HAL_H
#define SCADA_DRIVER_HAL_H

// The HAL interface of `libscada-driver` (driver interface contract 13.5,
// D-251): the hardware side of local I/O, as a frame protocol (2.2) is the
// device side of a protocol driver. A backend (simulator, GPIO, IIO; #107)
// implements it. Every function is noexcept and const: the object holds no
// mutable state, and a channel's open lines are its HalChannelState. No
// exception crosses the interface (2.2).

#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>

namespace scada::driver {

// The outcome of a HAL call for one channel.
enum class HalStatus : std::uint8_t {
    OK = 1,  // every line was read or written
    FAILED,  // the channel is not usable now: EBUSY, EIO and every other
             // error; retried at the channel's back-off
    ABSENT,  // a chip, line or IIO channel named is not on the unit (CS
             // B.1): ENOENT or ENODEV; from open_channel only; retried by
             // the main thread at the channel's maximum back-off, outside
             // the cycle, so a device plugged back in is found again; logged
             // once per change between ABSENT and present, not per retry
    GONE,    // the channel's open state no longer exists: its device went
             // away after the open (ENODEV on a line request whose chip was
             // unplugged); from read_inputs, write_outputs or
             // set_safe_state, never from open_channel (13.5). The
             // framework ends the channel at once, with no further call on
             // the state, and opens it again as ABSENT (D-346, D-351). A
             // write call that answers GONE still sets each result: OK for
             // the writes of the line requests that went before the
             // failing one, NOT_WRITTEN for the rest. One that answers
             // FAILED sets each too (D-411).
    REFUSED  // the configuration asks of this unit what its backend cannot
             // serve (a helper thread for outputs, a kernel without the GPIO
             // character device, ...), so no retry can help until the
             // configuration or the unit changes (13.5; #675). From
             // open_channel and release_lines only; no line was requested
             // or released. The run-time open retries it at the maximum
             // back-off, as ABSENT; the stop step never retries it. A cycle
             // call that answers it is taken as FAILED (cycle_status).
};
// The values are those of sys.dev.<device>.last_status (11.1): appended only.
static_assert(static_cast<int>(HalStatus::OK) == 1);
static_assert(static_cast<int>(HalStatus::FAILED) == 2);
static_assert(static_cast<int>(HalStatus::ABSENT) == 3);
static_assert(static_cast<int>(HalStatus::GONE) == 4);
static_assert(static_cast<int>(HalStatus::REFUSED) ==
              static_cast<int>(HalStatus::GONE) + 1);  // 5

// The status the framework takes from a cycle call (read_inputs,
// write_outputs, set_safe_state): REFUSED is an answer of the open only
// (13.5), so a backend that gives it from a cycle call is taken as FAILED.
[[nodiscard]] constexpr HalStatus cycle_status(HalStatus status) noexcept {
    return status == HalStatus::REFUSED ? HalStatus::FAILED : status;
}

// One write of an output line: the raw value, after the conversion of 8.4.
struct HalWrite {
    // The output's target point by its index within the channel: the
    // channel's devices in order, then each device's points. Its binding
    // (ProtocolData) names the line, which no other point has (CF-662).
    std::uint32_t point = 0;
    RawValue value{};
};

// The result of one HalWrite, in the same order (13.5: how each maps to an
// order's result and to a fail-safe state).
enum class HalWriteResult : std::uint8_t {
    OK = 1,       // the line holds the value
    REFUSED,      // the backend or the line refused it; the line is as before
    NOT_WRITTEN,  // nothing was written (the channel was not usable)
    UNKNOWN       // the call failed part way; the line's level is not known
};

// Why a channel's calls run where they do (13.1; 0.38), for the record of
// its placement (11.3, `io-channel-placement`).
enum class PlacementReason : std::uint8_t {
    SCAN_EXPLICIT = 1,  // `scan: every_cycle`: the scan thread
    HELPER_EXPLICIT,    // `scan: helper`: a helper
    IIO,                // every `iio` channel: a helper (phase 2)
    AUTO_PLATFORM,      // `scan: auto`, the chip and every ancestor on the
                        // platform bus (memory-mapped): the scan thread
    AUTO_OFF_PLATFORM   // `scan: auto`, an ancestor on another bus: a helper
};

// The bus a channel's device sits on, as its open found it (11.3,
// `io-channel-placement` BUS; DI 0.68, D-407): what the call bound was
// derived from. NONE: no device of a bus (the simulator, a test HAL).
// For a GPIO chip, the first device above it whose bus is not `platform`:
// I2C, SPI, USB or OTHER; PLATFORM when every one is; UNKNOWN when it could
// not be read.
enum class PlacementBus : std::uint8_t {
    NONE = 1,
    PLATFORM,
    I2C,
    SPI,
    USB,
    OTHER,
    UNKNOWN
};

// Where a channel's calls run, and how long one may take (13.1; 0.38).
struct HalPlacement {
    // True: read_inputs, write_outputs and set_safe_state of the channel
    // run on a helper thread (`scan: helper`, every `iio` channel, an
    // `auto` GPIO chip with an ancestor off the platform bus); false: on
    // the scan thread.
    bool helper = false;
    // The longest one of those calls may take on the channel, derived by
    // the backend from what the open found: for a bus, the messages per
    // call times the bus's own timeout per message times its tries; for
    // SPI, the kernel's own wait for each transfer (about twice the
    // transfer's time at its speed, plus 200 ms), summed over the call's
    // transfers, so that the stall rule never fires before the kernel
    // gives up. Where the open cannot read these (a GPIO expander: an I2C
    // adapter's timeout has no file, and the transfers per call are the
    // chip driver's), the cap: a backend reports a smaller bound only if
    // it never falls below what the kernel can take (DI 0.68, D-407).
    // Greater than 0 and at most MAX_CALL_BOUND_NS. The stall bound and
    // the join bound of 13.1 are this plus 1 s.
    std::int64_t call_bound_ns = 0;
    // Why: it agrees with `helper` (SCAN_EXPLICIT and AUTO_PLATFORM with
    // false, the others with true).
    PlacementReason reason = PlacementReason::SCAN_EXPLICIT;
    // The bus the open found (DI 0.68), for the record.
    PlacementBus bus = PlacementBus::NONE;
};

// The cap on a call bound (0.38): 5 s. A channel whose derived bound is
// above it fails its open: the framework closes the state and treats the
// open as FAILED, with a reason naming the bound and the cap. So the stop
// budget is fixed (13.4).
inline constexpr std::int64_t MAX_CALL_BOUND_NS = 5'000'000'000;

// Why a channel is opened (13.5; #525, D-351). START: the first open, and
// every open of the stop step; each output is requested by its `at_start`.
// REOPEN: an open after the channel's device went away (GONE), until one
// succeeds; each output with a safe value is requested at it, whatever
// its `at_start`, and every other output as it is (hold), since the device
// that came back may be a new or a reset one (the committee's rule 2).
enum class OpenKind : std::uint8_t { START = 1, REOPEN };

// Whether an open of `kind` requests `output` at its safe value: at START
// its `at_start` is `safe`; at REOPEN it has a safe value. An output the
// backend holds (`held`, W1) is never requested at a level. The one rule
// for every backend and for the framework, which takes the open's safe
// level as the output's fail-safe write (D-351).
[[nodiscard]] inline bool opens_at_safe(const CompiledOutput& output,
                                        OpenKind kind) noexcept {
    if (!output.held.empty() || !output.fail_safe.safe.has_value() ||
        output.fail_safe.at_start == AtStart::NOT_REQUESTED) {
        return false;
    }
    return kind == OpenKind::REOPEN ||
           output.fail_safe.at_start == AtStart::SAFE;
}

// Whether an open requests `output`'s line at all: not when its `at_start`
// is NOT_REQUESTED (13.4; D-411). The backend then leaves the line out as it
// leaves out a disabled device's: not looked for, not requested, not
// written; a write that names it is REFUSED.
[[nodiscard]] inline bool requests_line(const CompiledOutput& output) noexcept {
    return output.fail_safe.at_start != AtStart::NOT_REQUESTED;
}
// The same by the line: whether point `point` of `device` is the target of
// an output whose line an open does not request.
[[nodiscard]] inline bool leaves_line_out(const CompiledDevice& device,
                                          std::uint32_t point) noexcept {
    return std::ranges::any_of(
        device.outputs, [point](const CompiledOutput& output) {
            return output.point == point && !requests_line(output);
        });
}

// The level found on an output's line (`found_levels`), as a HalWrite's: HIGH
// is what a write of 1 sets, after the line's `active_low`.
enum class LineLevel : std::uint8_t { NOT_KNOWN = 0, LOW, HIGH };

// What a line of a channel's new configuration keeps of the old one, at a
// hand-over (13.5; 0.55, D-404). SAME: the same physical line, every
// setting the same. RECONFIGURE: the same physical line and electrical
// meaning (chip or device, line, `active_low`, a feedback input's `bias`),
// other settings. REPLACE: anything else; `old_point` then names the old
// point on the same physical line, if there is one, whose output ends.
enum class LineChangeKind : std::uint8_t { SAME = 1, RECONFIGURE, REPLACE };
struct LineChange {
    // `old_point` when no old point is on the same physical line.
    static constexpr std::uint32_t NO_POINT = UINT32_MAX;
    LineChangeKind kind = LineChangeKind::REPLACE;
    // The index within the old channel of the point on the same physical
    // line, as HalWrite's `point`; NO_POINT for a new line.
    std::uint32_t old_point = NO_POINT;
};

// A channel's open lines: the backend's state, a class derived from this.
// Created by open_channel on the main thread and owned by the framework,
// which destroys it after close_channel. The cycle calls no read_inputs,
// write_outputs or set_safe_state for a channel until its open has
// succeeded: the main thread hands the state to the scan thread or the
// channel's helper with one release store that the cycle reads with
// acquire, and takes no lock the cycle takes (13.5), so no two threads
// ever touch it.
class HalChannelState {
public:
    HalChannelState() = default;
    virtual ~HalChannelState() = default;
    HalChannelState(const HalChannelState&) = delete;
    HalChannelState& operator=(const HalChannelState&) = delete;
    HalChannelState(HalChannelState&&) = delete;
    HalChannelState& operator=(HalChannelState&&) = delete;
};

class Hal {
public:
    Hal() = default;
    virtual ~Hal() = default;
    Hal(const Hal&) = delete;
    Hal& operator=(const Hal&) = delete;
    Hal(Hal&&) = delete;
    Hal& operator=(Hal&&) = delete;

    // Main thread, the loader thread, or the check mode (10, 17 B-12).
    // Allocates; never opens a device (CS B.1). Validates every binding of
    // CS annex B and compiles it into `out`, built aside, as
    // FrameProtocol::configure does (2.2): each point's line binding in its
    // ProtocolData, each output's `at_start` in CompiledOutput::fail_safe,
    // and each output's lists as one write of its target line (the order's
    // value, high for `on`, low for `off`; 8.5). Errors go to `errors`
    // (CW-660, CF-662). An allocation failure is RESOURCE_EXHAUSTED, never
    // thrown. The framework then refuses an output left without `at_start`
    // at its place (CF-642).
    [[nodiscard]] virtual Status describe_channels(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept = 0;

    // Main thread, outside the cycle. Finds each device by its stable
    // identity (a GPIO chip's label, an IIO device's name), never by its
    // number, so a device plugged back in under another number is found
    // again (13.5). Requests the lines of `channel`, inputs as inputs and
    // each output by `kind`: at its safe value where opens_at_safe says so;
    // at START, an output whose `at_start` is LEVEL at `start_level` (the
    // open after a generation change, D-355); else as it is (hold). A
    // REOPEN never uses LEVEL: the device that came back replays nothing
    // (D-351). An output is requested at its level in the line request
    // itself (the level read for hold, the safe value, `start_level`), so
    // the line never takes another level on the way. Allocates. Strong
    // guarantee: on FAILED or ABSENT every line it requested is released,
    // `state` stays empty, and no close_channel follows.
    // Main thread, where a loaded version is first handled: at the start, at
    // a generation change (before D-404's step 0) and at a live reload,
    // before any plan, build, end, pause or hand-over. `running` is the
    // configuration served, null for the process's first one; `next` the one
    // loaded. Not OK refuses `next` for a limit of the process: the first
    // version ends the run (RunEnd::LIMIT_SHORT, EXIT_LIMIT); a later one is
    // refused as a reload or a generation change is, and the process keeps
    // running (DI 0.75). The HAL keeps no copy of either. The default admits
    // every configuration.
    [[nodiscard]] virtual Status admit(
        const CompiledConfig* running,
        const CompiledConfig& next) const noexcept {
        (void)running;
        (void)next;
        return {};
    }

    [[nodiscard]] virtual HalStatus open_channel(
        const CompiledChannel& channel, OpenKind kind,
        std::unique_ptr<HalChannelState>& state) const noexcept = 0;

    // Main thread, outside the cycle, on a state open_channel set: after
    // `set_safe_state` at an orderly stop, and at a reload or detach that
    // ends the channel (13.4). Releases the lines; the framework then
    // destroys `state`.
    virtual void close_channel(const CompiledChannel& channel,
                               HalChannelState& state) const noexcept = 0;

    // Main thread, after open_channel, or reconfigure_channel, answered OK
    // on `state`, before the state is handed over (13.1; 0.38). Makes no
    // system call and allocates nothing: what the answer needs (the chip's
    // bus, the bus's timeout) is found by open_channel, or by
    // release_lines for `next`, and kept in `state`. The answer is the same
    // for the same state until the channel is opened again or handed over;
    // after an OK reconfigure_channel it is `next`'s, whose `scan` or chip
    // may differ (DI 0.68; D-407).
    [[nodiscard]] virtual HalPlacement placement(
        const CompiledChannel& channel,
        const HalChannelState& state) const noexcept = 0;

    // Main thread, as `placement`: after an OK open_channel, or an OK
    // reconfigure_channel, on `state`, before the state is handed over
    // (13.5; D-411). `out[i]`, for the point `i` of `channel`, gets the level
    // that call found on an output line it requested as it was (hold), and
    // keeps it at; NOT_KNOWN for any other point, and where the backend
    // could not read it. The caller sizes `out` to the channel's points.
    // Makes no system call and allocates nothing: what it gives was read by
    // the call and kept in `state`.
    virtual void found_levels(const CompiledChannel& channel,
                              const HalChannelState& state,
                              std::span<LineLevel> out) const noexcept = 0;

    // Loader or main thread (13.5's hand-over; 0.55, D-404). What each line
    // of `next` keeps of `old`, the same channel in two configurations:
    // `out[i]` for the point `i` of `next`, by its index within the channel.
    // The caller sizes `out` to `next`'s points. The backend compares its
    // own bindings, so the framework needs no canonical form of a line's
    // identity (F3). Makes no system call and allocates nothing.
    virtual void classify_change(const CompiledChannel& old,
                                 const CompiledChannel& next,
                                 std::span<LineChange> out) const noexcept = 0;

    // Main thread, outside the cycle, once the scan thread and the
    // channel's helper are joined: the first half of a hand-over (13.5;
    // D-404). Makes ready in `state` all that reconfigure_channel needs,
    // `changes` being as classify_change gave them for `old` and `next`;
    // then releases every line of `state`, opened for `old`, that `next`
    // does not keep in place. Requests and writes no line, and touches none
    // that is SAME or RECONFIGURE (but for inputs that share a line request,
    // 13.5). What is made ready is `state`'s own: no pointer into `old`,
    // `next` or `changes` stays. OK: reconfigure_channel with the same
    // arguments may follow, once; or close_channel. FAILED: no line was
    // released, and only close_channel may follow.
    [[nodiscard]] virtual HalStatus release_lines(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& state) const noexcept = 0;

    // Main thread, as release_lines: the second half (0.55, D-404), after
    // release_lines answered OK on every channel that is handed over.
    // RECONFIGURE lines are reconfigured in their line request at the level
    // they hold, never released; then the lines that release_lines released
    // or `next` adds are requested, an output by its `at_start` as a START
    // open requests it. Without an OK release_lines on this `state` since
    // its open, or a second time after one: FAILED. OK: `state` serves
    // `next` only, and `old` may be destroyed. FAILED: `state` is valid only
    // for close_channel, which releases every line it still holds, kept or
    // requested here, and the levels of its output lines are not known.
    [[nodiscard]] virtual HalStatus reconfigure_channel(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& state) const noexcept = 0;
    // Any thread (0.59, D-404; the pair since 0.63). Whether a state of `old`
    // can be reconfigured to `next` at all: one backend, which reconfigures,
    // serves both. False: a hand-over never calls `release_lines` or
    // `reconfigure_channel` for them; the channel is closed and opened again
    // as a REOPEN, the expected path of a channel whose backend changed under
    // the same name and of a backend that does not reconfigure yet (`iio`),
    // not a defect. Makes no system call.
    [[nodiscard]] virtual bool reconfigures(
        const CompiledChannel& old,
        const CompiledChannel& next) const noexcept = 0;

    // Scan thread, or the channel's helper (13.1). Reads every input point
    // of `channel` once, one sample each, into `out`; a sample's `point`
    // is the point's index within the channel, as HalWrite's. Allocates
    // nothing.
    // Bounded: on the scan thread a memory-mapped controller's call,
    // microseconds (13.3). FAILED: no sample. GONE: no sample, and the
    // state is not usable again: the framework ends the channel (13.5).
    SCADA_RT [[nodiscard]] virtual HalStatus read_inputs(
        const CompiledChannel& channel, HalChannelState& state,
        SampleSink& out) const noexcept = 0;

    // Scan thread or helper. Writes `writes` (at most one per line, as the
    // framework gives them) in one call where the backend can, and sets
    // `results[i]` for `writes[i]`; `results.size() == writes.size()`.
    // Allocates nothing; bounded as read_inputs. GONE as read_inputs': the
    // framework ends the channel (13.5); the results are still set, OK for
    // each write of a line request that went before the failing one,
    // NOT_WRITTEN for the rest (D-351). FAILED: the results are set too, as
    // each line has it (D-411); a write whose result the backend does not
    // set is NOT_WRITTEN, which the framework sets before the call.
    SCADA_RT [[nodiscard]] virtual HalStatus write_outputs(
        const CompiledChannel& channel, HalChannelState& state,
        std::span<const HalWrite> writes,
        std::span<HalWriteResult> results) const noexcept = 0;

    // As write_outputs, for the fail-safe writes of 8.13, on the scan
    // thread or helper and in the stop step (13.4). The values are the
    // framework's, from the one fail-safe table: a backend may use a faster
    // or hardware-assisted path, never other values.
    SCADA_RT [[nodiscard]] virtual HalStatus set_safe_state(
        const CompiledChannel& channel, HalChannelState& state,
        std::span<const HalWrite> writes,
        std::span<HalWriteResult> results) const noexcept = 0;
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_HAL_H
