#ifndef SCADA_DRIVER_SRC_SELECTION_LOG_H
#define SCADA_DRIVER_SRC_SELECTION_LOG_H

// The command thread's log of the selections nobody asked to end (driver
// interface contract 8.6, 11.3; the committee on slice 7, Q6; D-184): one
// INFO record per selection ended by its timeout, a mode change, its mode's
// owner down, a device restart, a reload or its SELECT's OK lost, naming the
// output and the cause and never the user. Rate-limited per output and cause by
// LogLimit: within a period the rest are counted, and a summary carries the
// count.
//
// Command thread only. Nothing after the constructor allocates, locks or
// makes a system call. A record the full queue refuses gives its count back
// to the limit (PR 182 M2).

#include "command_core.h"
#include "log_limit.h"
#include "scada/common/log.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace scada::driver::detail {

// The REASON of a selection's end record.
[[nodiscard]] std::string_view selection_end_text(SelectionEnd why) noexcept;

class SelectionLogger final : public SelectionLog {
public:
    // The log of `config`'s outputs, in the order CommandCore counts them,
    // into `queue`; a null queue logs nothing. `config` and `clock` must
    // outlive it. May throw std::bad_alloc.
    SelectionLogger(const CompiledConfig& config,
                    std::shared_ptr<LogQueue> queue, const Clock& clock);

    void selection_ended(std::size_t output, const CompiledOutput& compiled,
                         SelectionEnd why,
                         std::int64_t now_ns) noexcept override;

    // Logs the summaries whose period ended by `now_ns`, while the queue
    // has room; the rest stay due.
    void due(std::int64_t now_ns) noexcept;

    // At the stop: logs every held summary, while the queue has room.
    void flush() noexcept;

private:
    // Logs one record of `count` ends; false when the queue refused it.
    bool push(std::size_t output, SelectionEnd why,
              std::uint64_t count) noexcept;

    std::shared_ptr<LogQueue> queue_;
    const Clock* clock_;
    std::vector<std::string_view> names_;  // per output
    LogLimit limit_;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SELECTION_LOG_H
