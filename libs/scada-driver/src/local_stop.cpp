#include "local_stop.h"

#include "channel_opener.h"
#include "fail_safe.h"
#include "scada/common/log.h"
#include "scada/driver/compiled.h"
#include "scan_engine.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string_view>

namespace scada::driver::detail {

void LocalStop::begin(std::int64_t now,
                      std::int64_t remaining_budget_ns) noexcept {
    if (begun_) {
        return;
    }
    begun_ = true;
    // No open from now on, before the close loop (E): a channel that opens
    // during the stop would be closed without its on_shutdown writes.
    opener_->stop();
    deadline_ns_ = now + std::clamp<std::int64_t>(remaining_budget_ns, 0,
                                                  LOCAL_STOP_BOUND_NS);
    engine_->request_fail_safe_shutdown();
}

bool LocalStop::step(std::int64_t now) noexcept {
    if (!begun_) {
        return false;
    }
    // The command thread is joined (C): its budget service runs here, so a
    // limited on_shutdown write is granted, or FAILED when the day's
    // budget is spent.
    if (serve_) {
        serve_(now);
    }
    if (engine_->stop_cycles() > 0 && engine_->stop_settled()) {
        return true;
    }
    if (now >= deadline_ns_) {
        timed_out_ = true;
        return true;
    }
    return false;
}

LocalStopReport LocalStop::finish(
    const std::function<void(const FailSafeRecord&)>& record) noexcept {
    LocalStopReport report;
    report.timed_out = timed_out_;
    const std::int64_t now = clock_->monotonic_ns();
    const auto rows = static_cast<std::uint32_t>(engine_->fail_safe_rows());
    for (std::uint32_t row = 0; row < rows; ++row) {
        const FailSafeState state = engine_->fail_safe_state(row);
        if (state == FailSafeState::FAILED) {
            ++report.failed;
            log_row(row, true);
        } else if (state == FailSafeState::PENDING) {
            log_row(row, false);
        }
    }
    // The scan thread has ended: the journal's one producer is now this
    // thread (D-253).
    report.not_applied = engine_->journal_not_applied(now);
    // close_channel only after set_safe_state (13.5): every state the stop
    // cycles took over had its on_shutdown written or left PENDING.
    report.unadopted = opener_->close_all();
    FailSafeRecord taken{};
    while (engine_->take_fail_safe_record(taken)) {
        ++report.journalled;
        if (record) {
            record(taken);
        }
    }
    return report;
}

void LocalStop::log_row(std::uint32_t row, bool failed) noexcept {
    if (log_ == nullptr) {
        return;
    }
    const CompiledOutput* output = engine_->fail_safe_output(row);
    const std::string_view name =
        output != nullptr ? std::string_view(output->name) : std::string_view();
    if (failed) {
        // ERROR, as the stop step's io-safe-write-failed: the output is left
        // in a state not known, with no further try (the committee on PR
        // 468; D-305).
        (void)log_->push(
            LogLevel::ERROR, clock_->realtime_ns(),
            "output's fail-safe write failed at the stop",
            {{"MESSAGE_ID", "io-failsafe-stop-failed"}, {"OUTPUT", name}});
        return;
    }
    (void)log_->push(
        LogLevel::WARNING, clock_->realtime_ns(),
        "output's fail-safe write not applied at the stop: "
        "left to the stop step",
        {{"MESSAGE_ID", "io-failsafe-not-applied"}, {"OUTPUT", name}});
}

}  // namespace scada::driver::detail
