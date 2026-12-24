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
//   shows for it alone (configuration schemas 14; the Modbus check gives
//   it, D-341);
// - 80 Modbus TCP meters with a channel each (`m01` to `m80`);
// - 20 Modbus RTU sensors on 2 serial lines (`line1`, `line2`) of 10 units
//   each at 19,200 bit/s, no parity: the lines run on pseudo-terminals,
//   which do not keep a parity setting, and the driver refuses a port that
//   does not hold the format it set (D-338).
//
// Which devices are dead is the simulator's business, not the tree's; the
// constants below say which, so that the fixture and the load check agree.
// Hosts, ports and serial devices are parameters: validation refuses a
// loopback host (CF-622), so a tree that is only validated uses
// documentation addresses, and one that runs gets the addresses of its
// simulator. Invented names and addresses only.

#include "scada/test/demotion_bounds.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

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
// The gateway whose channel pacing gives CW-606 (D-341).
inline constexpr std::string_view MODBUS_300_PACED_GATEWAY = "gw10";

// Pacing and time-out of every gateway unit (`min_request_interval` and
// `timeout` of the device; configuration schemas 5.2).
inline constexpr std::chrono::milliseconds MODBUS_300_UNIT_PACING{100};
inline constexpr std::chrono::milliseconds MODBUS_300_UNIT_TIMEOUT{200};
// The gateway whose 20 units are gone: the gateway itself answers each
// request for them with exception 0x0B after `MODBUS_300_DEAD_ANSWER`, as a
// real gateway does after its own time-out, below the units' time-out (the
// committee's ruling Q1 on #108).
inline constexpr std::string_view MODBUS_300_DEAD_GATEWAY = "gw01";
inline constexpr std::chrono::milliseconds MODBUS_300_DEAD_ANSWER{150};
// The gateway with one silent unit among 19 live ones (driver interface 15,
// tests 12 and 35).
inline constexpr std::string_view MODBUS_300_SILENT_GATEWAY = "gw02";
inline constexpr std::size_t MODBUS_300_SILENT_UNIT = 20;

// The two units that die during the run and come back (slice 108-b,
// D-339): unit 5 of `gw04` falls silent, unit 5 of `gw05` is answered by
// its gateway with exception 0x0B `MODBUS_300_DEAD_ANSWER` late. Both live
// until the test makes them die; the tree gives them the keys below, and
// the silent one's `MODBUS_300_STALE_POINT` a `max_age` that makes it STALE
// between its last good read and the verdict (`stale_max_age`).
inline constexpr std::string_view MODBUS_300_SILENT_DYING_GATEWAY = "gw04";
inline constexpr std::string_view MODBUS_300_LATE_DYING_GATEWAY = "gw05";
inline constexpr std::size_t MODBUS_300_DYING_UNIT = 5;
inline constexpr std::string_view MODBUS_300_STALE_POINT = "p_ac";
inline constexpr std::chrono::milliseconds MODBUS_300_DYING_BACKOFF{2000};
inline constexpr std::chrono::milliseconds MODBUS_300_DYING_BACKOFF_MAX{8000};
inline constexpr std::int64_t MODBUS_300_DYING_RETRIES = 2;
inline constexpr std::int64_t MODBUS_300_DYING_DEMOTE_AFTER = 3;

// The keys of a dying unit in `mode`, for the bounds of
// `scada/test/demotion_bounds.h`: its gateway's 20 units, its `normal`
// group's period, and two requests in one period, the `normal` one and, at
// most, the 10 s `slow` one, since failures count across groups (DI 7.4).
[[nodiscard]] FailureKeys modbus_300_dying_keys(FailureMode mode);

// A poll group of the tree: its name, period and priority.
struct Modbus300Group {
    std::string_view name;
    std::chrono::milliseconds period{0};
    int priority = 0;
};

// The poll groups of channel `channel` (`gw01`, `m01`, `line1`, ...), as
// its file names them, in that order: gateways `normal` 1 s and `slow`
// 10 s, meters `fast` 100 ms and `normal` 1 s, serial lines `normal` 2 s
// and `slow` 10 s.
[[nodiscard]] std::vector<Modbus300Group> modbus_300_groups(
    std::string_view channel);

// The share of its pacing budget that a unit of gateway `gateway` needs to
// keep every poll group on time: for each paced resource the unit uses (its
// own pacing, and the channel's when it has one), the requests per second
// that resource must carry times the time each holds it (the pacing
// interval, or a dead unit's answer delay when that is longer), as a
// fraction of one second. Above 1 the groups cannot be served (CW-606).
// Counts each group's points as one request per poll, which the inverter
// template's contiguous blocks give.
[[nodiscard]] double modbus_300_unit_load(std::string_view gateway);

// The tree: path relative to the tree's root, to the file's text.
using TreeFiles = std::map<std::string, std::string>;

// The whole tree with `endpoints`. It validates with no error and one
// warning, CW-606 on the paced gateway's channel file.
[[nodiscard]] TreeFiles modbus_300_tree(const Modbus300Endpoints& endpoints);

}  // namespace scada::test

#endif
