#ifndef SCADA_DRIVER_CHANNEL_ENGINE_H
#define SCADA_DRIVER_CHANNEL_ENGINE_H

// The exchanges of one channel worker (driver interface contract 6.2, 7.1
// to 7.5): connects with the `reconnect` back-off, takes the scheduler's
// choices, sends each request over the transport and waits for its answer
// with the two-stage deadline of 7.1, retries, classifies the outcome,
// counts failures toward demotion, probes demoted devices, applies the
// closing rules of 7.3 and the quiet time of 7.2, and turns every answer
// into tag writes through the processing of contract 5 (process_sample),
// with STALE checked at every transaction boundary (7.5).
//
// Orders: the engine executes writes (8.3 to 8.7; D-180) that the worker
// adds, each an output's list of writes run as an exclusive sequence, and
// ends each through the worker's OrderHost; select and operate (slice 7)
// and READ_NOW (6b-3) are still to come. Identity checks and device
// restarts (7.6) are here (D-147). The counts behind the system tags (11.1)
// are kept here and published by the worker (D-146). Review by a person:
// the order path is command handling.

#include "scada/common/large_allocator.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/identity.h"
#include "scada/driver/identity_run.h"
#include "scada/driver/protocol.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/scheduler.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/transport.h"
#include "scada/driver/write_outcome.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

namespace scada::driver {

// Where the engine's tag writes go: the channel's tag owner (5.1, 3.5).
// The most samples one delivery of `channel` holds: the engine's sink, the
// largest of a request's points and a device's points (a chain publishes at
// most its device's points). A tag writer sizes its pending STRING writes
// from it (#293, D-237).
[[nodiscard]] std::size_t delivery_capacity(
    const CompiledChannel& channel) noexcept;

class TagSink {
public:
    TagSink() = default;
    TagSink(const TagSink&) = delete;
    TagSink& operator=(const TagSink&) = delete;
    TagSink(TagSink&&) = delete;
    TagSink& operator=(TagSink&&) = delete;
    virtual ~TagSink() = default;

    // Point `point` of `device` is written as `sample` says (its own tag
    // when `write_tag`, then its bits).
    SCADA_RT virtual void write_point(
        std::uint32_t device, std::uint32_t point,
        const ProcessedSample& sample) noexcept = 0;

    // `sys.dev.<device>.state` (3.5) changed.
    SCADA_RT virtual void device_state(std::uint32_t device,
                                       DeviceStatus state) noexcept = 0;

    // `<output>.failsafe` (DI 8.13.3, CS 12.5) of output `output` of
    // `device` now reads `state`: 0 NONE, 1 APPLIED, 2 PENDING, 3 FAILED.
    // Written by the thread that writes the output's target, within a
    // delivery. A sink without the tag ignores it (D-272).
    SCADA_RT virtual void fail_safe_state(std::uint32_t /*device*/,
                                          std::uint32_t /*output*/,
                                          std::int64_t /*state*/) noexcept {}

    // The writes between these two calls are the samples of one delivery,
    // in order (DI 5.3): several samples of one point there are that many
    // writes and change entries (conformance test 6; #293, D-237). An
    // engine step makes at most one delivery. A sink that writes at once
    // ignores them.
    SCADA_RT virtual void delivery_begins() noexcept {}
    SCADA_RT virtual void delivery_ends() noexcept {}

    // Within a delivery, before a sample of a STRING point is processed
    // (D-238): `text_bytes` is the byte count of its decoded text when it
    // is a VALUE sample within the device's decoded-text bound, or NO_TEXT
    // when its processing leaves the point's text as it is. A sink that
    // holds a view of a point's text copies it here, before it changes.
    static constexpr std::size_t NO_TEXT = SIZE_MAX;
    SCADA_RT virtual void sample_begins(std::uint32_t /*device*/,
                                        std::uint32_t /*point*/,
                                        std::size_t /*text_bytes*/) noexcept {}

    // `sys.drv.<channel>.state` (11.1) changed. It is called before a
    // connect is begun, so a sink that wants CONNECTING seen while the
    // connect blocks wakes its readers here. Called only from the exchange,
    // which is not real-time (DI 2.5). A sink without the tag ignores it.
    virtual void channel_link(ChannelLink /*link*/) noexcept {}
};

// An order the worker hands the engine (8.1; D-180): its target output, the
// list it sends and the raw value its VALUE steps carry (8.4), the
// request's expiry, and the device's epoch that check 8 read. A READ_NOW
// (8.14; D-183) names a point instead and sends no list.
struct EngineOrder {
    std::uint64_t ticket = 0;    // unique among the orders of the channel
    std::int64_t expiry_ns = 0;  // monotonic
    std::uint64_t epoch = 0;
    std::uint64_t pattern = 0;  // `width` bits
    std::uint32_t device = 0;
    std::uint32_t output = 0;  // an index into the device's outputs
    std::uint32_t point = 0;   // a READ_NOW's: an index into its points
    OrderList list = OrderList::VALUE;
    std::uint8_t width = 0;
    bool read_now = false;
    // An AUTO request's order: check 6 again right before its first byte
    // (8.2 check 11, R-21).
    bool auto_source = false;
    // The value the device holds after the write (OrderValue::written).
    TagValue written{};
};

// How an order ended: its result, whether a first byte of it was sent and
// when, and when its last step was sent (monotonic): the write limits
// count at the first byte (8.9), a readback is fresh after the last (#104;
// D-180).
struct OrderEnd {
    std::uint64_t ticket = 0;
    Answer answer{};
    std::int64_t first_sent_ns = 0;
    std::int64_t last_sent_ns = 0;
    bool sent = false;
};

// The worker's side of the orders (D-180). Called on the worker's thread
// only, never waiting.
class OrderHost {
public:
    OrderHost() = default;
    virtual ~OrderHost() = default;
    OrderHost(const OrderHost&) = delete;
    OrderHost& operator=(const OrderHost&) = delete;
    OrderHost(OrderHost&&) = delete;
    OrderHost& operator=(OrderHost&&) = delete;

    // The epoch of `device` as the worker publishes it (DeviceView).
    SCADA_RT [[nodiscard]] virtual std::uint64_t epoch(
        std::uint32_t device) const noexcept = 0;
    // Claims order `ticket` right before its first byte, or before its end
    // when nothing of it is sent. False when the stop took it first: then
    // nothing of it is sent, and it is not ended.
    SCADA_RT [[nodiscard]] virtual bool claim(
        std::uint64_t ticket) noexcept = 0;
    // Check 6 for an AUTO order of `output` (an index into `device`'s
    // outputs) under the configuration running now, its panel input read
    // now (8.2 check 11, R-21). False fails the order closed.
    SCADA_RT [[nodiscard]] virtual bool auto_allowed(
        std::uint32_t device, std::uint32_t output) noexcept = 0;
    // The end of a claimed order, once.
    SCADA_RT virtual void ended(const OrderEnd& end) noexcept = 0;
};

// Counts of the engine, for the diagnostics of 11.1 and for the tests.
// What a connection kept across a generation change carries to the next
// engine (D-226): the counts of its system tags `connects` and
// `refused_connects`, which do not move, and its transaction counter, so
// that no id of an earlier request is used again on it.
struct KeptState {
    std::uint64_t connects = 0;
    std::uint64_t refused = 0;
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    ChannelState channel_state{};
};

struct EngineCounts {
    std::uint64_t requests = 0;      // frames sent
    std::uint64_t timeouts = 0;      // attempts with no answer in time
    std::uint64_t broken = 0;        // broken answers
    std::uint64_t retries = 0;       // attempts beyond the first
    std::uint64_t connects = 0;      // successful connects
    std::uint64_t refused = 0;       // connects the peer refused
    std::uint64_t losses = 0;        // connections lost (all devices failed)
    std::uint64_t own_closes = 0;    // closes the driver made itself (7.3)
    std::uint64_t resumed = 0;       // own closes followed by a quick reconnect
    std::uint64_t stale_frames = 0;  // frames of other requests dropped
    std::uint64_t chain_overflows = 0;  // chains too long for their buffer
    std::uint64_t jams = 0;   // serial lines never quiet before a send (G3)
    std::uint64_t rests = 0;  // dead blocks of live devices put to rest (G8)
    std::uint64_t early_verdicts = 0;  // COMM_FAIL before the retries (J2)
};

// An event of a device, for the log (11.3; D-147, D-149): noted by the
// engine, taken by the worker after each step.
enum class DeviceEvent : std::uint8_t {
    MISMATCH = 0,  // a check failed (with `refuse` or `warn`)
    MATCH,         // a device in MISMATCH matched again
    RESTART,       // a restart of the device's unit was detected
    DEMOTED,       // the device was demoted (7.4)
    RECOVERED,     // a demoted device answered and is no longer demoted
    // Points of the device are absent (5.2): the first answer that said so
    // since the connect, once per connection; `check` holds its points.
    POINT_ABSENT,
    // An answer of the device gave its STRING VALUE samples more decoded
    // text than its bound (5.1, D-238): the first time, once per device;
    // `check` holds the bound.
    TEXT_OVER_BOUND,
    // The device refuses service: it entered REFUSING (7.4; DI 0.19,
    // D-278), once per episode.
    REFUSING,
    // A refusing device answered and is no longer REFUSING.
    SERVING,
    // A write's answer echoed another address, value or quantity than the
    // request's (DI 0.20, D-285); `echo` holds the last one's fields.
    ECHO_MISMATCH,
    // A whole frame that answers no request of the device was dropped
    // (STALE, 7.2; DI 0.26): `expected_unit` and `received_unit` hold the
    // last one's.
    STALE_FRAME,
    // A read of a `side_effect` range timed out on a serial line, where
    // nothing can be closed: its flags may be lost (7.3; DI 0.33, D-322).
    // `lost` holds the last one's space and addresses.
    SIDE_EFFECT_LOST,
    // A VALUE sample's kind was not its point's raw type, a protocol fault
    // refused BAD (5.1, D-376): the first time, once per device;
    // `check` holds the point and `reason` the sample's RawKind.
    SAMPLE_KIND,
};
inline constexpr std::size_t DEVICE_EVENTS = 13;

// The range of a request whose answer was lost: its address space (the
// protocol's, `FrameProtocol::space_name`) and first and last address.
struct LostRange {
    std::uint32_t space = 0;
    std::uint64_t first = 0;
    std::uint64_t last = 0;

    friend bool operator==(const LostRange&, const LostRange&) = default;
};

// The answers of a device that carry a protocol code (`raw` of 2.2), per
// code, for the record `driver-device-exception` (11.3; DI 0.28, D-306):
// one slot for each of the codes 01 to 0B, the codes Modbus defines, and
// slot 0 for every other code, which keeps the latest such code.
inline constexpr std::size_t EXCEPTION_SLOTS = 12;

// The slot of protocol code `raw`, which is not 0.
[[nodiscard]] constexpr std::size_t exception_slot(std::uint16_t raw) noexcept {
    return raw >= 1 && raw < EXCEPTION_SLOTS ? raw : 0;
}

// The answers of one slot since the worker last took them.
struct ExceptionCount {
    std::uint16_t code = 0;  // the slot's code; slot 0: the latest one's
    std::uint64_t count = 0;

    friend bool operator==(const ExceptionCount&,
                           const ExceptionCount&) = default;
};

// An event of the channel's connection, for the log (11.3; D-149).
enum class ChannelEvent : std::uint8_t {
    LOST = 0,  // the connection is lost: every device CONNECTING (7.3)
    // A connect failed: refused, timed out, unreachable or a port that
    // would not open, with its reason (the lead's interim ruling, D-149).
    REFUSED,
    CLOSED,  // the driver closed the connection itself (7.3)
    // A serial port opened, with its RS-485 settings: the record
    // `driver-serial-rs485` (11.3; 0.27). Its path is the transport's
    // (`serial_port`), not the record's: it may be longer than `text`.
    SERIAL_OPENED,
};
inline constexpr std::size_t CHANNEL_EVENTS = 4;

// Why a connection was lost or closed, or a connect failed:
// `EventRecord::reason` of a LOST, CLOSED or REFUSED event (D-149).
enum class CloseReason : std::uint8_t {
    PEER = 0,     // the peer closed it, or it failed
    TIMEOUTS,     // a run of time-outs spanning every live unit
    NOT_RESUMED,  // the driver's own close was not followed by a reconnect
                  // in time
    PARTIAL,      // a frame not taken whole: a send cut off mid-frame, or
                  // a read's answer that stopped part-way (a write's is
                  // BROKEN)
    BROKEN,       // a broken answer on a stream
    SIDE_EFFECT,  // a side-effect read that failed
    // A connect that failed (REFUSED events).
    REFUSED,      // the peer refused it
    TIMED_OUT,    // no connection within `connect_timeout`
    UNREACHABLE,  // a stream's connect failed otherwise (no route, ...)
    OPEN_FAILED,  // a serial port that would not open
    // A reload changed the channel's endpoint (DI 12; D-216).
    RECONFIGURED,
    // A write sent whole and not answered within its `write_timeout`, closed
    // on a stream so that it cannot arrive late (7.3; #403). Last, so that
    // the values above keep their numbers.
    WRITE_TIMEOUT,
    // A serial port that would not open for want of permission (EACCES,
    // EPERM): its text names the install option that gives the driver
    // units the port's group (#106, r-3c; D-288).
    NO_ACCESS,
};

// The events of one kind since they were last taken: how many, and the last
// one's details.
struct EventRecord {
    std::uint64_t count = 0;
    std::int64_t time_ns = 0;  // the wall clock at the last one
    // MISMATCH: the MismatchReason and the first failing check.
    std::uint8_t reason = 0;
    std::uint32_t check = 0;
    // MISMATCH: the check's value; MATCH: the identity text.
    std::array<char, TAG_STRING_MAX_BYTES> text{};
    std::size_t length = 0;
    // ECHO_MISMATCH: what the write sent and what its answer echoed.
    WriteEcho echo{};
    // STALE_FRAME: the unit id of the request waited for, and that of the
    // frame dropped when the protocol gave one (FrameState).
    std::uint32_t expected_unit = 0;
    std::optional<std::uint32_t> received_unit = std::nullopt;
    // SERIAL_OPENED: the port's RS-485 settings.
    Rs485 rs485{};
    // SIDE_EFFECT_LOST: the lost request's range.
    LostRange lost{};
    // The fields above (from `time_ns` on) hold an event's details. False
    // when none could be read: the record then gives only the count, and
    // the log leaves REASON, CHECK and VALUE out (PR 177 S4).
    bool has_details = false;
};

class ChannelEngine {
public:
    // The answer to wait for when nothing is to be done until an order
    // arrives.
    static constexpr std::int64_t NEVER =
        std::numeric_limits<std::int64_t>::max();
    // How long quiet times may keep finding bytes before a send: then the
    // line counts as jammed, one is counted in `jams`, and requests are sent
    // again without waiting until a discard finds the line quiet (G3, J6).
    // 5 s at any bit rate and `turnaround`: longer than the longest answer
    // at 1,200 bit/s (255 bytes: 2.3 s).
    static constexpr std::int64_t JAM_NS = 5'000'000'000;

    // Allocates every buffer, sized for `channel`, which must outlive the
    // engine, as must `protocol`, `transport`, `clock` and `tags`. Every
    // enabled device starts CONNECTING, its points not initialised. A
    // channel the scheduler refuses (Scheduler::check), keys out of range (a
    // back-off or time-out not above 0, CS refuses them), or a device whose
    // protocol gives no frame size, gives an engine whose `status` is that
    // error and which never connects.
    ChannelEngine(const CompiledChannel& channel, const FrameProtocol& protocol,
                  Transport& transport, Clock& clock, TagSink& tags);
    // The same with every device's caps given, one per device of
    // `channel`, in order: `FrameProtocol::device_caps` runs on the main
    // thread (DI 2.3), and the worker builds its engine with what the main
    // thread asked. Fewer caps than devices gives an engine whose `status`
    // is INVALID_ARGUMENT.
    // `publish` false: the engine of a reload, built on the main thread,
    // publishes no device state until its `take_over` (D-216).
    ChannelEngine(const CompiledChannel& channel, const FrameProtocol& protocol,
                  Transport& transport, Clock& clock, TagSink& tags,
                  std::span<const DeviceCaps> caps, bool publish = true);

    // Takes `stored`, the value point `point` of device `device` holds in
    // the tag database after the writes of 9.1, as its last value
    // (seed_point_state, review M4). `substituted`: the stored value carries
    // SUBSTITUTED (review R1 of #157). Out of range is ignored. Called once,
    // before the first step.
    void seed_point(std::uint32_t device, std::uint32_t point,
                    const TagValue& stored, bool substituted = false) noexcept;

    [[nodiscard]] Status status() const noexcept { return status_; }

    // A reload (DI 3.2, 12; D-216), on the worker at a boundary: this
    // engine, built for the channel's new configuration with `publish`
    // false, its order host set, and the clock and sink of `old`, takes
    // `old`'s run-time objects as `carry` maps them by name. `old` must
    // have no order in progress (`order_in_progress`): its queued orders
    // each end once, ABORTED NOT_STARTED when their output's row ends or
    // their device was reset (the lead's B2), or are queued here at their
    // output's new place, with the raw value checked before (the row of an
    // output whose conversion changed ends it). Kept: the connection and
    // its state, the failure tracker's devices (demotion and back-off kept
    // on a live row, reset on a reset row), the scheduler's timing, each
    // point's state by name (STALE timers, a counter's previous value),
    // every count. A reset device starts again, its points written
    // NOT_INIT; a disabled one has them written so and `state` 0. With
    // `carry.reconnect`, or another transport than `old`'s, this engine
    // connects at once, as after its own close (7.3); `old`'s transport is
    // left open for its host to close in order (FIN), off the worker's loop
    // (D-218: the worker hands it back to the main thread). A chain, a retry, a
    // pending verdict, an identity round and the read-backs of outputs that end
    // are not kept. `old` is left without orders and marked taken: its `step`
    // does nothing from then on. Refused, false and nothing changed, while
    // `old.order_in_progress()` (a write list half sent must neither start
    // again at its first step nor be answered NOT_STARTED; the caller tries
    // again at the next boundary), when `old` was taken already, or when
    // `carry.reconnect` comes with `old`'s own transport (a reconnect needs
    // the new endpoint's transport). Copies within reserved capacity, and
    // makes no system call.
    SCADA_RT [[nodiscard]] bool take_over(ChannelEngine& old,
                                          const ChannelCarry& carry) noexcept;
    // True once another engine took this one over.
    [[nodiscard]] bool taken() const noexcept { return taken_; }

    // `order`, checked under the configuration `carry` comes from, at its
    // place in the new one: false when it may not run there (its output
    // ends, its device starts again, its point is gone; the lead's B2).
    // For an order still in the worker's ring at a take-over (D-218).
    SCADA_RT [[nodiscard]] static bool move_order(const ChannelCarry& carry,
                                                  EngineOrder& order) noexcept;

    // Where orders end; before the first `add_order`. Borrowed.
    void set_order_host(OrderHost& host) noexcept { host_ = &host; }

    // Queues an order to run in its turn (6.2). One that cannot run is
    // ended at once through the host, nothing sent: an output or device
    // out of range or a list that is empty, REJECTED NOT_SUPPORTED;
    // `max_pending_writes` already queued, REJECTED BUSY (2.4). Never
    // allocates. Needs the host.
    SCADA_RT void add_order(const EngineOrder& order) noexcept;
    // Orders queued or in progress.
    [[nodiscard]] std::size_t orders() const noexcept { return orders_.size(); }
    // True while an order whose first step was sent has a step still to
    // run: a list between its steps. The worker steps on at the stop until
    // none is, so that a started order completes (DI 10; D-181).
    [[nodiscard]] bool order_in_progress() const noexcept;
    // The stop (DI 10; the committee's MUST 5 on PR 214, D-181): from now
    // on `step` sends only the next steps of the orders in progress, none
    // of another order, no read and no keep-alive, while a list waits
    // between its steps. Never undone.
    void finish_started() noexcept {
        finishing_ = true;
        drop_read_backs();  // the stop runs no read-back (B3)
    }

    // Whether the connection may be kept for the next engine at a
    // generation change (D-226): connected, at a boundary with no order in
    // progress, and the last exchange ended with its whole answer read (no
    // read given up, no request timed out or broken, no byte of a later
    // frame held), so that nothing of this engine's exchanges can still
    // arrive on it.
    [[nodiscard]] bool idle_connection() const noexcept;
    // Starts on a connection an earlier engine kept (D-226): `transport`
    // is open and was idle (`idle_connection`). As after a connect of its
    // own (every device starts as at a connect), but nothing is counted:
    // `kept` holds the earlier engine's counts and transaction counter.
    // Whatever arrived on the connection since is dropped, without
    // blocking, right before the first send, on every transport; with
    // serial frames (a line, or over a stream) the first send also keeps
    // the quiet time, as after a bad frame (D-229). Before the first `step`,
    // once; false, and nothing changed, otherwise.
    bool start_connected(const KeptState& kept) noexcept;

    // One transaction boundary: checks staleness, applies the rules of a
    // lost connection when a close's `connect_timeout` has passed, connects
    // when due, learns of a peer's close, or takes the next choice and runs
    // its exchange to the end. Returns the monotonic time of the next step:
    // now, a later time to wait for (pacing, a due group, the back-off, the
    // quiet time, a point's `max_age`), or NEVER. Never allocates. Not
    // real-time: the transport blocks up to its deadlines and makes system
    // calls (DI 2.5).
    std::int64_t step() noexcept;

    [[nodiscard]] const FailureTracker& failures() const noexcept {
        return failures_;
    }
    [[nodiscard]] const Scheduler& scheduler() const noexcept {
        return scheduler_;
    }
    [[nodiscard]] const EngineCounts& counts() const noexcept {
        return counts_;
    }
    // The connection's transaction counter (2.2).
    [[nodiscard]] const ChannelState& channel_state() const noexcept {
        return channel_state_;
    }
    [[nodiscard]] bool connected() const noexcept { return connected_; }
    [[nodiscard]] ChannelLink link() const noexcept { return link_; }

    // The system tag counts of device `device` (11.1, D-146), an index of
    // the channel's devices; every count 0 for an index out of range.
    [[nodiscard]] const DeviceCounts& device_counts(
        std::uint32_t device) const noexcept;
    // The bytes of the decode text buffer (2.2) and of device `device`'s
    // chain text room (5.5; 0 for an index out of range), as built.
    [[nodiscard]] std::size_t text_buffer_bytes() const noexcept {
        return text_.size();
    }
    [[nodiscard]] std::size_t chain_text_bytes(
        std::uint32_t device) const noexcept {
        return device < devices_.size() ? devices_[device].chain_text.size()
                                        : 0;
    }
    // `sys.dev.<device>.response_ms`; 0 for an index out of range.
    [[nodiscard]] double response_ms(std::uint32_t device) const noexcept;
    // `sys.dev.<device>.points_absent`: its points ABSENT now; 0 for an
    // index out of range.
    [[nodiscard]] std::uint64_t points_absent(
        std::uint32_t device) const noexcept;
    // `sys.dev.<device>.identity_ok` (3.6, 11.1; D-147): the last verdict
    // of the identity check, kept while a re-check is pending; none before
    // the first, nor for a device without checks or out of range.
    [[nodiscard]] std::optional<bool> identity_ok(
        std::uint32_t device) const noexcept;
    // `sys.dev.<device>.identity`: the values the last verdict's round read,
    // cleaned and joined (D-147); empty before the first verdict.
    [[nodiscard]] std::string_view identity_text(
        std::uint32_t device) const noexcept;
    // `sys.dev.<device>.restarts` (7.6, 11.1): the restarts detected since
    // the attach; 0 for an index out of range.
    [[nodiscard]] std::uint64_t restarts(std::uint32_t device) const noexcept;
    // The events of `kind` of `device` since the last take, into `out`, and
    // forgets them; false when there were none or the device is out of
    // range. The worker hands them to the main thread's log (D-147).
    SCADA_RT bool take_event(std::uint32_t device, DeviceEvent kind,
                             EventRecord& out) noexcept;
    // The same for the channel's events of `kind` (D-149).
    SCADA_RT bool take_channel_event(ChannelEvent kind,
                                     EventRecord& out) noexcept;
    // The answers of `device` with a protocol code of exception slot `slot`
    // since the last take, into `out`, and forgets them; false when there
    // were none or `device` or `slot` is out of range (DI 0.28, D-306).
    SCADA_RT bool take_exceptions(std::uint32_t device, std::size_t slot,
                                  ExceptionCount& out) noexcept;
    // The path of the channel's serial port, whole (up to
    // SERIAL_PATH_MAX_BYTES), for SERIAL_OPENED's record; empty on a stream.
    // Valid while the engine lives.
    [[nodiscard]] std::string_view serial_port() const noexcept {
        return transport_ != nullptr ? transport_->port() : std::string_view{};
    }
    // `sys.drv.<channel>.requests_per_s`: frames sent over the last 10 s.
    [[nodiscard]] double requests_per_s(std::int64_t now_ns) noexcept {
        return request_rate_.per_second(now_ns);
    }

private:
    // How one attempt ended.
    enum class End : std::uint8_t {
        ANSWER = 1,   // a complete, decoded answer: `decoded`
        TIMEOUT,      // no byte of its answer by the first deadline
        BROKEN,       // a broken frame, an overflow, or the answer deadline
        CLOSED,       // the peer closed the connection, or it failed
        PARTIAL,      // the frame was not taken whole
        NOT_SENT,     // encode refused the request
        UNREACHABLE,  // a gateway's answer that its unit did not respond
        ABANDONED,    // the wait was given up for a stop (DI 10, R-14)
    };

    // What the bytes received so far are.
    enum class Scan : std::uint8_t { MORE = 1, COMPLETE, BROKEN };

    // An order queued or in progress (D-180): what it asked, and what of it
    // was sent and when.
    struct PendingOrder {
        EngineOrder order{};
        std::int64_t first_sent_ns = 0;
        std::int64_t last_sent_ns = 0;
        std::uint32_t steps = 0;
        bool sent = false;
        bool claimed = false;  // the host's claim was taken
        // A READ_NOW's planned request (`read_now_request`).
        std::uint32_t request = 0;
    };
    // The WRITE Requests of an output's lists (OrderList order), built at
    // start from its WriteSteps: the order path builds none (D-180).
    struct OutputWrites {
        std::array<std::vector<Request>, 3> lists;
    };

    // The order path (channel_engine_orders.cpp; D-180).
    void build_writes() noexcept;
    [[nodiscard]] const WriteList* list_of(
        const EngineOrder& order) const noexcept;
    void run_order(const Choice& choice) noexcept;
    // Sends step `step` of `pending` and waits for its answer; how it ended.
    StepEnd send_step(PendingOrder& pending, std::uint32_t step,
                      DecodeResult& decoded) noexcept;
    // Ends orders_[index] with `answer` through the host, and forgets it.
    void finish_order(std::size_t index, const Answer& answer) noexcept;
    // Takes orders_[index] out of the queue; its end, to post with `post`.
    [[nodiscard]] OrderEnd take_order(std::size_t index,
                                      const Answer& answer) noexcept;
    // What a write step's end tells the failure counts and the connection
    // (7.3, 7.4): an answer is a valid answer; a time-out, a broken answer
    // and a gateway's "cannot reach" count toward demotion. True when the
    // run of time-outs found the connection lost.
    bool count_write_end(std::uint32_t device, StepEnd end,
                         const DecodeResult& decoded,
                         std::int64_t now_ns) noexcept;
    // The connection after a write step (7.2, 7.3).
    void after_write(StepEnd end, bool lost, std::int64_t now_ns) noexcept;
    // Orders in progress when the connection closes: each ends PARTIAL,
    // its first step having been sent (8.5).
    void end_in_progress() noexcept;
    // An order ended before its first byte: claimed, then ended unsent.
    void refuse_order(std::size_t index, const Answer& answer) noexcept;
    [[nodiscard]] std::size_t find_order(std::uint64_t ticket) const noexcept;
    // The orders a new connection ended in progress (8.6 rule 3).
    void end_reconnected(std::size_t count) noexcept;
    // Orders that expire while there is no connection: COMM_FAIL, nothing
    // sent (conformance test 41). The next expiry, or NEVER.
    std::int64_t expire_unconnected(std::int64_t now_ns) noexcept;

    // After a write order ended with `answer` at `end_ns`, its write sent
    // when `sent` (channel_engine_readback.cpp; 8.10, D-183): a wo target's
    // tag shows the value written on OK, and the output's feedback on this
    // channel is read back `settle` after `end_ns`.
    void written_end(const EngineOrder& order, const Answer& answer, bool sent,
                     std::int64_t end_ns) noexcept;
    // The read-back table (the committee on 6b-3, B3): two entries per
    // output, made at start.
    void set_up_read_backs();
    // Hands the read-back that is due to the scheduler, one at a time and
    // only when no order waits or runs. The next one's due time, or NEVER.
    std::int64_t hand_read_back(std::int64_t now_ns) noexcept;
    // Runs the read-back of `ticket` (READ_BACK_TICKET set).
    void run_read_back(std::uint64_t ticket) noexcept;
    // Forgets the read-back `index`, and removes its ticket from the
    // scheduler when it was handed: at most one is ever queued there.
    void drop_read_back(std::size_t index) noexcept;
    // Forgets every read-back: a lost or closed connection, the stop.
    void drop_read_backs() noexcept;
    // The request to send now for `request` of `device`, which reads
    // `point`: itself, or its split form (6.3); `send` false when it, or
    // its split form, is known ABSENT, or it has no split form.
    [[nodiscard]] std::uint32_t request_as_now(std::uint32_t device,
                                               std::uint32_t request,
                                               std::uint32_t point,
                                               bool& send) const noexcept;
    // READ_NOW (channel_engine_reads.cpp; 8.14, D-183).
    void add_read_now(const EngineOrder& order) noexcept;
    void run_read_now(std::size_t index) noexcept;
    // How one read of a READ_NOW ended: the answer to post; `sent` once a
    // byte of it left (PR 219 S5); `split` when the device refused it whole
    // and its split form is to be sent.
    struct ReadEnd {
        Answer answer{};
        bool sent = false;
        bool split = false;
    };
    // Sends `request` of `device` once and judges its answer for a
    // READ_NOW, a probe when `probe`, its wait for the answer never past
    // `expiry_ns` (8.7; PR 219 S1).
    [[nodiscard]] ReadEnd read_once(std::uint32_t device, std::uint32_t request,
                                    bool probe,
                                    std::int64_t expiry_ns) noexcept;
    // Judges the answer `decoded` to the read of `request` (`read_once`).
    [[nodiscard]] ReadEnd read_answered(std::uint32_t device,
                                        std::uint32_t request, bool probe,
                                        const DecodeResult& decoded,
                                        std::int64_t now_ns) noexcept;
    // Counts a READ_NOW read of `sent` that ended `end` without an answer:
    // toward demotion, never the run of time-outs (the committee on 6b-3).
    // A failed probe counts nothing: the unit's back-off and its next
    // probe stand (PR 219 S1, R-12).
    void read_failed(std::uint32_t device, const Request& sent, End end,
                     bool probe, std::int64_t now_ns) noexcept;
    // After a READ_NOW probe recovered `device` with its identity check
    // pending: its answer is published nowhere, and the check reads its
    // cycle, as after a scheduled probe (D-147; PR 219 B1).
    void identity_after_probe(std::uint32_t device,
                              std::int64_t now_ns) noexcept;
    // True when a READ_NOW probed a device of `device`'s unit within the
    // last 10 s (the committee on 6b-3: per physical unit).
    [[nodiscard]] bool probed_lately(std::uint32_t device,
                                     std::int64_t now_ns) const noexcept;
    // The split form of `request` of `device` that reads `point`, if any.
    [[nodiscard]] std::optional<std::uint32_t> split_form_of(
        std::uint32_t device, std::uint32_t request,
        std::uint32_t point) const noexcept;

    struct PointRun {
        PointState state;
        bool polled = false;  // the point is in a poll group
    };

    // A planned request that keeps failing while its device answers others:
    // a dead block of a live device (review G8).
    struct RequestRest {
        std::uint8_t failures = 0;  // in a row, after retries
        bool resting = false;
        // The device's `answers` at this run's first failure.
        std::uint64_t answers_mark = 0;
        std::int64_t until_ns = 0;
        std::int64_t backoff_ns = 0;
    };

    // Members in the order that packs them best.
    // No request: a point no READ_NOW can read (DeviceRun::read_now).
    static constexpr std::uint32_t NO_REQUEST =
        std::numeric_limits<std::uint32_t>::max();
    struct DeviceRun {
        std::uint64_t answers = 0;   // its polls that answered
        std::size_t max_frame = 0;   // `DeviceCaps::max_frame_bytes`
        std::size_t text_bound = 0;  // decoded_text_bound (D-238)
        // The request whose first attempt timed out, retries pending: its
        // points are written COMM_FAIL at `verdict_ns` if they are still
        // pending then (review J2).
        std::int64_t verdict_ns = 0;
        // Large containers (D-240), sized when the engine is built; step()
        // never grows them.
        LargeVector<PointRun> points;
        LargeVector<RequestRest> rests;  // per planned request
        // Samples of a chain of companions until its last request (5.5).
        LargeVector<DeliveredSample> chain;
        // The chain text room (5.5): the text of the held STRING samples,
        // copied at the end of each answer of the chain, as the frame and
        // the text buffer hold one answer only. The device's decoded-text
        // bound once per request of its longest chain; empty for a device
        // with no STRING point in a chain.
        LargeVector<std::byte> chain_text;
        std::size_t chain_text_used = 0;
        std::uint32_t attempts = 0;  // failed attempts of the request
        std::uint32_t verdict_request = 0;
        bool any_resting = false;
        DeviceState protocol;     // the protocol's own state (2.2)
        DeviceCounts diag;        // its system tag counts (11.1)
        ResponseWindow response;  // its times to the first byte
        DeviceStatus published = DeviceStatus::DISABLED;
        bool verdict_pending = false;
        bool comm_failed = false;     // its points were written COMM_FAIL
        bool chain_overflow = false;  // the chain did not fit: not published
        // A part of the chain was busy: the rest of the chain is read, and
        // nothing of it published (P9).
        bool chain_cut = false;
        // The identity check (3.6) and the restart rules (7.6; D-147).
        std::optional<IdentityRun> identity;  // with `identify`
        std::optional<RestartWatch> restart;  // with `restart_indication`
        // Per point: the processing of identity and restart samples read in
        // an identity round, apart from the point's own state and tag (no
        // point tag is written while the check is pending, ruling item 2).
        std::vector<PointState> scratch;
        bool identity_round = false;  // a round is in progress
        // An identity read of the current cycle was answered (busy and
        // refused too): the next cycle keeps the identity floor.
        bool identity_answered = false;
        std::optional<bool> identity_ok;  // the last verdict
        std::array<char, TAG_STRING_MAX_BYTES> identity_text{};
        std::size_t identity_length = 0;
        std::uint64_t restarts = 0;
        // Per DeviceEvent: since the worker last took them.
        std::array<EventRecord, DEVICE_EVENTS> events{};
        // Per exception slot: since the worker last took them (D-306).
        std::array<ExceptionCount, EXCEPTION_SLOTS> codes{};
        bool logged_demoted = false;   // a DEMOTED event not yet RECOVERED
        bool logged_refusing = false;  // a REFUSING event not yet SERVING
        bool absent_noted = false;     // POINT_ABSENT since the connect
        bool text_noted = false;       // TEXT_OVER_BOUND, once (D-238)
        bool kind_noted = false;       // SAMPLE_KIND, once (D-376)
        // When a READ_NOW last probed it (monotonic), or none (8.14).
        std::optional<std::int64_t> read_probe_ns;
        // Per point, the request a READ_NOW of it sends, found once at the
        // start (`read_now_request`; PR 219 S10); NO_REQUEST: none.
        LargeVector<std::uint32_t> read_now;
    };

    // The exchange and the connection: not real-time, since they reach the
    // transport (DI 2.5); the processing they call is.
    std::int64_t try_connect(std::int64_t now_ns) noexcept;
    // The state of a fresh connection, after `try_connect`'s or a kept
    // one's (`start_connected`).
    void begin_connection() noexcept;
    // Drops what a kept connection received before this engine's first
    // send (D-226); nothing after that send.
    void drain_kept() noexcept;
    void lose(std::int64_t now_ns) noexcept;
    void apply_loss(CloseReason reason) noexcept;
    // The reason of a failed connect's record.
    [[nodiscard]] CloseReason connect_failure(IoStatus status) const noexcept;
    void close_own(std::int64_t now_ns, bool lost, CloseReason reason) noexcept;
    void next_connect_after_backoff(std::int64_t now_ns) noexcept;
    End attempt(const Choice& choice, DecodeResult& decoded) noexcept;
    // `cap_ns`: no deadline of the wait is later (a write's expiry, 8.7).
    // `device`: the device the request is for, named by a stale frame's
    // record.
    End wait_answer(std::uint32_t device, const Request& request,
                    const Attempt& sent, std::size_t request_bytes,
                    std::size_t expected_max, std::int64_t timeout_ns,
                    std::size_t& have, std::size_t& frame_bytes,
                    std::int64_t cap_ns = NEVER) noexcept;
    void exchange(const Choice& choice) noexcept;
    void answered(const Choice& choice, const DecodeResult& decoded) noexcept;
    // The samples of an answer to the whole request (ABSENT, SPLIT,
    // DEVICE_INVALID) in the sink; false when its split form follows and
    // nothing is delivered.
    bool whole_answer(const Choice& choice,
                      const DecodeResult& decoded) noexcept;
    // The sink holds one sample of `outcome` per point of `request`.
    void request_samples(const Request& request, Outcome outcome) noexcept;
    void failed(const Choice& choice, End end) noexcept;
    // A probe ended `end` at `now`, after its retries. While no unit is
    // eligible, a gateway's exception empties the run and a time-out adds
    // to it and may close the connection; otherwise neither (7.3, 7.4;
    // D-375, R10).
    void probe_failed(const Choice& choice, DeviceRun& run, End end,
                      std::int64_t now) noexcept;
    // A probe was answered while no unit was eligible (D-375): the answer
    // counts as the connection's valid answer for the reconnect back-off.
    void probe_proves_connection() noexcept;
    void after_bad_frame(const Request& request, End end) noexcept;
    // A poll request failed after its retries and was counted: it rests for
    // its own back-off when it failed `demote_after` times in a row while
    // its device answered other requests in between (G8).
    void rest_if_dead_block(const Choice& choice) noexcept;
    // `choice` failed and the failure count of its unit, `counted_before`
    // before, rose: the request is failing (D-283).
    void mark_failing(const Choice& choice,
                      std::uint32_t counted_before) noexcept;
    // Whether `order`'s own point is failing (D-283, DI 8.13.4): its
    // feedback point, else its written point, COMM_FAIL; or, for a point
    // never read, its unit's failure count above 0. COMM_FAIL on the
    // device's other points does not hold it.
    [[nodiscard]] bool order_target_failing(
        const EngineOrder& order) const noexcept;
    // Marks each queued order held or not before the scheduler chooses.
    void hold_failing_orders() noexcept;

    // A busy part cut the chain of `device`: only the COMM_FAIL samples of
    // its failed parts are kept, and written at once unless `more` parts
    // follow, which are read but not published (P9, K4).
    SCADA_RT void cut_chain(std::uint32_t device, bool more) noexcept;
    // Drops what the worker holds of the chains order step `choice`
    // dropped (Scheduler::chain_dropped_on).
    SCADA_RT void drop_order_chains(const Choice& choice) noexcept;
    // Empties a device's chain: what it held is never published.
    SCADA_RT static void drop_chain(DeviceRun& run) noexcept;
    // Before a send after a quiet time: true when the line is quiet (or
    // jammed); false when bytes were found, with the quiet time restarted.
    bool settle(std::int64_t now_ns) noexcept;
    SCADA_RT void sync_scheduler() noexcept;
    // The link changed: kept and told to the sink. Not real-time.
    void set_link(ChannelLink link) noexcept;
    // Counts the answer `decoded` of device `device` (11.1, D-146).
    SCADA_RT void count_answer(DeviceRun& run,
                               const DecodeResult& decoded) noexcept;
    SCADA_RT void publish_states() noexcept;
    // The log events of `device`'s state `state` (11.3; D-149, D-278).
    SCADA_RT void note_transitions(std::uint32_t device,
                                   DeviceStatus state) noexcept;
    SCADA_RT void fail_points(std::uint32_t device) noexcept;
    // The points of `request` are written BAD with COMM_FAIL now.
    SCADA_RT void fail_points_of(std::uint32_t device,
                                 const Request& request) noexcept;
    // The points of the choice's request go bad with COMM_FAIL. In a chain
    // of companions they are part of the chain, so that its dependents see
    // their companion's outcome when it is processed (5.5, review G1).
    SCADA_RT void fail_request(const Choice& choice) noexcept;
    // Returns when a point next goes STALE, or NEVER.
    SCADA_RT std::int64_t check_staleness(std::int64_t now_ns) noexcept;
    // Writes COMM_FAIL to the points of a request whose retries still wait
    // for their turn when its verdict falls due (J2); returns the next such
    // time, or NEVER.
    SCADA_RT std::int64_t check_verdicts(std::int64_t now_ns) noexcept;
    SCADA_RT Scan scan(std::uint32_t device, const Request& request,
                       const Attempt& sent, std::size_t& have,
                       std::size_t& frame_bytes) noexcept;
    SCADA_RT void deliver(const Choice& choice,
                          std::span<const DeliveredSample> samples) noexcept;
    SCADA_RT void process(std::uint32_t device,
                          std::span<const DeliveredSample> samples) noexcept;
    // Holds `batch_`'s STRING VALUE samples within the device's decoded-
    // text bound (DI 5.1, D-238).
    SCADA_RT void bound_text(std::uint32_t device) noexcept;
    // Counts `sample`, a VALUE of another kind than its point's raw type,
    // and notes SAMPLE_KIND the first time for the device (5.1, D-376).
    SCADA_RT void sample_kind(std::uint32_t device,
                              const DeliveredSample& sample) noexcept;
    // DI 5.1: each STRING VALUE sample of the answer just decoded lies in
    // `frame` or in the used part of the text buffer; one outside both is
    // DEVICE_INVALID, BAD with OUT_OF_RANGE. Counts the sink's text faults.
    SCADA_RT void check_text(DeviceRun& run, std::span<const std::byte> frame,
                             const SampleSink& sink) noexcept;
    // DI 5.5: copies a held STRING sample's text into the device's chain
    // text room and points it there; false when it does not fit.
    SCADA_RT [[nodiscard]] static bool hold_text(
        DeviceRun& run, DeliveredSample& sample) noexcept;
    // TagSink::sample_begins' `text_bytes` of `sample`.
    SCADA_RT [[nodiscard]] static std::size_t text_bytes(
        const DeliveredSample& sample) noexcept;
    // `samples` into `batch_` in the order `process` takes them: restart
    // rules' points, then points without companions, then the rest.
    SCADA_RT void order_batch(
        std::uint32_t device,
        std::span<const DeliveredSample> samples) noexcept;
    // Every restart rule over the restart points at the front of `batch_`,
    // each processed on a copy of its state; true when one fired. Nothing is
    // written (the lead's ruling on PR 177 M2).
    SCADA_RT bool answer_restarted(std::uint32_t device,
                                   const SampleTimes& times) noexcept;
    // Whether `point` of `device` is the point of a restart rule.
    [[nodiscard]] SCADA_RT static bool is_restart_point(
        const CompiledDevice& device, std::uint32_t point) noexcept;
    // The companions of `batch_[index]` into `companions_`, as the points
    // before it in the batch gave them.
    SCADA_RT void gather_companions(std::uint32_t device,
                                    std::size_t index) noexcept;
    // The identity check and restart rules of a device at construction:
    // their point check, the scratch states of an identity round, the run
    // and the watch (D-147).
    void set_up_identity(std::uint32_t device, std::int64_t now_ns);

    // The identity check and the restart rules (channel_engine_identity.cpp;
    // D-147). The mode the scheduler is to give `device` now.
    [[nodiscard]] SCADA_RT DeviceMode
    mode_of(std::uint32_t device) const noexcept;
    // A new round of `device`'s check, to end by the tracker's deadline of
    // its pending check (ruling item 2; identity_setup.h).
    SCADA_RT void start_identity_round(std::uint32_t device) noexcept;
    // An IDENTITY choice answered, or failed after its retries.
    void identity_answered(const Choice& choice,
                           const DecodeResult& decoded) noexcept;
    void identity_failed(const Choice& choice, End end) noexcept;
    // The samples of an identity read: those of identity and restart points
    // go to the check and the watch through `scratch`; the rest are
    // dropped. True when a restart rule fired: the check takes nothing of
    // the answer after it, and the caller calls `restarted`.
    SCADA_RT bool identity_samples(
        std::uint32_t device,
        std::span<const DeliveredSample> samples) noexcept;
    // The verdict, once `device`'s identity cycle has no read left.
    void identity_cycle_done(std::uint32_t device) noexcept;
    // A valid sample of a restart rule's point; true when the device
    // restarted.
    SCADA_RT bool watch_restart(std::uint32_t device, std::uint32_t point,
                                const ProcessedSample& sample) noexcept;
    // A restart of `device`'s unit was detected (ruling item 6).
    void restarted(std::uint32_t device) noexcept;
    // Every point tag of `device` withheld with `flags` (withhold_point).
    SCADA_RT void withhold_points(std::uint32_t device, std::uint16_t flags,
                                  bool keep_not_init) noexcept;
    // Keeps the round's identity text as the device's (on a verdict).
    SCADA_RT void keep_identity_text(std::uint32_t device) noexcept;
    // Counts a STALE_FRAME of `device`: a frame of `received` dropped while
    // its request to `expected` waited.
    SCADA_RT void note_stale_frame(
        std::uint32_t device, std::uint32_t expected,
        std::optional<std::uint32_t> received) noexcept;
    // Counts an ECHO_MISMATCH of `device`, with `echo` as its details.
    SCADA_RT void note_echo_mismatch(std::uint32_t device,
                                     const WriteEcho& echo) noexcept;
    // Counts a SIDE_EFFECT_LOST of `device` if `request` reads a
    // `side_effect` range and `end` lost its answer: a time-out after it
    // was sent whole, a broken answer, a gateway's TARGET_SILENT (the last
    // attempt's `attempt_silent_`) or a close after it was sent whole, on
    // any framing (7.3, D-322, D-386). Nothing for any other request or
    // end; the caller checks that a CLOSED request was sent whole.
    SCADA_RT void note_side_effect_lost(std::uint32_t device,
                                        const Request& request,
                                        End end) noexcept;
    // Counts an event of `kind` of `device`, with `text` as its details.
    SCADA_RT void note_event(std::uint32_t device, DeviceEvent kind,
                             std::uint8_t reason, std::uint32_t check,
                             std::string_view text) noexcept;
    // `take_over` of one device `index` from `before` of `old`.
    void take_device(const ChannelEngine& old, std::uint32_t index,
                     const DeviceCarry& carry) noexcept;
    // `take_over` of `old`'s queued orders and read-backs.
    void take_orders(ChannelEngine& old, const ChannelCarry& carry) noexcept;
    // `old`'s read-back `from` into this engine's `into`, when its request
    // means the same here.
    void take_read_back(const ChannelEngine& old, const ChannelCarry& carry,
                        std::size_t from, std::size_t into) noexcept;

    // Counts an event of the channel's connection, with its reason.
    SCADA_RT void note_channel_event(ChannelEvent kind,
                                     CloseReason reason) noexcept;
    // Counts an open of the serial port, with the RS-485 settings the
    // transport read (11.3; 0.27).
    void note_serial_opened() noexcept;

    const CompiledChannel* channel_;
    const FrameProtocol* protocol_;
    Transport* transport_;
    Clock* clock_;
    TagSink* tags_;
    Status status_;
    Scheduler scheduler_;
    std::array<EventRecord, CHANNEL_EVENTS> channel_events_{};  // D-149
    FailureTracker failures_;
    ChannelState channel_state_;
    std::vector<DeviceRun> devices_;
    std::vector<std::byte> tx_;
    std::vector<std::byte> rx_;
    LargeVector<DeliveredSample> sink_storage_;  // D-240
    // The decode text buffer (2.2): the largest decoded-text bound of the
    // channel's devices that is above that device's `max_frame_bytes`;
    // empty when none is.
    LargeVector<std::byte> text_;
    std::vector<std::vector<OutputWrites>> writes_;  // per device, output
    std::vector<PendingOrder> orders_;  // reserved to max_pending_writes
    // A read-back of a write's feedback (8.10; B3): read `point` of `device`
    // by `request` from `due_ns` on, if the device is RUNNING with `epoch`.
    struct ReadBack {
        std::int64_t due_ns = 0;
        std::uint64_t epoch = 0;
        std::uint32_t device = 0;
        std::uint32_t point = 0;
        std::uint32_t request = 0;
        bool armed = false;
        bool handed = false;  // to the scheduler, not run yet
    };
    // The scheduler's ticket of a read-back: this bit and its entry. The
    // command thread's tickets count from 1 and never reach it (D-181).
    static constexpr std::uint64_t READ_BACK_TICKET = std::uint64_t{1} << 63U;
    // Two per output: entry `read_back_base_[device] + 2 * output + k`.
    std::vector<ReadBack> read_backs_;
    std::vector<std::size_t> read_back_base_;
    std::vector<std::uint64_t> ended_;  // reserved to the device count
    OrderHost* host_ = nullptr;
    std::size_t sink_count_ = 0;          // samples of the last decoded answer
    LargeVector<DeliveredSample> batch_;  // samples processed together
    std::vector<CompanionInput> companions_;
    ProcessedSample processed_;
    EngineCounts counts_;
    RateWindow request_rate_;
    ChannelLink link_ = ChannelLink::DISCONNECTED;
    // When the answer being waited for brought its first byte (11.1,
    // `response_ms`); set by `wait_answer`.
    std::int64_t first_byte_ns_ = 0;
    bool connected_ = false;
    // From a send to its whole answer (D-226): true while bytes of the
    // exchange may still arrive (a read given up, a time-out, a broken
    // answer).
    bool exchange_open_ = false;
    // Once `step` ran: `start_connected` comes before.
    bool stepped_ = false;
    // A kept connection's input is dropped before the first send (D-226).
    bool drain_kept_ = false;
    // `finish_started` was called: the stop.
    bool finishing_ = false;
    // A close the driver made itself, and when (7.3, R-17): the rules of a
    // lost connection apply when `connect_timeout` passes without the
    // reconnect, whatever the connect does after.
    bool own_close_ = false;
    std::int64_t own_close_ns_ = 0;
    bool answered_since_connect_ = false;
    std::int64_t backoff_ns_ = 0;
    std::int64_t next_connect_ns_ = 0;
    std::int64_t quiet_until_ns_ = 0;
    // Input is discarded by `settle` at every step until the next send
    // (7.2: bytes that arrive during a quiet time are not the next answer).
    bool discard_before_send_ = false;
    // A byte of the last `attempt` left (its send was OK or PARTIAL).
    bool attempt_sent_ = false;
    // The last `attempt` ended in a gateway's TARGET_SILENT, which reads
    // take as UNREACHABLE (7.4) but log as a side-effect loss (7.3, D-386).
    bool attempt_silent_ = false;
    // Quiet times keep finding bytes since `noisy_since_ns_`; `jammed_` once
    // that lasted JAM_NS.
    bool noisy_ = false;
    bool jammed_ = false;
    bool taken_ = false;  // another engine took it over (D-216)
    std::int64_t noisy_since_ns_ = 0;
    // Bytes a stream delivered after the last complete frame, kept at the
    // start of `rx_` for the next answer (Q12).
    std::size_t carry_ = 0;
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_CHANNEL_ENGINE_H
