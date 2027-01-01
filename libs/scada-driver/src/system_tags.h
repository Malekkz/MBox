#ifndef SCADA_DRIVER_SRC_SYSTEM_TAGS_H
#define SCADA_DRIVER_SRC_SYSTEM_TAGS_H

// The system tags of driver interface contract 11.1 (decision D-146): those
// of one channel and its devices, written by the channel's worker, which
// owns them with the channel's point tags, and those of the process,
// written by the main thread as the owner named like the process (CS 12.5).

#include "element.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/tag/scada_tag.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scada::driver::detail {

// The signals of `sys.drv.<channel>.<signal>` this slice writes, in slot
// order; `period.<group>` follow, one per poll group.
enum class ChannelSignal : std::uint8_t {
    STATE = 0,
    CONNECTS,
    REFUSED_CONNECTS,
    SECURED,
    REQUESTS_PER_S,
};
inline constexpr std::size_t CHANNEL_SIGNALS = 5;

// The signals of `sys.dev.<device>.<signal>` this slice writes, in slot
// order. `identity` and `identity_ok` exist only for a device with
// `identify` (11.1): for another their slots hold no handle and are never
// written. `selections_lost` and `last_command_stage` come with the command
// slices,
// `refresh_failures` with phase 5 (D-146).
enum class DeviceSignal : std::uint8_t {
    STATE = 0,
    LAST_OK_TIME,
    REQUESTS,
    ERRORS,
    TIMEOUTS,
    RESPONSE_MS,
    REQUESTS_PER_SCAN,
    PACING_LIMITED,
    LAST_STATUS,
    EXCEPTIONS,
    REFUSALS,
    SENTINELS,
    INVALID,
    POINTS_ABSENT,
    RESTARTS,
    IDENTITY_OK,
    IDENTITY,
};
inline constexpr std::size_t DEVICE_SIGNALS = 17;

// The signals of `sys.proc.<process>.<signal>`, in slot order.
enum class ProcessSignal : std::uint8_t {
    REALTIME = 0,
    CONFIG_ID,
    CONFIG_STATE,
    STALE_OUTCOMES,
    ANSWERS_DROPPED,
    SAFE_UNJOURNALLED,
    LOG_DROPPED,
    REGIONS_REFUSED,
};
inline constexpr std::size_t PROCESS_SIGNALS = 8;

// `sys.proc.<process>.config_state` (11.1).
enum class ConfigState : std::uint8_t {
    LOADING = 0,
    APPLIED = 1,
    // The load of the generation's file was refused, or no version
    // carries its hash (10; CS 13.5).
    REFUSED = 2,
    // Running the old configuration, waiting for the generation change:
    // `active` moved to a version of another hash (10).
    OLD = 3,
};

// One signal's name and tag type (11.1).
struct SignalSpec {
    std::string_view name;
    std::uint8_t type;  // SCADA_TYPE_*
};

[[nodiscard]] const SignalSpec& channel_signal(ChannelSignal signal) noexcept;
[[nodiscard]] const SignalSpec& device_signal(DeviceSignal signal) noexcept;
[[nodiscard]] const SignalSpec& process_signal(ProcessSignal signal) noexcept;

// `sys.drv.<channel>.<signal>` and `sys.dev.<device>.<signal>`.
[[nodiscard]] std::string channel_tag_name(std::string_view channel,
                                           std::string_view signal);
[[nodiscard]] std::string device_tag_name(std::string_view device,
                                          std::string_view signal);
// `sys.proc.<process>.<signal>`.
[[nodiscard]] std::string process_tag_name(std::string_view process,
                                           std::string_view signal);

// One system tag: its handle and type, and the value last written.
struct SystemSlot {
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    std::uint8_t type = 0;
    bool written = false;
    std::uint64_t last = 0;  // the bits of the value last written
};

// How a system tag is written: the tag library's `scada_tag_write`, or a
// unit test's recorder; a STRING by `scada_tag_write_string`, or a test's.
using TagWriteFn = int (*)(scada_ctx*, std::uint32_t, const scada_value*);
using TagWriteTextFn = int (*)(scada_ctx*, std::uint32_t, const char*,
                               std::size_t, std::uint8_t, std::uint16_t,
                               std::int64_t);

// Writes `bits` to `slot` by `write`, GOOD with no flags and source time 0,
// if it differs from the value last written or with `all`; true if it
// wrote. A write the library refuses is counted in `refused`. Allowed in
// real-time code: it compares and calls `write` once, and the library's
// `scada_tag_write` is real-time safe (#518).
SCADA_RT bool write_slot(TagWriteFn write, scada_ctx* ctx, SystemSlot& slot,
                         std::uint64_t bits, bool all,
                         std::uint64_t& refused) noexcept;

// The slots of a channel: CHANNEL_SIGNALS, then one `period.<group>` per
// poll group, then DEVICE_SIGNALS per device of the channel (disabled ones
// too). Filled by the main thread when it resolves the tags.
// The text a STRING system tag was last written with, kept whole so that a
// new text is compared byte by byte: the device chooses the identity text,
// so it could build a collision of any hash of it (PR 177 S3).
struct KeptText {
    std::array<char, TAG_STRING_MAX_BYTES> bytes{};
    std::size_t length = 0;
};

struct SystemTagHandles {
    std::vector<SystemSlot> slots;
    std::size_t groups = 0;
    std::size_t devices = 0;
    // One per device, for its `identity` (D-147); sized with `devices`.
    // A device without one has its text written at every call.
    std::vector<KeptText> identity_texts;
    // How they are written: the library's, or a test's (review M4).
    TagWriteFn write = &scada_tag_write;
    TagWriteTextFn write_text = &scada_tag_write_string;
};

// An average in ms (`response_ms`, `period.<group>`) rounded to a tenth of
// a ms before it is compared with the value last written, so that noise
// below the resolution writes nothing (PR 159 review S1; D-146). The value
// is the double nearest the tenth: 0.7, not 0.7000000000000001.
inline constexpr double TENTHS_PER_MS = 10.0;
[[nodiscard]] double rounded_ms(double average_ms) noexcept;

// The diagnostics of one device of a local channel (#518, D-344), kept by
// the scan engine on the scan thread and published by the same thread
// (owner `io.scan`). Sized before the first cycle; nothing here allocates.
struct LocalDevice {
    // The state published (3.5) and its epoch, which moves at every change
    // (D-181); `published` false until the first.
    DeviceStatus state = DeviceStatus::CONNECTING;
    std::uint64_t epoch = 0;
    bool published = false;
    // `requests`, `errors`, `sentinels`, `invalid`, `last_ok_time` and
    // `last_status`; the other counts stay 0 for a local device.
    DeviceCounts counts;
    ResponseWindow response;              // read_inputs calls that were OK
    std::uint64_t points_absent = 0;      // while the open is ABSENT
    std::uint64_t requests_per_scan = 0;  // 1 with an input point, else 0
    // The write call that counted this device last (LocalChannel::
    // write_calls), and whether it counted an error (11.1; D-355).
    std::uint64_t counted_call = 0;
    bool call_failed = false;
};

// The achieved period of the scan of one channel over its last PERIODS
// reads (`period.<group>`, 11.1): every group of a local channel is read
// at every scan, so each group's period is the scan's (D-344).
class ReadPeriods {
public:
    static constexpr std::size_t PERIODS = 10;

    // A read_inputs call at `mono_ns`.
    SCADA_RT void add(std::int64_t mono_ns) noexcept {
        element(times_, next_) = mono_ns;
        next_ = (next_ + 1) % times_.size();
        if (count_ < times_.size()) {
            ++count_;
        }
    }

    // The average time between the last reads, up to PERIODS of them; 0
    // before the second read.
    [[nodiscard]] SCADA_RT std::int64_t achieved_ns() const noexcept {
        if (count_ < 2) {
            return 0;
        }
        const std::size_t newest = (next_ + times_.size() - 1) % times_.size();
        const std::size_t oldest =
            (next_ + times_.size() - count_) % times_.size();
        return (element(times_, newest) - element(times_, oldest)) /
               static_cast<std::int64_t>(count_ - 1);
    }

private:
    std::array<std::int64_t, PERIODS + 1> times_{};
    std::size_t next_ = 0;
    std::size_t count_ = 0;
};

// The diagnostics of one local channel (#518, D-344).
struct LocalChannel {
    ChannelLink link = ChannelLink::DISCONNECTED;
    std::uint64_t connects = 0;        // open states taken over
    RateWindow requests;               // HAL calls: reads and writes
    std::uint64_t write_calls = 0;     // write_outputs and set_safe_state
    ReadPeriods periods;               // the read_inputs calls' times
    std::vector<LocalDevice> devices;  // one per device of the channel
};

class SystemTags {
public:
    // How often counters, `last_ok_time` and averages are written at most
    // (11.1, D-389): 300 devices would otherwise write about 1,000 changes a
    // second to the change rings. `last_status`, `points_absent` and
    // `requests_per_scan` go with the states, as they change.
    static constexpr std::int64_t PERIOD_NS = 10'000'000'000;

    // `ctx` is borrowed and used only from the worker's thread; the tags
    // are written by `handles.write`.
    SystemTags(scada_ctx* ctx, SystemTagHandles handles) noexcept;

    // Writes what changed: the states, `last_status`, `points_absent` and
    // `requests_per_scan` at every call, the counters, `last_ok_time` and
    // averages at most once every PERIOD_NS of `now_ns`; with `all`, every
    // signal at once, changed or not (9.1: "Diagnostic tags are written with
    // their current values"). Returns true when it wrote anything. Not
    // real-time: a worker is not (DI 2.5).
    bool publish(ChannelEngine& engine, const CompiledChannel& channel,
                 std::int64_t now_ns, bool all) noexcept;

    // Writes the counters, times and averages that changed since they were
    // last written, whatever the period: their last values, at the stop,
    // once the connection is closed and nothing more is counted (D-146);
    // `last_status`, `points_absent` and `requests_per_scan` too (D-389).
    // The states are not written: the stop writes the channel's own. Returns
    // true when it wrote anything. Not real-time.
    bool flush(ChannelEngine& engine, const CompiledChannel& channel,
               std::int64_t now_ns) noexcept;

    // Writes the states of a channel whose worker stopped, once its
    // connection is closed: `state` DISCONNECTED, each device's `state` as
    // DI 3.5 gives it for a channel not connected (CONNECTING; DISABLED for
    // a disabled device) and `pacing_limited` false, so that the tags left
    // after the stop do not say "connected" (PR 159 review M3; D-146). True
    // when it wrote anything. Not real-time.
    bool stopped(const CompiledChannel& channel) noexcept;

    // Writes every signal of a channel that has no engine, a disabled one
    // (CS 4.6), once at its start: never connected, every device DISABLED,
    // every count 0 (9.1: "Diagnostic tags are written with their current
    // values"; D-146). Returns true when it wrote anything. Not real-time.
    bool publish_idle(const CompiledChannel& channel) noexcept;
    // The same for device `device` alone: a disabled device of a channel
    // that runs (3.5; #517). False for a device out of range.
    bool publish_idle_device(const CompiledChannel& channel,
                             std::size_t device) noexcept;

    // Writes `sys.drv.<channel>.state` at once if it changed; true if it
    // wrote.
    bool link(ChannelLink link) noexcept;

    // Writes `sys.dev.<device>.state` at once if it changed; true if it
    // wrote. The scan thread, inside its cycle (D-344).
    SCADA_RT bool device_state(std::size_t device, DeviceStatus state) noexcept;

    // The system tags of a local channel that runs (#518, D-344), from
    // `local`: the channel's states and each device's `last_status`,
    // `points_absent` and `requests_per_scan` at every call, its counters,
    // times and averages at most once every PERIOD_NS of `now_ns`, or at once
    // with `counters_now`; with `all`, every signal, changed or not (9.1). The
    // devices' `state` is written by `device_state` when it changes, and
    // here only with `all`. A device the configuration disables is left to
    // `publish_idle_device`; a disabled channel writes nothing. True when it
    // wrote anything. The scan thread, inside its cycle.
    SCADA_RT bool publish_local(LocalChannel& local,
                                const CompiledChannel& channel,
                                std::int64_t now_ns, bool all,
                                bool counters_now) noexcept;

    // The monotonic time at which `publish` next writes the counters.
    [[nodiscard]] std::int64_t next_due_ns() const noexcept { return due_ns_; }

    // Writes the library refused.
    [[nodiscard]] std::uint64_t refused() const noexcept { return refused_; }

private:
    // Writes `bits` of the slot's type if it differs from the last value,
    // or with `all`; true if it wrote.
    SCADA_RT bool put(std::size_t slot, std::uint64_t bits, bool all) noexcept;
    // publish_local's counters, times and averages of the channel and of
    // each device it serves.
    SCADA_RT bool put_local_counters(LocalChannel& local,
                                     const CompiledChannel& channel,
                                     std::int64_t now_ns, bool all) noexcept;
    // Writes `text` to a STRING slot if it differs from `kept`, the text
    // last written, byte by byte, or with `all`, and keeps it there; true
    // if it wrote. Without `kept`, written at every call.
    bool put_text(std::size_t slot, std::string_view text, KeptText* kept,
                  bool all) noexcept;
    // `identity_ok` and `identity` of each device with a verdict (D-147).
    bool put_identity(ChannelEngine& engine, const CompiledChannel& channel,
                      bool all) noexcept;
    bool put_states(ChannelEngine& engine, const CompiledChannel& channel,
                    std::int64_t now_ns, bool all) noexcept;
    bool put_counters(ChannelEngine& engine, const CompiledChannel& channel,
                      std::int64_t now_ns, bool all) noexcept;
    // `last_status`, `points_absent` and `requests_per_scan` of `device`,
    // written with the states as they change, not with the counters
    // (11.1, D-389); true if it wrote.
    bool put_device_now(ChannelEngine& engine, const CompiledChannel& channel,
                        std::size_t device, bool all) noexcept;
    [[nodiscard]] SCADA_RT std::size_t device_slot(
        std::size_t device, DeviceSignal signal) const noexcept;

    scada_ctx* ctx_;
    TagWriteFn write_;
    TagWriteTextFn write_text_;
    SystemTagHandles handles_;
    std::int64_t due_ns_ = 0;
    std::uint64_t refused_ = 0;
};

// The `sys.proc.<process>.*` tags, written by the main thread (D-146). The
// counter `safe_unjournalled` stays 0 until the fail-safe slice;
// `log_dropped` counts from 5b-3 on (D-148), `answers_dropped` from 6a-2
// (D-151), `stale_outcomes` from the generation change (D-213).
class ProcessTags {
public:
    // One slot per ProcessSignal, in order, resolved by the main thread.
    using Slots = std::array<SystemSlot, PROCESS_SIGNALS>;

    // `ctx` is borrowed and used only from the main thread; `write` is the
    // library's, or a test's.
    ProcessTags(scada_ctx* ctx, const Slots& slots,
                TagWriteFn write = &scada_tag_write) noexcept;

    // Every signal at the start: no real-time thread (a driver has none,
    // DI 2.5), `config_id` 0 until the compile step gives one (slice 8),
    // LOADING, every count 0. True when it wrote anything.
    bool publish_start() noexcept;

    // `config_state` APPLIED, once READY=1 is sent. True if it wrote.
    bool applied() noexcept;

    // `config_id` (the first 64 bits of the `config_id`, 0 for none) and
    // `config_state`, as a pair a reader can take whole (DI 10, 11.1; #289,
    // D-234): when the id moves, `config_id` 0, then the state, then the
    // new id; for the same id, the state alone. A reader takes the id, the
    // state, and the id again, and counts the state only when both ids are
    // equal and not 0. A write that fails ends the change. True if it
    // wrote.
    bool configuration(std::uint64_t config_id, ConfigState state) noexcept;

    // `config_state` LOADING again, at the stop: the tags left after the
    // stop do not say "applied" (PR 159 review M3; D-146). True if it
    // wrote.
    bool stopped() noexcept;

    // `log_dropped` with `count`, the records lost on the way to the
    // journal since the start (11.1, 11.3), if it changed. True if it
    // wrote.
    bool log_dropped(std::uint64_t count) noexcept;

    // `answers_dropped` with `count`, the results not posted by their
    // request's expiry since the start (8.8), if it changed. True if it
    // wrote.
    bool answers_dropped(std::uint64_t count) noexcept;

    // `stale_outcomes` with `count`, the outcomes of an older generation
    // dropped (DI 9.2 step 7), if it changed. True if it wrote.
    bool stale_outcomes(std::uint64_t count) noexcept;

    // `regions_refused` with `count`, the regions of other processes this
    // process could not map at their latest look and has not mapped since
    // (TD 2.2 `refused_now`; DI 11.1, D-271), if it changed. True if it
    // wrote.
    bool regions_refused(std::uint64_t count) noexcept;

    // Writes the library refused.
    [[nodiscard]] std::uint64_t refused() const noexcept { return refused_; }

private:
    scada_ctx* ctx_;
    TagWriteFn write_;
    Slots slots_;
    std::uint64_t refused_ = 0;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SYSTEM_TAGS_H
