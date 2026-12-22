#ifndef SCADA_TAGD_FAILING_WAIT_H
#define SCADA_TAGD_FAILING_WAIT_H

// The start's wait for a usable version while it keeps failing (decision
// D-321, the pattern of D-320): a version store whose `active` or version
// cannot be read, or a tag-set.json that cannot be read. scada-tagd reports
// readiness and waits in-process, so it stays under its unit's start limit;
// this keeps the problem visible meanwhile: the first failure's own record
// (the caller's), a WARNING every period while it lasts, and a NOTICE when
// it ends, only if a WARNING was logged. Private to libscada-tagd.

#include <cstdint>
#include <optional>
#include <string>

namespace scada::tagd::detail {

// The period of the WARNING: 10 min, at most 144 records a day.
inline constexpr std::int64_t FAILING_WARNING_PERIOD_NS =
    std::int64_t{600} * 1'000'000'000;

// The fields of the episode's WARNING and of its closing NOTICE.
struct FailingFields {
    std::string reason;              // the latest failure's (the WARNING's)
    std::uint64_t count = 0;         // failed looks in the episode
    std::int64_t first_time_us = 0;  // wall time of the first, since the epoch
};

// One episode at a time. Not thread-safe: the main loop's only.
class FailingWait {
public:
    // `period_ns` above 0; 0 or less takes FAILING_WARNING_PERIOD_NS.
    explicit FailingWait(std::int64_t period_ns) noexcept;

    // A look failed for `reason`, at monotonic `now_ns` and wall time
    // `wall_us`. The first failure starts an episode. The WARNING's fields
    // when one is due: a period after the first failure, and then a period
    // after the last WARNING was logged, so a long pause gives one record,
    // not a burst.
    [[nodiscard]] std::optional<FailingFields> failed(std::string reason,
                                                      std::int64_t now_ns,
                                                      std::int64_t wall_us);

    // The wait stopped failing. The NOTICE's fields if a WARNING was logged
    // in the episode, nothing otherwise; the episode ends either way.
    [[nodiscard]] std::optional<FailingFields> ended() noexcept;

    // Whether an episode is going on.
    [[nodiscard]] bool failing() const noexcept { return failing_; }

private:
    std::int64_t period_ns_;
    bool failing_ = false;
    bool warned_ = false;
    std::int64_t next_due_ns_ = 0;
    FailingFields fields_;
};

}  // namespace scada::tagd::detail

#endif  // SCADA_TAGD_FAILING_WAIT_H
