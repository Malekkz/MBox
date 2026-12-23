#ifndef SCADA_TEST_MODBUS_300_TREE_H
#define SCADA_TEST_MODBUS_300_TREE_H

// Test support: the configuration tree of the 300-device test of phase 2
// (issue #108; configuration schemas section 14, "The 300-device test";
// driver interface section 15). One composition, so that every part of the
// acceptance runs on the same tree:
//
// - 200 Modbus TCP inverters on 10 gateway channels (`gw01` to `gw10`) of
//   20 units each, with 100 ms device pacing; `gw10` also has 100 ms
//   channel pacing, which cannot serve its `normal` group, so that CW-606
//   is meant to show for it alone (configuration schemas 14; given once
//   #521 adds it to the Modbus check);
// - 80 Modbus TCP meters with a channel each (`m01` to `m80`);
// - 20 Modbus RTU sensors on 2 serial lines (`line1`, `line2`) of 10 units
//   each at 19,200 bit/s.
//
// Which devices are dead is the simulator's business, not the tree's.
// Hosts, ports and serial devices are parameters: validation refuses a
// loopback host (CF-622), so a tree that is only validated uses
// documentation addresses, and one that runs gets the addresses of its
// simulator. Invented names and addresses only.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace scada::test {

// Where each channel connects.
struct Modbus300Endpoints {
    // The host of TCP channel `channel` (`gw01`, `m01`, ...), as an IPv4
    // literal.
    std::function<std::string(std::string_view channel)> host;
    // Its port.
    std::function<std::uint16_t(std::string_view channel)> port;
    // The device path of serial channel `channel` (`line1`, `line2`).
    std::function<std::string(std::string_view channel)> serial_device;
};

// Documentation addresses (192.0.2.0/24 and 198.51.100.0/24, RFC 5737),
// port 502, and serial devices under /dev/serial/by-path: a tree that
// validates but is never run.
[[nodiscard]] Modbus300Endpoints documentation_endpoints();

// The composition's counts, for the tests that check them.
inline constexpr std::size_t MODBUS_300_GATEWAYS = 10;
inline constexpr std::size_t MODBUS_300_UNITS_PER_GATEWAY = 20;
inline constexpr std::size_t MODBUS_300_METERS = 80;
inline constexpr std::size_t MODBUS_300_LINES = 2;
inline constexpr std::size_t MODBUS_300_SENSORS_PER_LINE = 10;
inline constexpr std::size_t MODBUS_300_DEVICES =
    MODBUS_300_GATEWAYS * MODBUS_300_UNITS_PER_GATEWAY + MODBUS_300_METERS +
    MODBUS_300_LINES * MODBUS_300_SENSORS_PER_LINE;
// The gateway whose channel pacing is to give CW-606 (#521).
inline constexpr std::string_view MODBUS_300_PACED_GATEWAY = "gw10";

// The tree: path relative to the tree's root, to the file's text.
using TreeFiles = std::map<std::string, std::string>;

// The whole tree with `endpoints`. It validates with no error; once #521
// lands, with one warning, CW-606 on the paced gateway's channel file.
[[nodiscard]] TreeFiles modbus_300_tree(const Modbus300Endpoints& endpoints);

}  // namespace scada::test

#endif
