// The memory of the loader of the expanded file at the limits of
// configuration schemas contract 13.3 (64 MiB, 8,000,000 nodes; decision
// D-192), which a driver's check mode must hold under its RLIMIT_DATA of
// 256 MiB (13.1). Each shape is loaded in a child process of its own, which
// makes the file in memory, loads it and reports from /proc/self/status:
// VmPeak (the peak of the address space), VmHWM (the peak resident set) and
// VmData (the data segment and private mappings, what RLIMIT_DATA counts)
// before and after the load. A performance test, with release flags.

#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"

#include <gtest/gtest.h>

#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace scada::conf {
namespace {

constexpr std::size_t LIMIT_BYTES = std::size_t{64} << 20U;
constexpr unsigned MIB_BITS = 20;
// A config_id in hex.
constexpr std::size_t HEX_ID_DIGITS = 64;
constexpr std::size_t READ_BLOCK = 256;
// The shapes: no text, 6 bytes (near the mean of the corpus's files), and
// near the 64 KiB of a scalar.
constexpr std::size_t NO_TEXT = 0;
constexpr std::size_t SHORT_TEXT = 6;
constexpr std::size_t LONG_TEXT = 65'000;
constexpr std::int64_t MOST_NODES_AT_LEAST = 7'000'000;
// The search of the smallest data limit: steps of 4 MiB from 64 MiB, the
// file alone, to 1 GiB.
constexpr std::size_t STEP = std::size_t{4} << MIB_BITS;
constexpr std::size_t SEARCH_LOW = LIMIT_BYTES;
constexpr std::size_t SEARCH_HIGH = std::size_t{1} << (MIB_BITS + 10);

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

// The header of an expanded file whose root is a map of `channels`, a
// sequence of `items` scalars of `text_each` bytes each.
std::string header(std::size_t items, std::size_t text_each) {
    const std::size_t nodes = 3 + items;
    const std::size_t text =
        std::string_view("channels").size() + items * text_each;
    return "{\"format\":\"scada-expanded\",\"format_version\":\"1\","
           "\"writer\":\"test\",\"process\":\"drv-modbus\",\"config_id\":\"" +
           std::string(HEX_ID_DIGITS, 'a') +
           "\",\"config_hash\":null,\"secrets\":[],"
           "\"counts\":[\"" +
           std::to_string(nodes) + "\",\"" + std::to_string(text) + "\",\"" +
           std::to_string(items) +
           "\",\"1\"],\"files\":[\"drivers/modbus/a.yaml\"],"
           "\"instances\":[],\"fail_safe\":[],\"root\":[\"mf0:1.1\","
           "\"nP1.1 channels\",[\"s1.1\"";
}

// The largest file of `text_each`-byte scalars within the limit.
std::string file_of(std::size_t text_each) {
    const std::size_t each = std::string_view(",\"sP1.1 \"").size() + text_each;
    const std::size_t room = LIMIT_BYTES - header(0, text_each).size() -
                             std::string_view("]]}\n").size() - 64;
    const std::size_t items = room / each;
    std::string text;
    text.reserve(LIMIT_BYTES);
    text.append(header(items, text_each));
    const std::string scalar = ",\"sP1.1 " + std::string(text_each, 'x') + "\"";
    for (std::size_t i = 0; i < items; ++i) {
        text += scalar;
    }
    text += "]]}\n";
    return text;
}

struct Measured {
    std::int64_t data_before_kib = -1;
    std::int64_t data_after_kib = -1;
    std::int64_t peak_kib = -1;
    std::int64_t hwm_kib = -1;
    std::int64_t nodes = -1;
    std::int64_t bytes = -1;
    std::int64_t load_ms = -1;
    std::int64_t loaded = 0;
};

// Runs `make` and the load in a child process and returns what it measured,
// under an RLIMIT_DATA of `data_limit` bytes if not 0.
Measured measure_in_child(const std::function<std::string()>& make,
                          std::size_t data_limit = 0) {
    std::array<int, 2> pipe_ends{-1, -1};
    if (::pipe(pipe_ends.data()) != 0) {
        return {};
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(pipe_ends[0]);
        if (data_limit != 0) {
            const rlimit limit{.rlim_cur = data_limit, .rlim_max = data_limit};
            if (::setrlimit(RLIMIT_DATA, &limit) != 0) {
                ::_exit(2);
            }
        }
        Measured measured;
        {
            const std::string text = make();
            measured.bytes = static_cast<std::int64_t>(text.size());
            measured.data_before_kib = status_kib("VmData");
            const auto start = std::chrono::steady_clock::now();
            const Result<ExpandedConfig> config = load_expanded_config(text);
            measured.load_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count();
            measured.loaded = config.ok() ? 1 : 0;
            if (config.ok()) {
                measured.nodes = static_cast<std::int64_t>(
                    config.value().tree.document.size());
            }
            measured.data_after_kib = status_kib("VmData");
            measured.peak_kib = status_kib("VmPeak");
            measured.hwm_kib = status_kib("VmHWM");
        }
        const std::string line = std::to_string(measured.data_before_kib) +
                                 " " + std::to_string(measured.data_after_kib) +
                                 " " + std::to_string(measured.peak_kib) + " " +
                                 std::to_string(measured.hwm_kib) + " " +
                                 std::to_string(measured.nodes) + " " +
                                 std::to_string(measured.bytes) + " " +
                                 std::to_string(measured.load_ms) + " " +
                                 std::to_string(measured.loaded) + "\n";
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
    values >> measured.data_before_kib >> measured.data_after_kib >>
        measured.peak_kib >> measured.hwm_kib >> measured.nodes >>
        measured.bytes >> measured.load_ms >> measured.loaded;
    return measured;
}

void report(const Measured& measured) {
    ::testing::Test::RecordProperty("bytes", std::to_string(measured.bytes));
    ::testing::Test::RecordProperty("nodes", std::to_string(measured.nodes));
    ::testing::Test::RecordProperty("vm_data_before_kib",
                                    std::to_string(measured.data_before_kib));
    ::testing::Test::RecordProperty("vm_data_after_kib",
                                    std::to_string(measured.data_after_kib));
    ::testing::Test::RecordProperty("vm_peak_kib",
                                    std::to_string(measured.peak_kib));
    ::testing::Test::RecordProperty("vm_hwm_kib",
                                    std::to_string(measured.hwm_kib));
    ::testing::Test::RecordProperty("load_ms",
                                    std::to_string(measured.load_ms));
    std::cout << "bytes " << measured.bytes << ", nodes " << measured.nodes
              << ", VmData before " << measured.data_before_kib
              << " KiB, after " << measured.data_after_kib << " KiB, VmPeak "
              << measured.peak_kib << " KiB, VmHWM " << measured.hwm_kib
              << " KiB, load " << measured.load_ms << " ms\n";
}

// The most nodes 64 MiB holds: empty scalars, 9 bytes each with their
// comma, so about 7.46 million: the node limit of 8,000,000 cannot be
// reached within the size limit.
TEST(ExpandedLoaderMemory, TheMostNodes) {
    const Measured measured = measure_in_child([] { return file_of(NO_TEXT); });
    report(measured);
    ASSERT_EQ(measured.loaded, 1);
    EXPECT_GT(measured.nodes, MOST_NODES_AT_LEAST);
}

// The smallest RLIMIT_DATA, in steps of 4 MiB, under which the file of the
// most nodes is made in memory and loaded: what a check mode that reads the
// file into memory needs (13.1 gives it 256 MiB). Informative: the figure is
// recorded, and it is checked only to lie in the range searched.
TEST(ExpandedLoaderMemory, TheSmallestDataLimitForTheMostNodes) {
    std::size_t low = SEARCH_LOW;
    std::size_t high = SEARCH_HIGH;
    ASSERT_EQ(measure_in_child([] { return file_of(NO_TEXT); }, high).loaded,
              1);
    while (high - low > STEP) {
        const std::size_t middle = low + (high - low) / STEP / 2 * STEP;
        if (measure_in_child([] { return file_of(NO_TEXT); }, middle).loaded ==
            1) {
            high = middle;
        } else {
            low = middle;
        }
    }
    ::testing::Test::RecordProperty("smallest_data_limit_mib",
                                    std::to_string(high >> MIB_BITS));
    std::cout << "the smallest RLIMIT_DATA that loads the most nodes: "
              << (high >> MIB_BITS) << " MiB\n";
    EXPECT_GT(high, SEARCH_LOW);
}

// The most text: scalars at the limit of 64 KiB.
TEST(ExpandedLoaderMemory, TheMostText) {
    const Measured measured =
        measure_in_child([] { return file_of(LONG_TEXT); });
    report(measured);
    ASSERT_EQ(measured.loaded, 1);
}

// Scalars of 6 bytes, near the mean of the corpus's files.
TEST(ExpandedLoaderMemory, ShortScalars) {
    const Measured measured =
        measure_in_child([] { return file_of(SHORT_TEXT); });
    report(measured);
    ASSERT_EQ(measured.loaded, 1);
}

}  // namespace
}  // namespace scada::conf
