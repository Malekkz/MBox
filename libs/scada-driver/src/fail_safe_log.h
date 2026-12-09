#ifndef SCADA_DRIVER_SRC_FAIL_SAFE_LOG_H
#define SCADA_DRIVER_SRC_FAIL_SAFE_LOG_H

// The fail-safe journal of local outputs to the log (driver interface
// contract 8.13.5; #287 slice 287-d2, D-274). Until phase 5 posts the
// journal to the events queue, the main thread of `scada-io` (#107) drains
// it into log records at each tick, and once more after the orderly stop's
// `LocalStop::finish`. It also logs what the scan engine counts for the
// main thread: records the ring had no room for (`safe_unjournalled`), and
// the start and the end of each channel's disagreement between the HAL and
// the channel's state (the SCADA ruling on PR 349; D-272).
//
// Main thread only. Allocates (log fields are formatted); not real-time.

#include "fail_safe.h"
#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/driver/transport.h"
#include "scan_engine.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace scada::driver::detail {

// The words of a journal record's fields, for the log and its tests.
[[nodiscard]] std::string_view state_word(FailSafeState state) noexcept;
[[nodiscard]] std::string_view condition_word(
    FailSafeCondition condition) noexcept;
[[nodiscard]] std::string_view control_word(ControlRead control) noexcept;
[[nodiscard]] std::string_view event_word(FailSafeEvent event) noexcept;

class FailSafeLog {
    struct Key {
        explicit Key() = default;
    };

public:
    FailSafeLog(Key /*key*/, const Clock& clock,
                std::vector<bool> disagrees) noexcept
        : clock_(&clock), disagrees_(std::move(disagrees)) {}

    // Builds the log of `engine`'s journal: one disagreement flag per
    // channel. `engine` and `clock` must outlive it. Out of memory:
    // RESOURCE_EXHAUSTED.
    [[nodiscard]] static Result<std::unique_ptr<FailSafeLog>> create(
        const ScanEngine& engine, const Clock& clock) noexcept;

    // The main thread's log queue (D-148); none: nothing is logged, and
    // the journal is still drained so that the ring keeps room.
    void set_log(std::shared_ptr<LogQueue> queue) noexcept {
        log_ = std::move(queue);
    }

    // Main thread: every journal record taken from `engine` as a log record
    // (`record`), then a record for any growth of `safe_unjournalled`, then
    // one for each channel whose disagreement started or ended since the
    // last call. Returns the journal records taken.
    std::size_t drain(ScanEngine& engine) noexcept;

    // One journal record as a log record, MESSAGE_ID `io-failsafe`: the
    // output, the EVENT, and for a state change FROM and TO. The level is
    // ERROR for a change to FAILED, WARNING for PENDING and NOT_APPLIED,
    // NOTICE otherwise. Also `LocalStop::finish`'s record callback.
    void record(const ScanEngine& engine,
                const FailSafeRecord& record) noexcept;

private:
    const Clock* clock_;
    std::shared_ptr<LogQueue> log_;
    std::vector<bool> disagrees_;
    std::uint64_t unjournalled_ = 0;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_FAIL_SAFE_LOG_H
