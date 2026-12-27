#ifndef SCADA_DRIVER_SRC_STOP_BUDGET_REFUSAL_H
#define SCADA_DRIVER_SRC_STOP_BUDGET_REFUSAL_H

// The message of the framework's refusal CF-645 (driver interface contract
// 17.1; D-286): a channel whose stop budget exceeds STOP_BUDGET_LIMIT_NS.

#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"

#include <cstdint>
#include <span>
#include <string>

namespace scada::driver::detail {

// The CF-645 message of `channel`, whose stop budget is `budget_ns` and its
// parts `parts` (as `stop_budget_parts` gives them): "channel {name}: stop
// budget {b} ms exceeds 62000 ms ({parts})", and on `rtu_over_tcp` "; on
// rtu_over_tcp the rest of a forwarded answer has the time-out again"
// (D-372). Milliseconds are rounded up,
// so that a budget past the limit by a part of a millisecond never reads
// as the limit (the C++ review of PR 399). A part naming no device of
// `channel` is left out.
[[nodiscard]] std::string stop_budget_refusal(
    const CompiledChannel& channel, std::int64_t budget_ns,
    std::span<const UnitBudget> parts);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_STOP_BUDGET_REFUSAL_H
