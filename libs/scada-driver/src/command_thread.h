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
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "selection_log.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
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

    // Starts the thread. The calling thread must have blocked the stop
    // signals (2.4). UNAVAILABLE if it cannot be started.
    [[nodiscard]] Status start() noexcept;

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
        core_.set_generation(generation);
    }
    // Orders still in flight and results held for a retry, as of the
    // thread's last wake: the stop's second part waits for none. Any
    // thread.
    [[nodiscard]] std::size_t held_by_workers() const noexcept;

    // Stops the thread and joins it: bounded, the thread waits at most a
    // second and wakes at the stop at once. An order a worker still holds
    // then stays unanswered (9.3). Main thread, after the workers stopped
    // or the stop's budget was spent; any number of times.
    void stop() noexcept;

    // Results lost (8.8). Any thread.
    [[nodiscard]] std::uint64_t answers_dropped() const noexcept {
        return core_.answers_dropped();
    }
    // Outcomes of another generation dropped (DI 9.2 step 7). Any thread.
    [[nodiscard]] std::uint64_t stale_outcomes() const noexcept {
        return core_.stale_outcomes();
    }

private:
    bool begin_drain(bool retiring) noexcept;
    // At a generation change: every `cmd` queue read until RETIRING.
    void abort_queued() noexcept;
    void run() noexcept;
    // Takes what each `cmd` queue holds now, at most its record count a
    // wake (a stopped queue returns at once, D-151).
    void take_requests() noexcept;
    // Ends the wake: outcomes, retries and the notify.
    void finish_wake() noexcept;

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
    CommandCore core_;
    // Release by `begin_stop` and `stop`, acquire by the thread at each
    // wake.
    std::atomic<bool> draining_{false};
    // The drain is a generation change's (`begin_retire`).
    std::atomic<bool> retiring_{false};
    std::function<bool()> take_gate_;
    std::atomic<bool> stopping_{false};
    std::atomic<std::size_t> held_{0};
    std::jthread thread_;
    std::int64_t last_notify_ns_ = 0;
    std::unique_ptr<SelectionLogger> selection_log_;
    // The next selection's timeout, as of the last wake: the thread wakes
    // for it (8.6, rule 5).
    std::optional<std::int64_t> next_selection_;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMMAND_THREAD_H
