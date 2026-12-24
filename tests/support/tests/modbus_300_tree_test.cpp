// The load check of the 300-device tree (issue #108; the committee's
// ruling "Load" on its plan): every gateway unit needs at most about 70 %
// of its pacing budget, counting the late 0x0B answers of the dead-unit
// gateway, so that a missed period there is the driver's and not the
// tree's. Only the paced gateway, which is to give CW-606, needs more than
// its budget, on purpose.

#include "scada/test/modbus_300_tree.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>

namespace {

using scada::test::MODBUS_300_GATEWAYS;
using scada::test::MODBUS_300_PACED_GATEWAY;
using scada::test::modbus_300_unit_load;

// The ruling's bound: at most about 70 % of the budget, 7 requests a second
// at 100 ms pacing.
constexpr double LOAD_BOUND = 0.7;

std::string gateway_name(std::size_t gateway) {
    const std::string number = std::to_string(gateway);
    return number.size() < 2 ? "gw0" + number : "gw" + number;
}

TEST(Modbus300Tree, EveryGatewayUnitButThePacedOnesFitsItsBudget) {
    for (std::size_t gateway = 1; gateway <= MODBUS_300_GATEWAYS; ++gateway) {
        const std::string name = gateway_name(gateway);
        const double load = modbus_300_unit_load(name);
        RecordProperty(name, std::to_string(load));
        if (name == MODBUS_300_PACED_GATEWAY) {
            EXPECT_GT(load, 1.0) << name;
        } else {
            EXPECT_LE(load, LOAD_BOUND) << name;
        }
    }
}

}  // namespace
