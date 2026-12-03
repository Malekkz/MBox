#ifndef SCADA_DRIVER_RELOAD_H
#define SCADA_DRIVER_RELOAD_H

// The plan of a reload (driver interface contract 12; decision D-214): what
// a new configuration of the same `config_hash` changes against the one
// running, row by row of the table of 12, each object matched by name. The
// plan is pure: the driver's swap (slice 10b) carries it out.

#include "scada/common/result.h"
#include "scada/driver/compiled.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace scada::driver {

// What happens to a device or a channel that is enabled in one
// configuration and not in the other (the row "enabled or disabled").
enum class EnableChange : std::uint8_t {
    NONE,
    ENABLED,   // it goes CONNECTING
    DISABLED,  // its selections end, it disconnects, its points NOT_INIT
};

// One device kept by the reload: its indexes in both configurations and
// the rows that apply to it.
struct DevicePlan {
    std::uint32_t old_index = 0;
    std::uint32_t new_index = 0;
    // The row "a device's addresses, encoding or identity": INITIALISING,
    // its points NOT_INIT until read, its selections end.
    bool reset = false;
    // A row applied live at the next boundary (timing, scaling, markers,
    // `max_age`, read rules); the device's run-time objects are kept.
    bool live = false;
    EnableChange enable = EnableChange::NONE;
    // For each point of the new device, the index of the point of the same
    // name in the old one, so that run-time objects follow the name.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::uint32_t> point_from{};
};

// One channel kept by the reload.
struct ChannelPlan {
    std::uint32_t old_index = 0;
    std::uint32_t new_index = 0;
    // The row "a channel's address, port, serial settings": it reconnects.
    bool reconnect = false;
    bool live = false;
    EnableChange enable = EnableChange::NONE;
    // In the order of the new channel's devices.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<DevicePlan> devices{};
};

// Where an output stands in a configuration.
struct OutputAt {
    std::uint32_t channel = 0;
    std::uint32_t device = 0;
    std::uint32_t output = 0;

    friend bool operator==(const OutputAt&, const OutputAt&) = default;
};

// One output kept by the reload.
struct OutputPlan {
    OutputAt old_place{};
    OutputAt new_place{};
    // Its selection and refresh end, and an order checked under the old
    // configuration is answered ABORTED NOT_STARTED (the lead's B2): the
    // output's own row (its encoding, its target's keys, limits, select
    // model, timeout, refresh, rate limits, fail-safe keys), or a device or
    // channel row of the device it is on, in either configuration.
    bool ends = false;
    // The row "an output's area authority": the AUTO selections and
    // refreshes the new entry would refuse end; nothing else does (R-23).
    bool authority = false;
};

// The plan, or the reason the reload is refused.
struct ReloadPlan {
    // Set when the reload is refused: the new configuration changes what
    // only a generation change or a restart may change (12; the lead's Q2).
    // Every other field is then empty.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::optional<std::string> refusal{};
    // A change of `process_settings` or of the file's own enumerations.
    bool live = false;
    // In the order of the new configuration's channels.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<ChannelPlan> channels{};
    // In the order of the new configuration's outputs, channel by channel
    // and device by device.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<OutputPlan> outputs{};
};

// True when nothing changes but `config_id`: no row applies anywhere and
// every object keeps its index.
[[nodiscard]] bool unchanged(const ReloadPlan& plan) noexcept;

// The plan of replacing `old` by `now`, two configurations of the same
// `config_hash`. Channels match by name, devices by name within their
// channel, points by name within their device, outputs by name. A channel,
// device, point or output that is in one configuration and not in the
// other, a point whose tag type, tag or bits differ, or other sources of
// commands, refuse the plan (`refusal`). Fails with RESOURCE_EXHAUSTED
// when memory runs out.
[[nodiscard]] Result<ReloadPlan> reload_plan(
    const CompiledConfig& old, const CompiledConfig& now) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_RELOAD_H
