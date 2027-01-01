#ifndef SCADA_DRIVER_SRC_LOCAL_STOP_H
#define SCADA_DRIVER_SRC_LOCAL_STOP_H

// The orderly stop of local outputs (driver interface contract 13.4, 13.5;
// #287 slice 287-d1, D-254), run by the main thread of `scada-io` (#107):
//   1. begin(): the command thread has been joined first, so that no order
//      is admitted any more and the limiters are the main thread's (the
//      SCADA review of the 287-d plan, C); the channel opener is stopped,
//      so that no channel opens during the stop (E); the scan thread is
//      asked to apply `on_shutdown` at its next cycle, and from that cycle
//      it ends every order ABORTED NOT_STARTED (A-2).
//   2. step(), at each tick of the main thread, which keeps sending its
//      watchdog notifications between two (E): it serves the write budgets
//      of limited outputs, and reports the stop done once every on_shutdown
//      write of an opened channel has left PENDING, or once the bound has
//      passed: the smaller of 5 s and what remains of the stop budget, with
//      no key of its own (Q1). It never blocks.
//   3. The main thread stops and joins the scan thread.
//   4. finish(): each row still PENDING is journalled NOT_APPLIED and logged
//      (the stop step `scada-io-safe` repeats it after the process ends),
//      each FAILED row is logged, the journal is drained after the last
//      stop cycle (E), and only then is every opened channel closed: the
//      write, the journal, the release (13.5; #528).

#include "channel_end.h"
#include "channel_opener.h"
#include "fail_safe.h"
#include "scada/common/log.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/transport.h"
#include "scan_engine.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace scada::driver::detail {

// The bound of the orderly stop's fail-safe writes: the stop step's bound
// (13.4), which a stop budget left smaller shortens (Q1; D-254).
inline constexpr std::int64_t LOCAL_STOP_BOUND_NS = 5'000'000'000;

// What the stop did, for the main thread's last records.
struct LocalStopReport {
    // Rows still PENDING at the end: journalled NOT_APPLIED, left to the
    // stop step. A row of a channel never opened is one of them.
    std::size_t not_applied = 0;
    std::size_t failed = 0;  // rows FAILED at the end (a spent budget, 8.9)
    // States handed over that the scan thread never took over: closed
    // without their on_shutdown writes. 0 in an orderly stop.
    std::size_t unadopted = 0;
    bool timed_out = false;      // the bound ended the wait
    std::size_t journalled = 0;  // journal records drained by finish()
    // Outputs that are gone and hold their level with no writer (Q3).
    std::size_t uncontrolled = 0;
};

// The rate limit of `io-failsafe-end-failed` (11.3; D-148's rule): per
// output, the first failure at once, those within the next 10 s held and
// counted, then one summary. Kept by the main thread across the ends, so
// that reloads in a row do not flood the log; by the output's name, since
// each end has its own configuration.
class EndFailureLimit {
public:
    // A failure of `output` at `now_ns`: true to log it now, else it is
    // held. Without memory for the name it is logged.
    bool admit(std::string_view output, std::int64_t now_ns) noexcept;
    // Takes one summary due by `now_ns`: the output and how many failures
    // were held. Nothing when none is due.
    struct Held {
        std::string output;
        std::uint64_t count = 0;
    };
    [[nodiscard]] std::optional<Held> due(std::int64_t now_ns);

private:
    struct Entry {
        std::int64_t until_ns = 0;
        std::uint64_t held = 0;
    };
    std::map<std::string, Entry, std::less<>> outputs_;
};

// The record of failed ends of `output`; COUNT when it stands for `count`
// above 1. `log` may be null.
void log_end_failed(LogQueue* log, const Clock& clock, std::string_view output,
                    std::uint64_t count) noexcept;

// An output the new configuration no longer serves keeps its level, since
// its `on_shutdown` is `hold`, and nothing controls it from here on (the
// committee on #528, Q3): the journal record `io-failsafe` EVENT
// `uncontrolled`, and the WARNING `io-output-uncontrolled`, both with LEVEL,
// the last level known (`unknown` without one). `log` may be null.
void log_uncontrolled(LogQueue* log, const Clock& clock,
                      std::string_view output,
                      const std::optional<TagValue>& level) noexcept;

class LocalStop {
public:
    // `engine`, `opener` and `clock` must outlive the stop.
    LocalStop(ScanEngine& engine, ChannelOpener& opener,
              const Clock& clock) noexcept
        : engine_(&engine), opener_(&opener), clock_(&clock) {}

    // Before begin(): the main thread's log queue (D-148).
    void set_log(std::shared_ptr<LogQueue> queue) noexcept {
        log_ = std::move(queue);
    }
    // Before begin(): the service of the write budgets, which the command
    // thread ran until it was joined (D-272): `CommandCore::serve_fail_safe`
    // on the main thread. None when no output has `write_limits`.
    void set_budget_server(std::function<void(std::int64_t)> serve) {
        serve_ = std::move(serve);
    }

    // Main thread, once, at the stop signal, after the command thread was
    // joined. `remaining_budget_ns` is what is left of the stop budget.
    void begin(std::int64_t now, std::int64_t remaining_budget_ns) noexcept;

    // Instead of begin(): the channels end while the process goes on (a
    // reload or a generation change; the committee on 107-c2b, Q4; D-353).
    // Each output `end` names writes its `on_shutdown` once; one that is
    // gone and holds its level is recorded by finish(). `end` and
    // `failures` outlive the stop.
    void begin_end(std::int64_t now, std::int64_t remaining_budget_ns,
                   const ChannelEnd& end, EndFailureLimit& failures) noexcept;

    // Main thread: true once the stop's writes are done or its bound has
    // passed; then stop and join the scan thread, and call finish().
    [[nodiscard]] bool step(std::int64_t now) noexcept;

    // Main thread, once, after the scan thread has ended. `record` gets
    // every journal record left, the NOT_APPLIED ones included.
    LocalStopReport finish(
        const std::function<void(const FailSafeRecord&)>& record) noexcept;

private:
    void log_row(std::uint32_t row, bool failed) noexcept;
    // A row of an end whose one write was not answered OK.
    void end_failed(std::uint32_t row) noexcept;
    // Records each output gone at its level; how many.
    std::size_t record_uncontrolled() noexcept;
    void start(std::int64_t now, std::int64_t remaining_budget_ns) noexcept;

    ScanEngine* engine_;
    ChannelOpener* opener_;
    const Clock* clock_;
    std::shared_ptr<LogQueue> log_;
    std::function<void(std::int64_t)> serve_;
    std::int64_t deadline_ns_ = 0;
    bool begun_ = false;
    std::uint64_t request_ = 0;  // the engine's number for this stop's request
    bool timed_out_ = false;
    EndFailureLimit* failures_ = nullptr;  // set by begin_end
    const ChannelEnd* end_ = nullptr;      // set by begin_end
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_LOCAL_STOP_H
