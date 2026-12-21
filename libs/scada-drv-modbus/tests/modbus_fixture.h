#ifndef SCADA_DRV_MODBUS_TESTS_MODBUS_FIXTURE_H
#define SCADA_DRV_MODBUS_TESTS_MODBUS_FIXTURE_H

// Expanded files for the Modbus protocol's tests, written as YAML and
// compiled by the framework's compile step with the Modbus protocol, as the
// driver and its check mode compile them (D-185). The YAML reader is the
// framework's test fixture (`compile_fixture.h`, `expanded_of`).

#include "compile_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/drv_modbus/binding.h"
#include "scada/drv_modbus/protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::drv_modbus::test {

// One channel `c1` of `channel_keys` (YAML flow-map entries) with one
// device `d1` of unit 1, `device_keys` (lines indented by eight spaces)
// and `points` (list items indented by six spaces).
inline std::string one_device(
    std::string_view points, std::string_view device_keys = {},
    std::string_view channel_keys = "type: tcp, host: 192.0.2.1") {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, ";
    text += channel_keys;
    text +=
        " }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        unit_id: 1\n";
    text += device_keys;
    text += "        points:\n";
    text += points;
    return text;
}

// The result of compiling a fixture with the Modbus protocol.
struct Compiled {
    Status status;
    driver::CompiledConfig config;
    std::vector<std::string> errors;
};

// The bound on a plan's requests (#484, D-240): at most two a segment and
// the keep-alive's. The planner's segments are not visible here; each is one
// or more of its plan points, and a point is one plan point per place (at
// least one). Counting plan points is looser than D-240's bound on segments;
// the PlanAllocation tests of scada-driver pin the exact sizes.
inline void expect_plan_bound(const driver::CompiledConfig& config) {
    for (const driver::CompiledChannel& channel : config.channels) {
        for (const driver::CompiledDevice& device : channel.devices) {
            std::size_t plan_points = 0;
            for (const driver::CompiledPoint& point : device.points) {
                if (!point.protocol) {
                    continue;
                }
                const auto& binding =
                    driver::protocol_data<ModbusPoint>(*point.protocol);
                plan_points += std::max<std::size_t>(
                    {std::size_t{1}, binding.parts, binding.places});
            }
            EXPECT_LE(device.plan.requests.size(), (2 * plan_points) + 1);
        }
    }
}

inline Compiled compile_modbus(std::string_view yaml) {
    Compiled out;
    const std::optional<conf::ExpandedConfig> file =
        driver::test::expanded_of(yaml);
    if (!file) {
        out.status = {StatusCode::INVALID_ARGUMENT, "no fixture"};
        return out;
    }
    const ModbusProtocol protocol;
    conf::Diagnostics errors;
    out.status = driver::compile_config(driver::CompileSource{.file = &*file},
                                        protocol, out.config, errors);
    out.errors = driver::test::lines_of(errors);
    expect_plan_bound(out.config);
    return out;
}

// `compile_modbus`, and a failure of the test when the compile refuses it.
inline Compiled compile_ok(std::string_view yaml) {
    Compiled compiled = compile_modbus(yaml);
    EXPECT_TRUE(compiled.status.ok()) << driver::test::joined(compiled.errors);
    return compiled;
}

// The first device of the first channel; fails the test when there is none.
inline const driver::CompiledDevice* first_device(const Compiled& compiled) {
    if (compiled.config.channels.empty() ||
        compiled.config.channels.front().devices.empty()) {
        ADD_FAILURE() << "no device: " << driver::test::joined(compiled.errors);
        return nullptr;
    }
    return &compiled.config.channels.front().devices.front();
}

inline const ModbusPoint& point_of(const driver::CompiledDevice& device,
                                   std::size_t index) {
    return driver::protocol_data<ModbusPoint>(
        *device.points.at(index).protocol);
}

// True when some error line has `code` (`CF-650`) and `text`.
inline bool has_error(const Compiled& compiled, std::string_view code,
                      std::string_view text) {
    return std::ranges::any_of(compiled.errors, [&](const std::string& line) {
        return line.find(code) != std::string::npos &&
               line.find(text) != std::string::npos;
    });
}

}  // namespace scada::drv_modbus::test

#endif  // SCADA_DRV_MODBUS_TESTS_MODBUS_FIXTURE_H
