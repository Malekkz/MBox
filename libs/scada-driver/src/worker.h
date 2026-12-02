#ifndef SCADA_DRIVER_SRC_WORKER_H
#define SCADA_DRIVER_SRC_WORKER_H

// The writer thread of one owner of the process, which becomes the worker
// of one channel (driver.h; DI 2.4, 2.6, 9.1, 10; D-142 as amended by
// 8a-3b): it starts right after the attach, writes 9.1 for its owner at
// once, and waits; after the checked load the main thread gives it its
// channel (`assign`) and its handles (`begin`), and it runs that channel.
// A thread never given a channel waits until the stop, with its owner's
// tags not good (the review of 8a-3, B3).

#include "command_link.h"
#include "event_log.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"
#include "system_tags.h"
#include "tag_writer.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include <pthread.h>

namespace scada::driver::detail {

// The worker is its engine's order host (D-180, D-181): it gives the
// engine each device's epoch, claims an order's cell in the link at its
// first byte, and posts its outcome.
class Worker final : private OrderHost {
public:
    // Where the thread is. Each phase is stored with release and read with
    // acquire, so that what the thread wrote before (the failure, the
    // writes of 9.1) is seen by the main thread that reads the phase.
    enum class Phase : std::uint8_t {
        STARTING = 1,  // writing the tags of its owner (9.1)
        WRITTEN,       // 9.1 done; waiting for a channel and its handles
        RUNNING,       // in the loop, or idle for a disabled channel
        FAILED,        // `failure()` says why; the thread has returned
        DONE,          // stopped and disconnected; the thread has returned
    };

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
    [[nodiscard]] Status start() noexcept;

    // Gives the waiting thread its channel, after the checked load. All is
    // borrowed but the transport, and must outlive the worker. `transport`
    // is null for a disabled channel, which is never connected (CS 4.6).
    // `caps` holds one entry per device of the channel, asked on the main
    // thread (DI 2.3). Main thread only, once, before `set_log`,
    // `set_link`, `prepare` and `begin`; the thread reads none of it before
    // `begin`.
    void assign(const CompiledChannel& channel, const FrameProtocol& protocol,
                std::unique_ptr<Transport> transport,
                std::vector<DeviceCaps> caps,
                std::int64_t stall_limit_ns) noexcept;

    // The queue the worker logs into (11.3, D-148); none: it logs nothing.
    // After `assign`, before `prepare`, main thread only.
    void set_log(std::shared_ptr<LogQueue> queue) noexcept;

    // The link to the command thread (DI 2.4, D-151), borrowed; none: no
    // order comes. After `assign`, before `prepare`, main thread only.
    void set_link(OrderLink* link) noexcept { link_ = link; }

    // Allocates the log of the channel's events and the table of the
    // orders the engine holds, on the main thread, before `begin`.
    // RESOURCE_EXHAUSTED without memory.
    [[nodiscard]] Status prepare() noexcept;

    // Hands the worker its point handles and its system tags (D-146) once
    // it is WRITTEN and assigned: it then builds its engine and runs, or,
    // for a disabled channel, writes its system tags and idles until the
    // stop. Main thread only, once.
    void begin(PointHandles handles, SystemTagHandles system) noexcept;

    // Whether `assign` gave it a channel. Main thread only.
    [[nodiscard]] bool assigned() const noexcept { return channel_ != nullptr; }
    // The owner it writes; none for a channel without a tag.
    [[nodiscard]] std::optional<std::uint16_t> owner() const noexcept {
        return owner_;
    }

    // Asks the thread to stop at its next transaction boundary; a read in
    // flight and a connect are given up, a write step never is, and an
    // order whose first step was sent completes its list first (DI 10;
    // D-181). Safe from any thread, any number of times.
    void request_stop() noexcept;

    // Moved at every transaction boundary and every wake of a wait (2.6).
    [[nodiscard]] std::uint64_t progress() const noexcept {
        // Relaxed: only whether it moved matters, never what it orders.
        return progress_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] Phase phase() const noexcept {
        return phase_.load(std::memory_order_acquire);
    }
    // True once the thread has returned (FAILED or DONE).
    [[nodiscard]] bool returned() const noexcept {
        const Phase now = phase();
        return now == Phase::FAILED || now == Phase::DONE;
    }
    // Valid once the phase is FAILED.
    [[nodiscard]] const Status& failure() const noexcept { return failure_; }
    [[nodiscard]] std::int64_t stall_limit_ns() const noexcept {
        return stall_limit_ns_;
    }
    // Valid once assigned.
    [[nodiscard]] const CompiledChannel& channel() const noexcept {
        return *channel_;
    }
    // Tag writes and notifies the library refused while running (M9).
    [[nodiscard]] std::uint64_t refused_writes() const noexcept {
        // Relaxed: a count read for the log, ordering nothing.
        return refused_.load(std::memory_order_relaxed);
    }

    // Joins the thread if it has returned; true when it is joined (or was
    // never started).
    bool join_if_returned() noexcept;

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
    // Logs the engine's events through `events_`, and the summaries due.
    void hand_events(ChannelEngine& engine) noexcept;
    // At the stop: logs every count `events_` holds, waiting for room in
    // the queue a bounded time (PR 182 M2).
    void flush_events() noexcept;
    // Publishes each device's state to the command thread (check 8).
    void publish_states(const ChannelEngine& engine) noexcept;
    // Every order waiting: each goes to the engine, which ends it once
    // (D-181), or, without an engine or for a READ_NOW (slice 6b-3), is
    // claimed and answered REJECTED NOT_SUPPORTED with nothing sent.
    void answer_orders(ChannelEngine* engine) noexcept;

    // OrderHost (D-180, D-181), on the worker's thread.
    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t device) const noexcept override;
    SCADA_RT [[nodiscard]] bool claim(std::uint64_t ticket) noexcept override;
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
    std::unique_ptr<Transport> transport_;
    std::vector<DeviceCaps> caps_;
    std::int64_t stall_limit_ns_ = 0;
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
    // The orders the engine holds, reserved to the link's capacity.
    HeldOrders held_;
    std::optional<EventLog> events_;
    std::atomic<Phase> phase_{Phase::STARTING};
    Status failure_;  // written before the phase becomes FAILED
    // A POSIX thread, for its stack size (DI 2.4).
    pthread_t thread_{};
    bool started_ = false;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_WORKER_H
