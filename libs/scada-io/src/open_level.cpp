#include "open_level.h"

#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"

#include <cstddef>
#include <optional>

namespace scada::io::detail {

namespace {

// The level an output's `safe_state` writes on a line: ON is high, OFF
// low, a VALUE its low bit.
bool safe_level(const driver::OrderChoice& choice) noexcept {
    if (choice.list == driver::OrderList::ON) {
        return true;
    }
    if (choice.list == driver::OrderList::OFF) {
        return false;
    }
    return (choice.pattern & 1U) != 0;
}

}  // namespace

std::optional<bool> level_at_start(const driver::CompiledDevice& device,
                                   const driver::CompiledOutput& output,
                                   driver::OpenKind kind, std::size_t first,
                                   std::size_t points,
                                   std::size_t& index) noexcept {
    index = first + output.point;
    if (!device.enabled || output.point >= device.points.size() ||
        index >= points || !output.held.empty()) {
        return std::nullopt;
    }
    const std::optional<driver::OrderChoice>& safe = output.fail_safe.safe;
    if (safe.has_value() && driver::opens_at_safe(output, kind)) {
        return safe_level(*safe);
    }
    if (kind == driver::OpenKind::START &&
        output.fail_safe.at_start == driver::AtStart::LEVEL) {
        return (output.fail_safe.start_level.pattern & 1U) != 0;
    }
    return std::nullopt;
}

}  // namespace scada::io::detail
