#ifndef SCADA_DRIVER_CARRY_TYPES_H
#define SCADA_DRIVER_CARRY_TYPES_H

// The maps by which a channel's run-time objects pass to the engine of a
// new configuration at a reload (DI 3.2, 12; D-216), apart from carry.h so
// that the run-time classes (failure.h, scheduler.h) can take them without
// the compiled configuration.

#include <cstdint>
#include <limits>
#include <vector>

namespace scada::driver {

inline constexpr std::uint32_t NOT_CARRIED =
    std::numeric_limits<std::uint32_t>::max();

// One device of the new channel.
struct DeviceCarry {
    // The device of the old channel of its name.
    std::uint32_t from = 0;
    // Its state starts again (INITIALISING, its points NOT_INIT, its
    // demotion count and back-off reset): its reset row, or it was enabled
    // or disabled. Its diagnostic counters are kept either way (DI 3.2).
    bool reset = false;
    // For each of its points, the old device's point of its name.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::uint32_t> point_from{};
};

// Where an output of the old channel goes.
struct OutputMove {
    std::uint32_t device = NOT_CARRIED;  // NOT_CARRIED: to another channel
    std::uint32_t output = 0;
    // Its row ends it (OutputPlan::ends): an order checked under the old
    // configuration is answered ABORTED NOT_STARTED (the lead's B2).
    bool ends = true;
};

struct ChannelCarry {
    // In the order of the new channel's devices.
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    std::vector<DeviceCarry> devices{};
    // Per old device, its index in the new channel.
    std::vector<std::uint32_t> device_to{};
    // Per old device, per old output.
    std::vector<std::vector<OutputMove>> outputs{};
    // Per new poll group, the old group of its name, or NOT_CARRIED.
    std::vector<std::uint32_t> group_from{};
    // NOLINTEND(readability-redundant-member-init)
    // The channel reconnects (its reset row): the driver's own close, then
    // a connect without back-off.
    bool reconnect = false;
};

// The command thread's side (D-217): where each old output, device and
// point is in the new configuration, so that the orders in flight, the
// selections, the rate references and the write limiters follow the name.

// Where an output of the old configuration goes.
struct CommandOutputMove {
    // Its place in the new configuration; NOT_CARRIED when the plan has
    // no output of its name (never in a plan that pairs).
    std::uint32_t channel = NOT_CARRIED;
    std::uint32_t device = 0;
    std::uint32_t output = 0;
    // Its own row, or a device or channel row of its device, in either
    // configuration (OutputPlan::ends): its selection ends, and an order
    // checked under the old configuration is answered ABORTED NOT_STARTED
    // (the lead's B2).
    bool ends = true;
    // Its area authority changed (R-23): an AUTO selection the new entry
    // refuses ends.
    bool authority = false;
};

// Where a device of the old configuration goes.
struct CommandDeviceMove {
    std::uint32_t channel = NOT_CARRIED;
    std::uint32_t device = 0;
    // It starts again (its reset row, enabled or disabled), as
    // DeviceCarry::reset: a READ_NOW checked before is not sent.
    bool reset = true;
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    // Per old point, its index in the new device; NOT_CARRIED for none.
    std::vector<std::uint32_t> point_to{};
    // Per old output of the device.
    std::vector<CommandOutputMove> outputs{};
    // NOLINTEND(readability-redundant-member-init)
};

struct CommandCarry {
    // Per old channel, per old device.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::vector<CommandDeviceMove>> devices{};
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_CARRY_TYPES_H
