// How long the loader takes to read and compile the file of `scada-io` at a
// generation change (DI 13.5; #107, D-355): the wait for it is bounded, and
// past the bound every output takes its `on_shutdown`. `scada-io` reads its
// own file only (`expanded/io.json`, CS 13), so the trees are of `io`.
//
// A large site's tree is gated: its 99th percentile stays under a fifth of
// the bound, on every architecture. Larger ones are printed only. The file is
// in the page cache: the storage's read time comes on top.

#include "channel_end.h"
#include "compile_fixture.h"
#include "io_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/load.h"
#include "scada/io/io_hal.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the trees' sizes

constexpr std::string_view CONFIG_ID =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view HASH =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

constexpr std::string_view FAIL_SAFE_KEYS =
    ", no_feedback: true, on_shutdown: safe, "
    "on_control_loss: { action: safe, after: 0s }, "
    "on_generation_change: hold }\n";

struct Shape {
    std::size_t channels = 0;
    std::size_t devices = 0;  // per channel
    std::size_t lines = 0;    // per device; every fourth is an output's
};

void append(std::string& text, std::initializer_list<std::string_view> parts) {
    for (const std::string_view part : parts) {
        text += part;
    }
}

// A simulator tree of `shape`, each output with its fail-safe keys.
std::string tree_of(const Shape& shape) {
    std::string text = "channels:\n";
    std::string outputs = "outputs:\n";
    for (std::size_t channel = 0; channel < shape.channels; ++channel) {
        const std::string name = "c" + std::to_string(channel);
        append(text, {"  - protocol: io\n    file: drivers/io/", name,
                      ".yaml\n    channel: { name: ", name,
                      ", backend: simulator }\n    devices:\n"});
        for (std::size_t device = 0; device < shape.devices; ++device) {
            const std::string owner = name + "d" + std::to_string(device);
            append(text, {"      - name: ", owner, "\n        points:\n"});
            for (std::size_t line = 0; line < shape.lines; ++line) {
                const std::string point = "p" + std::to_string(line);
                const std::string offset =
                    std::to_string((device * shape.lines) + line);
                if (line % 4 != 3) {
                    append(text, {"          - { name: ", point,
                                  ", address: { line: ", offset,
                                  ", direction: input, debounce: 20ms } }\n"});
                    continue;
                }
                append(text,
                       {"          - { name: ", point,
                        ", access: rw, storage: volatile, address: { line: ",
                        offset, ", direction: output, at_start: hold } }\n"});
                append(outputs,
                       {"  - { name: ", owner, "_", point,
                        ", area: a, safe_state: off, kind: single, target: ",
                        owner, ".", point, FAIL_SAFE_KEYS});
            }
        }
    }
    return text + outputs;
}

// The tree's expanded file, held open as the store's would be.
std::optional<driver::HeldFile> file_of(const Shape& shape,
                                        const std::filesystem::path& path) {
    std::optional<conf::ExpandedConfig> file = driver::test::expanded_of(
        tree_of(shape), driver::test::loader_limits());
    if (!file) {
        return std::nullopt;
    }
    file->process = "io";
    file->config_id = CONFIG_ID;
    file->config_hash = std::string(HASH);
    // As the writer gives them (13.3).
    for (conf::OutputAuthority& authority : file->authority) {
        authority.at.file = "drivers/modbus/c1.yaml";  // expanded_of
        authority.at.line = 1;
        authority.at.column = 1;
    }
    file->process_settings.generation_change_limit = "5s";
    file->process_settings.control_attach_grace = "60s";
    file->process_settings.io_priority = "80";
    file->process_settings.scan_period = "10ms";
    if (!conf::resolve_process_settings(file->process_settings,
                                        file->process)) {
        ADD_FAILURE() << "the process settings are refused";
        return std::nullopt;
    }
    const Result<std::string> text = conf::write_expanded_config(*file);
    if (!text.ok()) {
        ADD_FAILURE() << text.status().message();
        return std::nullopt;
    }
    std::ofstream(path, std::ios::binary) << text.value();
    driver::HeldFile held;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): open is a vararg function
    held.file = Fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    held.version = 1;
    held.config_id = CONFIG_ID;
    held.config_hash = HASH;
    held.bytes = text.value().size();
    return held;
}

// `loads` loads of the tree, sorted, in microseconds; empty after a failure.
std::vector<std::int64_t> times_of(const Shape& shape, std::size_t loads) {
    const std::filesystem::path path =
        std::filesystem::path(::testing::TempDir()) /
        ("scada-io-read-" + std::to_string(::getpid()) + ".json");
    const std::optional<driver::HeldFile> held = file_of(shape, path);
    std::vector<std::int64_t> times;
    if (!held) {
        return times;
    }
    const test::TestClock clock;
    const IoHal hal(clock);
    const driver::DirectoryZones zones{std::string()};
    for (std::size_t load = 0; load < loads; ++load) {
        const auto start = std::chrono::steady_clock::now();
        const driver::Loaded loaded =
            driver::load_held(*held, "io", hal, zones);
        const auto took = std::chrono::steady_clock::now() - start;
        if (loaded.outcome != driver::LoadOutcome::LOADED) {
            ADD_FAILURE() << loaded.reason;
            times.clear();
            break;
        }
        times.push_back(
            std::chrono::duration_cast<std::chrono::microseconds>(took)
                .count());
    }
    std::filesystem::remove(path);
    std::ranges::sort(times);
    if (!times.empty()) {
        std::cout << shape.channels << " channels, "
                  << shape.channels * shape.devices * shape.lines
                  << " lines, file " << held->bytes / 1024
                  << " KiB: loads=" << times.size()
                  << " min_us=" << times.front()
                  << " median_us=" << times[times.size() / 2]
                  << " p99_us=" << times[(times.size() * 99) / 100]
                  << " max_us=" << times.back() << "\n";
    }
    return times;
}

TEST(GenerationReadPerf, ALargeSitesFileIsReadWithinAFifthOfTheBound) {
    const std::vector<std::int64_t> times =
        times_of({.channels = 16, .devices = 4, .lines = 8}, 300);
    ASSERT_FALSE(times.empty());
    const std::int64_t p99_us = times[(times.size() * 99) / 100];
    RecordProperty("p99_us", std::to_string(p99_us));
    EXPECT_LE(p99_us * 1000, driver::detail::GENERATION_READ_BOUND_NS / 5);
}

// Not gated: the figures that POINTS_WARNED and MAX_POINTS_WITH_OUTPUTS are
// taken from (D-355), up to the largest file accepted, by points and, with
// the most channels of a unit (CF-1002's default), by channels. Past the
// bound every output takes its `on_shutdown`, the safe side (Q5 on #528).
TEST(GenerationReadPerf, LargerTreesArePrinted) {
    struct Case {
        Shape shape;
        std::size_t loads = 0;
    };
    for (const Case& each :
         {Case{{.channels = 16, .devices = 8, .lines = 16}, 100},
          Case{{.channels = 16, .devices = 7, .lines = 32}, 100},
          Case{{.channels = 300, .devices = 1, .lines = 4}, 100},
          Case{{.channels = 300, .devices = 1, .lines = 12}, 100},
          Case{{.channels = 16, .devices = 16, .lines = 32}, 100},
          Case{{.channels = 16, .devices = 16, .lines = 64}, 100},
          Case{{.channels = 35, .devices = 8, .lines = 64}, 100}}) {
        ASSERT_FALSE(times_of(each.shape, each.loads).empty());
    }
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
