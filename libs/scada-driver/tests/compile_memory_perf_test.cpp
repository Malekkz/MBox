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
// outputs (8a-2c) and the check mode.
// A performance test, with release flags; not built under the sanitizers.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/names.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <memory>
#include <new>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace scada::driver {
namespace {

constexpr unsigned MIB_BITS = 20;
constexpr std::size_t POINTS_PER_DEVICE = 65'536;
// Room left in the file for its header and the closing brackets: more than
// they take.
constexpr std::size_t ROOM = 2048;
// The nodes of one coil point, of one device beside its points, and of the
// file beside its devices (the root map, the channel and its keys).
constexpr std::size_t POINT_NODES = 9;
constexpr std::size_t DEVICE_NODES = 7;
constexpr std::size_t FILE_NODES = 17;
// A device name `d<n>` and a point name `p<n>_<padding>` within the 127
// bytes of a tag name `d<n>.p<n>_...` (CS 1.3).
constexpr std::size_t MAX_POINT_NAME = conf::MAX_TAG_NAME - 3;
constexpr std::size_t DATA_LIMIT = std::size_t{512} << MIB_BITS;
// What the run may use at its peak, in KiB.
constexpr std::int64_t PEAK_LIMIT_KIB = std::int64_t{480} << 10U;
constexpr std::size_t HEX_ID_DIGITS = 64;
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

// One coil point, `{ name, address: { table: coil, register } }`: 9 nodes,
// the densest valid point. Its name is padded with `pad` letters.
void point(Root& root, std::size_t index, std::size_t pad) {
    std::string name = "p" + std::to_string(index);
    if (pad > 0) {
        name += '_';
        name.append(std::min(pad, MAX_POINT_NAME - name.size()), 'x');
    }
    root.begin_map(2);
    root.key("name");
    root.scalar('s', name);
    root.key("address");
    root.begin_map(2);
    root.key("table");
    root.scalar('s', "coil");
    root.key("register");
    root.scalar('i', std::to_string(index));
    root.end();
    root.end();
}

// The points the node limit allows: 9 nodes each, after the file's and
// each device's own nodes.
std::size_t points_at_the_node_limit() {
    std::size_t points = 0;
    for (std::size_t devices = 1;; ++devices) {
        const std::size_t room =
            conf::MAX_EXPANDED_NODES - FILE_NODES - devices * DEVICE_NODES;
        points = room / POINT_NODES;
        if (points <= devices * POINTS_PER_DEVICE) {
            return points;
        }
    }
}

// The root of the file: one channel, the points in devices of 65,536 on
// registers 0 up, each name padded with `pad` letters.
Root root_of(std::size_t points, std::size_t pad) {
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
    root.begin_map(2);
    root.key("name");
    root.scalar('s', "c1");
    root.key("type");
    root.scalar('s', "tcp");
    root.end();
    root.key("devices");
    root.begin_sequence();
    std::size_t devices = 0;
    for (std::size_t first = 0; first < points; first += POINTS_PER_DEVICE) {
        const std::size_t count = std::min(POINTS_PER_DEVICE, points - first);
        root.begin_map(3);
        root.key("name");
        root.scalar('s', "d" + std::to_string(devices));
        root.key("unit_id");
        root.scalar('i', std::to_string(DEVICE_UNIT_BASE + devices));
        root.key("points");
        root.begin_sequence();
        for (std::size_t index = 0; index < count; ++index) {
            point(root, index, pad);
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

// The worst valid file for `drv-modbus`: the most coil points the node
// limit allows, their names padded so that the file reaches 64 MiB.
std::string worst_file() {
    const std::size_t points = points_at_the_node_limit();
    const std::size_t plain = root_of(points, 0).text().size();
    // Each letter of padding adds a byte; the first adds two (`_x`).
    const std::size_t spare = conf::EXPANDED_MAX_BYTES - ROOM - plain;
    const std::size_t pad = spare / points > 1 ? spare / points - 1 : 0;
    Root root = root_of(points, pad);
    std::string file =
        R"({"format":"scada-expanded","format_version":"1",)"
        R"("writer":"test","process":"drv-modbus","config_id":")" +
        std::string(HEX_ID_DIGITS, 'a') +
        R"(","config_hash":null,"secrets":[],"counts":[)" + root.counts() +
        R"(],"files":["drivers/modbus/a.yaml"],"instances":[],)"
        R"("fail_safe":[],"authority":[],"sources":[],)"
        R"("process_settings":{"generation_change_limit":"5s",)"
        R"("control_attach_grace":"60s","cpus":[]},"root":)";
    file += root.text();
    file += "}\n";
    return file;
}

struct Measured {
    std::int64_t bytes = -1;
    std::int64_t nodes = -1;
    std::int64_t points = -1;
    std::int64_t data_after_load_kib = -1;
    std::int64_t data_after_kib = -1;
    std::int64_t peak_kib = -1;
    std::int64_t hwm_kib = -1;
    std::int64_t load_ms = -1;
    std::int64_t compile_ms = -1;
    // 1 when the file loaded and compiled; 0 when not; -2 when memory
    // ran out while the file was made.
    std::int64_t done = 0;
};

std::int64_t milliseconds_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start)
        .count();
}

// In the child: make, load, free the text, compile; measure.
Measured load_and_compile() {
    Measured measured;
    try {
        std::string text = worst_file();
        measured.bytes = static_cast<std::int64_t>(text.size());
        auto start = std::chrono::steady_clock::now();
        Result<conf::ExpandedConfig> loaded =
            conf::load_expanded_config(text, "drv-modbus");
        measured.load_ms = milliseconds_since(start);
        // The driver frees the file's text once it is loaded.
        std::string().swap(text);
        if (!loaded.ok()) {
            std::cerr << "load: " << loaded.status().message() << "\n";
            return measured;
        }
        measured.nodes =
            static_cast<std::int64_t>(loaded.value().tree.document.size());
        measured.data_after_load_kib = status_kib("VmData");
        auto file =
            std::make_unique<conf::ExpandedConfig>(std::move(loaded.value()));
        const test::TestProtocol protocol;
        CompiledConfig compiled;
        conf::Diagnostics errors;
        start = std::chrono::steady_clock::now();
        // The compile frees the file before it plans (D-185).
        const Status status =
            compile_config(std::move(file), {}, protocol, compiled, errors);
        measured.compile_ms = milliseconds_since(start);
        if (!status.ok()) {
            std::cerr << "compile: " << status.message() << "\n";
            return measured;
        }
        std::size_t points = 0;
        for (const CompiledChannel& channel : compiled.channels) {
            for (const CompiledDevice& device : channel.devices) {
                points += device.points.size();
            }
        }
        measured.points = static_cast<std::int64_t>(points);
        measured.data_after_kib = status_kib("VmData");
        measured.peak_kib = status_kib("VmPeak");
        measured.hwm_kib = status_kib("VmHWM");
        measured.done = 1;
    } catch (const std::bad_alloc&) {
        measured.done = -2;
    }
    return measured;
}

std::string line_of(const Measured& measured) {
    std::string line;
    for (const std::int64_t value :
         {measured.bytes, measured.nodes, measured.points,
          measured.data_after_load_kib, measured.data_after_kib,
          measured.peak_kib, measured.hwm_kib, measured.load_ms,
          measured.compile_ms, measured.done}) {
        line += std::to_string(value) + " ";
    }
    line += "\n";
    return line;
}

// Runs the load and compile in a child under RLIMIT_DATA `data_limit`.
Measured measure_in_child(std::size_t data_limit) {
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
        const std::string line = line_of(load_and_compile());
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
        measured.data_after_load_kib >> measured.data_after_kib >>
        measured.peak_kib >> measured.hwm_kib >> measured.load_ms >>
        measured.compile_ms >> measured.done;
    return measured;
}

void report(const Measured& measured) {
    for (const auto& [name, value] :
         {std::pair<const char*, std::int64_t>{"bytes", measured.bytes},
          {"nodes", measured.nodes},
          {"points", measured.points},
          {"vm_data_after_load_kib", measured.data_after_load_kib},
          {"vm_data_after_kib", measured.data_after_kib},
          {"vm_peak_kib", measured.peak_kib},
          {"vm_hwm_kib", measured.hwm_kib},
          {"load_ms", measured.load_ms},
          {"compile_ms", measured.compile_ms}}) {
        ::testing::Test::RecordProperty(name, std::to_string(value));
    }
    std::cout << "bytes " << measured.bytes << ", nodes " << measured.nodes
              << ", points " << measured.points << ", VmData after load "
              << measured.data_after_load_kib << " KiB, after compile "
              << measured.data_after_kib << " KiB, VmPeak " << measured.peak_kib
              << " KiB, VmHWM " << measured.hwm_kib << " KiB, load "
              << measured.load_ms << " ms, compile " << measured.compile_ms
              << " ms\n";
}

TEST(CompileMemory, TheWorstValidTreeFitsTheCheckModesLimit) {
    const Measured measured = measure_in_child(DATA_LIMIT);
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
}

}  // namespace
}  // namespace scada::driver
