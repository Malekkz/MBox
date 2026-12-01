#ifndef SCADA_DRIVER_TESTS_HOLD_FAIL_SAFE_H
#define SCADA_DRIVER_TESTS_HOLD_FAIL_SAFE_H

// Fail-safe data that holds in every case and has no refresh, for outputs
// built in code by tests and by `scada-drv-test --output` (D-150): such an
// output takes commands (R-22 refuses them on an output whose fail-safe
// data is not compiled, or would act).

#include "scada/driver/compiled.h"

#include <cstdint>

namespace scada::driver::test {

inline constexpr std::int64_t HOLD_RETRY_NS = 5'000'000'000;  // CS default
inline constexpr std::uint8_t HOLD_MAX_REFUSALS = 3;          // CS default

inline constexpr OutputFailSafe HOLD_FAIL_SAFE{
    .on_shutdown = FailSafeAction::HOLD,
    .on_control_loss = FailSafeAction::HOLD,
    .on_generation_change = FailSafeAction::HOLD,
    .retry_ns = HOLD_RETRY_NS,
    .max_refusals = HOLD_MAX_REFUSALS,
};

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_HOLD_FAIL_SAFE_H
