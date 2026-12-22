#include "failing_wait.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace scada::tagd::detail {

FailingWait::FailingWait(std::int64_t period_ns) noexcept
    : period_ns_(period_ns > 0 ? period_ns : FAILING_WARNING_PERIOD_NS) {}

std::optional<FailingFields> FailingWait::failed(std::string reason,
                                                 std::int64_t now_ns,
                                                 std::int64_t wall_us) {
    if (!failing_) {
        failing_ = true;
        warned_ = false;
        fields_ =
            FailingFields{.reason = {}, .count = 0, .first_time_us = wall_us};
        next_due_ns_ = now_ns + period_ns_;
    }
    fields_.reason = std::move(reason);
    ++fields_.count;
    if (now_ns < next_due_ns_) {
        return std::nullopt;
    }
    // From the time it is logged, not from the time it was due.
    next_due_ns_ = now_ns + period_ns_;
    warned_ = true;
    return fields_;
}

std::optional<FailingFields> FailingWait::ended() noexcept {
    if (!failing_) {
        return std::nullopt;
    }
    failing_ = false;
    if (!warned_) {
        return std::nullopt;
    }
    warned_ = false;
    return std::move(fields_);
}

}  // namespace scada::tagd::detail
