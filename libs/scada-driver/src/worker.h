#ifndef SCADA_DRIVER_SRC_WORKER_H
#define SCADA_DRIVER_SRC_WORKER_H

// The writer thread of one owner of the process, which becomes the worker
// of one channel (driver.h; DI 2.4, 2.6, 9.1, 10; D-142 as amended by
// 8a-3b): it starts right after the attach, writes 9.1 for its owner at
// once, and waits; after the checked load the main thread gives it its
// channel (`assign`) and its handles (`begin`), and it runs that channel.
// A thread never given a channel waits until the stop, with its owner's
// tags not good (the review of 8a-3, B3).

#include "channel_thread.h"
#include "command_link.h"
#include "event_log.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"
#include "system_tags.h"
#include "tag_writer.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <pthread.h>

namespace scada::driver::detail {

// An order taken from the link, as the engine takes it.
[[nodiscard]] EngineOrder engine_order_of(const Order& order) noexcept;
// Whether an order taken from the ring runs on the running configuration
// (epoch `running_epoch`): one checked under an older one (`order_epoch`,
// not 0) is moved to its new place by `older`, the carry from that one;
// false when it may not run there, and the worker answers it ABORTED
// NOT_STARTED with nothing sent (the lead's B2; D-218). The ring never
// holds an order two configurations old.
SCADA_RT [[nodiscard]] bool place_ring_order(std::uint64_t order_epoch,
                                             std::uint64_t running_epoch,
                                             const ChannelCarry& older,
                                             EngineOrder& order) noexcept;

// The worker is its engine's order host (D-180, D-181): it gives the
// engine each device's epoch, claims an order's cell in the link at its
// first byte, and posts its outcome.
// A channel's side of a reload (DI 12; D-218), built aside by the main
// thread and handed to its worker, which takes it over at a transaction
// boundary with no order in progress: the new compiled channel, an engine
// built for it with `publish` false over the worker's own tag writer
// (`Worker::sink`), the carry from the running engine (D-216), the
// transport of a reconnect (null: the running one stays), the devices'
// caps, and the point handles, system tags and event log by the new
// positions. Once taken over it holds the old ones, which the main thread
// frees. Review by a person: command handling.
struct EngineHandover {
    std::uint64_t epoch = 0;
    const CompiledChannel* channel = nullptr;
    // The new configuration's stall limit (stall_limit_ns), stored by the
    // worker at the take-over (the committee on PR 271).
    std::int64_t stall_limit_ns = 0;
    // Before the engine, which borrows them: it is destroyed first.
    std::unique_ptr<Transport> transport;
    std::vector<DeviceCaps> caps;
    std::unique_ptr<ChannelEngine> engine;
    ChannelCarry carry;
    PointHandles handles;
    // pending_room of `channel` (D-237, D-238).
    PendingRoom room;
    std::optional<SystemTags> system;
    std::optional<EventLog> events;
};

// Whether the stop eventfd wakes the worker's wait at the end of a turn
// (#622, D-400). It does, unless the stop came with an order in progress:
// then the eventfd stays readable, and the worker waits for that order's
// next step without it. A stop seen with no order in progress wakes the
// wait at once, so the loop ends at its check rather than at its next
// timed wake.
[[nodiscard]] constexpr bool stop_wakes_wait(bool stopping,
                                             bool order_in_progress) noexcept {
    return !stopping || !order_in_progress;
}

// The protocol drivers' channel thread (ProtocolThread, channel_thread.h).
class Worker final : public ProtocolThread, private OrderHost {
public:
    // Where the thread is: ChannelThread::Phase. Each phase is stored with
    // release and read with acquire, so that what the thread wrote before
    // (the failure, the writes of 9.1) is seen by the main thread that
    // reads the phase.

    // The writer of `owner`, an owner index of the process attached as
    // `ctx`; none for a channel without a tag, whose worker writes nothing
    // at 9.1. `ctx` and `clock` are borrowed and must outlive the worker.
    // `write` writes 9.1's values (write_owner_not_initialised).
    Worker(scada_ctx* ctx, std::optional<std::uint16_t> owner, Clock& clock,
           int (*write)(scada_ctx*, std::uint32_t,
                        const scada_value*) = &scada_tag_write) noexcept;
    // Asks the thread to stop and joins it only if it has returned: a
    // worker still running is never joined here, so a destructor never
    // waits without a bound (the Driver ends the process instead).
    ~Worker() override;
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    Worker(Worker&&) = delete;
    Worker& operator=(Worker&&) = delete;

    // Creates the stop and begin eventfds and starts the thread, which
    // writes every tag of its owner at once (9.1) and waits. The calling
    // thread must have blocked the stop signals: the new thread inherits
    // its mask (DI 2.4). UNAVAILABLE if the thread or an eventfd cannot be
    // had.
    [[nodiscard]] Status start() noexcept override;
    [[nodiscard]] ThreadPolicy policy() const noexcept override {
        return policy_;
    }

    // Gives the waiting thread its channel, after the checked load. All is
    // borrowed but the transport, and must outlive the worker. `transport`
    // is null for a disabled channel, which is never connected (CS 4.6).
    // `caps` holds one entry per device of the channel, asked on the main
    // thread (DI 2.3). Main thread only, once, before `set_log`,
    // `set_link`, `prepare` and `begin`; the thread reads none of it before
    // `begin`.
    // `kept`: `transport` is a connection an earlier worker kept across a
    // generation change (`take_kept`, D-226), open and idle, with that
    // worker's counts; the engine starts on it connected.
    void assign(const CompiledChannel& channel, const FrameProtocol& protocol,
                const SpaceNames& names, std::unique_ptr<Transport> transport,
                std::vector<DeviceCaps> caps, std::int64_t stall_limit_ns,
                std::optional<KeptState> kept) noexcept override;

    // The queue the worker logs into (11.3, D-148); none: it logs nothing.
    // After `assign`, before `prepare`, main thread only.
    void set_log(std::shared_ptr<LogQueue> queue) noexcept override;

    // The link to the command thread (DI 2.4, D-151), borrowed; none: no
    // order comes. After `assign`, before `prepare`, main thread only.
    void set_link(OrderLink* link) noexcept override { link_ = link; }

    // Allocates the log of the channel's events and the table of the
    // orders the engine holds, on the main thread, before `begin`.
    // RESOURCE_EXHAUSTED without memory.
    [[nodiscard]] Status prepare() noexcept override;

    // Hands the worker its point handles and its system tags (D-146) once
    // it is WRITTEN and assigned: it then builds its engine and runs, or,
    // for a disabled channel, writes its system tags and idles until the
    // stop. Main thread only, once.
    void begin(PointHandles handles, SystemTagHandles system) noexcept override;

    // Whether `assign` gave it a channel. Main thread only.
    [[nodiscard]] bool assigned() const noexcept override {
        return channel_ != nullptr;
    }
    // The owner it writes; none for a channel without a tag.
    [[nodiscard]] std::optional<std::uint16_t> owner() const noexcept override {
        return owner_;
    }

    // Asks the thread to stop at its next transaction boundary; a read in
    // flight and a connect are given up, a write step never is, and an
    // order whose first step was sent completes its list first (DI 10;
    // D-181). Safe from any thread, any number of times.
    void request_stop() noexcept override;

    // Asks the thread to keep its connection at the next stop when it is
    // idle there (D-226): connected, no order sent ended after this call,
    // and the last exchange ended with its whole answer read
    // (`ChannelEngine::idle_connection`). A kept connection is neither
    // closed nor shown stopped. Main thread, before the command thread's
    // drain, so that an order answered during the drain counts (#379), and
    // before `request_stop`. Once per worker: a worker serves one
    // generation.
    void keep_connection_at_stop() noexcept override {
        keep_at_stop_.store(true, std::memory_order_release);
    }
    // The connection the thread kept at its stop, open, with its engine's
    // counts in `counts`; null when it kept none. Main thread, once the
    // thread has returned.
    [[nodiscard]] std::unique_ptr<Transport> take_kept(
        KeptState& counts) noexcept override;

    // Moved at every transaction boundary and every wake of a wait (2.6).
    [[nodiscard]] std::uint64_t progress() const noexcept override {
        // Relaxed: only whether it moved matters, never what it orders.
        return progress_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] Phase phase() const noexcept override {
        return phase_.load(std::memory_order_acquire);
    }
    // True once the thread has returned (FAILED or DONE).
    [[nodiscard]] bool returned() const noexcept override {
        const Phase now = phase();
        return now == Phase::FAILED || now == Phase::DONE;
    }
    // Valid once the phase is FAILED.
    [[nodiscard]] const Status& failure() const noexcept override {
        return failure_;
    }
    // The limit of the configuration the thread runs: a reload stores the
    // new one at the take-over. Any thread.
    [[nodiscard]] std::int64_t stall_limit_ns() const noexcept override {
        return stall_limit_ns_.load(std::memory_order_acquire);
    }
    // The channel the thread runs, valid once assigned. A reload swaps it
    // at the take-over; the main thread frees the old one only after the
    // acknowledgement, so a pointer read before stays valid. Any thread.
    [[nodiscard]] const CompiledChannel& channel() const noexcept override {
        return *named_channel_.load(std::memory_order_acquire);
    }
    // Tag writes and notifies the library refused while running (M9).
    [[nodiscard]] std::uint64_t refused_writes() const noexcept override {
        // Relaxed: a count read for the log, ordering nothing.
        return refused_.load(std::memory_order_relaxed);
    }

    // Joins the thread if it has returned; true when it is joined (or was
    // never started).
    bool join_if_returned() noexcept override;

    // --- A reload (DI 12; D-218) -------------------------------------------

    // The tag writer the running engine writes through, for the engine of
    // a reload, which writes through it once taken over; null before the
    // worker made it. Main thread, once the phase is RUNNING.
    [[nodiscard]] TagSink* sink() noexcept override {
        return writer_.has_value() ? &*writer_ : nullptr;
    }
    // The running transport, for the engine of a reload that keeps it.
    // Main thread, once RUNNING, while no hand-over is offered.
    [[nodiscard]] Transport* transport() const noexcept override {
        return transport_.get();
    }
    // The queue it logs into, for a reload's event log. Main thread.
    [[nodiscard]] const std::shared_ptr<LogQueue>& log_queue()
        const noexcept override {
        return log_queue_;
    }
    // The configuration epoch of the start. Main thread, before `begin`.
    void set_config_epoch(std::uint64_t epoch) noexcept override {
        config_epoch_ = epoch;
        acknowledged_.store(epoch, std::memory_order_release);
    }
    // Main thread: hands `handover` to the thread, which takes it over at
    // its next transaction boundary with no order in progress, and then
    // acknowledges its epoch. False, and
    // `handover` left with the caller, while an earlier one is not yet
    // taken over or its old side not yet taken back.
    [[nodiscard]] bool offer(
        std::unique_ptr<EngineHandover>& handover) noexcept override;
    // The configuration epoch the thread runs. Any thread.
    [[nodiscard]] std::uint64_t acknowledged_epoch() const noexcept override {
        return acknowledged_.load(std::memory_order_acquire);
    }
    // Main thread: the old side of the last take-over, once the thread let
    // go of it; null before.
    [[nodiscard]] std::unique_ptr<EngineHandover> take_retired() noexcept
        override;
    // For tests only (DriverSettings): the thread never takes an offer
    // over, so that the main thread's bound is reached (a stall during a
    // swap). Main thread, before `begin`.
    void set_record_budget(std::size_t budget) noexcept override {
        record_budget_.store(budget, std::memory_order_relaxed);
    }
    void set_ignore_offers(bool ignore) noexcept override {
        ignore_offers_ = ignore;
    }
    // For tests only (DriverSettings::offer_with_strings_pending): a running
    // channel takes an offer over only at a boundary where its writer holds
    // a pending STRING write. Main thread, before `begin`.
    void set_offer_with_strings_pending(bool only) noexcept override {
        offer_with_strings_pending_ = only;
    }
    // For tests only (DriverSettings::offer_gate): asked at each boundary
    // before an offer is taken over, with the time the turn's step asks to
    // wake at; false: not at that boundary. Main thread, before `begin`.
    void set_offer_gate(
        std::function<bool(std::int64_t next_ns)> gate) override {
        offer_gate_ = std::move(gate);
    }

private:
    void run() noexcept;
    void fail(Status status) noexcept;
    // Waits for `begin` or the stop, without a bound and without reading
    // what `assign` writes; true when begun.
    bool await_begin() noexcept;
    // Builds the engine and runs it until the stop.
    void serve(TagWriter& writer) noexcept;
    // Waits until `next_ns`, at most a third of the stall limit, for the
    // stop eventfd (unless `stop_wakes` is false: the stop was seen, and a
    // started order is completed), `extra` (another eventfd, or -1) or, on a
    // stream, for the peer's close (transport.h).
    void wait_until(std::int64_t next_ns, int extra,
                    bool stop_wakes = true) noexcept;
    [[nodiscard]] bool stopping() const noexcept {
        return stop_.load(std::memory_order_acquire);
    }
    void moved() noexcept { progress_.fetch_add(1, std::memory_order_relaxed); }
    // Whether an offer may be taken over at this boundary: not under the
    // test hooks that hold it (ignore_offers_, offer_gate_).
    // `next_ns`: the time the turn's step asks to wake at, for the gate.
    [[nodiscard]] bool offers_open(std::int64_t next_ns) const {
        return !ignore_offers_ && (!offer_gate_ || offer_gate_(next_ns));
    }
    // Logs the engine's events through `events_`, and the summaries due.
    void hand_events(ChannelEngine& engine) noexcept;
    // At the stop: logs every count `events_` holds, waiting for room in
    // the queue a bounded time (PR 182 M2).
    void flush_events() noexcept;
    // Publishes each device's state to the command thread (check 8).
    void publish_states(const ChannelEngine& engine) noexcept;
    // Takes over the offered hand-over at a boundary, if any and if no
    // order is in progress; `engine` is replaced by the new engine. Swaps
    // only: allocates, frees, closes and notifies nothing (a reconnect's
    // old transport is closed by `close_retired` right after; D-218).
    SCADA_RT void adopt(std::unique_ptr<ChannelEngine>& engine) noexcept;
    // A disabled channel's hand-over: its new compiled channel only; true
    // when it was taken over (the caller notifies).
    SCADA_RT bool adopt_idle() noexcept;
    // A reconnect's old transport, which `adopt` left in its hand-over:
    // closed in order, then the hand-over is acknowledged. Right after
    // `adopt`, before the new engine's first step; not real-time.
    void close_retired() noexcept;
    // Hands `taken` back to the main thread and acknowledges `epoch`.
    SCADA_RT void acknowledge(EngineHandover* taken,
                              std::uint64_t epoch) noexcept;
    // Every order waiting: each goes to the engine, which ends it once
    // (D-181), or, without an engine or for a READ_NOW (slice 6b-3), is
    // claimed and answered REJECTED NOT_SUPPORTED with nothing sent.
    void answer_orders(ChannelEngine* engine) noexcept;

    // OrderHost (D-180, D-181), on the worker's thread.
    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t device) const noexcept override;
    SCADA_RT [[nodiscard]] bool claim(std::uint64_t ticket) noexcept override;
    SCADA_RT [[nodiscard]] bool auto_allowed(
        std::uint32_t device, std::uint32_t output) noexcept override;
    SCADA_RT void ended(const OrderEnd& end) noexcept override;

    // Claims `order`'s cell and posts its end with nothing sent; nothing
    // when the stop claimed it first.
    void refuse(const Order& order, Reason reason) noexcept;
    // The eventfd of the orders, or -1 without a link.
    [[nodiscard]] int order_wake() const noexcept {
        return link_ == nullptr ? -1 : link_->order_wake();
    }

    // Written by `assign` on the main thread before `begun_` is stored with
    // release; read by the worker only after it loads `begun_` with acquire.
    const CompiledChannel* channel_ = nullptr;
    const FrameProtocol* protocol_ = nullptr;
    const SpaceNames* names_ = nullptr;
    std::unique_ptr<Transport> transport_;
    std::vector<DeviceCaps> caps_;
    // `assign`'s `kept`: the engine starts connected on `transport_`.
    std::optional<KeptState> start_kept_;
    // Release by `keep_connection_at_stop`, acquire by the thread when an
    // order ends (`ended`) and at its stop.
    std::atomic<bool> keep_at_stop_{false};
    // Written by the thread at its stop, before its last phase (release);
    // read by `take_kept` once it has returned (acquire).
    std::optional<KeptState> kept_;
    // An order sent ended after the stop was asked (worker thread).
    bool sent_at_stop_ = false;
    // Stored by `assign` and by a take-over (release); read by the main
    // thread's watchdog (acquire).
    std::atomic<std::int64_t> stall_limit_ns_{0};
    // `channel_` as the main thread may read it: stored by `assign` and by
    // a take-over (release), read by `channel()` (acquire). The worker
    // reads `channel_` itself.
    std::atomic<const CompiledChannel*> named_channel_{nullptr};
    Clock* clock_;
    scada_ctx* ctx_;
    std::optional<std::uint16_t> owner_;
    int (*write_)(scada_ctx*, std::uint32_t, const scada_value*);
    Fd stop_fd_;
    Fd begin_fd_;
    // Written by `begin` before `begun_` is stored with release; read by
    // the worker after it loads `begun_` with acquire.
    PointHandles handles_;
    SystemTagHandles system_;
    // Release by `begin`, acquire by the worker: publishes `handles_` and
    // `system_`.
    std::atomic<bool> begun_{false};
    // Release by `request_stop`, acquire by the worker at every boundary.
    std::atomic<bool> stop_{false};
    // Relaxed: counters, read only to see whether they moved or for a log.
    std::atomic<std::uint64_t> progress_{0};
    std::atomic<std::uint64_t> refused_{0};
    // The worker's log queue, shared with the Logger, and the log of its
    // devices' events, made by `start` before the thread runs (D-148).
    std::shared_ptr<LogQueue> log_queue_;
    OrderLink* link_ = nullptr;
    // The engine while it runs, for the host's epochs (worker thread).
    const ChannelEngine* engine_ = nullptr;
    // Made by the thread in `run`, before RUNNING; `sink` hands it out.
    std::optional<TagWriter> writer_;
    // A reload's hand-over (D-218): offered (release by `offer`, acquire
    // by the thread) and taken back (release by the thread, acquire by
    // `take_retired`); each owns what it points to.
    std::atomic<EngineHandover*> offered_{nullptr};
    std::atomic<EngineHandover*> retired_{nullptr};
    std::atomic<std::uint64_t> acknowledged_{0};
    // The thread's configuration epoch, and the carry from the one before
    // for the orders still in the ring (worker thread). The ring is emptied
    // at every boundary before a take-over, so it never holds an order two
    // configurations old: a reload is offered only once the one before was
    // acknowledged by every thread.
    std::uint64_t config_epoch_ = 0;
    std::uint64_t carried_from_ = 0;
    ChannelCarry older_carry_;
    bool ignore_offers_ = false;
    bool offer_with_strings_pending_ = false;
    std::function<bool(std::int64_t next_ns)> offer_gate_;
    // A hand-over taken over whose old transport is still to be closed
    // (worker thread; never held across a loop pass).
    EngineHandover* closing_ = nullptr;
    // The orders the engine holds, reserved to the link's capacity.
    HeldOrders held_;
    std::optional<EventLog> events_;
    // The channel's budget of records per period, set by the main thread
    // (D-314); the thread passes it to `events_` at each step.
    std::atomic<std::size_t> record_budget_{PROCESS_RECORDS_PER_PERIOD};
    std::atomic<Phase> phase_{Phase::STARTING};
    Status failure_;  // written before the phase becomes FAILED
    // A POSIX thread, for its stack size (DI 2.4).
    pthread_t thread_{};
    bool started_ = false;
    ThreadPolicy policy_ = ThreadPolicy::NORMAL;  // main thread
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_WORKER_H
