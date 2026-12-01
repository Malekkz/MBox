// The memory of the load and compile of the worst valid file (the lead's
// ruling for #104, D-185): the largest expanded file CF-1016 lets through.
// Templates make its 64 MiB bound reachable before its 8,000,000 nodes
// (CS 13.3), so the file is filled with the smallest points to just below
// 64 MiB, in devices of 65,536 points (the most of one template, CF-414).
// A driver's check mode holds it under its RLIMIT_DATA of 512 MiB (CS
// 13.1). In a child process under that limit, the file is made in memory,
// loaded, its text freed, and compiled with the test protocol, which frees
// the loaded file before it plans, as the driver does at start; the child
// reports VmPeak, VmHWM and VmData from /proc/self/status. A peak above
// 480 MiB fails the run; the rest of 512 MiB is the margin, and the room
// below 480 MiB is the budget of the outputs (8a-2c) and the check mode.
// A performance test, with release flags; not built under the sanitizers.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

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
// Room left in the file for its header, the last point and the closing
// brackets: more than they take.
constexpr std::size_t ROOM = 2048;
// At least this many points fit (about 430,000).
constexpr std::int64_t AT_LEAST_POINTS = 420'000;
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

// One point: `{ name, address: { table, register, type } }`, 11 nodes.
void point(Root& root, std::size_t index) {
    root.begin_map(2);
    root.key("name");
    root.scalar('s', "p" + std::to_string(index));
    root.key("address");
    root.begin_map(3);
    root.key("table");
    root.scalar('s', "holding");
    root.key("register");
    root.scalar('i', std::to_string(index));
    root.key("type");
    root.scalar('s', "uint16");
    root.end();
    root.end();
}

// One device of up to 65,536 points on registers 0 up, as many as fit
// below `limit` bytes of root text. Returns its points.
std::size_t device(Root& root, std::size_t number, std::size_t limit) {
    root.begin_map(3);
    root.key("name");
    root.scalar('s', "d" + std::to_string(number));
    root.key("unit_id");
    root.scalar('i', std::to_string(DEVICE_UNIT_BASE + number));
    root.key("points");
    root.begin_sequence();
    std::size_t points = 0;
    while (points < POINTS_PER_DEVICE && root.text().size() < limit) {
        point(root, points);
        ++points;
    }
    root.add_items(points);
    root.end();
    root.end();
    return points;
}

// The worst valid file for `drv-modbus`: one channel with as many devices
// of the smallest points as fit below 64 MiB (EXPANDED_MAX_BYTES).
std::string worst_file() {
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
    const std::size_t limit = conf::EXPANDED_MAX_BYTES - ROOM;
    std::size_t devices = 0;
    while (root.text().size() < limit) {
        device(root, devices, limit);
        ++devices;
    }
    root.add_items(devices);
    root.end();
    root.end();
    root.end();
    root.end();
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

TEST(CompileMemory, TheWorstValidFileFitsTheCheckModesLimit) {
    const Measured measured = measure_in_child(DATA_LIMIT);
    report(measured);
    ASSERT_EQ(measured.done, 1) << "the load and compile did not finish "
                                   "under RLIMIT_DATA of 512 MiB";
    EXPECT_LE(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES));
    EXPECT_GT(measured.bytes,
              static_cast<std::int64_t>(conf::EXPANDED_MAX_BYTES - ROOM));
    EXPECT_GE(measured.points, AT_LEAST_POINTS);
    EXPECT_LE(measured.peak_kib, PEAK_LIMIT_KIB);
}

}  // namespace
}  // namespace scada::driver
