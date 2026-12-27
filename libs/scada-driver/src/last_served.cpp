#include "last_served.h"

#include "channel_end.h"
#include "running_config.h"
#include "scada/confstore/store.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/reload.h"
#include "stop_step.h"

#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <unistd.h>

namespace scada::driver::detail {

namespace {

LastServed compare(const confstore::Store& store, std::string_view process,
                   const std::string& running_dir, const CompiledConfig& now,
                   const Hal& hal, const ZoneSource& zones) {
    LastServed out;
    const RunningRead running = read_running(running_dir, ::geteuid());
    const auto* const recorded = std::get_if<RunningConfig>(&running);
    if (recorded == nullptr || recorded->config_id == now.config_id) {
        return out;
    }
    std::string_view unusable;
    const std::optional<StepLoad> loaded =
        load_running(store, process, running, hal, zones, unusable);
    if (!loaded.has_value()) {
        out.not_compared = "no version is the recorded configuration";
        return out;
    }
    if (loaded->config == nullptr) {
        out.not_compared = loaded->reason;
        return out;
    }
    const CompiledConfig& last = *loaded->config;
    for (const OutputAt& place : gone_outputs(last, now)) {
        const CompiledOutput& output = last.channels[place.channel]
                                           .devices[place.device]
                                           .outputs[place.output];
        if (output.fail_safe.on_shutdown == FailSafeAction::HOLD) {
            out.uncontrolled.push_back(output.name);
        }
    }
    return out;
}

}  // namespace

LastServed compare_last_served(const confstore::Store& store,
                               std::string_view process,
                               const std::string& running_dir,
                               const CompiledConfig& now, const Hal& hal,
                               const ZoneSource& zones) noexcept {
    try {
        return compare(store, process, running_dir, now, hal, zones);
    } catch (const std::bad_alloc&) {
        LastServed out;
        out.not_compared = "out of memory";  // short: needs none
        return out;
    }
}

}  // namespace scada::driver::detail
