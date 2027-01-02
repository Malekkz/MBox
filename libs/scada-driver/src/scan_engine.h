#ifndef SCADA_DRIVER_SRC_SCAN_ENGINE_H
#define SCADA_DRIVER_SRC_SCAN_ENGINE_H

// The scan of local I/O (driver interface contract 13.1, 13.3, 13.5;
// #287, D-252): each cycle, per channel, the orders taken are written
// (D-265), the HAL reads every input point once, each sample goes through
// the processing of 5 to its tag, and the staleness check of 7.5 runs. The
// engine is built outside the cycle (it allocates) and scanned on the scan
// thread (it does not). Review by a person: the orders are command
// handling.

#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/reload.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/transport.h"

#include "channel_end.h"
#include "channel_opener.h"
#include "command_link.h"
#include "fail_safe.h"
#include "fail_safe_budget.h"
#include "helper_mailbox.h"
#include "system_tags.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace scada::driver::detail {

// A HAL call longer than this is counted as slow (13.1).
inline constexpr std::int64_t SLOW_HAL_CALL_NS = 1'000'000;
// 13.1's slow-call rule (D-359, D-410): this many slow calls of one
// scan-thread channel within SLOW_WINDOW_CYCLES scan cycles move it to a
// helper, where the rule is armed (SCHED_FIFO, and not an explicit
// `every_cycle`).
inline constexpr std::size_t SLOW_CALLS_TO_MOVE = 3;
inline constexpr std::uint64_t SLOW_WINDOW_CYCLES = 1'000;
// What a helper channel's exchange may take past its call bound before it
// is a stall (13.1, 0.38; D-359): the bound plus 1 s, at most 6 s.
inline constexpr std::int64_t HELPER_STALL_MARGIN_NS = 1'000'000'000;

// What the fail-safe table reads of one output in one cycle (8.13.2 rules
// 1 and 2; D-272): its mode tag, and the read of the process that owns its
// auto request tag.
struct FailSafeRead {
    TagReading mode{};
    ControlRead control = ControlRead::DOWN;
    // The owner's `heartbeat_timeout_ms` from the same `scada_proc_status`
    // call, in ns; 0: not known (D-276).
    std::int64_t heartbeat_timeout_ns = 0;
};

// What the scan thread asks of its host for an order (D-265) and for the
// fail-safe table (D-272). Called on the scan thread only, never waiting.
// Every channel has one: a test that wants no control uses an explicit
// host that reads no AUTO and no controller, never a null one.
class ScanOrderHost {
public:
    ScanOrderHost() = default;
    virtual ~ScanOrderHost() = default;
    ScanOrderHost(const ScanOrderHost&) = delete;
    ScanOrderHost& operator=(const ScanOrderHost&) = delete;
    ScanOrderHost(ScanOrderHost&&) = delete;
    ScanOrderHost& operator=(ScanOrderHost&&) = delete;

    // Check 6 for an AUTO order of `output` (an index into `device`'s
    // outputs) under the configuration running now, its panel input read
    // now (8.2 check 11, R-21). False fails the order closed.
    SCADA_RT [[nodiscard]] virtual bool auto_allowed(
        std::uint32_t device, std::uint32_t output) noexcept = 0;

    // Rules 1 and 2 for `output` of `device` at `now` (CLOCK_MONOTONIC):
    // the mode tag as read now, and `read_control` of the process that
    // owns the output's `req_auto` tag. The tag-backed host is #107's.
    SCADA_RT virtual void fail_safe_read(std::uint32_t device,
                                         std::uint32_t output, std::int64_t now,
                                         FailSafeRead& out) noexcept = 0;
};

// One channel the scan thread serves: its compiled form, the state
// open_channel gave it, which the scan thread owns from now on (13.5), and
// the sink of its tags (one per channel, as a protocol channel's).
// A null `state` is a channel whose open failed (FAILED or ABSENT, 13.5):
// its devices are published CONNECTING, it is not read, and each order to
// it is refused REJECTED COMM_FAIL without a HAL call (D-265). `link`
// carries the channel's orders and their outcomes (null: no orders),
// `host`, which every channel must have, answers check 6 again and reads
// rules 1 and 2 for the fail-safe table (D-272), and an order of another
// `generation` or `config_epoch` is ended ABORTED NOT_STARTED.
struct ScanChannel {
    const CompiledChannel* compiled = nullptr;
    HalChannelState* state = nullptr;
    // With a null `state`: the slot through which the main thread hands the
    // state over once open_channel succeeds (13.5; D-254). The scan thread
    // takes it over at the start of the channel's next cycle: its devices
    // are published RUNNING and its PENDING fail-safe rows are sent at once,
    // after `at_start` (the device's return, D-253). Until then each point
    // of the channel is written BAD at every change of the slot's status:
    // COMM_FAIL for FAILED or not tried, 5.2's ABSENT for ABSENT.
    ChannelSlot* slot = nullptr;
    // The channel's exchange with its helper (13.1; D-359), made with the
    // slots outside the cycle, so that a channel the opener places on a
    // helper has one before the engine is built. Null: the channel is never
    // served by a helper.
    HelperMailbox* mailbox = nullptr;
    TagSink* tags = nullptr;
    OrderLink* link = nullptr;
    ScanOrderHost* host = nullptr;
    std::uint32_t generation = 0;
    std::uint64_t config_epoch = 0;
};

// The OK read_inputs calls in a row after which a DEMOTED device of an
// open local channel is RUNNING again (DI 3.5, 0.36; D-344): 100 ms at the
// default 10 ms scan, 1 s at the 100 ms cap. A FAILED call starts the count
// again.
inline constexpr std::uint32_t RECOVERY_CYCLES = 10;

// The fail-safe journal's least capacity in records (D-272).
inline constexpr std::size_t FAIL_SAFE_JOURNAL_CAPACITY = 64;

// The most records one row can add in the cycle that takes a reopen over:
// the reopen's, and a condition that starts, its first write and its answer
// (#640, D-399).
inline constexpr std::size_t FAIL_SAFE_RECORDS_PER_ROW = 4;

// The journal's capacity for `rows` rows: every output of the process may
// be reopened in one cycle, and none of their records may be lost.
[[nodiscard]] constexpr std::size_t fail_safe_journal_capacity(
    std::size_t rows) noexcept {
    return std::max(FAIL_SAFE_JOURNAL_CAPACITY,
                    rows * FAIL_SAFE_RECORDS_PER_ROW);
}

// The fail-safe table's settings (8.13; D-272): `control_attach_grace`
// (8.13.2 rule 3) and the records its journal ring holds, 0 for
// `fail_safe_journal_capacity` of the engine's rows.
// `budgets` holds the write budget of every row whose target has
// `write_limits`, shared with the command thread (D-272); built for the
// scanned channels in their order, it must outlive the engine. A row with
// such a target and no budget is refused at create().
struct FailSafeSettings {
    std::int64_t grace_ns = 0;
    std::size_t journal_capacity = 0;
    FailSafeBudgets* budgets = nullptr;
};

// What a channel of a rebuilt engine takes over from the old engine's
// (d2d-1; D-404): the old channel, and for each new point, by its index in
// the channel, the old point on the same line; NO_CARRY for new ones.
inline constexpr std::uint32_t NO_CARRY = 0xFFFF'FFFFU;
struct EngineCarry {
    std::uint32_t old_channel = NO_CARRY;
    std::vector<std::uint32_t> old_points;
    // By the new device index: the old device it takes its state and counts
    // from (d2d-2), NO_CARRY for none. Empty: by name, as d2d-1 did.
    std::vector<std::uint32_t> old_devices;
};

// What each channel of `now` takes over at a reload in place from `old`'s,
// by `plan` (d2d-2; D-404): channels and devices kept by the plan, and the
// points of each kept device by `point_from`. A device reset, enabled or
// disabled takes nothing: it starts as at a start. One entry per channel
// of `now`. May throw std::bad_alloc.
[[nodiscard]] std::vector<EngineCarry> engine_carry(const ReloadPlan& plan,
                                                    const CompiledConfig& old,
                                                    const CompiledConfig& now);

// No fail-safe row: an output with no safe or release order.
inline constexpr std::uint32_t NO_FAIL_SAFE_ROW = 0xFFFF'FFFFU;

// No state written to a row's `<output>.failsafe` yet.
inline constexpr std::uint8_t NOT_SHOWN = 8;

// Where a fail-safe row is: its channel, device and output.
struct FailSafePlace {
    std::uint32_t channel = 0;
    std::uint32_t device = 0;
    std::uint32_t output = 0;
};

// What one channel's scans counted, for its diagnostics.
struct ScanCounts {
    std::uint64_t reads = 0;          // read_inputs calls
    std::uint64_t read_failures = 0;  // of them FAILED
    std::uint64_t slow_calls = 0;     // HAL calls above SLOW_HAL_CALL_NS
    // Of them, the scan thread's own: a helper's calls may sleep on a bus,
    // and are neither 13.1's window nor `io-slow-calls` (D-410).
    std::uint64_t scan_slow_calls = 0;
    // Of those, the ones made while the rule was not armed for the channel,
    // decided by the scan thread at each call: `io-slow-calls`' count. An
    // armed channel's are the window's, and its move `io-channel-moved`'s
    // (D-410; #685: the main thread no longer combines two counts read at
    // different times).
    std::uint64_t scan_slow_unarmed = 0;
    // Samples naming no input point (out of range, or an output's point),
    // and samples beyond the buffer, which the sink dropped.
    std::uint64_t stray_samples = 0;
    // Input points an OK read left out, each written COMM_FAIL for that
    // scan: a backend bug must not hold a value GOOD.
    std::uint64_t missing_samples = 0;
    std::uint64_t orders_written = 0;  // orders in a write_outputs call
    std::uint64_t write_failures = 0;  // write_outputs calls FAILED
    std::uint64_t safe_writes = 0;     // writes in a set_safe_state call
    std::uint64_t safe_failures = 0;   // set_safe_state calls FAILED
    // HAL calls (read_inputs, write_outputs or set_safe_state) that
    // answered GONE: the channel ended and was handed back to be opened
    // again (D-346, D-351).
    std::uint64_t gone = 0;
    // A helper channel's stalls (13.1; D-359): exchanges out past the call
    // bound plus HELPER_STALL_MARGIN_NS, each applied once as a failed call,
    // and whether the exchange out now is one.
    std::uint64_t helper_stalls = 0;
    bool helper_stalled = false;
    // The scan's cycles so far, every channel's alike (13.1's window and
    // `io-slow-calls`' CYCLES; D-410).
    std::uint64_t cycles = 0;
    // 13.1's slow-call rule held for this channel, armed (D-410): it is to
    // move to a helper. Set once, never cleared.
    bool move_wanted = false;
    // The rule's window when it held (D-410): the cycles from the oldest of
    // its slow calls to the newest; 0 before.
    std::uint64_t move_window_cycles = 0;
    // The rule is armed for this channel: SCHED_FIFO (or the tests'
    // assumption of it), and a placement that is not an explicit
    // `every_cycle`. Unarmed, slow calls are counted and alarmed only.
    bool slow_rule_armed = false;
    // The rule may move this channel: its placement is not an explicit
    // `every_cycle` and it serves no output (D-410, D-411).
    bool movable = false;
    // The rule held for a channel it may not move because it serves an
    // output, armed (D-411): the move is refused. Set once, never cleared.
    bool move_refused = false;
};

// One device's demotions (D-344), for the main thread's records: DEMOTED
// now, and how many times it became so since the engine was built.
struct Demotions {
    bool demoted = false;
    std::uint64_t count = 0;
};

// A device's first VALUE sample whose kind was not its point's raw type, a
// protocol fault refused BAD (5.1, D-376), for the main thread's one record:
// the point's index within the device and the sample's kind.
struct SampleKindFault {
    std::uint32_t point = 0;
    RawKind kind = RawKind::UNSIGNED;
};

class ScanEngine {
    // Only create() names it, so only create() constructs an engine.
    struct Key {
        explicit Key() = default;
    };

public:
    ScanEngine(Key /*key*/, const Hal& hal, const Clock& clock) noexcept
        : hal_(&hal), clock_(&clock) {}
    ScanEngine(const ScanEngine&) = delete;
    ScanEngine& operator=(const ScanEngine&) = delete;
    ScanEngine(ScanEngine&&) = delete;
    ScanEngine& operator=(ScanEngine&&) = delete;
    ~ScanEngine() = default;

    // Outside the cycle. Builds the engine for `channels`, each with a
    // non-null compiled form and sink, which must outlive it, as must its
    // state and link, `hal` and `clock`: one point state per point, reset
    // at `clock`'s monotonic time (9.1), one sample buffer for the channel
    // with the most points, and room for the link's capacity of orders.
    // Sets each link to the deferred wake and publishes each device's
    // state (D-265). Out of memory: RESOURCE_EXHAUSTED; a channel without
    // its compiled form, sink or host: INVALID_ARGUMENT. Builds the
    // fail-safe table (D-272): one row per output with a safe or release
    // order, attached at `clock`'s monotonic time.
    // `publish` false (a rebuild in place, d2d-1; D-404): nothing is
    // written yet, and `publish_first` writes the devices' states later,
    // past the rebuild's point of no return.
    [[nodiscard]] static Result<std::unique_ptr<ScanEngine>> create(
        const Hal& hal, std::span<const ScanChannel> channels,
        const Clock& clock, const FailSafeSettings& fail_safe = {},
        bool publish = true) noexcept;
    // On the scan thread, outside the cycle, once, after a `create` with
    // `publish` false: each device's state, as `create` would have written
    // it (D-265), but for a device `carry_from` took over, whose state the
    // old engine published already.
    void publish_first() noexcept;
    // On the scan thread, after a `create` with `publish` false and before
    // `publish_first`, the old engine's thread being this one (a rebuild in
    // place, d2d-1; D-404): each channel of `carry` (by the new index) takes
    // over its old channel's link and counters, each device of the same
    // name its state and counts, and each point its state and the value
    // last written to its line, so that the rebuild shows nothing on any
    // display. A channel, device or point with none starts as at a start.
    void carry_from(const ScanEngine& old,
                    std::span<const EngineCarry> carry) noexcept;

    // One scan of every channel, on the scan thread. A stop or generation
    // limit requested since the last cycle is applied first. Then per
    // channel (13.5, D-272): the orders taken and checked; each order to
    // be written ends control lost of its output, and an AUTO one its
    // grace (`order_accepted`; D-380); every
    // fail-safe row is evaluated and its write sent if due
    // (set_safe_state); the orders written (write_outputs, D-265), a line
    // with a fail-safe write in this cycle left out; then read_inputs, each
    // sample processed and written, a read other than OK (FAILED, an ABSENT
    // that 13.5 allows from open_channel only, or GONE of a channel with no
    // slot) written COMM_FAIL to every input point of the channel, an
    // input an OK read left out written COMM_FAIL, then the staleness
    // check. A GONE from any of the three calls ends the channel at once
    // (end_gone), and no other HAL call is made for it in that cycle.
    // After every channel, if any outcome was posted, one wake of the
    // command thread (13.3, 0.16). A READ_NOW taken in the cycle is answered
    // after the channel's read (8.14; D-335). Allocates nothing; the only
    // system calls are the HAL's, the clock's and that one wake.
    SCADA_RT void scan() noexcept;

    // The counts of channel `index`; zeros for an index out of range. Any
    // thread: the main thread publishes them as the channel's diagnostics
    // (13.1's slow calls; #107) while the scan thread counts.
    [[nodiscard]] ScanCounts counts(std::size_t index) const noexcept;

    // The demotions of device `device` of channel `index`; none out of
    // range. Any thread.
    [[nodiscard]] Demotions demotions(std::size_t index,
                                      std::size_t device) const noexcept;

    // The first sample of another kind than its point's raw type of device
    // `device` of channel `index` (D-376); none before one, or out of
    // range. Any thread.
    [[nodiscard]] std::optional<SampleKindFault> sample_kind(
        std::size_t index, std::size_t device) const noexcept;

    // The outputs of channel `index`, each device's in order (none out of
    // range), and the reopens of output `output` among them at hold: its
    // level not known, so its target BAD NOT_INIT until its next OK write
    // (the committee on #525, D-351). Any thread.
    [[nodiscard]] std::size_t output_count(std::size_t index) const noexcept {
        return index < channels_.size() ? channels_[index].row_of.size() : 0;
    }
    [[nodiscard]] std::uint64_t uncertain_reopens(
        std::size_t index, std::size_t output) const noexcept;
    // The name of that output; empty out of range. Any thread.
    [[nodiscard]] std::string_view output_name(
        std::size_t index, std::size_t output) const noexcept;

    // The diagnostics of channel `index` (#518, D-344), for its system
    // tags; null for an index out of range. The scan thread only, between
    // its scans, or once the scan has ended.
    // The orders channel `index` holds, taken and not yet ended; 0 out of
    // range. The scan thread only, between its scans (a test's check that
    // every order left the queue).
    [[nodiscard]] std::size_t pending_orders(std::size_t index) const noexcept {
        return index < channels_.size() ? channels_[index].pending.size() : 0;
    }

    SCADA_RT [[nodiscard]] LocalChannel* local(std::size_t index) noexcept {
        return index < channels_.size() ? &channels_[index].local : nullptr;
    }

    // Main thread, one caller at a time: the writer's stop signal (8.13.2
    // "Shutdown"). Applied at the start of the next cycle, on the scan thread,
    // so the table keeps one thread (D-253). Taking it ends every output:
    // an end given up before it no longer narrows what the stop waits for
    // and journals (#702, D-419). The request's number, for `stop_done`.
    std::uint64_t request_fail_safe_shutdown() noexcept {
        const std::uint64_t number = next_request();
        shutdown_requested_.store(number, std::memory_order_release);
        posted_.store(number, std::memory_order_release);
        return number;
    }
    // The scan thread, before its first cycle: 13.1's slow-call rule is
    // armed (SCHED_FIFO applied, or assumed by a test; D-410). Unarmed,
    // slow calls are counted only.
    void arm_slow_rule(bool armed) noexcept { slow_rule_armed_ = armed; }
    // Main thread: the slowest of channel `index`'s slow calls on the scan
    // thread since the last take, in ns, 0 if none; then 0 again (D-410).
    [[nodiscard]] std::int64_t take_slow_max_ns(std::size_t index) noexcept;
    // Main thread: `slowest` taken and not logged, kept for the next take.
    void keep_slow_max_ns(std::size_t index, std::int64_t slowest) noexcept;
    // Main thread: the writer's own measure of the generation limit passed
    // (CS 13.5, G6), applied as the stop signal is. Its number.
    std::uint64_t request_generation_limit() noexcept {
        const std::uint64_t number = next_request();
        generation_requested_.store(number, std::memory_order_release);
        posted_.store(number, std::memory_order_release);
        return number;
    }
    // The main thread, once, when the channels end while the process goes
    // on (a reload or a generation change; D-353): from the next cycle on
    // every order is ended ABORTED NOT_STARTED, as at the stop, and each row
    // of an output that ends writes its `on_shutdown` in one attempt
    // (FailSafeTable::end). `stop_done` then waits for those rows only.
    // Its number.
    std::uint64_t request_channel_end(const ChannelEnd& end) noexcept;
    // Main thread, at a stop while such an end runs (d2d-2): the end is given
    // up, so that the stop's own request decides what is waited for. The
    // scan thread drops the end's narrowing (`ending_`, each row's `ending`)
    // when it takes this (#702, D-419). Its number.
    std::uint64_t cancel_channel_end() noexcept {
        const std::uint64_t number = next_request();
        end_cancelled_.store(number, std::memory_order_release);
        posted_.store(number, std::memory_order_release);
        return number;
    }
    // The output at `place`, null when the scan does not serve it.
    [[nodiscard]] const CompiledOutput* output_at(
        const OutputAt& place) const noexcept;
    // Main thread, after the scan thread has ended: the last level known of
    // that output's line, which is never read back (13.2): the value last
    // written OK, or before a write the level its open found (D-411). Nothing
    // when neither is known, or after a write whose result is not.
    [[nodiscard]] std::optional<TagValue> last_level(
        const OutputAt& place) const noexcept;
    // The same as the HAL got it: what the next generation requests the line
    // at (AtStart::LEVEL).
    [[nodiscard]] std::optional<RawValue> last_written(
        const OutputAt& place) const noexcept;

    // Main thread, after the scan thread has ended: output `place`'s seed;
    // none out of range.
    [[nodiscard]] std::optional<OutputSeed> output_seed(
        const OutputAt& place) const noexcept;

    // The channels and the name of channel `index` (empty out of range);
    // any thread.
    [[nodiscard]] std::size_t channel_count() const noexcept {
        return channels_.size();
    }
    [[nodiscard]] std::string_view channel_name(
        std::size_t index) const noexcept {
        return index < channels_.size()
                   ? std::string_view(channels_[index].served.compiled->name)
                   : std::string_view();
    }

    // The fail-safe rows and where each is; any thread.
    [[nodiscard]] std::size_t fail_safe_rows() const noexcept {
        return places_.size();
    }
    [[nodiscard]] FailSafePlace fail_safe_place(
        std::uint32_t row) const noexcept {
        return row < places_.size() ? places_[row] : FailSafePlace{};
    }
    // A row's state as the scan thread last published it, for the main
    // thread (`<output>.failsafe`, 8.13.3); NONE for an unknown row.
    [[nodiscard]] FailSafeState fail_safe_state(
        std::uint32_t row) const noexcept;
    // Rows that reached FAILED since the engine was built: the main thread
    // logs each (8.13.3; D-272). Any thread.
    [[nodiscard]] std::uint64_t fail_safe_failures() const noexcept {
        return failures_.load(std::memory_order_relaxed);
    }
    // The journal (8.13.5): the thread that posts it takes the records;
    // `safe_unjournalled` is what the ring had no room for.
    [[nodiscard]] bool take_fail_safe_record(FailSafeRecord& out) noexcept {
        return table_->take_record(out);
    }
    [[nodiscard]] std::uint64_t safe_unjournalled() const noexcept {
        return table_->unjournalled();
    }
    // True while a write on channel `index` was answered NOT_WRITTEN although
    // the channel read usable: the HAL and the channel's state disagree.
    // The main thread logs it once when it starts and once when it stops
    // (the SCADA ruling on PR 349; D-272). Any thread.
    [[nodiscard]] bool hal_disagrees(std::size_t index) const noexcept;

    // Whether row `row` is one of `request_channel_end`'s, once applied.
    // After the scan thread has ended.
    [[nodiscard]] bool fail_safe_ending(std::uint32_t row) const noexcept;

    // The orderly stop (13.4; D-254). From the cycle that applies the stop
    // request on, every order is ended ABORTED NOT_STARTED with nothing
    // sent (the SCADA review of the 287-d plan, A-2). Each cycle publishes,
    // after its fail-safe work and in one word, the highest request number
    // it has taken and whether it is settled: stopping, every fail-safe row
    // of an opened channel out of PENDING and no state handed over waiting
    // to be taken over; a channel never opened is not waited for (#702,
    // D-419). Any thread.
    struct StopProgress {
        std::uint64_t taken = 0;
        bool settled = false;
    };
    [[nodiscard]] StopProgress stop_progress() const noexcept {
        const std::uint64_t word = stop_word_.load(std::memory_order_acquire);
        return {.taken = word >> 1U, .settled = (word & 1U) != 0};
    }
    // Request `number` was taken by a cycle that then published settled: a
    // cycle that took only earlier requests never answers for it.
    // The scan thread, after the engine's last cycle (D-420, A4): every
    // order the engine still holds is answered once. It writes tags, so it
    // runs on the thread that owns them (contract 13.2), outside a cycle. Per
    // helper channel: a result in its mailbox is taken and applied, else an
    // exchange still out, or one whose GONE the main thread took at the
    // join, is applied as a stall; then, on every channel, the
    // orders not answered yet are ended by the stop's refusal (ABORTED
    // NOT_STARTED, nothing sent) and the answers held are flushed. Called
    // before a rebuild retires the engine, the helpers joined, and at a stop
    // before the thread ends, so before the command thread abandons what is
    // left. Not real-time.
    void answer_left(std::int64_t now) noexcept;
    [[nodiscard]] bool stop_done(std::uint64_t number) const noexcept {
        const StopProgress progress = stop_progress();
        return progress.taken >= number && progress.settled;
    }
    // The output of fail-safe row `row`; null for an unknown row.
    [[nodiscard]] const CompiledOutput* fail_safe_output(
        std::uint32_t row) const noexcept;
    // After the scan thread has ended: journals NOT_APPLIED for each row
    // still PENDING (left to the stop step) and returns how many there
    // were (D-254).
    std::size_t journal_not_applied(std::int64_t now) noexcept;

    // Wakes of the command thread that failed other than with EAGAIN:
    // counted, never logged (13.3, 0.16). Any thread.
    [[nodiscard]] std::uint64_t wake_errors() const noexcept {
        return wake_errors_.load(std::memory_order_relaxed);
    }

private:
    // A point of a channel by its index within the channel (13.5).
    struct PointRef {
        std::uint32_t device = 0;
        std::uint32_t point = 0;
        // Read by read_inputs: no output targets it, and it is served.
        bool input = false;
        // Neither its device nor its channel is disabled (3.5): the scan
        // never writes the tag of a point that is not served.
        bool served = false;
    };

    // A channel's counts, written by the scan thread and read by any.
    struct Counters {
        std::atomic<std::uint64_t> reads{0};
        std::atomic<std::uint64_t> read_failures{0};
        std::atomic<std::uint64_t> slow_calls{0};
        std::atomic<std::uint64_t> stray_samples{0};
        std::atomic<std::uint64_t> missing_samples{0};
        std::atomic<std::uint64_t> orders_written{0};
        std::atomic<std::uint64_t> write_failures{0};
        std::atomic<std::uint64_t> safe_writes{0};
        std::atomic<std::uint64_t> safe_failures{0};
        std::atomic<std::uint64_t> gone{0};
        std::atomic<std::uint64_t> helper_stalls{0};
        std::atomic<bool> helper_stalled{false};
        std::atomic<bool> disagrees{false};
        std::atomic<bool> move_wanted{false};
        std::atomic<std::uint64_t> move_window_cycles{0};
        std::atomic<bool> slow_rule_armed{false};
        std::atomic<bool> movable{false};
        std::atomic<bool> move_refused{false};
        std::atomic<std::uint64_t> scan_slow_calls{0};
        std::atomic<std::uint64_t> scan_slow_unarmed{0};
        // The slowest of the scan thread's slow calls since the main thread
        // last took it (`io-slow-calls`' MAX_US; D-410).
        std::atomic<std::int64_t> slow_max_ns{0};
    };

    // One device's demotions, written by the scan thread and read by any.
    struct DeviceHealth {
        std::atomic<bool> demoted{false};
        std::atomic<std::uint64_t> count{0};
        // The first sample of another kind (D-376), set once: the point's
        // index plus 1, shifted by KIND_BITS, with the sample's kind in the
        // low bits, so that one load reads both; 0 before one.
        std::atomic<std::uint64_t> first_kind{0};
    };
    static constexpr unsigned KIND_BITS = 8;

    struct Channel {
        ScanChannel served{};
        std::vector<PointRef> points;  // by index within the channel
        std::vector<PointState> states;
        // The scan that last delivered each point's sample, so that an
        // input an OK read left out is found without clearing per scan.
        std::vector<std::uint64_t> delivered_in;
        // The value last written OK to each point's line; none before, and
        // none after a write whose result is not known (D-355).
        std::vector<std::optional<RawValue>> written;
        std::uint64_t scans = 0;
        // 13.1's window (D-410): the cycles of the channel's last slow calls
        // on the scan thread, oldest first, and how many of them are set.
        std::array<std::uint64_t, SLOW_CALLS_TO_MOVE> slow_at{};
        std::size_t slow_seen = 0;
        Counters* counters = nullptr;
        // The orders (D-265): the first point of each device by its index
        // within the channel, the orders taken and not yet ended in the
        // order they were taken, the claim table, and one write_outputs
        // call's writes, results and the indexes into `pending` they are
        // of; each reserved to the link's capacity.
        std::vector<std::uint32_t> first_point;
        std::vector<Order> pending;
        HeldOrders held;
        std::vector<HalWrite> writes;
        std::vector<HalWriteResult> results;
        std::vector<std::size_t> batch;
        // The READ_NOWs taken in this cycle, answered after its read and
        // empty between cycles (8.14; D-335); reserved as `pending`.
        std::vector<Order> reads;
        // The indexes into `pending` that leave it after write_orders.
        std::vector<std::size_t> dropped;
        // A helper channel (D-359): the orders of the exchange in flight
        // already answered (TIMEOUT at their expiry), by their place in
        // `batch`; the READ_NOWs its read answers; and when it was posted.
        std::vector<std::uint8_t> batch_answered;
        std::size_t posted_reads = 0;
        std::int64_t posted_ns = 0;
        // How long an exchange may be out before it is a stall: the
        // placement's call bound plus HELPER_STALL_MARGIN_NS, set at the
        // take-over; and whether the exchange out has been applied as one
        // (13.1; D-359), cleared when its result is taken.
        std::int64_t stall_after_ns = 0;
        bool stalled = false;
        // Its placement may move (not an explicit `every_cycle`), read from
        // the slot at the take-over (13.1; D-410).
        bool movable = false;
        // The rule would move it but for its outputs, read from the slot at
        // the take-over (D-411): its window runs, and a held rule is a
        // refusal, never a move.
        bool kept = false;
        // 13.1's rule held (D-410): the channel moves at the end of this
        // cycle. Then, MOVING: the main thread has the state, and the scan
        // makes no HAL call on it until the slot is OPEN again.
        bool move_due = false;
        bool moving = false;
        // The fail-safe rows (D-272): the first output of each device by
        // its index within the channel, each output's row or
        // NO_FAIL_SAFE_ROW, the channel's rows, and one set_safe_state
        // call's writes, results and rows; each reserved in create().
        std::vector<std::uint32_t> first_output;
        std::vector<std::uint32_t> row_of;
        std::vector<std::uint32_t> rows;
        std::vector<HalWrite> safe_writes;
        std::vector<HalWriteResult> safe_results;
        std::vector<std::uint32_t> safe_rows;
        // The attempt of each row's write (FailSafeTable::attempt), so that
        // an answer after the row changed settles no row (D-359).
        std::vector<std::uint32_t> safe_attempts;
        std::vector<const TagValue*> safe_shown;
        std::vector<std::int64_t> safe_expiry;  // the grant's, or 0
        // The last HAL call on the channel was not FAILED: with an open
        // state, the device is usable (check 8; D-253 "for c2").
        bool hal_ok = true;
        // The open state the scan thread uses: `served.state`, or the one
        // taken over from `served.slot`; null while the channel is not open.
        // On a helper channel it only marks the channel open: the scan never
        // passes it to the HAL (D-359).
        HalChannelState* state = nullptr;
        // The channel's calls run on its helper, through `served.mailbox`
        // (13.1; D-359): set at the take-over from the slot's placement.
        bool on_helper = false;
        // The slot status last written to the channel's points.
        OpenStatus shown_open = OpenStatus::OPEN;
        // The diagnostics behind the system tags, each device's state and
        // epoch included (#518, D-344), and each device's demotions for the
        // main thread, one per device.
        LocalChannel local;
        std::span<DeviceHealth> health;
        // The open channel's last read_inputs failed, and the OK calls since
        // (D-344).
        bool demoted = false;
        std::uint32_t ok_streak = 0;
        // The index of the channel's first output in `uncertain_`.
        std::size_t first_uncertain = 0;
        // The channel was ended as GONE and its state handed back: the
        // state taken over next is a reopen, whose points start again
        // (13.5).
        bool gone = false;
    };

    // The channel's read; true when it posted an outcome (a READ_NOW's).
    SCADA_RT bool scan_channel(Channel& channel) noexcept;
    // The open state a HAL call of the scan thread takes: the only way the
    // engine reaches it. A helper channel's state is its helper's alone
    // (D-359), so reaching one from here is a broken invariant: the process
    // panics (coding standard, in every build), never calls the HAL with it.
    SCADA_RT static HalChannelState& scan_state(Channel& channel) noexcept;
    // What follows a read_inputs call, on the scan thread or from a helper's
    // result (D-359): `samples` and `dropped` from its sink, `times` when it
    // was answered, `duration_ns` how long it took, and `reads` the READ_NOWs
    // it answers (those kept before it was made).
    SCADA_RT bool apply_read(Channel& channel, HalStatus status,
                             std::span<const DeliveredSample> samples,
                             std::uint64_t dropped, const SampleTimes& times,
                             std::int64_t duration_ns,
                             std::size_t reads) noexcept;
    // A helper channel's cycle (13.1, 13.5; D-359), in place of the fail-safe
    // part, the orders' write and the read: the result of the exchange in
    // flight applied as the calls' own, or, with none in flight, the orders
    // picked; the rows evaluated every cycle; then, with none in flight, the
    // next request posted (the fail-safe writes due, the orders' writes and
    // the read); the staleness check. True when it posted an outcome.
    SCADA_RT bool helper_cycle(Channel& channel) noexcept;
    // One channel's work in a cycle: its orders taken, then its moving,
    // helper or scan-thread cycle. True when it posted an outcome.
    SCADA_RT bool cycle_channel(Channel& channel) noexcept;
    // A channel moving to a helper (13.1; D-410): no HAL call; the rows are
    // evaluated, so that a write due goes at the helper's first exchange;
    // the orders and READ_NOWs wait, each ended at its own expiry.
    SCADA_RT bool moving_cycle(Channel& channel, std::int64_t now) noexcept;
    // After a scan-thread channel's cycle: MOVING stored if the rule held.
    SCADA_RT static void start_move(Channel& channel) noexcept;
    // While MOVING: the main thread's answer taken, once it stored OPEN.
    SCADA_RT static void finish_move(Channel& channel) noexcept;
    // The READ_NOWs held past their expiry, ended EXPIRED (D-410).
    SCADA_RT static bool expire_reads(Channel& channel,
                                      std::int64_t now) noexcept;
    // Every fail-safe row of the channel evaluated at `now` (8.13).
    SCADA_RT void evaluate_rows(Channel& channel, std::int64_t now) noexcept;
    // A helper's result applied: the fail-safe writes, the orders' writes,
    // then the read, as if each call had just been made.
    SCADA_RT bool apply_result(Channel& channel, const HelperResult& result,
                               std::int64_t now) noexcept;
    // While an exchange is in flight: an order of it whose expiry passed is
    // answered TIMEOUT NO_RESPONSE once; its late result then answers
    // nothing more (the committee on the 107-f plan, point 4; D-359).
    // With `all`, every order of it not yet answered is (a stall).
    SCADA_RT bool expire_in_flight(Channel& channel, std::int64_t now,
                                   bool all) noexcept;
    // While an exchange is in flight, once it has been out for the stall
    // bound (13.1, 0.38; D-359): applied once as a failed read_inputs
    // (D-344), its orders not yet answered TIMEOUT NO_RESPONSE, the
    // READ_NOWs it carried answered as after a failed read. The rows stay
    // PENDING and no refusal is counted (8.13). Its late result is applied
    // for what it says.
    SCADA_RT bool stall(Channel& channel, std::int64_t now) noexcept;
    // While an exchange is in flight: each order taken and not in it is
    // checked for what cannot change before it is picked, its expiry and
    // its device's state and epoch (8.2 check 11, 3.5), and ended at once if
    // refused, so that an order is not held for a stalled helper (D-359).
    // The places of the batch and of `dropped` (the orders the stop claimed
    // at the post) in `pending` are kept, and neither is swept.
    SCADA_RT static bool sweep_pending(Channel& channel,
                                       std::int64_t now) noexcept;
    // While stopping with an exchange in flight (D-420, A1): the orders
    // waiting behind it, the writes of `pending` in neither the batch nor
    // `dropped` and the READ_NOWs past `posted_reads`, ended at once by
    // `stop_refusal`, nothing sent. The places of the batch and of `dropped`
    // are kept. True when it posted an outcome.
    SCADA_RT bool refuse_waiting(Channel& channel) noexcept;
    // Order `index` of `pending` removed, the places of the batch and of
    // `dropped` after it moved down by one. Within the capacity.
    SCADA_RT static void erase_pending(Channel& channel,
                                       std::size_t index) noexcept;
    // Whether a helper channel still holds an order of an exchange or an
    // answer not posted (D-420, A2): a batch entry not answered, a claim
    // of the stop in `dropped`, READ_NOWs posted, or an order still held.
    SCADA_RT [[nodiscard]] static bool helper_orders_out(
        const Channel& channel) noexcept;
    // Of those, the exchange's own: a batch entry not answered, or READ_NOWs
    // posted.
    SCADA_RT [[nodiscard]] static bool exchange_orders_out(
        const Channel& channel) noexcept;
    // With no exchange in flight: the next request, the fail-safe writes due
    // (their lines left out of the orders' writes, 13.5), the orders' writes
    // and the read, posted at `now`.
    SCADA_RT void post_request(Channel& channel, std::int64_t now) noexcept;
    // Whether `status`, the answer of a HAL call on the open `channel`,
    // ends it: GONE, on a channel whose state came through its slot, a
    // helper's included (D-406), whose helper let the state go before the
    // answer the scan took.
    SCADA_RT [[nodiscard]] static bool ends_gone(const Channel& channel,
                                                 HalStatus status) noexcept;
    // A HAL call that answered GONE (ends_gone; 13.5; D-346, D-351): its
    // devices CONNECTING, a new epoch each, its points 5.2's ABSENT, each
    // APPLIED fail-safe row PENDING again (`level_unknown`), no HAL call
    // from now on, and the state handed back to the main thread; then a
    // READ_NOW held is answered (`reads`, the first so many held: every
    // one, since none can reach the device now). True when it posted an
    // outcome.
    SCADA_RT bool end_gone(Channel& channel, std::size_t reads) noexcept;
    // A HAL call of `channel` that took `duration_ns`: above
    // SLOW_HAL_CALL_NS it is counted, and on a scan-thread channel whose
    // rule is armed it enters 13.1's window, which sets `move_wanted` once
    // SLOW_CALLS_TO_MOVE of them fall within SLOW_WINDOW_CYCLES (D-410).
    SCADA_RT void note_call(Channel& channel,
                            std::int64_t duration_ns) noexcept;
    // scan_engine_fail_safe.cpp. The requests of the stop and the
    // generation limit; the cycle's fail-safe part; the target's tag and
    // `<output>.failsafe` after it.
    // create()'s parts: a device's fail-safe rows and budgets, and the
    // order link's buffers and first device states. May throw bad_alloc.
    Status add_fail_safe_rows(Channel& channel, std::uint32_t channel_index,
                              std::uint32_t device, FailSafeBudgets* budgets,
                              std::vector<const CompiledOutput*>& row_outputs);
    static void prepare_link(Channel& channel);
    // create()'s part: the diagnostics of the channel and its devices.
    static void prepare_local(Channel& channel);
    // Publishes each device of the channel: DISABLED for one the
    // configuration disables (3.5; check 8), `open` for the others.
    SCADA_RT static void publish_devices(Channel& channel,
                                         DeviceStatus open) noexcept;
    // Publishes `state` for `device` of the channel if it changed (D-344):
    // its epoch moves, and the order link's atomic and the tag are written,
    // the atomic first when the device gets worse, the tag first when it
    // becomes RUNNING, so that no reader sees it usable before it is.
    SCADA_RT static void set_device_state(Channel& channel,
                                          std::uint32_t device,
                                          DeviceStatus state) noexcept;
    // A HAL call of the open channel failed, `read_inputs` or
    // `write_outputs` (3.5; D-344): its devices DEMOTED, if they are not,
    // and the count of OK reads starts again.
    SCADA_RT static void demote(Channel& channel) noexcept;
    // Keeps what one write of a call left on its line (`Channel::written`).
    SCADA_RT static void keep_written(Channel& channel, const HalWrite& write,
                                      HalWriteResult result) noexcept;
    // After a write_outputs or set_safe_state call that sent `writes`: one
    // request for each device with a line in it, and one error for each with
    // a line not written OK (11.1; D-355).
    SCADA_RT static void count_writes(Channel& channel, HalStatus status,
                                      std::span<const HalWrite> writes,
                                      std::span<const HalWriteResult> results,
                                      std::int64_t sent_ns) noexcept;
    // After a read_inputs call of an open channel: the counters of each
    // device it reads, and its state by the hysteresis of D-344.
    SCADA_RT static void note_read(Channel& channel, HalStatus status,
                                   std::int64_t duration_ns,
                                   const SampleTimes& times) noexcept;
    // The start of a channel's cycle: takes over a state handed over
    // through its slot, or writes its points BAD at a change of the slot's
    // status (13.5; D-254).
    SCADA_RT void adopt(Channel& channel) noexcept;
    // At the take-over of a reopened state (13.5; the committee on #525,
    // D-351): each output's row told of the reopen (FailSafeTable::
    // reopened), the target of an output the open requested at its safe
    // value shown as that write's, and that of any other output at the level
    // the open found (D-411), or BAD with NOT_INIT when it is not known,
    // with its reopen counted for the main thread.
    SCADA_RT void reopen_outputs(Channel& channel,
                                 const ChannelSlot& slot) noexcept;
    // At any other take-over: each output whose level the open found, and
    // holds, shown at it (D-411); every other target is left as it is.
    SCADA_RT void show_found(Channel& channel,
                             const ChannelSlot& slot) noexcept;
    // The target of `output` of `device` at the level the open found; false,
    // with nothing written, when none was found or no value stands for it.
    SCADA_RT bool show_level(Channel& channel, const ChannelSlot& slot,
                             std::uint32_t device,
                             const CompiledOutput& output) noexcept;
    // The HANDED take-over (D-404): each output seeded shows its target as
    // the previous generation left it; the seeds are taken.
    SCADA_RT void show_seeds(Channel& channel, ChannelSlot& slot) noexcept;
    // Writes the target `point_index` of `device` BAD with NOT_INIT, as
    // before any write: a level not known (reopen_outputs).
    SCADA_RT void show_not_init(Channel& channel, std::uint32_t device,
                                std::uint32_t point_index) noexcept;
    SCADA_RT void fail_unopened(Channel& channel, OpenStatus status) noexcept;
    SCADA_RT void take_fail_safe_requests(std::int64_t now) noexcept;
    SCADA_RT void take_shutdown(std::int64_t now) noexcept;
    SCADA_RT void take_end(std::int64_t now) noexcept;
    SCADA_RT void publish_stop() noexcept;
    [[nodiscard]] SCADA_RT bool stop_rows_settled() const noexcept;
    SCADA_RT bool fail_safe_cycle(Channel& channel, std::int64_t now) noexcept;
    // True when a GONE ended the channel and that posted an outcome.
    SCADA_RT bool send_safe_writes(Channel& channel, std::int64_t now) noexcept;
    // send_safe_writes' parts (D-359): the rows' writes due into
    // `safe_writes` with their rows, attempts, shown values and grants; and
    // the answer of a set_safe_state call with `safe_results` filled (a
    // GONE keeps the results it set, D-351).
    SCADA_RT void build_safe_writes(Channel& channel,
                                    std::int64_t now) noexcept;
    SCADA_RT void apply_safe(Channel& channel, HalStatus status,
                             std::int64_t first_sent, std::int64_t last_sent,
                             std::int64_t duration_ns) noexcept;
    SCADA_RT void publish_fail_safe_states(Channel& channel) noexcept;
    // carry_from's part for the devices: each takes its old device's state
    // and counts, by the plan's pairing or, with none, by name.
    static void carry_devices(Channel& channel, const Channel& before,
                              const EngineCarry& each) noexcept;
    // carry_from's part for the fail-safe rows: each output kept on its
    // line takes its old output's row (FailSafeTable::carry); a new output
    // keeps its new row.
    void carry_rows(const ScanEngine& old, const Channel& channel,
                    const Channel& before, const EngineCarry& each) noexcept;
    // The row of the output on point `point` of `channel` (its index in the
    // channel), NO_FAIL_SAFE_ROW for none.
    [[nodiscard]] static std::uint32_t row_at_point(
        const Channel& channel, std::uint32_t point) noexcept;
    SCADA_RT [[nodiscard]] static std::uint32_t row_of(
        const Channel& channel, std::uint32_t device,
        std::uint32_t output) noexcept;
    SCADA_RT [[nodiscard]] static bool line_has_safe_write(
        const Channel& channel, std::uint32_t line) noexcept;
    // scan_engine_orders.cpp. Each returns whether it posted an outcome.
    // pick_orders checks the orders and keeps those to be written this
    // cycle in `batch`, unclaimed; write_orders claims and writes them.
    // take_read keeps a READ_NOW for the cycle's read, or refuses it;
    // answer_reads answers the first `count` of those kept from the samples
    // of an OK read (none for a failed one), and drops them: a helper's read
    // answers only those taken before its request was posted (D-359).
    SCADA_RT bool take_orders(Channel& channel, std::int64_t now) noexcept;
    SCADA_RT bool take_read(Channel& channel, const Order& order,
                            std::int64_t now) const noexcept;
    SCADA_RT static bool answer_reads(Channel& channel,
                                      std::span<const DeliveredSample> samples,
                                      std::size_t count) noexcept;
    SCADA_RT bool pick_orders(Channel& channel, std::int64_t now) noexcept;
    SCADA_RT bool write_orders(Channel& channel) noexcept;
    // write_orders' parts: claim the batch into `writes`, and settle and
    // answer each written order.
    SCADA_RT void batch_writes(Channel& channel) noexcept;
    // The answer of a write_outputs call with `results` filled (the scan's
    // own, or a helper's, D-359), then the batch and the orders the stop
    // took leave the queue.
    SCADA_RT bool apply_writes(Channel& channel, HalStatus status,
                               std::int64_t first_sent, std::int64_t last_sent,
                               std::int64_t duration_ns) noexcept;
    SCADA_RT bool answer_writes(Channel& channel, HalStatus status,
                                std::int64_t first_sent,
                                std::int64_t last_sent) noexcept;
    // The stop's refusal (A-2 of D-254): while stopping, no order is
    // written, and each is ended ABORTED NOT_STARTED with nothing sent;
    // none otherwise. The one rule for the pick and for the orders waiting
    // behind a helper's exchange (D-420, A1).
    SCADA_RT [[nodiscard]] std::optional<Answer> stop_refusal() const noexcept {
        if (!stopping_) {
            return std::nullopt;
        }
        return Answer{.status = SCADA_RESULT_ABORTED,
                      .reason = Reason::NOT_STARTED};
    }
    // The refusal of order `order`, nothing sent: claimed, then ended with
    // `answer`; nothing when the stop claimed it first. True when posted.
    SCADA_RT static bool refuse(Channel& channel, const Order& order,
                                const Answer& answer) noexcept;
    // The answer of an order whose first byte may not leave now, or none.
    SCADA_RT [[nodiscard]] static std::optional<Answer> check_order(
        Channel& channel, const Order& order, std::int64_t now_ns) noexcept;
    // The tag of an order's target after its write (8.10; 13.2, 0.16), and
    // of any target, given the value an OK shows (fail-safe writes too).
    SCADA_RT void settle_target(Channel& channel, const Order& order,
                                HalWriteResult result) noexcept;
    SCADA_RT void settle_point(Channel& channel, std::uint32_t device,
                               std::uint32_t point_index, HalWriteResult result,
                               const TagValue& written) noexcept;
    // Whether a write's result shows the HAL and the channel disagree.
    SCADA_RT static void note_result(Channel& channel, HalStatus status,
                                     HalWriteResult result) noexcept;
    SCADA_RT void deliver(Channel& channel,
                          std::span<const DeliveredSample> samples,
                          const SampleTimes& times) noexcept;
    // Writes COMM_FAIL to every input point, or with `only_missing` to
    // those the scan's OK read left out; returns how many it wrote.
    SCADA_RT std::uint64_t fail_inputs(Channel& channel,
                                       const SampleTimes& times,
                                       bool only_missing) noexcept;
    SCADA_RT void check_staleness(Channel& channel,
                                  std::int64_t now_mono_ns) noexcept;
    SCADA_RT void write(Channel& channel, std::uint32_t index) noexcept;

    const Hal* hal_;
    const Clock* clock_;
    std::vector<Channel> channels_;
    // Sized once in create() and never resized: atomics cannot move.
    std::vector<Counters> counters_;
    std::vector<DeviceHealth> health_;  // every device of every channel
    std::vector<DeliveredSample> samples_;
    ProcessedSample processed_{};
    std::atomic<std::uint64_t> wake_errors_{0};
    // The stop (D-254): set by the scan thread when it takes the request.
    bool stopping_ = false;
    bool shut_down_ = false;  // the stop signal taken: every output ends
    // (taken << 1) | settled, as `stop_progress` reads it: one word, so that
    // a settled never comes from another cycle than its taken (D-419).
    std::atomic<std::uint64_t> stop_word_{0};
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    // Scan thread: every request up to this number has been applied.
    std::uint64_t taken_ = 0;
    // The fail-safe table and its rows (D-272): where each row is, the
    // state last written to its `<output>.failsafe` (8 for none yet, so the
    // first cycle writes every row) and the state published to any thread.
    std::unique_ptr<FailSafeTable> table_;
    std::vector<FailSafePlace> places_;
    // Each row's budget slot or NO_BUDGET, and whether a cycle asked for
    // a grant, so that the command thread is woken (D-272).
    FailSafeBudgets* budgets_ = nullptr;
    std::vector<std::uint32_t> slot_of_row_;
    bool budget_asked_ = false;
    bool slow_rule_armed_ = false;
    std::atomic<std::uint64_t> cycles_{0};
    std::vector<std::uint8_t> shown_;
    // Sized once in create() and never resized: atomics cannot move.
    std::vector<std::atomic<std::uint8_t>> published_;
    // Each output's reopens at hold (uncertain_reopens), every channel's
    // outputs in turn from its `first_uncertain`; sized once in create().
    std::vector<std::atomic<std::uint64_t>> uncertain_;
    std::atomic<std::uint64_t> failures_{0};
    // Each request kind: the number of the one not yet taken, 0 for none.
    // The numbers come from `next_request_`, in the order asked (D-419).
    [[nodiscard]] std::uint64_t next_request() noexcept {
        return next_request_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    std::atomic<std::uint64_t> next_request_{0};
    // The highest number whose request is fully posted: stored after its
    // slot, and read by the scan thread before it takes any slot, so that
    // `taken_` never passes a request it did not see (C++ on PR 703).
    std::atomic<std::uint64_t> posted_{0};
    std::atomic<std::uint64_t> shutdown_requested_{0};
    std::atomic<std::uint64_t> generation_requested_{0};
    std::atomic<std::uint64_t> end_cancelled_{0};
    // The rows of `request_channel_end`, written before its number; and
    // the number until the scan thread takes it.
    std::vector<std::uint8_t> end_rows_;
    std::atomic<std::uint64_t> end_requested_{0};
    bool ending_ = false;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SCAN_ENGINE_H
