#include "write_list_warnings.h"

#include "pacing_warnings.h"
#include "scada/conf/diagnostic.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

// The shorter of two limits, 0 being none.
std::int64_t shorter(std::int64_t limit_ns, std::int64_t other_ns) noexcept {
    if (other_ns <= 0) {
        return limit_ns;
    }
    return limit_ns <= 0 ? other_ns : std::min(limit_ns, other_ns);
}

// The writes of the longest of `output`'s lists.
std::uint8_t longest_list(const CompiledOutput& output) noexcept {
    return std::max({output.value.size, output.on.size, output.off.size});
}

// The shortest period of a poll group `device`'s plan reads in; 0: none.
std::int64_t shortest_period(const CompiledChannel& channel,
                             const CompiledDevice& device) noexcept {
    std::int64_t shortest = 0;
    const std::size_t groups =
        std::min(channel.poll_groups.size(), device.plan.by_group.size());
    for (std::size_t group = 0; group < groups; ++group) {
        if (!device.plan.by_group[group].empty()) {
            shortest = shorter(shortest, channel.poll_groups[group].period_ns);
        }
    }
    return shortest;
}

// A unit as it is gathered: its key, write interval, limits and longest
// list.
struct Gathered {
    std::uint32_t key = CompiledDevice::OWN_UNIT;
    std::int64_t interval_ns = 0;
    UnitHold hold;
};

}  // namespace

std::vector<UnitHold> unit_holds(const CompiledChannel& channel) {
    std::vector<Gathered> units;
    for (std::size_t index = 0; index < channel.devices.size(); ++index) {
        const CompiledDevice& device = channel.devices[index];
        // OWN_UNIT is never shared: each such device is a unit of its own,
        // as the scheduler keys them.
        auto found = units.end();
        if (device.unit != CompiledDevice::OWN_UNIT) {
            found = std::find_if(units.begin(), units.end(),
                                 [&device](const Gathered& unit) {
                                     return unit.key == device.unit;
                                 });
        }
        if (found == units.end()) {
            units.push_back(
                Gathered{.key = device.unit,
                         .interval_ns = channel.pacing.min_write_interval_ns,
                         .hold = UnitHold{.device = index}});
            found = units.end() - 1;
        }
        Gathered& unit = *found;
        // The scheduler paces a unit at the largest interval of all its
        // devices, a disabled one included (Scheduler's constructor), and
        // the warning describes what the scheduler does (D-385). Only the
        // enabled devices poll, keep alive and write.
        unit.interval_ns =
            std::max(unit.interval_ns, device.pacing.min_write_interval_ns);
        if (!device.enabled) {
            continue;
        }
        unit.hold.poll_ns =
            shorter(unit.hold.poll_ns, shortest_period(channel, device));
        unit.hold.idle_ns = shorter(unit.hold.idle_ns, device.idle_timeout_ns);
        unit.hold.keepalive_ns =
            shorter(unit.hold.keepalive_ns, device.keepalive_ns);
        for (std::size_t output = 0; output < device.outputs.size(); ++output) {
            if (device.outputs[output].local) {
                continue;
            }
            const std::uint8_t writes = longest_list(device.outputs[output]);
            if (writes > unit.hold.writes) {
                unit.hold.device = index;
                unit.hold.output = output;
                unit.hold.writes = writes;
            }
        }
    }
    std::vector<UnitHold> holds;
    for (Gathered& unit : units) {
        if (unit.hold.writes == 0) {
            continue;
        }
        // At most WRITE_STEPS_MAX - 1 intervals of at most 60 s (CS 4.5,
        // 4.6: `min_write_interval` is 0 s to 60 s, the compile's PACING
        // range): no overflow.
        unit.hold.held_ns =
            static_cast<std::int64_t>(unit.hold.writes - 1) * unit.interval_ns;
        holds.push_back(unit.hold);
    }
    return holds;
}

void warn_long_write_lists(
    const CompiledChannel& channel,
    std::span<const std::vector<std::optional<conf::Diagnostic>>> places,
    conf::Diagnostics& out) {
    if (!channel.enabled) {
        return;
    }
    for (const UnitHold& hold : unit_holds(channel)) {
        // The shortest limit names the warning; on a tie, the poll period,
        // then `idle_timeout`.
        std::int64_t limit_ns = hold.poll_ns;
        std::string what = "its shortest poll period";
        if (hold.idle_ns > 0 && (limit_ns <= 0 || hold.idle_ns < limit_ns)) {
            limit_ns = hold.idle_ns;
            what = "idle_timeout";
        }
        if (hold.keepalive_ns > 0 &&
            (limit_ns <= 0 || hold.keepalive_ns < limit_ns)) {
            limit_ns = hold.keepalive_ns;
            what = "keepalive";
        }
        if (limit_ns <= 0 || hold.held_ns <= limit_ns ||
            hold.device >= places.size() ||
            hold.output >= places[hold.device].size()) {
            continue;
        }
        const std::optional<conf::Diagnostic>& place =
            places[hold.device][hold.output];
        if (!place.has_value()) {
            continue;
        }
        const CompiledDevice& device = channel.devices[hold.device];
        conf::Diagnostic warning = *place;
        warning.severity = conf::Severity::WARNING;
        warning.code = FRAMEWORK_WARNING_WRITE_LIST;
        std::string& message = warning.message;
        message = "output ";
        message += device.outputs[hold.output].name;
        message += ": its write list holds ";
        if (device.unit == CompiledDevice::OWN_UNIT) {
            message += "device ";
            message += device.name;
        } else {
            message += "unit ";
            message += std::to_string(device.unit);
        }
        message += " for ";
        message += warning_duration(hold.held_ns);
        message += ", longer than ";
        message += what;
        message += ' ';
        message += warning_duration(limit_ns);
        out.add(std::move(warning));
    }
}

}  // namespace scada::driver::detail
