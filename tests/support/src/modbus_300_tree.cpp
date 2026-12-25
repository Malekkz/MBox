#include "scada/test/modbus_300_tree.h"

#include "scada/test/demotion_bounds.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scada::test {
namespace {

// Two digits, for names that sort in order.
std::string two_digits(std::size_t number) {
    const std::string text = std::to_string(number);
    return text.size() < 2 ? "0" + text : text;
}

constexpr std::uint16_t MODBUS_PORT = 502;
// The first host of the gateways and of the meters in their /24.
constexpr std::size_t FIRST_HOST = 10;

using std::chrono::milliseconds;

// The poll groups of each kind of channel (configuration schemas 14: a
// realistic control period for each kind of device).
constexpr milliseconds GATEWAY_NORMAL{1000};
constexpr milliseconds GATEWAY_SLOW{10000};
constexpr milliseconds METER_FAST{100};
constexpr milliseconds METER_NORMAL{1000};
constexpr milliseconds LINE_NORMAL{2000};
constexpr milliseconds LINE_SLOW{10000};
constexpr int FAST_PRIORITY = 1;
constexpr int NORMAL_PRIORITY = 2;
constexpr int SLOW_PRIORITY = 3;

// The inverter's requests per second: one block of 10 float32 values in
// `normal`, one of 2 words in `slow`, each one request per poll.
constexpr double INVERTER_REQUESTS_PER_SECOND =
    1.0 / std::chrono::duration<double>(GATEWAY_NORMAL).count() +
    1.0 / std::chrono::duration<double>(GATEWAY_SLOW).count();

// The 100 ms channel pacing of the paced gateway.
constexpr milliseconds PACED_CHANNEL{100};

std::string duration_text(milliseconds duration) {
    return std::to_string(duration.count()) + "ms";
}

// The inverter behind a gateway: 10 float32 values in one block, read each
// second, and two status words read every 10 s.
constexpr std::string_view INVERTER = R"(template: inverter
protocol: modbus
points:
  - { name: p_ac, address: { table: holding, register: 1, type: float32 }, poll_group: normal }
  - { name: q_ac, address: { table: holding, register: 3, type: float32 }, poll_group: normal }
  - { name: u_l1, address: { table: holding, register: 5, type: float32 }, poll_group: normal }
  - { name: u_l2, address: { table: holding, register: 7, type: float32 }, poll_group: normal }
  - { name: u_l3, address: { table: holding, register: 9, type: float32 }, poll_group: normal }
  - { name: i_l1, address: { table: holding, register: 11, type: float32 }, poll_group: normal }
  - { name: i_l2, address: { table: holding, register: 13, type: float32 }, poll_group: normal }
  - { name: i_l3, address: { table: holding, register: 15, type: float32 }, poll_group: normal }
  - { name: freq, address: { table: holding, register: 17, type: float32 }, poll_group: normal }
  - { name: temp, address: { table: holding, register: 19, type: float32 }, poll_group: normal }
  - { name: state, address: { table: holding, register: 101, type: uint16 }, poll_group: slow }
  - { name: fault, address: { table: holding, register: 102, type: uint16 }, poll_group: slow }
)";

// A meter on its own connection: 4 values every 100 ms, 6 every second.
constexpr std::string_view METER = R"(template: meter
protocol: modbus
points:
  - { name: p, address: { table: holding, register: 1, type: float32 }, poll_group: fast }
  - { name: q, address: { table: holding, register: 3, type: float32 }, poll_group: fast }
  - { name: i, address: { table: holding, register: 5, type: float32 }, poll_group: fast }
  - { name: u, address: { table: holding, register: 7, type: float32 }, poll_group: fast }
  - { name: e_imp, address: { table: holding, register: 21, type: uint32 }, poll_group: normal }
  - { name: e_exp, address: { table: holding, register: 23, type: uint32 }, poll_group: normal }
  - { name: pf, address: { table: holding, register: 25, type: float32 }, poll_group: normal }
  - { name: freq, address: { table: holding, register: 27, type: float32 }, poll_group: normal }
  - { name: thd_u, address: { table: holding, register: 29, type: float32 }, poll_group: normal }
  - { name: thd_i, address: { table: holding, register: 31, type: float32 }, poll_group: normal }
)";

// A sensor on a serial line: 4 input registers every 2 s, its status every
// 10 s.
constexpr std::string_view SENSOR = R"(template: sensor
protocol: modbus
points:
  - { name: t_air, address: { table: input, register: 1, type: int16 }, poll_group: normal }
  - { name: rh, address: { table: input, register: 2, type: uint16 }, poll_group: normal }
  - { name: wind, address: { table: input, register: 3, type: uint16 }, poll_group: normal }
  - { name: rain, address: { table: input, register: 4, type: uint16 }, poll_group: normal }
  - { name: status, address: { table: input, register: 11, type: uint16 }, poll_group: slow }
)";

// The `poll_groups` map of channel `name`.
std::string poll_groups_text(std::string_view name) {
    std::string text = "  poll_groups:\n";
    for (const Modbus300Group& group : modbus_300_groups(name)) {
        text += "    ";
        text += group.name;
        text += ": { period: " + duration_text(group.period) +
                ", priority: " + std::to_string(group.priority) + " }\n";
    }
    return text;
}

// The keys a dying unit adds to its device line (D-339); none for the
// others.
std::string dying_keys_text(std::string_view gateway, std::size_t unit) {
    if (unit != MODBUS_300_DYING_UNIT ||
        (gateway != MODBUS_300_SILENT_DYING_GATEWAY &&
         gateway != MODBUS_300_LATE_DYING_GATEWAY)) {
        return {};
    }
    std::string text =
        ", retries: " + std::to_string(MODBUS_300_DYING_RETRIES) +
        ", demote_after: " + std::to_string(MODBUS_300_DYING_DEMOTE_AFTER) +
        ", backoff: " + duration_text(MODBUS_300_DYING_BACKOFF) +
        ", backoff_max: " + duration_text(MODBUS_300_DYING_BACKOFF_MAX);
    if (gateway == MODBUS_300_SILENT_DYING_GATEWAY) {
        const milliseconds max_age = std::chrono::duration_cast<milliseconds>(
            stale_max_age(modbus_300_dying_keys(FailureMode::SILENT)));
        text += ", overrides: { " + std::string(MODBUS_300_STALE_POINT) +
                ": { max_age: " + duration_text(max_age) + " } }";
    }
    return text;
}

std::string gateway_file(std::size_t gateway,
                         const Modbus300Endpoints& endpoints) {
    const std::string name = "gw" + two_digits(gateway);
    std::string text = "channel:\n  name: " + name +
                       "\n  type: tcp\n  host: " + endpoints.host(name) +
                       "\n  port: " + std::to_string(endpoints.port(name)) +
                       "\n";
    if (name == MODBUS_300_PACED_GATEWAY) {
        text +=
            "  min_request_interval: " + duration_text(PACED_CHANNEL) + "\n";
    }
    text += poll_groups_text(name) + "devices:\n";
    for (std::size_t unit = 1; unit <= MODBUS_300_UNITS_PER_GATEWAY; ++unit) {
        text +=
            "  - { name: " + name + ".inv" + two_digits(unit) +
            ", template: inverter, unit_id: " + std::to_string(unit) +
            ", min_request_interval: " + duration_text(MODBUS_300_UNIT_PACING) +
            ", timeout: " + duration_text(MODBUS_300_UNIT_TIMEOUT) +
            dying_keys_text(name, unit) + " }\n";
    }
    return text;
}

std::string meter_file(std::size_t meter, const Modbus300Endpoints& endpoints) {
    const std::string name = "m" + two_digits(meter);
    return "channel:\n  name: " + name +
           "\n  type: tcp\n  host: " + endpoints.host(name) +
           "\n  port: " + std::to_string(endpoints.port(name)) + "\n" +
           poll_groups_text(name) + "devices:\n  - { name: " + name +
           ".meter, template: meter, unit_id: 1 }\n";
}

std::string line_file(std::size_t line, const Modbus300Endpoints& endpoints) {
    const std::string name = "line" + std::to_string(line);
    std::string text =
        "channel:\n  name: " + name +
        "\n  type: rtu\n  device: " + endpoints.serial_device(name) +
        "\n"
        "  baud: 19200\n"
        "  parity: none\n" +
        poll_groups_text(name) + "devices:\n";
    for (std::size_t unit = 1; unit <= MODBUS_300_SENSORS_PER_LINE; ++unit) {
        text += "  - { name: " + name + ".s" + two_digits(unit) +
                ", template: sensor, unit_id: " + std::to_string(unit) +
                ", timeout: 300ms }\n";
    }
    return text;
}

}  // namespace

Modbus300Endpoints documentation_endpoints() {
    return Modbus300Endpoints{
        .host =
            [](std::string_view channel) {
                // gwNN in 192.0.2.0/24, mNN in 198.51.100.0/24.
                const bool gateway = channel.starts_with("gw");
                const std::size_t number =
                    std::stoul(std::string(channel.substr(gateway ? 2 : 1)));
                return std::string(gateway ? "192.0.2." : "198.51.100.") +
                       std::to_string(FIRST_HOST + number);
            },
        .port = [](std::string_view /*channel*/) { return MODBUS_PORT; },
        .serial_device =
            [](std::string_view channel) {
                return "/dev/serial/by-path/platform-serial-" +
                       std::string(channel);
            },
    };
}

std::vector<Modbus300Group> modbus_300_groups(std::string_view channel) {
    if (channel.starts_with("gw")) {
        return {{"normal", GATEWAY_NORMAL, NORMAL_PRIORITY},
                {"slow", GATEWAY_SLOW, SLOW_PRIORITY}};
    }
    if (channel.starts_with("line")) {
        return {{"normal", LINE_NORMAL, NORMAL_PRIORITY},
                {"slow", LINE_SLOW, SLOW_PRIORITY}};
    }
    return {{"fast", METER_FAST, FAST_PRIORITY},
            {"normal", METER_NORMAL, NORMAL_PRIORITY}};
}

double modbus_300_unit_load(std::string_view gateway) {
    const auto seconds = [](milliseconds duration) {
        return std::chrono::duration<double>(duration).count();
    };
    // Each request holds the unit for its pacing, or until a dead unit's
    // late answer, whichever is longer.
    const milliseconds held =
        gateway == MODBUS_300_DEAD_GATEWAY
            ? std::max(MODBUS_300_UNIT_PACING, MODBUS_300_DEAD_ANSWER)
            : MODBUS_300_UNIT_PACING;
    double load = INVERTER_REQUESTS_PER_SECOND * seconds(held);
    if (gateway == MODBUS_300_PACED_GATEWAY) {
        // The channel's pacing is shared by every unit behind it.
        load = std::max(load,
                        INVERTER_REQUESTS_PER_SECOND *
                            static_cast<double>(MODBUS_300_UNITS_PER_GATEWAY) *
                            seconds(PACED_CHANNEL));
    }
    return load;
}

FailureKeys modbus_300_dying_keys(FailureMode mode) {
    return FailureKeys{
        .mode = mode,
        .timeout = MODBUS_300_UNIT_TIMEOUT,
        .quiet = Duration::zero(),
        .answer = MODBUS_300_DEAD_ANSWER,
        .period = GATEWAY_NORMAL,
        .pacing = MODBUS_300_UNIT_PACING,
        .backoff = MODBUS_300_DYING_BACKOFF,
        .backoff_max = MODBUS_300_DYING_BACKOFF_MAX,
        .retries = MODBUS_300_DYING_RETRIES,
        .demote_after = MODBUS_300_DYING_DEMOTE_AFTER,
        .requests_per_period = 2,
        .units = static_cast<std::int64_t>(MODBUS_300_UNITS_PER_GATEWAY),
        .dead_on_channel = 1,
        .identity = false};
}

TreeFiles modbus_300_tree(const Modbus300Endpoints& endpoints) {
    TreeFiles files;
    files.emplace("system.yaml",
                  "unit:\n  id: site-0300\n  name: Test 300\n"
                  "time:\n  timezone: Etc/UTC\n  sync:\n    mode: none\n");
    files.emplace("templates/inverter.yaml", std::string(INVERTER));
    files.emplace("templates/meter.yaml", std::string(METER));
    files.emplace("templates/sensor.yaml", std::string(SENSOR));
    for (std::size_t gateway = 1; gateway <= MODBUS_300_GATEWAYS; ++gateway) {
        files.emplace("drivers/modbus/gw" + two_digits(gateway) + ".yaml",
                      gateway_file(gateway, endpoints));
    }
    for (std::size_t meter = 1; meter <= MODBUS_300_METERS; ++meter) {
        files.emplace("drivers/modbus/m" + two_digits(meter) + ".yaml",
                      meter_file(meter, endpoints));
    }
    for (std::size_t line = 1; line <= MODBUS_300_LINES; ++line) {
        files.emplace("drivers/modbus/line" + std::to_string(line) + ".yaml",
                      line_file(line, endpoints));
    }
    return files;
}

}  // namespace scada::test
