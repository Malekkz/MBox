#ifndef SCADA_DRIVER_SRC_COMMAND_THREAD_H
#define SCADA_DRIVER_SRC_COMMAND_THREAD_H

// The command thread of a driver process (driver interface contract 2.4,
// 8, 10; decision D-151). Review by a person: command handling.
//
// It takes every request from the process's `cmd.<protocol>.<S>` queues,
// one per source, with one wait set, and posts every answer to
// `result.<protocol>.<S>`: it is the one thread on both sides of them (TD
// 9.2). It waits in one `poll` on the wait set's descriptor, the eventfd
// the workers raise after an outcome, and its stop eventfd (2.4); at most
// a second, so that it posts the results held for a retry and calls
// `scada_tag_notify` about once a second even when nothing comes. The
// checks and the orders are CommandCore's.
//
// The stop (DI 10, 9.3; D-181) is in two parts. `begin_stop`, before the
// workers stop: the thread takes no new request, posts the outcomes
// already posted, and claims every order still in flight for the stop: one
// not started is answered ABORTED NOT_STARTED and is never sent; one its
// worker claimed first is completed by the worker, and its outcome is
// answered as it comes, a full result queue retried. `stop`, once the
// workers have stopped or the stop's budget is spent: an order whose
// outcome has not come stays unanswered, as 9.3 allows; the results held
// for a retry are posted once; each post once, a refusal counted, nothing
// waited for. A request still queued stays for the library to answer at
// the next attach (TD 9.2).

#include "command_core.h"
#include "command_link.h"
#include "scada/common/fd.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "selection_log.h"

#include <pthread.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace scada::driver::detail {

// The tags the checks read for an output (8.2): its mode tag, its area's
// panel input and its target; SCADA_INVALID_HANDLE where it has none or
// the name was not found, which reads as not found and fails closed.
struct OutputHandles {
    std::uint32_t mode = SCADA_INVALID_HANDLE;
    std::uint32_t panel = SCADA_INVALID_HANDLE;
    std::uint32_t target = SCADA_INVALID_HANDLE;
};

// The queue names of a source (2.4, D-75): `cmd.<protocol>.<source>` and
// `result.<protocol>.<source>`, where the protocol is the process name
// `drv-<protocol>` without its prefix (CS 12.2).
[[nodiscard]] std::string request_queue_name(const std::string& process,
                                             const std::string& source);
[[nodiscard]] std::string result_queue_name(const std::string& process,
                                            const std::string& source);

// The command side of a reload (DI 12; D-217), built aside by the main
// thread with `CommandThread::prepare_reload` and handed over with
// `offer_reload`: the new configuration, the links in its channel order,
// a core built for it, its outputs' tags and its selection log, and the
// carry from the running configuration. Review by a person: command
// handling.
class CommandReload {
public:
    // Main thread, before `offer_reload`: names the target of a handle in
    // the new configuration, and the tags of a new output (a new panel
    // input resolved here; R-23). Allocate.
    void add_target(std::uint32_t handle, TargetRef target) {
        core_->add_target(handle, target);
    }
    void add_output(const CompiledOutput& output, OutputHandles handles) {
        outputs_.insert_or_assign(&output, handles);
    }
    // The configuration epoch it carries.
    [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_; }

private:
    friend class CommandThread;
    // Made by CommandThread::prepare_reload only.
    struct Key {
        explicit Key() = default;
    };

public:
    explicit CommandReload(Key /*key*/) noexcept {}

private:
    const CompiledConfig* config_ = nullptr;
    std::vector<OrderLink*> links_;
    std::unordered_map<const CompiledOutput*, OutputHandles> outputs_;
    std::unique_ptr<CommandCore> core_;
    std::unique_ptr<SelectionLogger> log_;
    CommandCarry carry_;
    std::uint64_t epoch_ = 0;
};

class CommandThread final : private CommandReads, private ResultPort {
public:
    // `ctx`, `config`, `clock` and the links are borrowed and outlive the
    // thread; one link per channel. Makes the outcome and stop eventfds.
    // May throw std::bad_alloc.
    CommandThread(scada_ctx* ctx, const CompiledConfig& config,
                  std::vector<OrderLink*> links, const Clock& clock);
    // Stops and joins the thread if it runs, then closes the queues and
    // the wait set: before the context is detached.
    ~CommandThread() override;
    CommandThread(const CommandThread&) = delete;
    CommandThread& operator=(const CommandThread&) = delete;
    CommandThread(CommandThread&&) = delete;
    CommandThread& operator=(CommandThread&&) = delete;

    // The eventfd the workers raise after an outcome (OrderLink::open);
    // -1 if it could not be made, which `open` reports.
    [[nodiscard]] int outcome_wake() const noexcept {
        return outcome_fd_.get();
    }

    // Main thread, before `start`: opens the queues of `sources` and the
    // wait set over them. The first failure is returned, with the queue's
    // name in `detail`.
    [[nodiscard]] Status open(const std::string& process,
                              std::span<const std::string> sources,
                              std::string& detail) noexcept;

    // Main thread, before `start`: names the target of a handle, and the
    // tags of an output. Allocate.
    void add_target(std::uint32_t handle, TargetRef target);
    void add_output(const CompiledOutput& output, OutputHandles handles);

    // Main thread, before `start`: the thread's log queue, for the ends of
    // selections nobody asked for (Q6; D-184). None: not logged. May throw
    // std::bad_alloc.
    void set_log(std::shared_ptr<LogQueue> queue);

    // Main thread, before `start`: asked at each wake before requests are
    // taken; false: none is taken at that wake. Empty: always taken. For
    // tests only (DriverSettings::take_gate).
    void set_take_gate(std::function<bool()> gate) {
        take_gate_ = std::move(gate);
    }
    // Main thread, before `start`: called on the thread at a generation
    // change's drain once what was queued is answered and notified, before
    // the drain is reported done; it must return in bounded time. Empty:
    // none. For tests only (DriverSettings::drain_hold, #379).
    void set_drain_hold(std::function<void()> hold) {
        drain_hold_ = std::move(hold);
    }
    // For tests only, before `start`: the thread's tag reads, its posts and
    // its requests go to these instead of the tag library and the queues,
    // so that a unit test drives a started thread. Each is used on the
    // thread; `requests` gives the next request and its source, false when
    // there is none now. Borrowed; they outlive the thread.
    struct TestPorts {
        CommandReads* reads = nullptr;
        ResultPort* results = nullptr;
        std::function<bool(std::size_t&, scada_write_request&)> requests;
    };
    void set_test_ports(TestPorts ports) { test_ports_ = std::move(ports); }

    // Starts the thread. The calling thread must have blocked the stop
    // signals (2.4). The thread runs under the normal scheduler
    // (SCHED_OTHER) whatever the calling thread's policy, or under the
    // caller's where the kernel refuses that (`policy`); its stack is the
    // build setting of the workers' (D-335, D-349).
    // UNAVAILABLE if it cannot be started.
    [[nodiscard]] Status start() noexcept;

    // How the started thread is scheduled (D-349): INHERITED only where the
    // caller may not leave SCHED_IDLE. Main thread, after `start`.
    [[nodiscard]] ThreadPolicy policy() const noexcept { return policy_; }

    // The stop's first part (DI 10 steps 2 to 4; D-181): the thread takes
    // no request from now on, answers every queued order ABORTED
    // NOT_STARTED, and goes on answering the outcomes of the orders the
    // workers hold, a full result queue retried, until `stop`. Waits at
    // most a second for the first part; true when it was done. Main
    // thread, before the workers are stopped.
    bool begin_stop() noexcept { return begin_drain(false); }
    // The same at a generation change (DI 9.2 steps 1, 2 and 4; D-213):
    // first `scada_queue_next` on every `cmd` queue until it says
    // RETIRING, so that the library answers ABORTED what is still queued
    // (TD 9.5), a request it hands over all the same answered ABORTED
    // NOT_STARTED and never dispatched; then every selection ends. The
    // drain as `begin_stop` follows. Main thread, once the heartbeat said
    // RETIRING.
    bool begin_retire() noexcept { return begin_drain(true); }

    // The generation attached to, stamped on every order (DI 9.2 step 7;
    // D-213). Main thread, before `start`.
    void set_generation(std::uint32_t generation) noexcept {
        core_->set_generation(generation);
    }
    // The configuration epoch of the start (D-217). Main thread, before
    // `start`.
    void set_config_epoch(std::uint64_t epoch) noexcept {
        core_->set_config_epoch(epoch);
        acknowledged_.store(epoch, std::memory_order_release);
    }

    // Main thread: the command side of a reload to `config` (epoch
    // `epoch`), over the same links in `config`'s channel order, with
    // `carry` from the running configuration (D-217). The caller adds its
    // targets and outputs, then offers it. Allocates; may throw
    // std::bad_alloc.
    [[nodiscard]] std::unique_ptr<CommandReload> prepare_reload(
        const CompiledConfig& config, std::vector<OrderLink*> links,
        CommandCarry carry, std::uint64_t epoch);
    // The hand-over is in two steps (D-217), because a link's device views
    // are indexed by the device's position, which a reload may change:
    // the workers publish by the new positions once they took over.
    //
    // Main thread, first: hands `reload` to the thread, which from its next
    // wake, between requests, takes no request and ends no selection by
    // its sweep (outcomes and retries go on), and says so through
    // `holding_epoch`. False, and `reload` left with the caller, while an
    // earlier one is not yet taken over or its retired side not yet taken
    // back, or while the thread drains or stops (a stop or a generation
    // change in progress): false means the reload was refused, and the
    // caller reports it so (D-217).
    [[nodiscard]] bool offer_reload(
        std::unique_ptr<CommandReload>& reload) noexcept;
    // Main thread, instead of `release_reload`: ends the hold and gives the
    // offered reload back, the thread keeping its running core and taking
    // requests again from its next wake; a later offer is taken as any
    // other. Null when nothing is offered, or once `release_reload` was
    // called (the thread takes it over). 10b-3 calls it when a worker does
    // not take its hand-over within its bound, or exits under the stall
    // rule (D-217).
    [[nodiscard]] std::unique_ptr<CommandReload> withdraw_reload() noexcept;
    // The epoch of the reload the thread holds requests for; 0 for none
    // yet, and again from the thread's next wake once it was taken over or
    // withdrawn (until then it may still show a withdrawn epoch). Any
    // thread.
    [[nodiscard]] std::uint64_t holding_epoch() const noexcept {
        return holding_.load(std::memory_order_acquire);
    }
    // Main thread, second, once every worker took over: the thread takes
    // the offered reload over at its next wake and acknowledges its epoch.
    void release_reload() noexcept;
    // Wakes ended, and the selections' sweeps run (none while a reload is
    // held), for tests. Any thread.
    [[nodiscard]] std::uint64_t wakes() const noexcept {
        // Acquire: what the wake did is seen once its count is.
        return wakes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t sweeps() const noexcept {
        return sweeps_.load(std::memory_order_acquire);
    }
    // The configuration epoch the thread runs: the last one it took over.
    // Any thread.
    [[nodiscard]] std::uint64_t acknowledged_epoch() const noexcept {
        return acknowledged_.load(std::memory_order_acquire);
    }
    // Main thread: the running side the last take-over replaced (its
    // configuration, links, core and log), once the thread let go of it;
    // null before. The caller frees it, and with it the old core.
    [[nodiscard]] std::unique_ptr<CommandReload> take_retired() noexcept;
    // Orders still in flight and results held for a retry, as of the
    // thread's last wake: the stop's second part waits for none. Any
    // thread.
    [[nodiscard]] std::size_t held_by_workers() const noexcept;

    // Stops the thread and joins it: bounded, the thread waits at most a
    // second and wakes at the stop at once. An order a worker still holds
    // then stays unanswered (9.3). Main thread, after the workers stopped
    // or the stop's budget was spent; any number of times.
    void stop() noexcept;
    // The orders `stop` left unanswered (9.3); read only once it returned.
    [[nodiscard]] std::size_t unanswered() const noexcept {
        return core_->unanswered();
    }

    // Selections ended for `why`, for tests: read only once `stop` returned
    // (the join orders the thread's counts before it).
    [[nodiscard]] std::uint64_t selections_ended(
        SelectionEnd why) const noexcept {
        return core_->selections_ended(why);
    }

    // Results lost (8.8). Any thread.
    [[nodiscard]] std::uint64_t answers_dropped() const noexcept {
        return current_.load(std::memory_order_acquire)->answers_dropped();
    }
    // Outcomes of another generation dropped (DI 9.2 step 7). Any thread.
    [[nodiscard]] std::uint64_t stale_outcomes() const noexcept {
        return current_.load(std::memory_order_acquire)->stale_outcomes();
    }

private:
    bool begin_drain(bool retiring) noexcept;
    // At a generation change: every `cmd` queue read until RETIRING.
    // The stop's first part, once `begin_drain` asked for it.
    void drain() noexcept;
    void abort_queued() noexcept;
    void run() noexcept;
    // Takes what each `cmd` queue holds now, at most its record count a
    // wake (a stopped queue returns at once, D-151).
    void take_requests() noexcept;
    // Ends the wake: outcomes, retries, the sweep unless `holding`, and the
    // notify.
    void finish_wake(bool holding = false) noexcept;
    // Takes over the reload offered once released (D-217); true while one
    // is offered and not released: requests are held.
    bool adopt_reload() noexcept;
    // The selections' sweep, counted where it runs.
    std::optional<std::int64_t> sweep(std::int64_t now) noexcept;

    // CommandReads, over the tag library.
    TagReading mode(const CompiledOutput& output) noexcept override;
    TagReading panel(const CompiledOutput& output) noexcept override;
    TagReading target(const CompiledOutput& output) noexcept override;
    [[nodiscard]] TagReading read(std::uint32_t handle) const noexcept;
    [[nodiscard]] const OutputHandles* handles_of(
        const CompiledOutput& output) const noexcept;

    // ResultPort, to the `result` queues.
    int post(std::size_t source,
             const scada_write_result& result) noexcept override;

    scada_ctx* ctx_;
    const CompiledConfig* config_;
    std::vector<OrderLink*> links_;  // before `core_`, which borrows them
    const Clock* clock_;
    std::vector<scada_queue*> requests_;  // one per source
    std::vector<scada_queue*> results_;   // one per source
    scada_waitset* waitset_ = nullptr;
    int waitset_fd_ = -1;  // the wait set's own; never closed here
    Fd outcome_fd_;
    Fd stop_fd_;
    Fd drained_fd_;  // raised by the thread when `begin_stop`'s part is done
    std::unordered_map<const CompiledOutput*, OutputHandles> outputs_;
    // Made in the constructor; replaced only by `adopt_reload`, on the
    // thread. `current_` is the same core for the counts read from any
    // thread: stored before the replaced one is handed back.
    std::unique_ptr<CommandCore> core_;
    std::atomic<const CommandCore*> current_{nullptr};
    // The reload offered (release by `offer_reload`, acquire by the
    // thread), and the side it replaced (release by the thread, acquire by
    // `take_retired`). Each owns what it points to.
    std::atomic<CommandReload*> offered_{nullptr};
    std::atomic<CommandReload*> retired_{nullptr};
    std::atomic<std::uint64_t> acknowledged_{0};
    std::atomic<std::uint64_t> holding_{0};
    // The offered reload's epoch, stored before `offered_` (and ordered by
    // it), so that the thread never reads a reload a withdraw may free.
    std::atomic<std::uint64_t> offered_epoch_{0};
    std::atomic<std::uint64_t> wakes_{0};
    std::atomic<std::uint64_t> sweeps_{0};
    std::atomic<bool> released_{false};
    std::shared_ptr<LogQueue> log_queue_;  // for a reload's selection log
    // Release by `begin_stop` and `stop`, acquire by the thread at each
    // wake.
    std::atomic<bool> draining_{false};
    // The drain is a generation change's (`begin_retire`).
    std::atomic<bool> retiring_{false};
    std::function<bool()> take_gate_;
    std::function<void()> drain_hold_;
    TestPorts test_ports_;
    std::atomic<bool> stopping_{false};
    std::atomic<std::size_t> held_{0};
    pthread_t thread_{};
    bool started_ = false;  // main thread: started and not joined yet
    ThreadPolicy policy_ = ThreadPolicy::NORMAL;  // main thread
    std::int64_t last_notify_ns_ = 0;
    std::unique_ptr<SelectionLogger> selection_log_;
    // The next selection's timeout, as of the last wake: the thread wakes
    // for it (8.6, rule 5).
    std::optional<std::int64_t> next_selection_;
    bool budget_waiting_ = false;  // a fail-safe budget is still asked for
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMMAND_THREAD_H
