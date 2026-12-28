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

    // Main thread, at each look: journal records taken from `engine` as log
    // records (`record`), then a record for any growth of
    // `safe_unjournalled`, then one for each channel whose disagreement
    // started or ended since the last call. It takes no more than the log
    // queue has room for, and at most half the queue's capacity: the rest
    // stays in the ring for the next look, so a burst larger than the queue
    // (a reopen of many outputs) loses no record (#640, D-399). Returns the
    // journal records taken.
    std::size_t drain(ScanEngine& engine) noexcept;

    // The same for the last look, when no next one comes (the scan thread
    // has ended): takes every record, and waits for room as `wait_for_room`
    // does.
    std::size_t drain_last(ScanEngine& engine) noexcept;

    // Waits while the log queue is full, for at most ROOM_WAITS waits of
    // ROOM_WAIT_NS in the life of this object: the lines are released after
    // the journal, and it may hold that back only so long (8.13.5). After
    // that a record the queue has no room for is dropped, and the queue
    // counts it.
    void wait_for_room() noexcept;

    // One journal record as a log record, MESSAGE_ID `io-failsafe`: the
    // output, the EVENT, and for a state change FROM and TO. The level is
    // ERROR for a change to FAILED, WARNING for PENDING and NOT_APPLIED,
    // NOTICE otherwise. Also `LocalStop::finish`'s record callback.
    void record(const ScanEngine& engine,
                const FailSafeRecord& record) noexcept;

private:
    static constexpr long ROOM_WAIT_NS = 1'000'000;  // 1 ms
    static constexpr int ROOM_WAITS = 100;

    // True when a record pushed now would be dropped.
    [[nodiscard]] bool full() const noexcept;
    // The counts' and the disagreements' records; what finds no room is
    // logged at the next look.
    void log_counts(ScanEngine& engine) noexcept;

    const Clock* clock_;
    int waits_left_ = ROOM_WAITS;
    std::shared_ptr<LogQueue> log_;
    std::vector<bool> disagrees_;
    std::uint64_t unjournalled_ = 0;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_FAIL_SAFE_LOG_H
