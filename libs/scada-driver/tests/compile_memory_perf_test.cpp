// The memory of the load and compile of the worst valid tree (the lead's
// ruling for #104, D-185). The points come from the expanded tree, which
// CF-113 caps at 4,000,000 nodes (CS 1.3; D-114); the densest valid point
// is a coil with no type, `{ name, address: { table, register } }`, 9
// nodes. So the file holds as many such points as the node limit allows,
// in devices of 65,536 (the most of one template, CF-414): about 444,000.
// Their names are then padded within the 127 bytes of a tag name, so that
// the file also reaches its 64 MiB (CS 13.3): every name a heap string, and
// the most text the Document can hold. A driver's check mode holds it
// under its RLIMIT_DATA of 512 MiB (CS 13.1). In a child process under that
// limit, the file is made in memory, loaded, its text freed, and compiled
// with the test protocol, which frees the loaded file before it plans, as
// the driver does at start; the child reports VmPeak, VmHWM and VmData
// from /proc/self/status. A peak above 480 MiB fails the run; the rest of
// 512 MiB is the margin, and the room below 480 MiB is the budget of the
// outputs (8a-2c) and the check mode. A second child, under a data limit
// above the driver's start budget, also builds the channel engines, as the
// driver's start does, and is held to that budget (560 MiB). That child
// attaches first to a real generation of scada-tagd, whose tag set holds
// every tag of the file, so that its peak counts the tag database's
// regions it maps, as a driver's start does (the review of 8a-3, "also
// required"; 8a-3b).
// A performance test, with release flags; not built under the sanitizers.

#include "compile_fixture.h"
#include "driver_fixture.h"
#include "heap_probe.h"
#include "loopback.h"
#include "pending_texts.h"
#include "reference_load.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/name_pattern.h"
#include "scada/conf/names.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"
#include "scada/driver/load.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/tag/types.h"
#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"
#include "sim_transport.h"
#include "tagd_fixture.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGTERM is POSIX's, declared here
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

// The real driver the generation-change and reload gates run (D-257):
// SCADA_MEMORY_DRIVER_PROCESS names its process, `drv-test` by default
// (scada-drv-test), `drv-modbus` for scada-drv-modbus, whose commands are
// then in SCADA_DRV_TEST_COMMAND and SCADA_DRV_TEST_COUNTED_COMMAND.
std::string driver_process() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const named = std::getenv("SCADA_MEMORY_DRIVER_PROCESS");
    return named == nullptr || *named == '\0' ? std::string("drv-test")
                                              : std::string(named);
}

// The environment of a drop-in: its `Environment=` assignments, each one
// NAME=VALUE, or why there are none to run with.
struct DriverEnvironment {
    std::vector<std::string> assignments;
    std::string error;  // empty when the assignments are usable
};

// Parses `text`, the drop-in at `path`. Each `Environment=` line must hold
// exactly one assignment NAME=VALUE: NAME of upper-case letters, digits
// and `_`, VALUE without quotes, backslashes or white space (no several
// assignments on one line, no quoting to interpret). A refused line, or a
// drop-in with no assignment, is an error naming `path`: a gate that ran
// without the deployed environment would measure something else (the C++
// review of PR 362).
DriverEnvironment parse_driver_environment(std::string_view text,
                                           std::string_view path) {
    DriverEnvironment out;
    constexpr std::string_view KEY = "Environment=";
    constexpr std::string_view REFUSED = "\"'\\ \t";
    std::size_t line_number = 0;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{}
                                             : text.substr(end + 1);
        ++line_number;
        if (!line.starts_with(KEY)) {
            continue;
        }
        const std::string_view assignment = line.substr(KEY.size());
        const std::size_t equals = assignment.find('=');
        const std::string_view name = assignment.substr(0, equals);
        const bool name_ok =
            !name.empty() && equals != std::string_view::npos &&
            std::ranges::all_of(name, [](char letter) {
                return (letter >= 'A' && letter <= 'Z') ||
                       (letter >= '0' && letter <= '9') || letter == '_';
            });
        if (!name_ok ||
            assignment.find_first_of(REFUSED) != std::string_view::npos) {
            out.assignments.clear();
            out.error = std::string(path) + ":" + std::to_string(line_number) +
                        ": not one assignment NAME=VALUE without quotes or "
                        "white space: " +
                        std::string(line);
            return out;
        }
        out.assignments.emplace_back(assignment);
    }
    if (out.assignments.empty()) {
        out.error = std::string(path) + ": no Environment= assignment";
    }
    return out;
}

// The drop-in at `path`, read and parsed; an unreadable file is an error,
// as parse_driver_environment's are.
DriverEnvironment read_driver_environment(const std::string& path) {
    std::ifstream file(path);
    if (!file) {
        return {.assignments = {}, .error = path + ": cannot be read"};
    }
    std::string text;
    std::string line;
    while (std::getline(file, line)) {
        text += line;
        text += '\n';
    }
    return parse_driver_environment(text, path);
}

// The environment the drivers are deployed with: the drop-in every unit
// scada-drv-<protocol>.service reads
// (deploy/systemd/scada-drv-.service.d/environment.conf; D-263, D-268), so
// that a gate run with it runs as the units do.
DriverEnvironment deployed_driver_environment() {
    return read_driver_environment(SCADA_DRIVER_ENVIRONMENT_DROPIN);
}

// scada-drv-test takes each channel's endpoint on its command line; a
// protocol driver takes it from the channel's keys (`host`).
bool takes_endpoints() {
    return driver_process() == "drv-test";
}

constexpr unsigned MIB_BITS = 20;
// The bits from KiB to bytes.
constexpr unsigned KIB_BITS = 10;
constexpr std::size_t POINTS_PER_DEVICE = 65'536;
// Room left in the file for its header and the closing brackets: more than
// they take.
constexpr std::size_t ROOM = 2048;
// The nodes of one coil point, of one device beside its points, and of the
// file beside its devices (the root map, the channel and its keys).
constexpr std::size_t POINT_NODES = 9;
constexpr std::size_t DEVICE_NODES = 7;
constexpr std::size_t FILE_NODES = 17;
// The output-dense file: its own nodes (the `outputs` key and list too),
// and a writable coil (13) with its output (15) per pair.
constexpr std::size_t OUTPUTS_FILE_NODES = FILE_NODES + 2;
constexpr std::size_t PAIR_NODES = 28;
constexpr std::size_t OUTPUT_KEYS = 7;
// A device name `d<n>` and a point name `p<n>_<padding>` within the 127
// bytes of a tag name `d<n>.p<n>_...` (CS 1.3).
constexpr std::size_t MAX_POINT_NAME = conf::MAX_TAG_NAME - 3;
constexpr std::size_t DATA_LIMIT = std::size_t{512} << MIB_BITS;
// What the run may use at its peak, in KiB.
constexpr std::int64_t PEAK_LIMIT_KIB = std::int64_t{480} << 10U;
// A running driver's peak with its engines built, attached to a real
// generation, against its own measured budget (the lead's ruling on 8a-3b,
// amending the one on 8a-2c-1): 572.8 MiB on the worst tree, gated at
// 660 MiB, about 15 % above. The check child's gate is CS 13.1's; no limit
// binds a running driver, and #105 sizes the unit's from this, its private
// part and the tag regions it maps (D-185).
constexpr std::int64_t START_PEAK_LIMIT_KIB = std::int64_t{660} << 10U;
// The start child's RLIMIT_DATA: above the start budget, so the budget is
// what the test asserts and not what the kernel refuses, and bounded, so a
// run that grows without end fails instead of taking the machine.
constexpr std::size_t START_DATA_LIMIT = std::size_t{1024} << MIB_BITS;
constexpr std::size_t HEX_ID_DIGITS = 64;
// The generation of the file made: its `config_hash`, and the version's.
constexpr std::string_view CONFIG_HASH =
    "1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::size_t READ_BLOCK = 256;
constexpr int DEVICE_UNIT_BASE = 1;

// A field of /proc/self/status in KiB, or -1.
std::int64_t status_kib(std::string_view field) {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.starts_with(field) && line.size() > field.size() &&
            line[field.size()] == ':') {
            std::istringstream values(line.substr(field.size() + 1));
            std::int64_t kib = -1;
            values >> kib;
            return kib;
        }
    }
    return -1;
}

// The root of an expanded file, written node by node, with the counts the
// header must give (CS 13.3; the encoding of D-192): every node, the text
// of its scalars and keys, the items of its sequences, the entries of its
// maps.
class Root {
public:
    void scalar(char type, std::string_view text) {
        separate();
        out_ += '"';
        out_ += type;
        out_ += "P1.1 ";
        out_ += text;
        out_ += '"';
        ++nodes_;
        text_ += text.size();
    }
    void key(std::string_view text) { scalar('n', text); }
    void begin_map(std::size_t entries) {
        begin('m');
        entries_ += entries;
    }
    void begin_sequence() { begin('s'); }
    // The items of a sequence, counted once it is complete.
    void add_items(std::size_t items) { items_ += items; }
    void end() {
        out_ += ']';
        first_ = false;
    }

    [[nodiscard]] std::string& text() { return out_; }
    [[nodiscard]] std::size_t nodes() const { return nodes_; }
    [[nodiscard]] std::string counts() const {
        return "\"" + std::to_string(nodes_) + "\",\"" + std::to_string(text_) +
               "\",\"" + std::to_string(items_) + "\",\"" +
               std::to_string(entries_) + "\"";
    }

private:
    void separate() {
        if (!first_) {
            out_ += ',';
        }
        first_ = false;
    }
    // The root gives its file (D-192); every other node takes its parent's.
    void begin(char kind) {
        const bool root = nodes_ == 0;
        separate();
        out_ += "[\"";
        out_ += kind;
        out_ += root ? "f0:1.1\"" : "1.1\"";
        ++nodes_;
        first_ = false;
    }

    std::string out_;
    std::size_t nodes_ = 0;
    std::size_t text_ = 0;
    std::size_t items_ = 0;
    std::size_t entries_ = 0;
    bool first_ = true;
};

// The name of point `index`, padded with `pad` letters.
// A protocol driver's channel `host` (CS A.1), where nothing listens on
// its default port; scada-drv-test takes its endpoints on the command line
// instead (takes_endpoints()), and its trees stay as they were.
// The port a protocol driver's channels connect to: one this process
// holds bound and never listens on, so that each connect is refused at
// once and no other program on the machine is reached (the C++ review of
// PR 362; Modbus would otherwise take 502). Kept for the whole run.
std::uint16_t refusing_port() {
    static const scada::test::driver_it::LocalPort REFUSING(false);
    return REFUSING.port();
}

// The keys a protocol driver's channel takes for its endpoint, `host` and
// `port`; none for scada-drv-test, which takes endpoints on its command
// line.
constexpr std::size_t ENDPOINT_KEYS = 2;
std::size_t endpoint_keys() {
    return takes_endpoints() ? 0U : ENDPOINT_KEYS;
}

void channel_host(Root& root) {
    if (!takes_endpoints()) {
        root.key("host");
        root.scalar('s', "127.0.0.1");
        root.key("port");
        root.scalar('i', std::to_string(refusing_port()));
    }
}

std::string point_name(std::size_t index, std::size_t pad) {
    std::string name = "p" + std::to_string(index);
    if (pad > 0) {
        name += '_';
        name.append(std::min(pad, MAX_POINT_NAME - name.size()), 'x');
    }
    return name;
}

// One coil point, `{ name, address: { table: coil, register } }`: 9 nodes,
// the densest valid point. Its name is padded with `pad` letters.
void point(Root& root, std::size_t index, std::size_t pad) {
    root.begin_map(2);
    root.key("name");
    root.scalar('s', point_name(index, pad));
    root.key("address");
    root.begin_map(2);
    root.key("table");
    root.scalar('s', "coil");
    root.key("register");
    root.scalar('i', std::to_string(index));
    root.end();
    root.end();
}

// One STRING point, `{ name, address: { table: holding, register, type:
// string, length: 2 } }`: 13 nodes, the densest STRING point, on one
// register so that a device of 65,536 fits its registers.
constexpr std::size_t STRING_POINT_NODES = 13;
// With `latin1`, `encoding: latin1` too, text converted into the decode
// text buffer (DI 2.2), and `quality_from` the register `h`, a companion
// after it that no request of the string reaches: a chain (5.5).
constexpr std::size_t STRING_ADDRESS_KEYS = 4;
void string_point(Root& root, std::size_t index, std::size_t pad,
                  bool latin1 = false) {
    root.begin_map(latin1 ? 3 : 2);
    root.key("name");
    root.scalar('s', point_name(index, pad));
    if (latin1) {
        root.key("quality_from");
        root.begin_sequence();
        root.begin_map(3);
        root.key("point");
        root.scalar('s', "h");
        root.key("bit");
        root.scalar('i', "0");
        root.key("map");
        root.begin_map(1);
        root.key("1");
        root.scalar('s', "bad");
        root.end();
        root.end();
        root.add_items(1);
        root.end();
    }
    root.key("address");
    root.begin_map(STRING_ADDRESS_KEYS + (latin1 ? 1 : 0));
    root.key("table");
    root.scalar('s', "holding");
    root.key("register");
    root.scalar('i', std::to_string(index));
    root.key("type");
    root.scalar('s', "string");
    root.key("length");
    root.scalar('i', "2");
    if (latin1) {
        root.key("encoding");
        root.scalar('s', "latin1");
    }
    root.end();
    root.end();
}

// The nodes a device's `health` key adds with `rules` rules, each
// `{ point, good_when, applies_to: all }` (7 nodes).
constexpr std::size_t HEALTH_RULE_NODES = 7;
constexpr std::size_t health_nodes(std::size_t rules) {
    return rules == 0 ? 0 : 2 + (rules * HEALTH_RULE_NODES);
}

// The points the node limit allows: 9 nodes each, after the file's and
// each device's own nodes, with `rules` health rules a device; `strings`
// of them STRING points of 13.
std::size_t points_at_the_node_limit(std::size_t rules = 0,
                                     std::size_t strings = 0) {
    std::size_t points = 0;
    for (std::size_t devices = 1;; ++devices) {
        const std::size_t room =
            conf::MAX_EXPANDED_NODES - FILE_NODES -
            (devices * (DEVICE_NODES + health_nodes(rules))) -
            (strings * (STRING_POINT_NODES - POINT_NODES));
        points = room / POINT_NODES;
        if (points <= devices * POINTS_PER_DEVICE) {
            return points;
        }
    }
}

// The root of the file: one channel, the points in devices of 65,536 on
// registers 0 up, each name padded with `pad` letters; with `rules`, each
// device has that many health rules, rule k on health point k, each
// applying to `all` (CS 4.9).
// `disabled`: the channel carries `enabled: false` (the enable fallback's
// tree, D-222). `strings`: the first points of the first device, the
// largest, are STRING points (#293, D-237).
Root root_of(std::size_t points, std::size_t pad, std::size_t rules = 0,
             bool disabled = false, std::size_t strings = 0) {
    Root root;
    root.text().reserve(conf::EXPANDED_MAX_BYTES);
    root.begin_map(1);
    root.key("channels");
    root.begin_sequence();
    root.add_items(1);
    root.begin_map(4);
    root.key("protocol");
    root.scalar('s', "modbus");
    root.key("file");
    root.scalar('s', "drivers/modbus/a.yaml");
    root.key("channel");
    const std::size_t channel_keys = (disabled ? 3U : 2U) + endpoint_keys();
    root.begin_map(channel_keys);
    root.key("name");
    root.scalar('s', "c1");
    root.key("type");
    root.scalar('s', "tcp");
    channel_host(root);
    if (disabled) {
        root.key("enabled");
        root.scalar('b', "false");
    }
    root.end();
    root.key("devices");
    root.begin_sequence();
    std::size_t devices = 0;
    for (std::size_t first = 0; first < points; first += POINTS_PER_DEVICE) {
        const std::size_t count = std::min(POINTS_PER_DEVICE, points - first);
        root.begin_map(rules == 0 ? 3 : 4);
        root.key("name");
        root.scalar('s', "d" + std::to_string(devices));
        root.key("unit_id");
        root.scalar('i', std::to_string(DEVICE_UNIT_BASE + devices));
        if (rules > 0) {
            root.key("health");
            root.begin_sequence();
            for (std::size_t rule = 0; rule < rules; ++rule) {
                root.begin_map(3);
                root.key("point");
                root.scalar('s', point_name(rule, pad));
                root.key("good_when");
                root.scalar('i', "1");
                root.key("applies_to");
                root.scalar('s', "all");
                root.end();
            }
            root.add_items(rules);
            root.end();
        }
        root.key("points");
        root.begin_sequence();
        for (std::size_t index = 0; index < count; ++index) {
            if (first + index < strings) {
                string_point(root, index, pad);
            } else {
                point(root, index, pad);
            }
        }
        root.add_items(count);
        root.end();
        root.end();
        ++devices;
    }
    root.add_items(devices);
    root.end();
    root.end();
    root.end();
    root.end();
    return root;
}

// The expanded file of `root`, with `fail_safe` and `authority` the
// tables of its outputs (CS 13.3; D-192).
std::string file_of(Root& root, const std::string& fail_safe,
                    const std::string& authority) {
    std::string file =
        R"({"format":"scada-expanded","format_version":"1",)"
        R"("writer":"test","process":"drv-modbus","config_id":")" +
        std::string(HEX_ID_DIGITS, 'a') + R"(","config_hash":")" +
        std::string(CONFIG_HASH) + R"(","secrets":[],"counts":[)" +
        root.counts() +
        R"(],"files":["drivers/modbus/a.yaml"],"instances":[],)"
        R"("fail_safe":[)" +
        fail_safe + R"(],"authority":[)" + authority +
        R"(],"sources":[],)"
        R"("process_settings":{"generation_change_limit":"5s",)"
        R"("control_attach_grace":"60s","cpus":[]},"root":)";
    file += root.text();
    file += "}\n";
    return file;
}

// The worst valid file for `drv-modbus`: the most coil points the node
// limit allows, their names padded so that the file reaches 64 MiB.
std::string worst_file() {
    const std::size_t points = points_at_the_node_limit();
    const std::size_t plain = root_of(points, 0).text().size();
    // Each letter of padding adds a byte; the first adds two (`_x`).
    const std::size_t spare = conf::EXPANDED_MAX_BYTES - ROOM - plain;
    const std::size_t pad = spare / points > 1 ? spare / points - 1 : 0;
    Root root = root_of(points, pad);
    return file_of(root, "", "");
}

// The worst file with STRING points (#293, D-237): the worst tree whose
// largest device holds 65,536 STRING points, the most a delivery has, so
// that a tag writer reserves the most pending STRING writes; the rest
// coils, their names padded to 64 MiB.
std::string strings_file() {
    const std::size_t points = points_at_the_node_limit(0, POINTS_PER_DEVICE);
    const std::size_t plain =
        root_of(points, 0, 0, false, POINTS_PER_DEVICE).text().size();
    const std::size_t spare = conf::EXPANDED_MAX_BYTES - ROOM - plain;
    const std::size_t pad = spare / points > 1 ? spare / points - 1 : 0;
    Root root = root_of(points, pad, 0, false, POINTS_PER_DEVICE);
    return file_of(root, "", "");
}

// The root of `points` STRING points in channels of one device each, a
// device as large as a device may be, the last the rest (the committee on
// PR 295, item 4). A channel's tag writer reserves room for its STRING
// points and its largest delivery, its one device (D-237): this shape
// reserves the most the limits allow.
//
// `converting` (DI 2.2, 5.5): the strings are `latin1`, so each channel
// has a decode text buffer, and each takes its quality from the device's
// last register `h`, so that its device's requests are chains holding
// strings and the device has a chain text room.
Root string_channels_root(std::size_t points, bool converting = false) {
    Root root;
    root.text().reserve(conf::EXPANDED_MAX_BYTES);
    root.begin_map(1);
    root.key("channels");
    root.begin_sequence();
    std::size_t channels = 0;
    // A converting device keeps its last register for `h`.
    const std::size_t strings = POINTS_PER_DEVICE - (converting ? 1 : 0);
    for (std::size_t first = 0; first < points; first += strings) {
        const std::size_t count = std::min(strings, points - first);
        root.begin_map(4);
        root.key("protocol");
        root.scalar('s', "modbus");
        root.key("file");
        root.scalar('s', "drivers/modbus/a.yaml");
        root.key("channel");
        root.begin_map(2U + endpoint_keys());
        root.key("name");
        root.scalar('s', "c" + std::to_string(channels + 1));
        root.key("type");
        root.scalar('s', "tcp");
        channel_host(root);
        root.end();
        root.key("devices");
        root.begin_sequence();
        root.begin_map(3);
        root.key("name");
        root.scalar('s', "d" + std::to_string(channels));
        root.key("unit_id");
        root.scalar('i', std::to_string(DEVICE_UNIT_BASE));
        root.key("points");
        root.begin_sequence();
        for (std::size_t index = 0; index < count; ++index) {
            string_point(root, index, 0, converting);
        }
        if (converting) {
            // After every string, out of reach of their requests: each
            // string's request is held for it (5.5).
            root.begin_map(2);
            root.key("name");
            root.scalar('s', "h");
            root.key("address");
            root.begin_map(3);
            root.key("table");
            root.scalar('s', "holding");
            root.key("register");
            root.scalar('i', std::to_string(POINTS_PER_DEVICE - 1));
            root.key("type");
            root.scalar('s', "uint16");
            root.end();
            root.end();
        }
        root.add_items(count + (converting ? 1 : 0));
        root.end();
        root.end();
        root.add_items(1);
        root.end();
        root.end();
        ++channels;
    }
    root.add_items(channels);
    root.end();
    root.end();
    return root;
}

// Whether a file of string_channels_root(points) is within the node limit
// (CF-113) and the file's bytes (CF-1016).
bool string_channels_fit(std::size_t points, bool converting = false) {
    Root root = string_channels_root(points, converting);
    return root.nodes() <= conf::MAX_EXPANDED_NODES &&
           root.text().size() <= conf::EXPANDED_MAX_BYTES - ROOM;
}

// The most STRING points string_channels_root fits in a valid file; the
// file's nodes and bytes both grow with them.
std::size_t string_channels_points(bool converting = false) {
    std::size_t low = 1;  // fits
    std::size_t high = conf::MAX_EXPANDED_NODES / STRING_POINT_NODES + 1;
    while (high - low > 1) {
        const std::size_t middle = low + ((high - low) / 2);
        (string_channels_fit(middle, converting) ? low : high) = middle;
    }
    return low;
}

// The all-STRING tree in channels of one device (item 4 of the committee
// on PR 295), its points' count worked out once, before the children fork.
std::size_t string_channels_count() {
    static const std::size_t COUNT = string_channels_points();
    return COUNT;
}

std::string string_channels_file() {
    Root root = string_channels_root(string_channels_count());
    return file_of(root, "", "");
}

// The converting tree (DI 2.2, 5.5; the committee's item 7 on DI 0.13): the
// all-STRING tree of `latin1` strings in chains, as many as the limits
// allow, its count worked out once, before the children fork.
std::size_t converting_channels_count() {
    static const std::size_t COUNT = string_channels_points(true);
    return COUNT;
}

std::string converting_channels_file() {
    Root root = string_channels_root(converting_channels_count(), true);
    return file_of(root, "", "");
}

// One channel of the converting tree, as many strings as one device holds:
// a buffer and a chain text room of the largest a device has.
std::string converting_one_channel_file() {
    Root root = string_channels_root(
        std::min(converting_channels_count(), POINTS_PER_DEVICE - 1), true);
    return file_of(root, "", "");
}

// The converting tree at about `BYTES` bytes: as many of its points as fit
// them.
template <std::uint64_t BYTES>
std::string converting_sized() {
    const std::size_t all = converting_channels_count();
    const std::size_t whole = string_channels_root(all, true).text().size();
    const auto points = static_cast<std::size_t>(
        static_cast<double>(all) * static_cast<double>(BYTES - ROOM) /
        static_cast<double>(whole));
    Root root = string_channels_root(std::min(points, all), true);
    return file_of(root, "", "");
}

// The health tree (the review of PR 248): the coil tree with 16 health
// rules a device, each on its own health point and applying to `all`, so
// that every other point carries the most rules a point may (CF-617) and
// 16 companions. The points the node limit leaves, their names padded to
// the file's 64 MiB, the rules' `point` names with them.
std::string health_file() {
    constexpr std::size_t RULES = conf::MAX_HEALTH_RULES_PER_POINT;
    const std::size_t points = points_at_the_node_limit(RULES);
    const std::size_t devices =
        (points + POINTS_PER_DEVICE - 1) / POINTS_PER_DEVICE;
    const std::size_t plain = root_of(points, 0, RULES).text().size();
    const std::size_t spare = conf::EXPANDED_MAX_BYTES - ROOM - plain;
    const std::size_t names =
        std::max<std::size_t>(1, points + (devices * RULES));
    const std::size_t pad = spare / names > 1 ? (spare / names) - 1 : 0;
    Root root = root_of(points, pad, RULES);
    return file_of(root, "", "");
}

// One writable coil, `{ name, access: rw, storage: volatile, address:
// { table: coil, register } }`: 13 nodes, the smallest target.
void target(Root& root, std::size_t index) {
    root.begin_map(4);
    root.key("name");
    root.scalar('s', "p" + std::to_string(index));
    root.key("access");
    root.scalar('s', "rw");
    root.key("storage");
    root.scalar('s', "volatile");
    root.key("address");
    root.begin_map(2);
    root.key("table");
    root.scalar('s', "coil");
    root.key("register");
    root.scalar('i', std::to_string(index));
    root.end();
    root.end();
}

// One output on `device`'s coil `index`: `{ name, area, kind: single,
// target, no_feedback: true, interlocks: [], safe_state: hold }`, 15
// nodes, the smallest valid output (CS 7.2: `interlocks` and `safe_state`
// are required for a single).
void output(Root& root, std::size_t device, std::size_t index,
            std::size_t number) {
    root.begin_map(OUTPUT_KEYS);
    root.key("name");
    root.scalar('s', "o" + std::to_string(number));
    root.key("area");
    root.scalar('s', "a");
    root.key("kind");
    root.scalar('s', "single");
    root.key("target");
    root.scalar('s',
                "d" + std::to_string(device) + ".p" + std::to_string(index));
    root.key("no_feedback");
    root.scalar('b', "true");
    root.key("interlocks");
    root.begin_sequence();
    root.end();
    root.key("safe_state");
    root.scalar('s', "hold");
    root.end();
}

// The file of `pairs` coil targets, each with its output, in devices of
// 65,536, and the outputs' fail-safe and authority tables.
std::string outputs_file(std::size_t pairs) {
    Root root;
    root.text().reserve(conf::EXPANDED_MAX_BYTES);
    root.begin_map(2);
    root.key("channels");
    root.begin_sequence();
    root.add_items(1);
    root.begin_map(4);
    root.key("protocol");
    root.scalar('s', "modbus");
    root.key("file");
    root.scalar('s', "drivers/modbus/a.yaml");
    root.key("channel");
    root.begin_map(2U + endpoint_keys());
    root.key("name");
    root.scalar('s', "c1");
    root.key("type");
    root.scalar('s', "tcp");
    channel_host(root);
    root.end();
    root.key("devices");
    root.begin_sequence();
    std::size_t devices = 0;
    for (std::size_t first = 0; first < pairs; first += POINTS_PER_DEVICE) {
        const std::size_t count = std::min(POINTS_PER_DEVICE, pairs - first);
        root.begin_map(3);
        root.key("name");
        root.scalar('s', "d" + std::to_string(devices));
        root.key("unit_id");
        root.scalar('i', std::to_string(DEVICE_UNIT_BASE + devices));
        root.key("points");
        root.begin_sequence();
        for (std::size_t index = 0; index < count; ++index) {
            target(root, index);
        }
        root.add_items(count);
        root.end();
        root.end();
        ++devices;
    }
    root.add_items(devices);
    root.end();
    root.end();
    root.end();
    root.key("outputs");
    root.begin_sequence();
    std::string fail_safe;
    std::string authority;
    for (std::size_t number = 0; number < pairs; ++number) {
        output(root, number / POINTS_PER_DEVICE, number % POINTS_PER_DEVICE,
               number);
        const std::string name = "o" + std::to_string(number);
        fail_safe += (number == 0 ? "" : ",");
        fail_safe += R"([")" + name + R"(","hold","hold","","hold","5s","3"])";
        authority += (number == 0 ? "" : ",");
        authority += R"({"output":")" + name +
                     R"(","area":"a","local_blocks_auto":"false",)"
                     R"("panel_input":"","panel_active":"","at":"0:1.1"})";
    }
    root.add_items(pairs);
    root.end();
    root.end();
    return file_of(root, fail_safe, authority);
}

// The most pairs a valid file holds: within the node limit (28 nodes a
// pair), the outputs' limit and the file's 64 MiB, whichever binds first.
std::size_t pairs_at_the_limits() {
    std::size_t low = 0;
    std::size_t high = std::min(conf::EXPANDED_MAX_OUTPUTS,
                                conf::MAX_EXPANDED_NODES / PAIR_NODES);
    while (low < high) {
        const std::size_t middle = low + (high - low + 1) / 2;
        const std::size_t devices =
            (middle + POINTS_PER_DEVICE - 1) / POINTS_PER_DEVICE;
        const bool fits =
            OUTPUTS_FILE_NODES + devices * DEVICE_NODES + middle * PAIR_NODES <=
                conf::MAX_EXPANDED_NODES &&
            outputs_file(middle).size() <= conf::EXPANDED_MAX_BYTES - ROOM;
        if (fits) {
            low = middle;
        } else {
            high = middle - 1;
        }
    }
    return low;
}

std::string outputs_worst_file() {
    return outputs_file(pairs_at_the_limits());
}

struct Measured {
    std::int64_t bytes = -1;
    std::int64_t nodes = -1;
    std::int64_t points = -1;
    std::int64_t outputs = -1;
    std::int64_t data_before_load_kib = -1;
    std::int64_t data_after_kib = -1;
    std::int64_t peak_kib = -1;
    std::int64_t hwm_kib = -1;
    // After the channel engines are built, as at the driver's start: their
    // read and write requests (build_writes) beside the compiled file, and
    // the tag writers' rooms for pending STRING writes, filled (D-237).
    std::int64_t engine_peak_kib = -1;
    std::int64_t engine_hwm_kib = -1;
    // Those rooms' bytes as reserved.
    std::int64_t rooms_kib = -1;
    // VmPeak right after the attach, the tag database's regions mapped.
    std::int64_t attach_peak_kib = -1;
    // The tag database's regions the start maps, from /proc/self/maps.
    std::int64_t mapped_kib = -1;
    // The load: the file read, checked and compiled (load_generation).
    std::int64_t load_ms = -1;
    // 1 when the file loaded and compiled; 0 when not; -2 when memory
    // ran out while the file was made.
    std::int64_t done = 0;
};

// The store the children load from: a version 1 with the file made, as
// `scada-conf` commits it (CS 13.2), in a directory of the test's own.
const std::string& store_root() {
    static const std::optional<scada::test::TempDirectory> DIRECTORY =
        scada::test::TempDirectory::create("scada-driver-memory-");
    static const std::string ROOT =
        DIRECTORY.has_value() ? DIRECTORY->path().string() : std::string();
    return ROOT;
}

// The nodes the file's header counts (CS 13.3, `counts`: nodes first).
std::int64_t header_nodes(std::string_view text) {
    constexpr std::string_view MARK = R"("counts":[")";
    const std::size_t found = text.find(MARK);
    if (found == std::string_view::npos) {
        return -1;
    }
    std::int64_t nodes = 0;
    for (std::size_t place = found + MARK.size();
         place < text.size() && text[place] >= '0' && text[place] <= '9';
         ++place) {
        constexpr std::int64_t DECIMAL = 10;
        nodes = (nodes * DECIMAL) + (text[place] - '0');
    }
    return nodes;
}

// Writes `text` as the expanded file of `drv-modbus` in version 1, its
// meta.json, and `active`, replacing what an earlier child wrote.
bool write_store(const std::string& text) {
    namespace fs = std::filesystem;
    const fs::path root = store_root();
    const fs::path version = root / "versions" / confstore::version_name(1);
    std::error_code error;
    fs::create_directories(version / "expanded", error);
    confstore::Meta meta;
    meta.version = 1;
    meta.author = {0, "root"};
    meta.config_id = std::string(HEX_ID_DIGITS, 'a');
    meta.config_hash = std::string(CONFIG_HASH);
    meta.expanded_format = "1";
    const Result<std::string> meta_text = confstore::write_meta(meta);
    if (root.empty() || error || !meta_text.ok()) {
        std::cerr << "no store\n";
        return false;
    }
    std::ofstream(version / "meta.json", std::ios::binary | std::ios::trunc)
        << meta_text.value();
    std::ofstream file(version / confstore::expanded_file_path("drv-modbus"),
                       std::ios::binary | std::ios::trunc);
    file << text;
    file.close();
    if (!file) {
        std::cerr << "the expanded file cannot be written\n";
        return false;
    }
    fs::remove(root / "active", error);
    fs::create_symlink(confstore::link_target(1), root / "active", error);
    return !error;
}

std::int64_t milliseconds_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start)
        .count();
}

// What a child does with the file.
enum class Run : std::uint8_t {
    CHECK = 1,  // load and compile, as the check mode
    START,      // attach to the generation first, then load, compile and
                // build the engines, as a driver's start
    TAGS,       // load and compile, then write the tag set of the file
    // Load and compile, then write the tag set a real driver of the file
    // needs as drv-test, its system tags too (D-213): generation 1, and
    // generation 2 with one tag more.
    DRIVER_TAGS,
    DRIVER_TAGS_MORE,
    // Generation 3, with two tags more.
    DRIVER_TAGS_MOST,
};

// The process the file is of, and the owner of its one channel.
constexpr std::string_view PROCESS = "drv-modbus";
constexpr std::uint32_t PROCESS_HEARTBEAT_TIMEOUT_MS = 600'000;
constexpr std::size_t LEAST_RING = 1024;

// The tag-set file and the base directory of the generation the start
// attaches to, in the store's directory.
std::string tag_set_path() {
    return store_root() + "/tag-set.json";
}
std::string base_dir() {
    return store_root() + "/base";
}

// The JSON name of a tag type (libs/scada-tag/README.md, the tag-set file).
std::string_view type_name(tag::TagType type) {
    switch (type) {
        case tag::TagType::BOOL:
            return "bool";
        case tag::TagType::UINT64:
            return "uint64";
        case tag::TagType::FLOAT64:
            return "float64";
        case tag::TagType::STRING:
            return "string";
        case tag::TagType::INT64:
            break;
    }
    return "int64";
}

// The least change ring for `tags` tags: a power of two, at least 1,024
// and twice the tags (TD 5; CF-1003).
std::size_t ring_for(std::size_t tags) {
    std::size_t ring = LEAST_RING;
    while (ring < 2 * tags) {
        ring *= 2;
    }
    return ring;
}

// The tag set of `compiled`, as the driver's start needs it: one owner per
// channel with the tags of its points and bits, and the process's owner.
// The system tags (a few per channel and device) are left out: they do
// not change the size of what is mapped by much.
bool write_tag_set(const CompiledConfig& compiled) {
    const std::string uid = std::to_string(::geteuid());
    std::string owners;
    std::string tags;
    const auto add_tag = [&tags](const std::string& name,
                                 const std::string& owner,
                                 std::string_view type) {
        tags += tags.empty() ? R"({"name": ")" : R"(, {"name": ")";
        tags += name + R"(", "owner": ")" + owner + R"(", "type": ")";
        tags += std::string(type) + "\"}";
    };
    const auto add_owner = [&owners](const std::string& owner,
                                     std::size_t count) {
        owners += owners.empty() ? R"({"name": ")" : R"(, {"name": ")";
        owners += owner + R"(", "process": ")" + std::string(PROCESS) +
                  R"(", "change_ring_capacity": )" +
                  std::to_string(ring_for(count)) + "}";
    };
    for (const CompiledChannel& channel : compiled.channels) {
        const std::string owner = std::string(PROCESS) + "." + channel.name;
        std::size_t count = 0;
        for (const CompiledDevice& device : channel.devices) {
            for (const CompiledPoint& point : device.points) {
                if (point.rules.has_tag) {
                    add_tag(point_tag_name(device, point), owner,
                            type_name(point.rules.tag_type));
                    ++count;
                }
                for (const BitRule& bit : point.rules.bits) {
                    add_tag(device.name + "." + bit.name, owner, "bool");
                    ++count;
                }
            }
        }
        add_owner(owner, count);
    }
    add_owner(std::string(PROCESS), 1);
    add_tag("sys.proc." + std::string(PROCESS) + ".config_state",
            std::string(PROCESS), "int64");
    std::ofstream file(tag_set_path());
    file << R"({"format": 1, "heartbeat_check_ms": 50, "processes": [)"
         << R"({"name": "tagd", "uid": )" << uid << "}, " << R"({"name": ")"
         << PROCESS << R"(", "uid": )" << uid << R"(, "heartbeat_timeout_ms": )"
         << PROCESS_HEARTBEAT_TIMEOUT_MS << R"(}], "owners": [)" << owners
         << R"(], "queues": [], "tags": [)" << tags << "]}\n";
    return file.good();
}

// The generation change's own tag set, store and base directory, beside
// the start's (D-213).
std::string change_tag_set_path() {
    return store_root() + "/change-tag-set.json";
}
std::string change_store() {
    return store_root() + "/change-store";
}
std::string change_base_dir() {
    return store_root() + "/change-base";
}

// Calls `owned` with the name and type of each tag of `channel`'s owner:
// the channel's system tags, its points' and bits' tags, and its devices'
// system tags (CS 12.5; DI 11.1).
template <typename Owned>
void add_channel_tags(const CompiledChannel& channel, Owned owned) {
    namespace it = scada::test::driver_it;
    const std::string drv = "sys.drv." + channel.name + ".";
    for (const it::SystemTag& tag : it::CHANNEL_SYSTEM_TAGS) {
        owned(drv + std::string(tag.signal), tag.type);
    }
    for (const CompiledPollGroup& group : channel.poll_groups) {
        owned(drv + "period." + group.name, "float64");
    }
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledPoint& point : device.points) {
            if (point.rules.has_tag) {
                owned(point_tag_name(device, point),
                      type_name(point.rules.tag_type));
            }
            for (const BitRule& bit : point.rules.bits) {
                owned(device.name + "." + bit.name, "bool");
            }
        }
        const std::string dev = "sys.dev." + device.name + ".";
        for (const it::SystemTag& tag : it::DEVICE_SYSTEM_TAGS) {
            owned(dev + std::string(tag.signal), tag.type);
        }
        for (const it::SystemTag& tag : it::UNWRITTEN_DEVICE_TAGS) {
            owned(dev + std::string(tag.signal), tag.type);
        }
    }
}

// The tag set of `compiled` as the real driver (driver_process()) needs it
// (CS 12.5; DI 11.1): per channel an owner `<process>.<channel>` with the
// tags of its points and bits and the system tags of the channel and its
// devices, and the owner `<process>` with the `sys.proc` tags; and `more`
// tags more, so that each generation's `config_hash` differs.
bool write_driver_tag_set(const CompiledConfig& compiled, std::size_t more) {
    namespace it = scada::test::driver_it;
    const std::string uid = std::to_string(::geteuid());
    std::string owners;
    std::string tags;
    const auto add_tag = [&tags](const std::string& name,
                                 const std::string& owner,
                                 std::string_view type) {
        tags += tags.empty() ? R"({"name": ")" : R"(, {"name": ")";
        tags += name + R"(", "owner": ")" + owner + R"(", "type": ")";
        tags += std::string(type) + "\"}";
    };
    const std::string process = driver_process();
    const auto add_owner = [&owners, &process](const std::string& owner,
                                               std::size_t count) {
        owners += owners.empty() ? R"({"name": ")" : R"(, {"name": ")";
        owners += owner + R"(", "process": ")" + process +
                  R"(", "change_ring_capacity": )" +
                  std::to_string(ring_for(count)) + "}";
    };
    for (const CompiledChannel& channel : compiled.channels) {
        const std::string owner = process + "." + channel.name;
        std::size_t count = 0;
        add_channel_tags(channel,
                         [&](const std::string& name, std::string_view type) {
                             add_tag(name, owner, type);
                             ++count;
                         });
        add_owner(owner, count);
    }
    add_owner(process, it::PROCESS_SYSTEM_TAGS.size() + 1);
    for (const it::SystemTag& tag : it::PROCESS_SYSTEM_TAGS) {
        add_tag("sys.proc." + process + "." + std::string(tag.signal), process,
                tag.type);
    }
    for (std::size_t extra = 0; extra < more; ++extra) {
        add_tag(process + ".more" + std::to_string(extra), process, "int64");
    }
    std::ofstream file(change_tag_set_path());
    file << R"({"format": 1, "heartbeat_check_ms": 50, "processes": [)"
         << R"({"name": "tagd", "uid": )" << uid << "}, " << R"({"name": ")"
         << process << R"(", "uid": )" << uid << R"(, "heartbeat_timeout_ms": )"
         << PROCESS_HEARTBEAT_TIMEOUT_MS << R"(}], "owners": [)" << owners
         << R"(], "queues": [], "tags": [)" << tags << "]}\n";
    return file.good();
}

// The KiB of the mappings of files beneath base_dir(): the tag database's
// regions this process mapped (/proc/self/maps); -1 if unreadable.
std::int64_t mapped_regions_kib() {
    std::ifstream maps("/proc/self/maps");
    if (!maps) {
        return -1;
    }
    constexpr std::int64_t KIB = 1024;
    constexpr int HEX = 16;
    const std::string base = base_dir() + "/";
    std::int64_t total = 0;
    std::string line;
    while (std::getline(maps, line)) {
        if (line.find(base) == std::string::npos) {
            continue;
        }
        const std::size_t dash = line.find('-');
        const std::size_t space = line.find(' ');
        if (dash == std::string::npos || space == std::string::npos ||
            space < dash) {
            continue;
        }
        const std::uint64_t first =
            std::stoull(line.substr(0, dash), nullptr, HEX);
        const std::uint64_t last =
            std::stoull(line.substr(dash + 1, space - dash - 1), nullptr, HEX);
        total += static_cast<std::int64_t>((last - first) / KIB);
    }
    return total;
}

// Attaches as the file's process to the generation in base_dir(), as a
// driver's start does before it loads; false if refused. The context is
// never detached: the child ends by _exit.
bool attach_to_generation() {
    const std::string base = base_dir();
    const scada_attach_opts options{.base_dir = base.c_str(),
                                    .retain_dir = nullptr,
                                    .tagd_uid = std::int64_t{::geteuid()}};
    scada_ctx* ctx = nullptr;
    const int code =
        scada_tag_attach_opts(std::string(PROCESS).c_str(), &options, &ctx);
    if (code != SCADA_OK) {
        std::cerr << "attach: " << code << "\n";
        return false;
    }
    return true;
}

// The tags more than generation 1's that `run` writes for the real
// driver; nothing for a run that writes no driver tag set.
std::optional<std::size_t> driver_tags_more(Run run) {
    switch (run) {
        case Run::DRIVER_TAGS:
            return 0;
        case Run::DRIVER_TAGS_MORE:
            return 1;
        case Run::DRIVER_TAGS_MOST:
            return 2;
        default:
            return std::nullopt;
    }
}

// Each channel's tag writer reserves its room for pending STRING writes at
// the start (D-237, D-238): the rooms as pending_room makes them, into
// `rooms`, their entries and arenas filled whole, more than any step fills
// them, so that they are resident and counted (the committee on PR 295,
// item 4). Their bytes.
std::size_t filled_rooms(const CompiledConfig& compiled,
                         const test::TestProtocol& protocol,
                         std::vector<detail::PendingRoom>& rooms) {
    rooms.reserve(compiled.channels.size());
    std::size_t room_bytes = 0;
    for (const CompiledChannel& channel : compiled.channels) {
        std::size_t channel_points = 0;
        std::vector<DeviceCaps> caps;
        caps.reserve(channel.devices.size());
        for (const CompiledDevice& device : channel.devices) {
            channel_points += device.points.size();
            caps.push_back(protocol.device_caps(device));
        }
        detail::PendingRoom& room = rooms.emplace_back(
            detail::pending_room(channel, caps, channel_points));
        room.texts.resize(room.texts.capacity());
        std::fill(room.bytes.begin(), room.bytes.end(), 'x');
        room_bytes += (room.texts.capacity() * sizeof(detail::PendingText)) +
                      room.bytes.size() +
                      (room.last.capacity() * sizeof(std::uint32_t));
    }
    return room_bytes;
}

// In the child: as `run` says, make the file with `make`, load it, free
// the text, compile, and build the channel engines; measure.
Measured load_and_compile(std::string (*make)(), Run run) {
    Measured measured;
    try {
        if (run == Run::START) {
            if (!attach_to_generation()) {
                return measured;
            }
            measured.attach_peak_kib = status_kib("VmPeak");
        }
        std::string text = make();
        measured.bytes = static_cast<std::int64_t>(text.size());
        measured.nodes = header_nodes(text);
        // The file goes into a version of a store and its text is freed;
        // the load reads it back as the driver's start does (8a-3; the
        // review of 8a-3, S3): through read_expanded_file, its text freed
        // before the compile, which frees the file before it plans.
        if (!write_store(text)) {
            return measured;
        }
        std::string().swap(text);
        measured.data_before_load_kib = status_kib("VmData");
        Result<confstore::Store> store = confstore::Store::open(store_root());
        if (!store.ok()) {
            std::cerr << "store: " << store.status().message() << "\n";
            return measured;
        }
        const test::TestProtocol protocol;
        const DirectoryZones zones{std::string(zone_directory())};
        const auto start = std::chrono::steady_clock::now();
        const Loaded loaded = load_generation(store.value(), "drv-modbus",
                                              CONFIG_HASH, protocol, zones);
        measured.load_ms = milliseconds_since(start);
        if (loaded.outcome != LoadOutcome::LOADED) {
            std::cerr << "load: " << loaded.reason << "\n";
            return measured;
        }
        const CompiledConfig& compiled = *loaded.config;
        std::size_t points = 0;
        std::size_t outputs = 0;
        for (const CompiledChannel& channel : compiled.channels) {
            for (const CompiledDevice& device : channel.devices) {
                points += device.points.size();
                outputs += device.outputs.size();
            }
        }
        measured.points = static_cast<std::int64_t>(points);
        measured.outputs = static_cast<std::int64_t>(outputs);
        measured.data_after_kib = status_kib("VmData");
        measured.peak_kib = status_kib("VmPeak");
        measured.hwm_kib = status_kib("VmHWM");
        if (run == Run::TAGS) {
            measured.done = write_tag_set(compiled) ? 1 : 0;
            return measured;
        }
        if (const std::optional<std::size_t> more = driver_tags_more(run)) {
            measured.done = write_driver_tag_set(compiled, *more) ? 1 : 0;
            return measured;
        }
        if (run == Run::CHECK) {
            measured.done = 1;
            return measured;
        }
        // The driver's start builds one engine per channel from the
        // compiled file (8a-3); each builds its requests at once.
        test::SimBus bus;
        test::SimClock clock;
        test::SimTransport transport(bus, clock, 0);
        test::RecordingTags tags;
        std::vector<std::unique_ptr<ChannelEngine>> engines;
        engines.reserve(compiled.channels.size());
        for (const CompiledChannel& channel : compiled.channels) {
            engines.push_back(std::make_unique<ChannelEngine>(
                channel, protocol, transport, clock, tags));
            if (!engines.back()->status().ok()) {
                std::cerr << "engine: " << engines.back()->status().message()
                          << "\n";
                return measured;
            }
        }
        std::vector<detail::PendingRoom> rooms;
        const std::size_t room_bytes = filled_rooms(compiled, protocol, rooms);
        measured.rooms_kib = static_cast<std::int64_t>(room_bytes >> KIB_BITS);
        measured.engine_peak_kib = status_kib("VmPeak");
        measured.engine_hwm_kib = status_kib("VmHWM");
        if (run == Run::START) {
            measured.mapped_kib = mapped_regions_kib();
        }
        measured.done = 1;
    } catch (const std::bad_alloc&) {
        measured.done = -2;
    }
    return measured;
}

std::string line_of(const Measured& measured) {
    std::string line;
    for (const std::int64_t value :
         {measured.bytes, measured.nodes, measured.points, measured.outputs,
          measured.data_before_load_kib, measured.data_after_kib,
          measured.peak_kib, measured.hwm_kib, measured.engine_peak_kib,
          measured.engine_hwm_kib, measured.rooms_kib, measured.attach_peak_kib,
          measured.mapped_kib, measured.load_ms, measured.done}) {
        line += std::to_string(value) + " ";
    }
    line += "\n";
    return line;
}

// Runs the load and compile of the file `make` gives, and what `run`
// adds, in a child under RLIMIT_DATA `data_limit`.
Measured measure_in_child(std::size_t data_limit, std::string (*make)(),
                          Run run) {
    // The store's directory is the parent's, made before the fork, so that
    // it is removed once, when the test ends (a child leaves by _exit).
    if (store_root().empty()) {
        return {};
    }
    std::array<int, 2> pipe_ends{-1, -1};
    if (::pipe(pipe_ends.data()) != 0) {
        return {};
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(pipe_ends[0]);
        const rlimit no_core{.rlim_cur = 0, .rlim_max = 0};
        const rlimit limit{.rlim_cur = data_limit, .rlim_max = data_limit};
        if (::setrlimit(RLIMIT_CORE, &no_core) != 0 ||
            ::setrlimit(RLIMIT_DATA, &limit) != 0) {
            ::_exit(2);
        }
        const std::string line = line_of(load_and_compile(make, run));
        const ssize_t written = ::write(pipe_ends[1], line.data(), line.size());
        ::_exit(written == static_cast<ssize_t>(line.size()) ? 0 : 1);
    }
    ::close(pipe_ends[1]);
    std::string out;
    std::array<char, READ_BLOCK> buffer{};
    while (true) {
        const ssize_t count =
            ::read(pipe_ends[0], buffer.data(), buffer.size());
        if (count <= 0) {
            break;
        }
        out.append(buffer.data(), static_cast<std::size_t>(count));
    }
    ::close(pipe_ends[0]);
    int status = 0;
    ::waitpid(child, &status, 0);
    Measured measured;
    std::istringstream values(out);
    values >> measured.bytes >> measured.nodes >> measured.points >>
        measured.outputs >> measured.data_before_load_kib >>
        measured.data_after_kib >> measured.peak_kib >> measured.hwm_kib >>
        measured.engine_peak_kib >> measured.engine_hwm_kib >>
        measured.rooms_kib >> measured.attach_peak_kib >> measured.mapped_kib >>
        measured.load_ms >> measured.done;
    return measured;
}

void report(const Measured& measured) {
    for (const auto& [name, value] : {
             std::pair<const char*, std::int64_t>{"bytes", measured.bytes},
             {"nodes", measured.nodes},
             {"points", measured.points},
             {"outputs", measured.outputs},
             {"vm_data_before_load_kib", measured.data_before_load_kib},
             {"vm_data_after_kib", measured.data_after_kib},
             {"vm_peak_kib", measured.peak_kib},
             {"vm_hwm_kib", measured.hwm_kib},
             {"vm_peak_with_engines_kib", measured.engine_peak_kib},
             {"vm_hwm_with_engines_kib", measured.engine_hwm_kib},
             {"string_rooms_kib", measured.rooms_kib},
             {"vm_peak_after_attach_kib", measured.attach_peak_kib},
             {"mapped_tag_regions_kib", measured.mapped_kib},
             {"private_peak_kib",
              measured.mapped_kib < 0
                  ? -1
                  : measured.engine_peak_kib - measured.mapped_kib},
             {"load_ms", measured.load_ms},
         }) {
        ::testing::Test::RecordProperty(name, std::to_string(value));
    }
    std::cout << "bytes " << measured.bytes << ", nodes " << measured.nodes
              << ", points " << measured.points << ", outputs "
              << measured.outputs << ", VmData after load "
              << measured.data_before_load_kib << " KiB, after compile "
              << measured.data_after_kib << " KiB, VmPeak " << measured.peak_kib
              << " KiB, VmHWM " << measured.hwm_kib
              << " KiB, VmPeak with the engines " << measured.engine_peak_kib
              << " KiB (VmHWM " << measured.engine_hwm_kib
              << " KiB, STRING rooms " << measured.rooms_kib
              << " KiB), VmPeak after the attach " << measured.attach_peak_kib
              << " KiB, tag regions mapped " << measured.mapped_kib
              << " KiB, private part "
              << (measured.mapped_kib < 0
                      ? -1
                      : measured.engine_peak_kib - measured.mapped_kib)
              << " KiB, load and compile " << measured.load_ms << " ms\n";
}

// The base directory of the generation, as scada-tagd wants it (TD 3.1).
bool make_base_dir() {
    std::error_code error;
    std::filesystem::create_directories(base_dir(), error);
    constexpr mode_t BASE_DIR_MODE = 02750;
    return !error && ::chmod(base_dir().c_str(), BASE_DIR_MODE) == 0;
}

// A driver's start with the engines built, in its own child attached to a
// real generation of the file's tag set: the peak within the start budget
// (D-185; 8a-3b).
void expect_start_within_budget(std::string (*make)()) {
    // The tag set, from the compiled file, in a child of its own, so that
    // the measured child inherits none of that memory.
    const Measured listed = measure_in_child(START_DATA_LIMIT, make, Run::TAGS);
    ASSERT_EQ(listed.done, 1) << "the tag set was not written";
    ASSERT_TRUE(make_base_dir());
    std::optional<scada::test::tagd::RunningTagd> tagd =
        scada::test::tagd::ready_tagd(tag_set_path(), base_dir());
    if (!tagd.has_value()) {
        FAIL() << "scada-tagd did not start";
    }
    const Measured started =
        measure_in_child(START_DATA_LIMIT, make, Run::START);
    scada::test::tagd::stop(*tagd);
    std::error_code error;
    std::filesystem::remove_all(base_dir(), error);
    report(started);
    ASSERT_EQ(started.done, 1) << "the load, compile and engines' build did "
                                  "not finish";
    EXPECT_LE(started.engine_peak_kib, START_PEAK_LIMIT_KIB);
    // The regions were mapped and counted.
    EXPECT_GT(started.mapped_kib, 0);
}

// The tree `make` gives, for drv-test (the check of scada-drv-test takes
// the file of drv-test, 13.1), written read-only to `dir` beside a copy of
// scada-drv-test that the check user can reach. False if it cannot be.
bool stage_check_tree(std::string (*make)(), const std::filesystem::path& dir,
                      const char* drv_test) {
    std::string text = make();
    constexpr std::string_view FROM = R"("process":"drv-modbus")";
    const std::size_t place = text.find(FROM);
    if (place == std::string::npos) {
        return false;
    }
    text.replace(place, FROM.size(), R"("process":"drv-test")");
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all |
                                          std::filesystem::perms::group_read |
                                          std::filesystem::perms::group_exec |
                                          std::filesystem::perms::others_read |
                                          std::filesystem::perms::others_exec);
    std::filesystem::copy_file(drv_test, dir / "scada-drv-test");
    { std::ofstream(dir / "drv-test.json", std::ios::binary) << text; }
    std::filesystem::permissions(dir / "drv-test.json",
                                 std::filesystem::perms::owner_read);
    return true;
}

// The check child as stage 7 runs it, but with RLIMIT_DATA at the gate.
confchild::ChildSpec gated_check_spec(const std::filesystem::path& dir,
                                      int input, const std::string& lock) {
    constexpr std::size_t OUTPUT_LIMIT = (std::size_t{1} << MIB_BITS) + 1;
    constexpr std::size_t ERROR_LIMIT = std::size_t{64} << KIB_BITS;
    constexpr std::uint64_t CPU_SECONDS = 10;
    constexpr std::uint64_t OPEN_FILES = 16;
    constexpr std::chrono::seconds WALL{30};
    confchild::ChildSpec spec;
    spec.executable = (dir / "scada-drv-test").string();
    spec.arguments = {"--check"};
    spec.input = input;
    spec.limits = {.data_bytes = static_cast<std::uint64_t>(PEAK_LIMIT_KIB)
                                 << KIB_BITS,
                   .cpu_seconds = CPU_SECONDS,
                   .open_files = OPEN_FILES,
                   .file_bytes = 0,
                   .wall = WALL};
    spec.output_limit = OUTPUT_LIMIT;
    spec.error_limit = ERROR_LIMIT;
    spec.host_lock = lock;
    return spec;
}

// The check user: nobody when run as root (as a release build drops to
// scada-check), else the caller in a test build.
confchild::ChildTarget check_target() {
    constexpr uid_t NOBODY = 65534;
    if (::geteuid() == 0) {
        return {.drop = confchild::Drop::TO_CHECK_USER,
                .user = {.uid = NOBODY, .gid = NOBODY}};
    }
    return {.drop = confchild::Drop::CALLER_TEST_BUILD,
            .user = {.uid = ::getuid(), .gid = ::getgid()}};
}

// The check child ended accepting the tree within 13.1's CPU limit; its
// CPU time and peak are reported. How it ended is said in words, the step
// of a start that failed included (the host lock's wait, for one), so that
// such a failure never reads as one of memory (the review of PR 260).
void expect_check_accepted(const confchild::ChildOutcome& outcome,
                           const confchild::ChildLimits& limits) {
    constexpr std::int64_t CPU_LIMIT_MS = 10'000;
    const auto cpu_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(outcome.cpu_time)
            .count();
    ::testing::Test::RecordProperty("check_child_cpu_ms",
                                    std::to_string(cpu_ms));
    ::testing::Test::RecordProperty("check_child_peak_rss_kib_upper_bound",
                                    std::to_string(outcome.peak_rss_kib));
    std::cout << "the check child under RLIMIT_DATA of 480 MiB: ending "
              << static_cast<int>(outcome.ending) << ", status " << outcome.code
              << ", CPU " << cpu_ms << " ms of 13.1's 10 s, peak resident "
              << outcome.peak_rss_kib
              << " KiB at most (wait4 counts from the fork)\n";
    const std::string ended = confchild::describe(outcome, limits);
    EXPECT_EQ(outcome.ending, confchild::Ending::EXITED)
        << ended << "; step " << static_cast<int>(outcome.step) << ", errno "
        << outcome.error_number << "; " << outcome.errors;
    EXPECT_EQ(outcome.code, 0) << ended << "; " << outcome.errors;
    EXPECT_LE(cpu_ms, CPU_LIMIT_MS);
}

// The real check mode, `scada-drv-test --check`, run as stage 7 runs it
// (libscada-confchild's child, the limits of 13.1, the file read-only on
// descriptor 3), on the tree `make` gives, with RLIMIT_DATA at the 480 MiB
// gate instead of 512 MiB: it must finish and accept the tree (the review
// of 8a-4, Q5). The in-process figures above stay for diagnosis and the
// sanitizer builds. Its CPU time is reported against 13.1's 10 s, with an
// upper bound of its peak resident set (wait4 counts from the fork).
void expect_real_check_within_gate(std::string (*make)()) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* drv_test = std::getenv("SCADA_DRV_TEST_COMMAND");
    ASSERT_NE(drv_test, nullptr);
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-check-memory-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const std::filesystem::path dir = temp->path();
    ASSERT_TRUE(stage_check_tree(make, dir, drv_test));
    const std::string file = (dir / "drv-test.json").string();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd input(::open(file.c_str(), O_RDONLY | O_CLOEXEC));
    ASSERT_TRUE(input.valid());
    const Result<std::string> lock = confchild::test_build_lock_file();
    ASSERT_TRUE(lock.ok());
    const confchild::ChildSpec spec =
        gated_check_spec(dir, input.get(), lock.value());
    const Result<confchild::ChildOutcome> outcome =
        confchild::run_child(spec, check_target());
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    expect_check_accepted(outcome.value(), spec.limits);
}

TEST(CompileMemory, TheWorstValidTreeFitsTheCheckModesLimit) {
    const Measured measured =
        measure_in_child(DATA_LIMIT, worst_file, Run::CHECK);
    report(measured);
    ASSERT_EQ(measured.done, 1) << "the load and compile did not finish "
                                   "under RLIMIT_DATA of 512 MiB";
    // Within validation's limits, and at them: the tree's nodes (CF-113)
    // and the file's bytes (CF-1016).
    EXPECT_LE(measured.nodes,
              static_cast<std::int64_t>(conf::MAX_EXPANDED_NODES));
    EXPECT_GT(measured.nodes,
              static_cast<std::int64_t>(conf::MAX_EXPANDED_NODES - POINT_NODES -
                                        DEVICE_NODES));
    EXPECT_LE(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES));
    EXPECT_GT(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES -
                                        (std::size_t{1} << MIB_BITS)));
    EXPECT_EQ(measured.points,
              static_cast<std::int64_t>(points_at_the_node_limit()));
    EXPECT_LE(measured.peak_kib, PEAK_LIMIT_KIB);
    expect_start_within_budget(worst_file);
    expect_real_check_within_gate(worst_file);
}

// The worst tree with 65,536 STRING points on its largest device (#293,
// D-237): within the check child's limit and the start's budget.
TEST(CompileMemory, TheStringsTreeFitsTheCheckModesLimit) {
    const Measured measured =
        measure_in_child(DATA_LIMIT, strings_file, Run::CHECK);
    report(measured);
    ASSERT_EQ(measured.done, 1) << "the load and compile did not finish "
                                   "under RLIMIT_DATA of 512 MiB";
    EXPECT_LE(measured.nodes,
              static_cast<std::int64_t>(conf::MAX_EXPANDED_NODES));
    EXPECT_LE(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES));
    EXPECT_EQ(measured.points,
              static_cast<std::int64_t>(
                  points_at_the_node_limit(0, POINTS_PER_DEVICE)));
    EXPECT_LE(measured.peak_kib, PEAK_LIMIT_KIB);
    expect_start_within_budget(strings_file);
    expect_real_check_within_gate(strings_file);
}

// The all-STRING tree in channels of one device each (the committee on PR
// 295, item 4): the tag writers reserve the most room for pending STRING
// writes the limits allow, and the start's peak with it filled stays within
// the start's budget.
TEST(CompileMemory, TheStringChannelsTreeFitsTheStartBudget) {
    const std::size_t points = string_channels_count();  // before the forks
    const Measured measured =
        measure_in_child(DATA_LIMIT, string_channels_file, Run::CHECK);
    report(measured);
    ASSERT_EQ(measured.done, 1) << "the load and compile did not finish "
                                   "under RLIMIT_DATA of 512 MiB";
    EXPECT_LE(measured.nodes,
              static_cast<std::int64_t>(conf::MAX_EXPANDED_NODES));
    EXPECT_LE(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES));
    EXPECT_EQ(measured.points, static_cast<std::int64_t>(points));
    EXPECT_GT(points, 3 * POINTS_PER_DEVICE);  // four channels or more
    EXPECT_LE(measured.peak_kib, PEAK_LIMIT_KIB);
    expect_start_within_budget(string_channels_file);
}

// The converting tree: each channel's decode text buffer and each device's
// chain text room, a chain of every point, are built at the start, within
// the start's budget (DI 2.2, 5.5).
TEST(CompileMemory, TheConvertingStringChannelsTreeFitsTheStartBudget) {
    const std::size_t points = converting_channels_count();  // before forks
    const Measured measured =
        measure_in_child(DATA_LIMIT, converting_channels_file, Run::CHECK);
    report(measured);
    ASSERT_EQ(measured.done, 1) << "the load and compile did not finish "
                                   "under RLIMIT_DATA of 512 MiB";
    EXPECT_LE(measured.nodes,
              static_cast<std::int64_t>(conf::MAX_EXPANDED_NODES));
    // Each device's strings and its health point.
    EXPECT_GT(measured.points, static_cast<std::int64_t>(points));
    EXPECT_LE(measured.peak_kib, PEAK_LIMIT_KIB);
    expect_start_within_budget(converting_channels_file);
}

// The health tree: every point but the health points under 16 rules.
TEST(CompileMemory, TheHealthTreeFitsTheCheckModesLimit) {
    const Measured measured =
        measure_in_child(DATA_LIMIT, health_file, Run::CHECK);
    report(measured);
    ASSERT_EQ(measured.done, 1) << "the load and compile did not finish "
                                   "under RLIMIT_DATA of 512 MiB";
    EXPECT_LE(measured.nodes,
              static_cast<std::int64_t>(conf::MAX_EXPANDED_NODES));
    EXPECT_LE(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES));
    EXPECT_GT(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES -
                                        (std::size_t{1} << MIB_BITS)));
    EXPECT_EQ(measured.points,
              static_cast<std::int64_t>(
                  points_at_the_node_limit(conf::MAX_HEALTH_RULES_PER_POINT)));
    EXPECT_LE(measured.peak_kib, PEAK_LIMIT_KIB);
    expect_start_within_budget(health_file);
    expect_real_check_within_gate(health_file);
}

// The output-dense tree (the committee on the 8a-2c plan, Q5): outputs
// take nodes and bytes of the same tree, so the most a valid file holds,
// each on its own writable coil, is measured as the coil tree is.
TEST(CompileMemory, TheOutputDenseTreeFitsTheCheckModesLimit) {
    const Measured measured =
        measure_in_child(DATA_LIMIT, outputs_worst_file, Run::CHECK);
    report(measured);
    ASSERT_EQ(measured.done, 1) << "the load and compile did not finish "
                                   "under RLIMIT_DATA of 512 MiB";
    const auto pairs = static_cast<std::int64_t>(pairs_at_the_limits());
    EXPECT_EQ(measured.outputs, pairs);
    EXPECT_EQ(measured.points, pairs);
    EXPECT_LE(measured.nodes,
              static_cast<std::int64_t>(conf::MAX_EXPANDED_NODES));
    EXPECT_LE(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES));
    // At a limit: one more pair passes the nodes, the bytes or the
    // outputs' count.
    const auto next = static_cast<std::size_t>(pairs) + 1;
    const std::size_t devices =
        (next + POINTS_PER_DEVICE - 1) / POINTS_PER_DEVICE;
    EXPECT_TRUE(next > conf::EXPANDED_MAX_OUTPUTS ||
                OUTPUTS_FILE_NODES + devices * DEVICE_NODES +
                        next * PAIR_NODES >
                    conf::MAX_EXPANDED_NODES ||
                outputs_file(next).size() > conf::EXPANDED_MAX_BYTES - ROOM);
    EXPECT_LE(measured.peak_kib, PEAK_LIMIT_KIB);
    expect_start_within_budget(outputs_worst_file);
    expect_real_check_within_gate(outputs_worst_file);
}

// The generation change of the worst tree to the worst tree (the lead's
// ruling on slice 9, B1 and the timing; D-213), in the real driver:
// scada-drv-test --store attached to scada-tagd runs version 1, then
// scada-tagd starts again on a tag set with one tag more, and version 2,
// the same tree of another generation, is loaded in its place. The old
// configuration is freed before the new one loads (B1): VmPeak after the
// change is no more than after the start, and the resident peak (VmHWM)
// stays within the start budget, 660 MiB (the lead's ruling on the gate,
// option a). The real process's VmPeak is higher than the in-process start
// child's: its threads' stacks and malloc arenas are reserved, not
// resident, so it is printed and not held to 660 MiB.
// The change's DURATION_MS, from the RETIRING the driver saw to its
// `config_state` 1, is reported and held to the generation change limit
// of 5 s (reference 5.5). The channel's device is not there: the measure
// is of the configuration, not of the line.

constexpr std::string_view ID_ONE =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view ID_TWO =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr std::int64_t CHANGE_LIMIT_MS = 5'000;
// What the fixed version's VmHWM may exceed the first change's by: about a
// tenth of the compiled worst tree (about 340 MiB) that holding the
// configuration left would add (D-213).
constexpr std::int64_t FIXED_HWM_MARGIN_KIB = std::int64_t{32} << 10U;
// The start and the change of the worst tree, each far within it.
constexpr std::chrono::seconds CHANGE_WAIT{180};

// The `config_hash` of the tag set at `path`, lower-case hex; empty if it
// cannot be computed.
std::string hash_of_tag_set(const std::string& path) {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) {
        return {};
    }
    std::ifstream file(path, std::ios::binary);
    std::string text(static_cast<std::size_t>(size), '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (!file) {
        return {};
    }
    std::string detail;
    const Result<tag::TagSet> set = tag::parse_tag_set_json(text, detail);
    if (!set.ok()) {
        return {};
    }
    const Result<tag::ConfigHash> hash = tag::config_hash(set.value(), detail);
    if (!hash.ok()) {
        return {};
    }
    constexpr std::string_view DIGITS = "0123456789abcdef";
    std::string hex;
    for (const std::uint8_t byte : hash.value()) {
        constexpr unsigned NIBBLE_BITS = 4;
        constexpr std::uint8_t LOW_NIBBLE = 0x0F;
        hex += DIGITS[byte >> NIBBLE_BITS];
        hex += DIGITS[byte & LOW_NIBBLE];
    }
    return hex;
}

// Replaces the one `from` of `text` by `replacement`, of the same length,
// so that the header's counts still hold. False if `from` is not there.
bool replace_same(std::string& text, std::string_view from,
                  std::string_view replacement) {
    const std::size_t place = text.find(from);
    if (place == std::string::npos || from.size() != replacement.size()) {
        return false;
    }
    text.replace(place, from.size(), replacement);
    return true;
}

// Version `number` of the change's store: the worst file as the expanded
// file of the real driver's process of `config_id` and `hash`, its
// meta.json, then `active`.
bool write_change_version(confstore::VersionNumber number,
                          std::string_view config_id, const std::string& hash,
                          std::string (*make)() = worst_file) {
    namespace fs = std::filesystem;
    std::string text = make();
    // The process's name is in the header, which no count covers (as the
    // check's staged tree has it).
    constexpr std::string_view FROM = R"("process":"drv-modbus")";
    const std::size_t place = text.find(FROM);
    if (place == std::string::npos) {
        return false;
    }
    text.replace(place, FROM.size(),
                 R"("process":")" + driver_process() + "\"");
    if (!replace_same(text,
                      R"("config_id":")" + std::string(HEX_ID_DIGITS, 'a'),
                      R"("config_id":")" + std::string(config_id)) ||
        !replace_same(text, R"("config_hash":")" + std::string(CONFIG_HASH),
                      R"("config_hash":")" + hash)) {
        return false;
    }
    const fs::path root = change_store();
    const fs::path version =
        root / "versions" / confstore::version_name(number);
    std::error_code error;
    fs::create_directories(version / "expanded", error);
    confstore::Meta meta;
    meta.version = number;
    meta.author = {0, "root"};
    meta.config_id = std::string(config_id);
    meta.config_hash = hash;
    meta.expanded_format = "1";
    const Result<std::string> meta_text = confstore::write_meta(meta);
    if (error || !meta_text.ok()) {
        return false;
    }
    std::ofstream(version / "meta.json", std::ios::binary) << meta_text.value();
    {
        std::ofstream file(
            version / confstore::expanded_file_path(driver_process()),
            std::ios::binary);
        file << text;
        if (!file) {
            return false;
        }
    }
    const fs::path temporary = root / "active.tmp";
    fs::remove(temporary, error);
    fs::create_symlink(confstore::link_target(number), temporary, error);
    fs::rename(temporary, root / "active", error);
    return !error;
}

// A field of /proc/<pid>/status in KiB, or -1.
std::int64_t status_kib_of(int pid, std::string_view field) {
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.starts_with(std::string(field) + ":")) {
            return std::stoll(line.substr(field.size() + 1));
        }
    }
    return -1;
}

// The value of the field `key` of the first record of `err` with
// `message_id`, or -1.
std::int64_t record_field(const std::string& err, std::string_view message_id,
                          std::string_view key) {
    const std::size_t record = err.find(message_id);
    if (record == std::string::npos) {
        return -1;
    }
    const std::size_t end = err.find('\n', record);
    const std::string line = err.substr(
        record, end == std::string::npos ? std::string::npos : end - record);
    const std::string prefix = std::string(key) + "=\"";
    const std::size_t place = line.find(prefix);
    return place == std::string::npos
               ? -1
               : std::stoll(line.substr(place + prefix.size()));
}

// The driver logged `message_id` within CHANGE_WAIT.
bool driver_logs(scada::test::ChildProcess& driver,
                 std::string_view message_id) {
    return driver.wait_for_error(
        [message_id](std::string_view err) {
            return err.find(message_id) != std::string_view::npos;
        },
        CHANGE_WAIT);
}

// What the change measured; `failure` says which step failed, empty when
// none did.
struct ChangeFigures {
    std::string failure;
    std::int64_t start_peak_kib = -1;
    std::int64_t peak_kib = -1;
    std::int64_t hwm_kib = -1;
    std::int64_t took_ms = -1;
    bool reused = false;
    // After the change into a damaged version and the fixed version's
    // load (the committee on PR 265): VmHWM must not have grown.
    std::int64_t fixed_hwm_kib = -1;
    // Allocations of LARGE_BLOCK_BYTES or more through operator new over the
    // driver's whole run (scada-drv-test-counted; D-240): the large
    // containers are mapped, so 0. -1 if the count was not printed.
    std::int64_t large_allocations = -1;
    // From the driver's launch to its first `driver-running` record: the
    // attach, load, compile and start of generation 1 (D-240's timings).
    std::int64_t start_ms = -1;
};

// The count a counted driver (scada-drv-test-counted,
// scada-drv-modbus-counted) prints at its end, or -1.
std::int64_t large_allocations_of(std::string_view err) {
    constexpr std::string_view KEY = "-counted: large allocations ";
    const std::size_t found = err.rfind(KEY);
    if (found == std::string_view::npos) {
        return -1;
    }
    std::int64_t count = 0;
    const std::string_view digits = err.substr(found + KEY.size());
    const auto [end, error] =
        std::from_chars(digits.data(), digits.data() + digits.size(), count);
    return error == std::errc{} ? count : -1;
}

// The real driver --store on the change's store and base directory, its
// channels at a port where nothing listens.
std::optional<scada::test::ChildProcess> start_change_driver(
    const std::vector<std::string>& extra = {},
    const char* command_variable = "SCADA_DRV_TEST_COMMAND",
    const std::vector<std::string>& environment = {}) {
    std::vector<std::string> command{"env", "-u", "NOTIFY_SOCKET", "-u",
                                     "WATCHDOG_USEC"};
    // NAME=value settings of the driver's environment, as `env` takes them.
    command.insert(command.end(), environment.begin(), environment.end());
    const std::vector<std::string> drv = scada::test::tagd::command_from(
        command_variable,
        {"--base-dir", change_base_dir(), "--retain-dir",
         scada::test::tagd::retain_dir_for(change_base_dir()), "--tagd-uid",
         std::to_string(::geteuid()), "--store", change_store()});
    command.insert(command.end(), drv.begin(), drv.end());
    // An endpoint for each channel a test tree may have: `c1` of the
    // generated trees, `c1` to `c10` of the reference load. A channel the
    // tree does not have leaves its endpoint unused.
    // A protocol driver takes its channels' `host` from the tree instead.
    namespace ref = scada::test::driver_it::reference;
    for (std::size_t channel = 0; takes_endpoints() && channel < ref::CHANNELS;
         ++channel) {
        command.insert(command.end(), {"--endpoint", ref::channel_name(channel),
                                       "tcp", "127.0.0.1", "1"});
    }
    command.insert(command.end(), extra.begin(), extra.end());
    return scada::test::ChildProcess::start(command);
}

// Generation `number`'s tag set (`run`) and its version of `config_id`
// made active; the tag set's hash, or empty with `failure` set.
std::string prepare_generation(confstore::VersionNumber number, Run run,
                               std::string_view config_id, std::string& failure,
                               std::string (*make)() = worst_file) {
    if (measure_in_child(START_DATA_LIMIT, make, run).done != 1) {
        failure = "the tag set was not written";
        return {};
    }
    std::string hash = hash_of_tag_set(change_tag_set_path());
    if (hash.empty() || !write_change_version(number, config_id, hash, make)) {
        failure = "the version was not written";
        return {};
    }
    return hash;
}

// Version `number` of the change's store as a damaged version: its
// meta.json of `config_id` and `hash`, a directory where its expanded file
// should be (CS 13.5), and `active`.
bool write_damaged_version(confstore::VersionNumber number,
                           std::string_view config_id,
                           const std::string& hash) {
    namespace fs = std::filesystem;
    const fs::path root = change_store();
    const fs::path version =
        root / "versions" / confstore::version_name(number);
    std::error_code error;
    fs::create_directories(
        version / confstore::expanded_file_path(driver_process()), error);
    confstore::Meta meta;
    meta.version = number;
    meta.author = {0, "root"};
    meta.config_id = std::string(config_id);
    meta.config_hash = hash;
    meta.expanded_format = "1";
    const Result<std::string> meta_text = confstore::write_meta(meta);
    if (error || !meta_text.ok()) {
        return false;
    }
    std::ofstream(version / "meta.json", std::ios::binary) << meta_text.value();
    const fs::path temporary = root / "active.tmp";
    fs::remove(temporary, error);
    fs::create_symlink(confstore::link_target(number), temporary, error);
    fs::rename(temporary, root / "active", error);
    return !error;
}

// The driver logged `message_id` `times` times within CHANGE_WAIT.
bool driver_logs_times(scada::test::ChildProcess& driver,
                       std::string_view message_id, std::size_t times) {
    return driver.wait_for_error(
        [message_id, times](std::string_view err) {
            std::size_t count = 0;
            for (std::size_t place = err.find(message_id);
                 place != std::string_view::npos;
                 place = err.find(message_id, place + 1)) {
                ++count;
            }
            return count >= times;
        },
        CHANGE_WAIT);
}

// scada-tagd stopped and started again on the change's tag set; empty
// `tagd` if it did not start.
void restart_change_tagd(std::optional<scada::test::tagd::RunningTagd>& tagd) {
    if (tagd.has_value()) {
        scada::test::tagd::stop(*tagd);
    }
    tagd.reset();
    std::optional<scada::test::tagd::RunningTagd> started =
        scada::test::tagd::ready_tagd(change_tag_set_path(), change_base_dir());
    if (started.has_value()) {
        tagd.emplace(std::move(*started));
    }
}

// Generation 3 into a damaged version, then its fixed version (the tree
// `make` gives again) loaded at the driver's poll of `active`; VmHWM after
// it.
std::string damaged_then_fixed(
    std::optional<scada::test::tagd::RunningTagd>& tagd,
    scada::test::ChildProcess& driver, ChangeFigures& figures,
    std::string (*make)()) {
    constexpr std::string_view ID_THREE =
        "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
    constexpr std::string_view ID_FOUR =
        "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
    if (measure_in_child(START_DATA_LIMIT, make, Run::DRIVER_TAGS_MOST).done !=
        1) {
        return "the third tag set was not written";
    }
    const std::string third = hash_of_tag_set(change_tag_set_path());
    if (third.empty() || !write_damaged_version(3, ID_THREE, third)) {
        return "the damaged version was not written";
    }
    restart_change_tagd(tagd);
    if (!tagd.has_value()) {
        return "scada-tagd did not start a third time";
    }
    if (!driver_logs(driver, R"(CASE="damaged_version")")) {
        return "the damaged version was not refused: " + driver.err();
    }
    if (!write_change_version(4, ID_FOUR, third, make)) {
        return "the fixed version was not written";
    }
    // The start, the change and the fixed version: three runs.
    if (!driver_logs_times(driver, R"(MESSAGE_ID="driver-running")", 3)) {
        return "the fixed version did not run: " + driver.err();
    }
    figures.fixed_hwm_kib = status_kib_of(driver.pid(), "VmHWM");
    return {};
}

// The driver's start on generation 1, scada-tagd started again on
// generation 2 and the change, then the change into a damaged version and
// its fixed version; the driver stopped. Measured from its /proc status
// and its records. Every generation is the tree `make` gives.
ChangeFigures measure_change(
    std::optional<scada::test::tagd::RunningTagd>& tagd,
    scada::test::ChildProcess& driver, std::string (*make)(),
    std::chrono::steady_clock::time_point launched) {
    ChangeFigures figures;
    // A step that failed leaves neither process running.
    const auto stop_all = [&](std::string failure) {
        (void)driver.send_signal(SIGTERM);
        (void)driver.wait_for_ending(CHANGE_WAIT);
        if (tagd.has_value()) {
            scada::test::tagd::stop(*tagd);
        }
        figures.failure = std::move(failure);
        return figures;
    };
    if (!driver_logs(driver, R"(MESSAGE_ID="driver-running")")) {
        return stop_all("no start: " + driver.err());
    }
    figures.start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - launched)
                           .count();
    figures.start_peak_kib = status_kib_of(driver.pid(), "VmPeak");
    std::string failure;
    if (prepare_generation(2, Run::DRIVER_TAGS_MORE, ID_TWO, failure, make)
            .empty()) {
        return stop_all(failure);
    }
    restart_change_tagd(tagd);
    if (!tagd.has_value()) {
        return stop_all("scada-tagd did not start again");
    }
    if (!driver_logs(driver, R"(MESSAGE_ID="driver-generation-changed")")) {
        return stop_all("no change: " + driver.err());
    }
    figures.peak_kib = status_kib_of(driver.pid(), "VmPeak");
    figures.hwm_kib = status_kib_of(driver.pid(), "VmHWM");
    figures.reused =
        driver.err().find("driver-config-reused") != std::string::npos;
    figures.took_ms =
        record_field(driver.err(), "driver-generation-changed", "DURATION_MS");
    return stop_all(damaged_then_fixed(tagd, driver, figures, make));
}

// Generation 1 prepared, scada-tagd and the driver started, the change
// measured, the base directory removed.
ChangeFigures run_change(std::string (*make)() = worst_file,
                         const std::vector<std::string>& extra = {}) {
    namespace fs = std::filesystem;
    ChangeFigures figures;
    if (prepare_generation(1, Run::DRIVER_TAGS, ID_ONE, figures.failure, make)
            .empty()) {
        return figures;
    }
    std::error_code error;
    fs::create_directories(change_base_dir(), error);
    constexpr mode_t BASE_DIR_MODE = 02750;
    if (error || ::chmod(change_base_dir().c_str(), BASE_DIR_MODE) != 0) {
        figures.failure = "no base directory";
        return figures;
    }
    std::optional<scada::test::tagd::RunningTagd> tagd =
        scada::test::tagd::ready_tagd(change_tag_set_path(), change_base_dir());
    if (!tagd.has_value()) {
        figures.failure = "scada-tagd did not start";
        return figures;
    }
    // The counting build (D-240): its large allocations are counted over
    // the start, the change, the damaged version and its fix.
    const auto launched = std::chrono::steady_clock::now();
    std::optional<scada::test::ChildProcess> driver =
        start_change_driver(extra, "SCADA_DRV_TEST_COUNTED_COMMAND");
    if (!driver.has_value()) {
        scada::test::tagd::stop(*tagd);
        figures.failure = "the driver did not start";
        return figures;
    }
    figures = measure_change(tagd, *driver, make, launched);
    figures.large_allocations = large_allocations_of(driver->err());
    fs::remove_all(change_base_dir(), error);
    return figures;
}

void report_change(const ChangeFigures& figures,
                   std::string_view tree = "the worst tree") {
    ::testing::Test::RecordProperty("change_ms",
                                    std::to_string(figures.took_ms));
    ::testing::Test::RecordProperty("start_vm_peak_kib",
                                    std::to_string(figures.start_peak_kib));
    ::testing::Test::RecordProperty("change_vm_peak_kib",
                                    std::to_string(figures.peak_kib));
    ::testing::Test::RecordProperty("change_vm_hwm_kib",
                                    std::to_string(figures.hwm_kib));
    ::testing::Test::RecordProperty("fixed_vm_hwm_kib",
                                    std::to_string(figures.fixed_hwm_kib));
    ::testing::Test::RecordProperty("large_allocations",
                                    std::to_string(figures.large_allocations));
    ::testing::Test::RecordProperty("start_ms",
                                    std::to_string(figures.start_ms));
    std::cout << "generation change of " << tree
              << ": RETIRING to "
                 "config_state 1 "
              << figures.took_ms << " ms, VmPeak after the start "
              << figures.start_peak_kib << " KiB, after the change "
              << figures.peak_kib << " KiB, VmHWM " << figures.hwm_kib
              << " KiB, VmHWM after a damaged version and its fix "
              << figures.fixed_hwm_kib << " KiB\n";
}

// --- Repeated generation changes (#325, D-261) ------------------------------
// The start's VmPeak is reached in its first compile, before the worker's log
// queue is made (kept for the process's life, D-213), so that a change's
// peak, its compile's with that queue mapped, is higher by the queue's ring.
// That is once only: these runs compare every later change with the first.

// The figures after each of several changes; `failure` says which step
// failed, empty when none did.
struct ChangesFigures {
    std::string failure;
    std::int64_t start_peak_kib = -1;
    // Per change, in order: VmPeak, VmHWM and the size of the heap (brk).
    std::vector<std::int64_t> peak_kib;
    std::vector<std::int64_t> hwm_kib;
    std::vector<std::int64_t> heap_kib;
    // Per change, when the run asks the heap probe (HeapProbe, #400, D-261;
    // #485, D-282): the bytes in use in the heap, the bytes the heap holds
    // from the system (`arena`), VmSize of the same moment, the number of
    // malloc arenas, and the probe's whole line; empty otherwise.
    std::vector<std::int64_t> in_use_bytes;
    std::vector<std::int64_t> arena_bytes;
    std::vector<std::int64_t> vm_size_kib;
    std::vector<std::int64_t> arenas;
    std::vector<std::string> probe_lines;
    std::int64_t large_allocations = -1;
    // The SIGUSR2 sent while the changes ran (`storm`, run_changes), and
    // every probe line the driver wrote, whether asked by a storm or not.
    std::size_t storm_signals = 0;
    std::vector<std::string> storm_lines;
    // How the driver ended after its SIGTERM; nothing if it did not.
    std::optional<scada::test::ChildEnding> ending;
};

// The size of the process's heap (its brk area) in KiB; 0 without one.
std::int64_t heap_kib_of(int pid) {
    std::ifstream maps("/proc/" + std::to_string(pid) + "/maps");
    std::string line;
    while (std::getline(maps, line)) {
        if (line.ends_with("[heap]")) {
            const std::size_t dash = line.find('-');
            const std::size_t space = line.find(' ');
            if (dash == std::string::npos || space == std::string::npos) {
                return -1;
            }
            constexpr int HEX = 16;
            const std::uint64_t first =
                std::stoull(line.substr(0, dash), nullptr, HEX);
            const std::uint64_t last = std::stoull(
                line.substr(dash + 1, space - dash - 1), nullptr, HEX);
            constexpr std::uint64_t KIB = 1024;
            return static_cast<std::int64_t>((last - first) / KIB);
        }
    }
    return 0;
}

// One answer of the heap probe (HeapProbe's line, after its prefix).
struct ProbeFigures {
    std::int64_t in_use = -1;
    std::int64_t arena = -1;
    std::int64_t vm_size_kib = -1;
    std::int64_t arenas = -1;
};

// The figure after `label` in the probe's line `figures`; -1 without one.
std::int64_t probe_figure(std::string_view figures, std::string_view label) {
    const std::size_t found = figures.find(label);
    if (found == std::string_view::npos) {
        return -1;
    }
    const std::string_view rest = figures.substr(found + label.size());
    std::int64_t value = -1;
    const std::from_chars_result read =
        std::from_chars(rest.data(), rest.data() + rest.size(), value);
    return read.ec == std::errc{} ? value : -1;
}

// The figures of a probe line `line` (with its prefix); nullopt unless
// each was given, the bytes in use, the arena and VmSize above 0.
std::optional<ProbeFigures> parse_probe_line(std::string_view line) {
    const std::string_view prefix = scada::driver::test::HEAP_PROBE_PREFIX;
    if (!line.starts_with(prefix)) {
        return std::nullopt;
    }
    const std::string_view figures = line.substr(prefix.size());
    ProbeFigures parsed;
    const std::from_chars_result read = std::from_chars(
        figures.data(), figures.data() + figures.size(), parsed.in_use);
    if (read.ec != std::errc{}) {
        return std::nullopt;
    }
    parsed.arena = probe_figure(figures, ", arena ");
    parsed.vm_size_kib = probe_figure(figures, ", VmSize ");
    parsed.arenas = probe_figure(figures, ", arenas ");
    if (parsed.in_use <= 0 || parsed.arena <= 0 || parsed.vm_size_kib <= 0 ||
        parsed.arenas < 0) {
        return std::nullopt;
    }
    return parsed;
}

// The `number`th answer of the driver's heap probe (HeapProbe) in its
// stderr, after asking for it with SIGUSR2: the line, and in `figures` its
// figures; a failure without an answer, or when the probe has no mallinfo2
// (the gate fails, never passes, without the figures).
std::string probe_heap(scada::test::ChildProcess& driver, std::size_t number,
                       ProbeFigures& figures, std::string& line) {
    const std::string_view prefix = scada::driver::test::HEAP_PROBE_PREFIX;
    if (!driver.send_signal(SIGUSR2)) {
        return "the heap probe could not be asked";
    }
    std::size_t place = std::string_view::npos;
    const bool answered = driver.wait_for_error(
        [&](std::string_view err) {
            std::size_t count = 0;
            for (std::size_t found = err.find(prefix);
                 found != std::string_view::npos;
                 found = err.find(prefix, found + 1)) {
                if (++count == number &&
                    err.find('\n', found) != std::string_view::npos) {
                    place = found;
                    return true;
                }
            }
            return false;
        },
        CHANGE_WAIT);
    if (!answered) {
        return "no answer " + std::to_string(number) + " of the heap probe";
    }
    const std::string err = driver.err();
    const std::size_t end = err.find('\n', place);
    line = err.substr(place, end - place);
    const std::optional<ProbeFigures> parsed = parse_probe_line(line);
    if (!parsed.has_value()) {
        return "the heap probe gave no figures: " + line;
    }
    figures = *parsed;
    return "";
}

// A `config_id` of its own for each version, so that no change reuses the
// configuration kept from the one before (D-213).
std::string config_id_of(std::size_t number) {
    constexpr std::size_t ID_DIGITS = 64;
    constexpr std::string_view DIGITS = "0123456789abcdef";
    // Not a braced list: that would be a string of two characters.
    std::string config_id(ID_DIGITS, DIGITS[number % DIGITS.size()]);
    return config_id;
}

// With `wanted`, sends SIGUSR2 to `pid` about every millisecond until stopped,
// counting in `sent` what was sent (run_changes' `storm`); without, no
// thread. A pace, not a wait: the signals keep coming while a change runs.
std::jthread signal_storm(bool wanted, int pid, std::size_t& sent) {
    if (!wanted) {
        return {};
    }
    return std::jthread([pid, &sent](const std::stop_token& stop) {
        constexpr auto PACE = std::chrono::milliseconds(1);
        while (!stop.stop_requested()) {
            if (::kill(pid, SIGUSR2) == 0) {
                ++sent;
            }
            std::this_thread::sleep_for(PACE);
        }
    });
}

// Every heap probe line in the driver's stderr `err`.
std::vector<std::string> probe_lines_of(const std::string& err) {
    const std::string_view prefix = scada::driver::test::HEAP_PROBE_PREFIX;
    std::vector<std::string> lines;
    for (std::size_t found = err.find(prefix); found != std::string::npos;
         found = err.find(prefix, found + 1)) {
        const std::size_t end = err.find('\n', found);
        lines.push_back(
            err.substr(found, end == std::string::npos ? end : end - found));
    }
    return lines;
}

// Asks the probe for change `change`'s answer and keeps its figures in
// `figures`; the failure, empty when there is none.
std::string record_probe(scada::test::ChildProcess& driver, std::size_t change,
                         ChangesFigures& figures) {
    ProbeFigures probed;
    std::string line;
    std::string unanswered = probe_heap(driver, change, probed, line);
    if (!unanswered.empty()) {
        return unanswered;
    }
    figures.in_use_bytes.push_back(probed.in_use);
    figures.arena_bytes.push_back(probed.arena);
    figures.vm_size_kib.push_back(probed.vm_size_kib);
    figures.arenas.push_back(probed.arenas);
    figures.probe_lines.push_back(std::move(line));
    return "";
}

// The driver's start on generation 1 of the tree `make` gives, then
// `changes` generation changes, the tag set alternating between the first
// and the second (A, B, A, ...); the figures after each change. The driver
// runs with `environment` (NAME=value) added to its own.
// `probe`: ask the driver's heap probe after each change (HeapProbe; the
// counted drivers have one, and SIGUSR2 would end another driver).
// `storm`, without `probe`: send SIGUSR2 about every millisecond while each
// change runs, from its preparation until the driver logs it, and keep
// every probe line the driver wrote (#485: the probe never answers from a
// signal handler, and answering does not disturb a change).
ChangesFigures run_changes(std::string (*make)(), std::size_t changes,
                           const std::vector<std::string>& environment = {},
                           bool probe = false, bool storm = false) {
    namespace fs = std::filesystem;
    ChangesFigures figures;
    // A store of its own: an earlier test's damaged version 3 (a directory
    // where the expanded file goes) would refuse this run's version 3.
    std::error_code error;
    fs::remove_all(change_store(), error);
    if (prepare_generation(1, Run::DRIVER_TAGS, config_id_of(1),
                           figures.failure, make)
            .empty()) {
        return figures;
    }
    fs::create_directories(change_base_dir(), error);
    constexpr mode_t BASE_DIR_MODE = 02750;
    if (error || ::chmod(change_base_dir().c_str(), BASE_DIR_MODE) != 0) {
        figures.failure = "no base directory";
        return figures;
    }
    std::optional<scada::test::tagd::RunningTagd> tagd =
        scada::test::tagd::ready_tagd(change_tag_set_path(), change_base_dir());
    if (!tagd.has_value()) {
        figures.failure = "scada-tagd did not start";
        return figures;
    }
    std::optional<scada::test::ChildProcess> driver =
        start_change_driver({}, "SCADA_DRV_TEST_COUNTED_COMMAND", environment);
    if (!driver.has_value()) {
        scada::test::tagd::stop(*tagd);
        figures.failure = "the driver did not start";
        return figures;
    }
    const auto failed = [&](std::string failure) {
        figures.failure = std::move(failure);
    };
    if (!driver_logs(*driver, R"(MESSAGE_ID="driver-running")")) {
        failed("no start: " + driver->err());
    } else {
        figures.start_peak_kib = status_kib_of(driver->pid(), "VmPeak");
    }
    for (std::size_t change = 1; figures.failure.empty() && change <= changes;
         ++change) {
        const confstore::VersionNumber number = change + 1;
        const Run run =
            change % 2 == 1 ? Run::DRIVER_TAGS_MORE : Run::DRIVER_TAGS;
        std::jthread storming =
            signal_storm(storm, driver->pid(), figures.storm_signals);
        std::string failure;
        if (prepare_generation(number, run, config_id_of(number), failure, make)
                .empty()) {
            failed(failure);
            break;
        }
        restart_change_tagd(tagd);
        if (!tagd.has_value()) {
            failed("scada-tagd did not start again");
            break;
        }
        const bool changed = driver_logs_times(
            *driver, R"(MESSAGE_ID="driver-generation-changed")", change);
        // Stops and joins the storm, if there is one.
        storming = std::jthread();
        if (!changed) {
            failed("no change " + std::to_string(change) + ": " +
                   driver->err());
            break;
        }
        figures.peak_kib.push_back(status_kib_of(driver->pid(), "VmPeak"));
        figures.hwm_kib.push_back(status_kib_of(driver->pid(), "VmHWM"));
        figures.heap_kib.push_back(heap_kib_of(driver->pid()));
        if (probe) {
            std::string unanswered = record_probe(*driver, change, figures);
            if (!unanswered.empty()) {
                failed(std::move(unanswered));
                break;
            }
        }
    }
    (void)driver->send_signal(SIGTERM);
    figures.ending = driver->wait_for_ending(CHANGE_WAIT);
    if (tagd.has_value()) {
        scada::test::tagd::stop(*tagd);
    }
    figures.large_allocations = large_allocations_of(driver->err());
    figures.storm_lines = probe_lines_of(driver->err());
    fs::remove_all(change_base_dir(), error);
    // Versions past the fourth would outlive this run and be the active
    // one's neighbours in a later test's store: none is left.
    fs::remove_all(change_store(), error);
    return figures;
}

// The retained memory of change `change` in bytes, from its heap probe
// answer: VmSize - arena + the heap's bytes in use (#485, D-282;
// settled_after).
std::int64_t retained_bytes(const ChangesFigures& figures, std::size_t change) {
    constexpr std::int64_t KIB = 1024;
    return (figures.vm_size_kib[change] * KIB) - figures.arena_bytes[change] +
           figures.in_use_bytes[change];
}

void report_changes(const ChangesFigures& figures, std::string_view tree) {
    std::cout << "generation changes of " << tree << ": VmPeak after the start "
              << figures.start_peak_kib << " KiB\n";
    for (std::size_t index = 0; index < figures.peak_kib.size(); ++index) {
        const std::string number = std::to_string(index + 1);
        ::testing::Test::RecordProperty(
            "change_" + number + "_vm_peak_kib",
            std::to_string(figures.peak_kib[index]));
        ::testing::Test::RecordProperty("change_" + number + "_vm_hwm_kib",
                                        std::to_string(figures.hwm_kib[index]));
        ::testing::Test::RecordProperty(
            "change_" + number + "_heap_kib",
            std::to_string(figures.heap_kib[index]));
        std::cout << "  change " << number << ": VmPeak "
                  << figures.peak_kib[index] << " KiB, VmHWM "
                  << figures.hwm_kib[index] << " KiB, heap "
                  << figures.heap_kib[index] << " KiB\n";
        if (index < figures.in_use_bytes.size()) {
            ::testing::Test::RecordProperty(
                "change_" + number + "_heap_in_use_bytes",
                std::to_string(figures.in_use_bytes[index]));
            std::cout << "    " << figures.probe_lines[index] << "\n";
        }
        if (index < figures.vm_size_kib.size()) {
            const std::int64_t retained = retained_bytes(figures, index);
            ::testing::Test::RecordProperty(
                "change_" + number + "_retained_bytes",
                std::to_string(retained));
            std::cout << "    retained " << retained << " B\n";
        }
    }
}

TEST(GenerationChangeMemory, TheWorstTreeToTheWorstTreeAddsNoMemory) {
    const ChangeFigures figures = run_change();
    ASSERT_EQ(figures.failure, "");
    report_change(figures);
    EXPECT_FALSE(figures.reused);
    EXPECT_GT(figures.took_ms, 0);
    EXPECT_LE(figures.took_ms, CHANGE_LIMIT_MS);
    EXPECT_GT(figures.start_peak_kib, 0);
    EXPECT_LE(figures.peak_kib, figures.start_peak_kib);
    EXPECT_GT(figures.hwm_kib, 0);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
    // The damaged version released the configuration left: the fixed
    // version's compile does not raise the resident peak by more than a
    // tenth of the configuration it guards against (the lead's ruling on
    // PR 265, option a): +5.0 MiB measured, +360.8 MiB with the release
    // removed.
    EXPECT_GT(figures.fixed_hwm_kib, 0);
    EXPECT_LE(figures.fixed_hwm_kib, figures.hwm_kib + FIXED_HWM_MARGIN_KIB);
    // No large container went back to the heap (D-240).
    EXPECT_EQ(figures.large_allocations, 0);
}

// The same change on one channel of the converting tree (DI 2.2, 5.5): its
// text buffer and chain text room are large containers too, mapped, never
// heap blocks of LARGE_BLOCK_BYTES or more (D-240; the systems review of
// PR 322). One channel: a generation change of a tree of several channels
// aborts the driver today (#324), the case that issue's fix tests.
TEST(GenerationChangeMemory, TheConvertingTreeToTheConvertingTreeAddsNoMemory) {
    const ChangeFigures figures = run_change(converting_one_channel_file);
    ASSERT_EQ(figures.failure, "");
    report_change(figures, "the converting tree");
    EXPECT_FALSE(figures.reused);
    EXPECT_GT(figures.hwm_kib, 0);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
    // No large container went back to the heap (D-240).
    EXPECT_EQ(figures.large_allocations, 0);
}

// The bytes in use (HeapProbe), for scada-drv-test's one-arena gate (#400,
// D-261, the owner's rulings of 2026-12-13): the brk mapping's size (and
// with it VmPeak) may move within the 128 KiB that the drop-in's
// MALLOC_TOP_PAD_ and MALLOC_TRIM_THRESHOLD_ leave untrimmed with nothing
// more in use, and the heap up to its last block in use ("held") stays
// flat when a leak lands in a hole below the top; the bytes in use see
// every leak, and without one move by a few KiB.
// Every change after `baseline` holds at most `growth_bytes` more than it.
struct InUseRule {
    std::size_t baseline = 0;  // index: 1 is change 2
    std::int64_t growth_bytes = 0;
};

// Each change has its three figures, each read (above 0).
::testing::AssertionResult every_sample_read(const ChangesFigures& figures) {
    if (figures.hwm_kib.size() != figures.peak_kib.size() ||
        figures.heap_kib.size() != figures.peak_kib.size()) {
        return ::testing::AssertionFailure()
               << "figures of " << figures.peak_kib.size() << ", "
               << figures.hwm_kib.size() << " and " << figures.heap_kib.size()
               << " changes";
    }
    if (!figures.in_use_bytes.empty() &&
        figures.in_use_bytes.size() != figures.peak_kib.size()) {
        return ::testing::AssertionFailure()
               << "heap probe answers for " << figures.in_use_bytes.size()
               << " of " << figures.peak_kib.size() << " changes";
    }
    for (std::size_t change = 0; change < figures.peak_kib.size(); ++change) {
        if (figures.peak_kib[change] <= 0 || figures.hwm_kib[change] <= 0 ||
            figures.heap_kib[change] <= 0 ||
            (!figures.in_use_bytes.empty() &&
             figures.in_use_bytes[change] <= 0)) {
            return ::testing::AssertionFailure()
                   << "change " << change + 1 << " not read: VmPeak "
                   << figures.peak_kib[change] << ", VmHWM "
                   << figures.hwm_kib[change] << ", heap "
                   << figures.heap_kib[change];
        }
    }
    return ::testing::AssertionSuccess();
}

// Every change after the first against the first: VmPeak and the heap see
// a leak that maps memory or moves the brk; VmHWM sees one inside a
// thread's malloc arena, whose address space is reserved up front (the
// systems review of PR 335). VmHWM's tolerance is four times the drift
// measured over four changes without a leak (224 KiB). D-261.
// `growth_kib`: how far VmPeak and the heap may rise in all after the first
// change; 0, as every gate but the one-arena gate has it, holds them exactly
// (the heap equal). The one-arena gate takes 128 KiB (D-268, D-261).
// `in_use`: the bytes in use instead of the brk mapping's size
// (InUseRule); then `growth_kib` bounds VmPeak only.
// Change `change`'s bytes in use within `rule` (InUseRule).
bool in_use_within(const ChangesFigures& figures, std::size_t change,
                   const InUseRule& rule) {
    return change <= rule.baseline ||
           figures.in_use_bytes[change] <=
               figures.in_use_bytes[rule.baseline] + rule.growth_bytes;
}

// Change `change`'s brk mapping against the first: equal, or at most
// `growth_kib` above it.
bool mapping_within(const ChangesFigures& figures, std::size_t change,
                    std::int64_t growth_kib) {
    if (growth_kib == 0) {
        return figures.heap_kib[change] == figures.heap_kib[0];
    }
    return figures.heap_kib[change] <= figures.heap_kib[0] + growth_kib;
}

::testing::AssertionResult later_changes_add_nothing(
    const ChangesFigures& figures, std::int64_t growth_kib = 0,
    const InUseRule* in_use = nullptr) {
    constexpr std::int64_t HWM_DRIFT_KIB = 1024;
    // Every sample read: one that failed (-1, or a heap of 0) would pass the
    // checks below (the C++ review of PR 362).
    if (const ::testing::AssertionResult read = every_sample_read(figures);
        !read) {
        return read;
    }
    if (in_use != nullptr &&
        (figures.in_use_bytes.size() != figures.peak_kib.size() ||
         in_use->baseline >= figures.in_use_bytes.size())) {
        return ::testing::AssertionFailure()
               << "the bytes in use of " << figures.in_use_bytes.size()
               << " of " << figures.peak_kib.size()
               << " changes, baseline change " << in_use->baseline + 1;
    }
    ::testing::AssertionResult result = ::testing::AssertionSuccess();
    bool failed = false;
    for (std::size_t change = 1; change < figures.peak_kib.size(); ++change) {
        const bool peak =
            figures.peak_kib[change] <= figures.peak_kib[0] + growth_kib;
        const bool hwm =
            figures.hwm_kib[change] <= figures.hwm_kib[0] + HWM_DRIFT_KIB;
        const bool heap = in_use != nullptr
                              ? in_use_within(figures, change, *in_use)
                              : mapping_within(figures, change, growth_kib);
        if (!peak || !hwm || !heap) {
            if (!failed) {
                result = ::testing::AssertionFailure();
                failed = true;
            }
            result << "change " << change + 1 << ": VmPeak "
                   << figures.peak_kib[change] << " KiB (change 1 "
                   << figures.peak_kib[0] << " + " << growth_kib << "), VmHWM "
                   << figures.hwm_kib[change] << " KiB (change 1 "
                   << figures.hwm_kib[0] << " + " << HWM_DRIFT_KIB << "), ";
            if (in_use != nullptr) {
                result << "heap in use " << figures.in_use_bytes[change]
                       << " B (change " << in_use->baseline + 1 << " "
                       << figures.in_use_bytes[in_use->baseline] << " + "
                       << in_use->growth_bytes << "; brk mapping "
                       << figures.heap_kib[change] << " KiB)\n";
            } else {
                result << "heap " << figures.heap_kib[change]
                       << " KiB (change 1 " << figures.heap_kib[0] << " + "
                       << growth_kib << ")\n";
            }
        }
    }
    return result;
}

// #365, #485 (D-282): with one arena the free lists settle over the first
// changes (the converting tree's last step at change 15 in every trace), so
// a gate under the deployed environment holds the later changes to the
// earlier ones instead of to the first.
//
// The catch of a leak is the retained memory R = VmSize - arena + the
// heap's bytes in use, from the heap probe at one moment after each change:
// every mapping at its size and every heap block in use, without the
// heap's free top, trim slack and holes, which move with where blocks
// happen to land (#485). Its highest over changes `settle` + 1 to the last
// is at most its highest over changes 1 to `settle` plus
// `retained_allowance_kib`. VmPeak, which the gate held before #485, is
// the compile's peak plus the heap's height at that instant: it is printed,
// not held.
//
// A fragmentation ratchet keeps R flat and lifts the heap: the arena's
// highest over the later changes is at most its highest over the earlier
// ones plus `arena_ceiling_kib`, the drop-in's own slack (MALLOC_TOP_PAD_
// 64 KiB and MALLOC_TRIM_THRESHOLD_ 128 KiB). The heap's floor: its lowest
// over the later changes at most its highest over the earlier ones,
// exactly (the pinned trim moves the break by up to 56 KiB on
// scada-drv-test). VmHWM within 1 MiB of change 1. Every probe answer must
// report exactly one malloc arena, as the drop-in sets: with more, the
// figures would not be the one heap's, and the gate fails rather than
// measures.
struct SettleRule {
    std::int64_t retained_allowance_kib = 0;
    std::int64_t arena_ceiling_kib = 0;
};

::testing::AssertionResult settled_after(const ChangesFigures& figures,
                                         std::size_t settle,
                                         const SettleRule& rule) {
    constexpr std::int64_t HWM_DRIFT_KIB = 1024;
    constexpr std::int64_t KIB = 1024;
    if (const ::testing::AssertionResult read = every_sample_read(figures);
        !read) {
        return read;
    }
    const std::size_t count = figures.peak_kib.size();
    if (settle == 0 || settle >= count) {
        return ::testing::AssertionFailure()
               << "settle " << settle << " of " << count << " changes";
    }
    if (figures.in_use_bytes.size() != count ||
        figures.arena_bytes.size() != count ||
        figures.vm_size_kib.size() != count || figures.arenas.size() != count) {
        return ::testing::AssertionFailure()
               << "heap probe answers for " << figures.in_use_bytes.size()
               << " of " << count << " changes";
    }
    for (std::size_t change = 0; change < count; ++change) {
        if (figures.arenas[change] != 1) {
            return ::testing::AssertionFailure()
                   << "change " << change + 1 << ": " << figures.arenas[change]
                   << " malloc arenas, not the drop-in's one ("
                   << figures.probe_lines[change] << ")";
        }
    }
    const auto highest = [](const std::vector<std::int64_t>& values,
                            std::size_t first, std::size_t end) {
        return *std::max_element(
            values.begin() + static_cast<std::ptrdiff_t>(first),
            values.begin() + static_cast<std::ptrdiff_t>(end));
    };
    std::vector<std::int64_t> retained(count);
    for (std::size_t change = 0; change < count; ++change) {
        retained[change] = retained_bytes(figures, change);
    }
    const std::int64_t retained_before = highest(retained, 0, settle);
    const std::int64_t retained_after = highest(retained, settle, count);
    const std::int64_t arena_before = highest(figures.arena_bytes, 0, settle);
    const std::int64_t arena_after =
        highest(figures.arena_bytes, settle, count);
    const std::int64_t heap_before = highest(figures.heap_kib, 0, settle);
    const std::int64_t heap_floor_after = *std::min_element(
        figures.heap_kib.begin() + static_cast<std::ptrdiff_t>(settle),
        figures.heap_kib.end());
    const std::int64_t hwm_most = highest(figures.hwm_kib, 0, count);
    if (retained_after >
            retained_before + (rule.retained_allowance_kib * KIB) ||
        arena_after > arena_before + (rule.arena_ceiling_kib * KIB) ||
        heap_floor_after > heap_before ||
        hwm_most > figures.hwm_kib[0] + HWM_DRIFT_KIB) {
        return ::testing::AssertionFailure()
               << "changes " << settle + 1 << " to " << count
               << ": retained up to " << retained_after << " B (changes 1 to "
               << settle << " " << retained_before << " + "
               << rule.retained_allowance_kib << " KiB), arena up to "
               << arena_after << " B (" << arena_before << " + "
               << rule.arena_ceiling_kib << " KiB), heap at least "
               << heap_floor_after << " KiB (changes 1 to " << settle
               << " up to " << heap_before << "); VmHWM up to " << hwm_most
               << " KiB (change 1 " << figures.hwm_kib[0] << " + "
               << HWM_DRIFT_KIB << "); VmPeak, not held, up to "
               << highest(figures.peak_kib, settle, count)
               << " KiB (changes 1 to " << settle << " "
               << highest(figures.peak_kib, 0, settle) << ")";
    }
    return ::testing::AssertionSuccess();
}

// #325 (D-261): five changes of one channel of the converting tree, the
// tag set alternating. The start's peak is its compile's, reached before the
// worker's log queue is made (kept for the process's life, D-213), so the
// first change's VmPeak is above the start's by that queue's ring and a
// one-time growth of the heap. This tree's test above therefore holds no
// VmPeak against the start; this one holds every later change against the
// first in VmPeak, VmHWM and the heap, which a leak at each change would
// fail.
TEST(GenerationChangeMemory,
     FiveChangesOfTheConvertingTreeAddNothingAfterTheFirst) {
    constexpr std::size_t CHANGES = 5;
    const ChangesFigures figures =
        run_changes(converting_one_channel_file, CHANGES);
    ASSERT_EQ(figures.failure, "");
    report_changes(figures, "the converting tree");
    ASSERT_EQ(figures.peak_kib.size(), CHANGES);
    EXPECT_GT(figures.peak_kib[0], 0);
    EXPECT_GT(figures.hwm_kib[0], 0);
    EXPECT_TRUE(later_changes_add_nothing(figures));
    // No large container went back to the heap (D-240).
    EXPECT_EQ(figures.large_allocations, 0);
}

// #365, #485 (D-282): the converting tree as the drivers are deployed, one
// arena and the heap's growth pinned (their drop-in): 30 changes, the last
// 10 held to the first 20 (settled_after): the retained memory within the
// owner's 16 KiB, the arena within the drop-in's 192 KiB. The five-changes
// gate above keeps the default arenas, under which nothing settles to wait
// for; it holds VmPeak exactly, change to change.
TEST(GenerationChangeMemory,
     ThirtyChangesOfTheConvertingTreeUnderTheDeployedEnvironmentSettle) {
    constexpr std::size_t CHANGES = 30;
    constexpr std::size_t SETTLE = 20;
    // The owner's 16 KiB (#365), held on the retained memory since #485.
    constexpr SettleRule RULE{.retained_allowance_kib = 16,
                              .arena_ceiling_kib = 192};
    const DriverEnvironment environment = deployed_driver_environment();
    ASSERT_EQ(environment.error, "");
    const ChangesFigures figures =
        run_changes(converting_one_channel_file, CHANGES,
                    environment.assignments, /*probe=*/true);
    ASSERT_EQ(figures.failure, "");
    report_changes(figures, "the converting tree, deployed");
    ASSERT_EQ(figures.peak_kib.size(), CHANGES);
    EXPECT_TRUE(settled_after(figures, SETTLE, RULE));
    // No large container went back to the heap (D-240).
    EXPECT_EQ(figures.large_allocations, 0);
}

// The storm's answers (TheHeapProbeAnswersEverySignalDuringAChange): at
// least one, at most one a signal, each whole with one arena.
::testing::AssertionResult storm_answers_whole(const ChangesFigures& figures) {
    if (figures.storm_lines.empty() ||
        figures.storm_lines.size() > figures.storm_signals) {
        return ::testing::AssertionFailure()
               << figures.storm_lines.size() << " answers to "
               << figures.storm_signals << " signals";
    }
    for (const std::string& line : figures.storm_lines) {
        const std::optional<ProbeFigures> parsed = parse_probe_line(line);
        if (!parsed.has_value() || parsed->arenas != 1) {
            return ::testing::AssertionFailure() << "answer: " << line;
        }
    }
    return ::testing::AssertionSuccess();
}

// #485 (D-282): the heap probe of the settle gates reads the allocator on
// its own thread, which takes SIGUSR2 with sigwait, never in a signal
// handler. A change of the converting tree under the deployed environment
// with SIGUSR2 about every millisecond while it runs: the change is made,
// the driver ends cleanly on SIGTERM, and every answer is whole, with its
// figures and the drop-in's one arena. Signals sent while one is pending
// are merged, so there are at most as many answers as signals. One change:
// thousands of answers slow it, and two took 52 to 55 s in the serial perf
// run, near scada-drv-modbus's 120 s limit (D-270).
TEST(GenerationChangeMemory, TheHeapProbeAnswersEverySignalDuringAChange) {
    constexpr std::size_t CHANGES = 1;
    const DriverEnvironment environment = deployed_driver_environment();
    ASSERT_EQ(environment.error, "");
    const ChangesFigures figures =
        run_changes(converting_one_channel_file, CHANGES,
                    environment.assignments, /*probe=*/false, /*storm=*/true);
    ASSERT_EQ(figures.failure, "");
    EXPECT_EQ(figures.peak_kib.size(), CHANGES);
    // Ended by itself with 0 on SIGTERM; nothing, or a signal, fails.
    const scada::test::ChildEnding ending = figures.ending.value_or(
        scada::test::ChildEnding{.by_signal = true, .number = -1});
    EXPECT_FALSE(ending.by_signal) << ending.number;
    EXPECT_EQ(ending.number, 0);
    std::cout << "SIGUSR2 sent: " << figures.storm_signals
              << ", probe answers: " << figures.storm_lines.size() << "\n";
    EXPECT_GT(figures.storm_signals, CHANGES);
    EXPECT_TRUE(storm_answers_whole(figures));
}

// #365, #485 (D-282): the worst tree likewise, 20 changes with the last 7
// held to the first 13 (its last growth at change 9 unloaded), by the same
// rule (settled_after). Measured under load (four busy loops on four
// processors, x86-64, three runs a driver): the retained memory's highest
// over changes 14 to 20 was -0.19 to +2.27 KiB from its highest over
// changes 1 to 13, and it moved by up to 11.9 KiB from change to change on
// scada-drv-modbus (0.75 KiB on scada-drv-test); the arena within 4 KiB.
// So the converting tree's 16 KiB, above that spread: a leak of more than
// about 2.3 KiB a change over the 7 later changes fails, mapped blocks
// included, which this gate saw before #485 only in VmHWM, at 1 MiB. Its
// own CTest tests in perf share 1, one per driver, as a change of this
// tree takes about 9.5 s.
TEST(GenerationChangeMemory,
     TwentyChangesOfTheWorstTreeUnderTheDeployedEnvironmentSettle) {
    constexpr std::size_t CHANGES = 20;
    constexpr std::size_t SETTLE = 13;
    const DriverEnvironment environment = deployed_driver_environment();
    ASSERT_EQ(environment.error, "");
    constexpr SettleRule RULE{.retained_allowance_kib = 16,
                              .arena_ceiling_kib = 192};
    const ChangesFigures figures = run_changes(
        worst_file, CHANGES, environment.assignments, /*probe=*/true);
    ASSERT_EQ(figures.failure, "");
    report_changes(figures, "the worst tree, deployed");
    ASSERT_EQ(figures.peak_kib.size(), CHANGES);
    EXPECT_TRUE(settled_after(figures, SETTLE, RULE));
    // No large container went back to the heap (D-240).
    EXPECT_EQ(figures.large_allocations, 0);
}

// The same change with one small heap block kept alive from each attach
// (#294, D-240): a long-lived small block where the attach falls, as the
// layouts that failed PR 286 and PR 288 had. The large containers are
// mapped, so no small block can stop the fixed version from reusing the
// damaged one's room: the margin holds whatever the attach leaves.
TEST(GenerationChangeMemory,
     AWorstTreeChangeWithASmallBlockPinnedAtAttachAddsNoMemory) {
    const ChangeFigures figures =
        run_change(worst_file, {"--pin-small-block-at-attach"});
    ASSERT_EQ(figures.failure, "");
    report_change(figures, "the worst tree, a block pinned at attach");
    EXPECT_LE(figures.peak_kib, figures.start_peak_kib);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
    EXPECT_GT(figures.fixed_hwm_kib, 0);
    EXPECT_LE(figures.fixed_hwm_kib, figures.hwm_kib + FIXED_HWM_MARGIN_KIB);
    // The guard's count is the two other tests' to check; this one is the
    // placement.
}

// The same change on the worst tree with STRING points (#293, D-237): the
// real driver's tag writer reserves a pending STRING write for each of
// them and for each sample of the largest delivery; within the start's
// budget, and adding no memory at the change.
TEST(GenerationChangeMemory, TheStringsTreeToTheStringsTreeAddsNoMemory) {
    const ChangeFigures figures = run_change(strings_file);
    ASSERT_EQ(figures.failure, "");
    report_change(figures, "the strings tree");
    EXPECT_FALSE(figures.reused);
    EXPECT_GT(figures.start_peak_kib, 0);
    EXPECT_LE(figures.peak_kib, figures.start_peak_kib);
    EXPECT_GT(figures.hwm_kib, 0);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
    EXPECT_GT(figures.fixed_hwm_kib, 0);
    EXPECT_LE(figures.fixed_hwm_kib, figures.hwm_kib + FIXED_HWM_MARGIN_KIB);
    // No large container went back to the heap (D-240).
    EXPECT_EQ(figures.large_allocations, 0);
}

// The same change on the all-STRING tree in channels of one device each:
// more than one channel, so the reattach starts a worker per channel on
// threads that differ from the detached ones, and each worker's log queue,
// kept across the change, passes to its new thread (#324, D-260). Without
// the hand-over the driver ended at the first push of the second worker.
TEST(GenerationChangeMemory, TheStringChannelsTreeToItselfAddsNoMemory) {
    const ChangeFigures figures = run_change(string_channels_file);
    ASSERT_EQ(figures.failure, "");
    report_change(figures, "the string channels tree");
    EXPECT_FALSE(figures.reused);
    EXPECT_GT(figures.start_peak_kib, 0);
    EXPECT_LE(figures.peak_kib, figures.start_peak_kib);
    EXPECT_GT(figures.hwm_kib, 0);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
    EXPECT_GT(figures.fixed_hwm_kib, 0);
    EXPECT_LE(figures.fixed_hwm_kib, figures.hwm_kib + FIXED_HWM_MARGIN_KIB);
    EXPECT_EQ(figures.large_allocations, 0);
}

// The drop-in the one-arena gate runs with is read whole, or refused with
// its path (the C++ review of PR 362).
TEST(DeployedDriverEnvironment, TheInstalledDropInGivesItsFourAssignments) {
    const DriverEnvironment environment = deployed_driver_environment();
    EXPECT_EQ(environment.error, "");
    EXPECT_EQ(
        environment.assignments,
        (std::vector<std::string>{"MALLOC_ARENA_MAX=1", "MALLOC_TOP_PAD_=65536",
                                  "MALLOC_MMAP_THRESHOLD_=65536",
                                  "MALLOC_TRIM_THRESHOLD_=131072"}));
}

TEST(DeployedDriverEnvironment, ADropInWithoutAnAssignmentIsAnError) {
    for (const std::string_view text :
         {std::string_view{},
          std::string_view{"# only a comment\n[Service]\n"}}) {
        const DriverEnvironment environment =
            parse_driver_environment(text, "x.conf");
        EXPECT_TRUE(environment.assignments.empty());
        EXPECT_EQ(environment.error, "x.conf: no Environment= assignment");
    }
}

TEST(DeployedDriverEnvironment, AnUnreadableDropInIsAnError) {
    const std::string missing = SCADA_DRIVER_ENVIRONMENT_DROPIN ".missing";
    const DriverEnvironment environment = read_driver_environment(missing);
    EXPECT_TRUE(environment.assignments.empty());
    EXPECT_EQ(environment.error, missing + ": cannot be read");
}

TEST(DeployedDriverEnvironment, QuotesSpacesAndSeveralAssignmentsAreRefused) {
    for (const std::string_view line :
         {"Environment=\"MALLOC_ARENA_MAX=1\"", "Environment=A='1'",
          "Environment=MALLOC_ARENA_MAX=1 MALLOC_TOP_PAD_=0",
          "Environment=A=1\tB=2", "Environment=A=\\1", "Environment=a=1",
          "Environment==1", "Environment=NOVALUE"}) {
        const std::string text =
            "[Service]\nEnvironment=OK=1\n" + std::string(line) + "\n";
        const DriverEnvironment environment =
            parse_driver_environment(text, "x.conf");
        EXPECT_TRUE(environment.assignments.empty()) << line;
        EXPECT_TRUE(environment.error.starts_with("x.conf:3: "))
            << line << ": " << environment.error;
    }
}

// #329 (D-263): the setting the drivers are deployed with, one malloc arena
// and the heap's growth pinned (D-268), read from their drop-in
// (deploy/systemd/scada-drv-.service.d/environment.conf), held change to
// change as D-261 holds the converting tree: five changes of the tree of
// five STRING channels, whose workers run on threads of their own, every
// later change against the first in VmPeak, VmHWM and the heap. Not
// against the start: with one arena the heap grows by 60 to 112 KiB at the
// first change on the worst and strings trees (D-263).
// Against scada-drv-modbus (D-268, the owner's ruling of 2026-12-09 on
// #105): 15 changes, and VmPeak and the heap may rise at most 128 KiB in
// all after the first. With one arena and the C library's default top pad
// its larger heap (the Modbus compiled data) sometimes took one step of
// 128 KiB or more at a random later change; with the pinned pad a step is
// at most 64 KiB and a block under 64 KiB. A leak of about 9 KiB or more
// at each change passes the allowance, and VmHWM keeps its 1 MiB.
// Against scada-drv-test (#400, D-261, the owner's rulings of 2026-12-13):
// nine changes, and the heap is what it holds (HeapProbe), not its
// mapping's size, which is printed and may float in the 128 KiB trim band:
// changes 3 to 9 at most 32 KiB above change 2 (without a leak the bytes in
// use move by a few KiB; the heap held, printed, stays flat when a leak
// lands in a hole below the top). That fails a step of 68 KiB and a leak
// of about 5 KiB or more at each change; a smaller leak is below the gate's
// resolution. VmPeak follows the brk top and may rise within the trim band,
// as for scada-drv-modbus. The name keeps "Five" for the history that names
// the gate.
TEST(GenerationChangeMemory,
     FiveChangesOfTheStringChannelsTreeWithOneArenaAddNothingAfterTheFirst) {
    const bool modbus = driver_process() == "drv-modbus";
    constexpr std::size_t DRV_TEST_CHANGES = 9;
    constexpr InUseRule DRV_TEST_IN_USE{
        .baseline = 1, .growth_bytes = std::int64_t{32} * 1024};
    constexpr std::size_t MODBUS_CHANGES = 15;
    // The trim band (MALLOC_TRIM_THRESHOLD_): VmPeak for both, and the
    // heap mapping for scada-drv-modbus.
    constexpr std::int64_t TRIM_BAND_KIB = 128;
    const std::size_t changes = modbus ? MODBUS_CHANGES : DRV_TEST_CHANGES;
    const DriverEnvironment environment = deployed_driver_environment();
    ASSERT_EQ(environment.error, "");
    const ChangesFigures figures = run_changes(
        string_channels_file, changes, environment.assignments, !modbus);
    ASSERT_EQ(figures.failure, "");
    report_changes(figures, "the string channels tree, one arena");
    ASSERT_EQ(figures.peak_kib.size(), changes);
    if (!modbus && figures.in_use_bytes.size() == changes) {
        const std::int64_t baseline =
            figures.in_use_bytes[DRV_TEST_IN_USE.baseline];
        const std::int64_t highest = *std::max_element(
            figures.in_use_bytes.begin() +
                static_cast<std::ptrdiff_t>(DRV_TEST_IN_USE.baseline),
            figures.in_use_bytes.end());
        ::testing::Test::RecordProperty("heap_in_use_drift_bytes",
                                        std::to_string(highest - baseline));
        std::cout << "  heap in use after change 2: at most "
                  << highest - baseline << " B above it\n";
    }
    // Every sample read, then the bounds (later_changes_add_nothing).
    EXPECT_TRUE(later_changes_add_nothing(figures, TRIM_BAND_KIB,
                                          modbus ? nullptr : &DRV_TEST_IN_USE));
    // No large container went back to the heap (D-240).
    EXPECT_EQ(figures.large_allocations, 0);
}

// --- The reload's memory (the owner's (a); D-223) ---------------------------
// A live reload holds the running configuration and the new one at once;
// past a bound on the two expanded files together it goes through the
// detach and reattach instead. These runs measure the live reload's
// resident peak against the files' sizes, so that the bound is set from
// figures, and check that the worst tree, past the bound, stays within the
// start's budget of 660 MiB through the detach.

// The worst tree's shape with EIGHTHS eighths of its points, their names
// padded alike: a file of about EIGHTHS eighths of 64 MiB. DISABLED: its
// channel disabled.
template <std::size_t EIGHTHS, bool DISABLED = false>
std::string scaled_file() {
    constexpr std::size_t PARTS = 8;
    const std::size_t all = points_at_the_node_limit();
    const std::size_t plain = root_of(all, 0).text().size();
    const std::size_t spare = conf::EXPANDED_MAX_BYTES - ROOM - plain;
    const std::size_t pad = spare / all > 1 ? spare / all - 1 : 0;
    Root root = root_of(all * EIGHTHS / PARTS, pad, 0, DISABLED);
    return file_of(root, "", "");
}

// The worst tree's shape with EIGHTHS eighths of its points and no
// padding: the shortest names, the most nodes for each byte of the file
// (the committee on PR 277: such trees measured 9.11 resident bytes per
// byte against the padded tree's 7.5).
template <std::size_t EIGHTHS>
std::string unpadded_file() {
    constexpr std::size_t PARTS = 8;
    Root root = root_of(points_at_the_node_limit() * EIGHTHS / PARTS, 0);
    return file_of(root, "", "");
}

// The unpadded shape at about `BYTES` bytes: as many points as fit them;
// DISABLED: its channel disabled.
template <std::uint64_t BYTES, bool DISABLED = false>
std::string unpadded_sized() {
    const std::size_t all = points_at_the_node_limit();
    const std::size_t plain = root_of(all, 0).text().size();
    const auto points = static_cast<std::size_t>(
        static_cast<double>(all) * static_cast<double>(BYTES - ROOM) /
        static_cast<double>(plain));
    Root root = root_of(std::min(points, all), 0, 0, DISABLED);
    return file_of(root, "", "");
}

// Each of two files of the worst shape whose sum is just under the bound.
constexpr std::uint64_t UNDER_THE_BOUND =
    (RELOAD_FALLBACK_BYTES / 2) - (std::uint64_t{64} << 10U);

// The reference load (tests/integration/reference_load.h) of its first
// CHANNELS channels, as the expanded file of `drv-modbus` that scada-conf
// would write (D-223): a site's mix of kinds, names unpadded.
template <std::size_t CHANNELS>
std::string reference_file() {
    namespace ref = scada::test::driver_it::reference;
    std::optional<conf::ExpandedConfig> file =
        test::expanded_of(ref::yaml("1s", CHANNELS));
    if (!file.has_value()) {
        std::cerr << "reference: the YAML is not expanded\n";
        return {};
    }
    file->process = "drv-modbus";
    file->config_id = std::string(HEX_ID_DIGITS, 'a');
    file->config_hash = std::string(CONFIG_HASH);
    for (conf::OutputAuthority& authority : file->authority) {
        authority.at.file = "drivers/modbus/c1.yaml";
        authority.at.line = 1;
        authority.at.column = 1;
    }
    file->process_settings.generation_change_limit = "5s";
    file->process_settings.control_attach_grace = "60s";
    if (!conf::resolve_process_settings(file->process_settings,
                                        file->process)) {
        std::cerr << "reference: the process settings do not resolve\n";
        return {};
    }
    Result<std::string> text = conf::write_expanded_config(*file);
    if (!text.ok()) {
        std::cerr << "reference: not written: " << text.status().message()
                  << "\n";
        return {};
    }
    return std::move(text).value();
}

// What one reload measured; `failure` says which step failed.
struct ReloadFigures {
    std::string failure;
    std::int64_t start_hwm_kib = -1;
    std::int64_t hwm_kib = -1;
    std::int64_t took_ms = -1;
    std::int64_t file_bytes = -1;  // one version's expanded file
    bool fallback = false;
    bool by_enable = false;  // the fallback of a channel's enable change
};

// The size of version `number`'s expanded file in the change's store, or -1.
std::int64_t version_file_bytes(confstore::VersionNumber number) {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(
        std::filesystem::path(change_store()) / "versions" /
            confstore::version_name(number) /
            confstore::expanded_file_path(driver_process()),
        error);
    return error ? -1 : static_cast<std::int64_t>(size);
}

// The driver, started on version 1 of a tree with the reload bound,
// reloads version 2: `next`'s tree under another `config_id`.
ReloadFigures measure_reload(
    std::optional<scada::test::tagd::RunningTagd>& tagd,
    scada::test::ChildProcess& driver, const std::string& hash,
    std::string (*next)()) {
    ReloadFigures figures;
    const auto stop_all = [&](std::string failure) {
        (void)driver.send_signal(SIGTERM);
        (void)driver.wait_for_ending(CHANGE_WAIT);
        if (tagd.has_value()) {
            scada::test::tagd::stop(*tagd);
        }
        figures.failure = std::move(failure);
        return figures;
    };
    if (!driver_logs(driver, R"(MESSAGE_ID="driver-running")")) {
        return stop_all("no start: " + driver.err());
    }
    figures.start_hwm_kib = status_kib_of(driver.pid(), "VmHWM");
    if (!write_change_version(2, ID_TWO, hash, next)) {
        return stop_all("version 2 was not written");
    }
    if (!driver_logs(driver, R"(MESSAGE_ID="driver-reload-applied")")) {
        return stop_all("no reload: " + driver.err());
    }
    figures.hwm_kib = status_kib_of(driver.pid(), "VmHWM");
    figures.took_ms =
        record_field(driver.err(), "driver-reload-applied", "DURATION_MS");
    figures.fallback =
        driver.err().find(R"(FALLBACK="1")") != std::string::npos;
    figures.by_enable =
        driver.err().find(R"(REASON="a channel enabled or disabled")") !=
        std::string::npos;
    figures.file_bytes = version_file_bytes(2);
    return stop_all({});
}

// Version 2 is `next`'s tree, or `make`'s again when `next` is null.
ReloadFigures run_reload(std::string (*make)(), std::uint64_t bound,
                         std::string (*next)() = nullptr) {
    namespace fs = std::filesystem;
    ReloadFigures figures;
    std::error_code error;
    fs::remove_all(change_store(), error);
    const std::string hash =
        prepare_generation(1, Run::DRIVER_TAGS, ID_ONE, figures.failure, make);
    if (hash.empty()) {
        return figures;
    }
    fs::create_directories(change_base_dir(), error);
    constexpr mode_t BASE_DIR_MODE = 02750;
    if (error || ::chmod(change_base_dir().c_str(), BASE_DIR_MODE) != 0) {
        figures.failure = "no base directory";
        return figures;
    }
    std::optional<scada::test::tagd::RunningTagd> tagd =
        scada::test::tagd::ready_tagd(change_tag_set_path(), change_base_dir());
    if (!tagd.has_value()) {
        figures.failure = "scada-tagd did not start";
        return figures;
    }
    std::optional<scada::test::ChildProcess> driver =
        bound == scada::driver::RELOAD_FALLBACK_BYTES
            ? start_change_driver()
            : start_change_driver(
                  {"--reload-fallback-bytes", std::to_string(bound)});
    if (!driver.has_value()) {
        scada::test::tagd::stop(*tagd);
        figures.failure = "the driver did not start";
        return figures;
    }
    figures =
        measure_reload(tagd, *driver, hash, next != nullptr ? next : make);
    fs::remove_all(change_base_dir(), error);
    return figures;
}

void report_reload(std::string_view name, const ReloadFigures& figures) {
    ::testing::Test::RecordProperty(std::string(name) + "_file_bytes",
                                    std::to_string(figures.file_bytes));
    ::testing::Test::RecordProperty(std::string(name) + "_vm_hwm_kib",
                                    std::to_string(figures.hwm_kib));
    ::testing::Test::RecordProperty(std::string(name) + "_ms",
                                    std::to_string(figures.took_ms));
    std::cout << "reload " << name << ": file " << figures.file_bytes
              << " bytes (both " << 2 * figures.file_bytes
              << "), VmHWM after the start " << figures.start_hwm_kib
              << " KiB, after the reload " << figures.hwm_kib << " KiB, "
              << figures.took_ms << " ms, "
              << (figures.fallback ? "through the detach" : "live") << "\n";
}

// A bound no test tree reaches: every reload live.
constexpr std::uint64_t NO_BOUND = std::uint64_t{1} << 40U;
// The margin below the start's budget the bound keeps (D-223).
constexpr std::int64_t BOUND_MARGIN_KIB = std::int64_t{64} << 10U;

// One shape's line: the resident peak of a live reload against the two
// files' size, through two trees of the shape, and the size of both files
// at which a live reload would reach the start's budget less the margin.
struct ShapeLine {
    double kib_per_byte = 0;
    double base_kib = 0;
    double reach_bytes = 0;
};

ShapeLine shape_line(const std::string& name, std::string (*small)(),
                     std::string (*large)(), std::string& failure) {
    const ReloadFigures low = run_reload(small, NO_BOUND);
    const ReloadFigures high = run_reload(large, NO_BOUND);
    if (!low.failure.empty() || !high.failure.empty()) {
        failure = name + ": " + low.failure + high.failure;
        return {};
    }
    report_reload(name + "_small", low);
    report_reload(name + "_large", high);
    if (low.fallback || high.fallback || high.file_bytes <= low.file_bytes) {
        failure = name + ": not two live reloads of growing size";
        return {};
    }
    constexpr double FILES = 2.0;  // the running one and the new one
    ShapeLine line;
    line.kib_per_byte =
        static_cast<double>(high.hwm_kib - low.hwm_kib) /
        (FILES * static_cast<double>(high.file_bytes - low.file_bytes));
    line.base_kib =
        static_cast<double>(low.hwm_kib) -
        (line.kib_per_byte * FILES * static_cast<double>(low.file_bytes));
    line.reach_bytes =
        (static_cast<double>(START_PEAK_LIMIT_KIB - BOUND_MARGIN_KIB) -
         line.base_kib) /
        line.kib_per_byte;
    constexpr double BYTES_PER_KIB = 1024.0;
    ::testing::Test::RecordProperty(
        name + "_resident_bytes_per_byte",
        std::to_string(line.kib_per_byte * BYTES_PER_KIB));
    ::testing::Test::RecordProperty(name + "_reach_bytes",
                                    std::to_string(line.reach_bytes));
    std::cout << "reload shape " << name << ": "
              << line.kib_per_byte * BYTES_PER_KIB
              << " resident bytes per byte of both files, base "
              << line.base_kib << " KiB; both files may reach "
              << line.reach_bytes
              << " bytes within the budget less the margin\n";
    return line;
}

// The live reload's resident peak grows with the two files' size, at a
// rate that depends on the tree's shape (the committee on PR 277). A line
// through two trees of each shape gives the size at which a live reload
// would reach the budget less the margin: the padded worst tree, the same
// tree unpadded (the most nodes for each byte), and the reference load
// (a site's mix of kinds). The default bound must be within the least.
TEST(ReloadMemory, TheBoundKeepsALiveReloadOfEveryShapeWithinTheBudget) {
    struct Shape {
        const char* name;
        std::string (*small)();
        std::string (*large)();
    };
    const std::array<Shape, 3> shapes{{
        {.name = "padded", .small = scaled_file<2>, .large = scaled_file<6>},
        {.name = "unpadded",
         .small = unpadded_file<2>,
         .large = unpadded_file<6>},
        {.name = "reference",
         .small = reference_file<5>,
         .large = reference_file<10>},
    }};
    double least = std::numeric_limits<double>::max();
    for (const Shape& shape : shapes) {
        std::string failure;
        const ShapeLine line =
            shape_line(shape.name, shape.small, shape.large, failure);
        ASSERT_EQ(failure, "");
        EXPECT_LE(static_cast<double>(RELOAD_FALLBACK_BYTES), line.reach_bytes)
            << shape.name;
        least = std::min(least, line.reach_bytes);
    }
    std::cout << "reload: the least reach is " << least
              << " bytes of both files; the bound is " << RELOAD_FALLBACK_BYTES
              << "\n";
}

// The worst shape just under the bound (the committee on PR 277): two
// unpadded files whose sum is under RELOAD_FALLBACK_BYTES reload live
// within the start's budget. The perf gate is the backstop of the line's
// estimate.
TEST(ReloadMemory, TheWorstShapeJustUnderTheBoundReloadsLiveWithinTheBudget) {
    const ReloadFigures figures =
        run_reload(unpadded_sized<UNDER_THE_BOUND>, RELOAD_FALLBACK_BYTES);
    ASSERT_EQ(figures.failure, "");
    report_reload("unpadded_at_bound", figures);
    EXPECT_FALSE(figures.fallback);
    EXPECT_LT(static_cast<std::uint64_t>(2 * figures.file_bytes),
              RELOAD_FALLBACK_BYTES);
    EXPECT_GT(figures.hwm_kib, 0);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
}

// A live reload of the converting tree holds the buffers and rooms of both
// configurations at once, within the start's budget (DI 2.2, 5.5): two
// files whose sum is just under the bound, the worst live case (the
// systems review of PR 322).
TEST(ReloadMemory,
     TheConvertingTreeJustUnderTheBoundReloadsLiveWithinTheBudget) {
    const ReloadFigures figures =
        run_reload(converting_sized<UNDER_THE_BOUND>, RELOAD_FALLBACK_BYTES);
    ASSERT_EQ(figures.failure, "");
    report_reload("converting_at_bound", figures);
    EXPECT_FALSE(figures.fallback);
    EXPECT_LT(static_cast<std::uint64_t>(2 * figures.file_bytes),
              RELOAD_FALLBACK_BYTES);
    EXPECT_GT(figures.hwm_kib, 0);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
}

// The worst tree, past the bound, reloads through the detach and reattach
// within the start's budget.
TEST(ReloadMemory, TheWorstTreeReloadsThroughTheDetachWithinTheBudget) {
    const ReloadFigures figures = run_reload(worst_file, RELOAD_FALLBACK_BYTES);
    ASSERT_EQ(figures.failure, "");
    report_reload("worst", figures);
    EXPECT_TRUE(figures.fallback);
    EXPECT_GT(figures.hwm_kib, 0);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
}

// A channel's enable change (the owner's (b), D-222) on the worst shape
// just under the bound: the new configuration is loaded and built aside
// while the running one stays, as a live reload's is, and only then
// detached. Its peak must be within the start's budget.
TEST(ReloadMemory, AnEnableFallbackUnderTheBoundIsWithinTheBudget) {
    const ReloadFigures figures =
        run_reload(unpadded_sized<UNDER_THE_BOUND>, RELOAD_FALLBACK_BYTES,
                   unpadded_sized<UNDER_THE_BOUND, true>);
    ASSERT_EQ(figures.failure, "");
    report_reload("enable_at_bound", figures);
    EXPECT_TRUE(figures.fallback);
    EXPECT_TRUE(figures.by_enable) << "not the enable fallback";
    EXPECT_GT(figures.hwm_kib, 0);
    EXPECT_LE(figures.hwm_kib, START_PEAK_LIMIT_KIB);
}

}  // namespace
}  // namespace scada::driver
