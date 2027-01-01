// The corpus's pinned `io` files (`libs/scada-conf/tests/corpus/*/
// expanded-files/io.json`) through the framework's compile step with the I/O
// HAL: what validation accepted, the driver accepts; and the two views of
// every output agree (D-124, comment 7238798231). Validation resolves each
// output's fail-safe keys and `at_start` and writes them into the expanded
// file; the HAL and the framework read them and derive none, so the
// compiled output carries the file's values exactly.

#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"
#include "scada/io/io_hal.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace scada::io {
namespace {

std::string corpus_file(const std::string& name) {
    const std::filesystem::path path(std::string(SCADA_CONF_CORPUS_DIR) + "/" +
                                     name + "/expanded-files/io.json");
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    return input.gcount() == static_cast<std::streamsize>(text.size())
               ? text
               : std::string();
}

class Clock final : public driver::Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return 0;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return 0;
    }
};

std::string all_of(const std::vector<conf::Diagnostic>& diagnostics) {
    std::ostringstream out;
    for (const conf::Diagnostic& each : diagnostics) {
        out << conf::format(each) << "\n";
    }
    return out.str();
}

// The expanded file's view of an action: its word as written.
std::string word_of(driver::FailSafeAction action) {
    switch (action) {
        case driver::FailSafeAction::HOLD:
            return "hold";
        case driver::FailSafeAction::SAFE:
            return "safe";
        case driver::FailSafeAction::RELEASE:
            return "release";
        case driver::FailSafeAction::NOT_COMPILED:
            break;
    }
    return "";
}

std::string word_of(driver::AtStart at_start) {
    switch (at_start) {
        case driver::AtStart::HOLD:
            return "hold";
        case driver::AtStart::SAFE:
            return "safe";
        case driver::AtStart::LEVEL:  // never compiled, nor the next
        case driver::AtStart::NOT_REQUESTED:
        case driver::AtStart::NOT_COMPILED:
            break;
    }
    return "";
}

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NS_PER_MIN = 60 * NS_PER_S;
constexpr std::int64_t NS_PER_H = 60 * NS_PER_MIN;
constexpr std::int64_t DECIMAL = 10;

// A duration of the expanded file, in the forms its writer uses ("0s",
// "5s", "250ms", "10m", "24h"); empty is none, 0.
std::optional<std::int64_t> nanoseconds(std::string_view text) {
    if (text.empty()) {
        return 0;
    }
    std::int64_t unit = 0;
    if (text.ends_with("ms")) {
        unit = NS_PER_MS;
        text.remove_suffix(2);
    } else if (text.ends_with('s')) {
        unit = NS_PER_S;
        text.remove_suffix(1);
    } else if (text.ends_with('m')) {
        unit = NS_PER_MIN;
        text.remove_suffix(1);
    } else if (text.ends_with('h')) {
        unit = NS_PER_H;
        text.remove_suffix(1);
    } else {
        return std::nullopt;
    }
    std::int64_t value = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') {
            return std::nullopt;
        }
        value = (value * DECIMAL) + (digit - '0');
    }
    return value * unit;
}

// The validator's `at_start` of each output line of the file, by
// "<device>.<point>", read from the expanded tree as validation wrote it.
std::map<std::string, std::string> at_start_in(
    const conf::ExpandedConfig& file) {
    std::map<std::string, std::string> out;
    const conf::Document& document = file.tree.document;
    const std::optional<conf::NodeId> channels =
        document.find(document.root(), "channels");
    if (!channels) {
        return out;
    }
    for (const conf::NodeId channel : document.items(*channels)) {
        const std::optional<conf::NodeId> devices =
            document.find(channel, "devices");
        if (!devices) {
            continue;
        }
        for (const conf::NodeId device : document.items(*devices)) {
            const std::optional<conf::NodeId> device_name =
                document.find(device, "name");
            const std::optional<conf::NodeId> points =
                document.find(device, "points");
            if (!device_name || !points) {
                continue;
            }
            const std::string device_text(document.text(*device_name));
            for (const conf::NodeId point : document.items(*points)) {
                const std::optional<conf::NodeId> name =
                    document.find(point, "name");
                const std::optional<conf::NodeId> address =
                    document.find(point, "address");
                if (!name || !address) {
                    continue;
                }
                const std::optional<conf::NodeId> at_start =
                    document.find(*address, "at_start");
                if (at_start) {
                    out[device_text + "." + std::string(document.text(*name))] =
                        std::string(document.text(*at_start));
                }
            }
        }
    }
    return out;
}

// The target of each output of the file, by the output's name.
std::map<std::string, std::string> targets_in(
    const conf::ExpandedConfig& file) {
    std::map<std::string, std::string> out;
    const conf::Document& document = file.tree.document;
    const std::optional<conf::NodeId> outputs =
        document.find(document.root(), "outputs");
    if (!outputs) {
        return out;
    }
    for (const conf::NodeId output : document.items(*outputs)) {
        const std::optional<conf::NodeId> name = document.find(output, "name");
        const std::optional<conf::NodeId> target =
            document.find(output, "target");
        if (name && target) {
            out[std::string(document.text(*name))] =
                std::string(document.text(*target));
        }
    }
    return out;
}

constexpr std::array<const char*, 4> CORPUS = {
    "s3-valid-pump-with-fail-safe", "s5-valid-fail-safe-defaults",
    "s5-valid-process-settings", "s6-io-simulator-defaults"};

// Each compiled output by its name.
std::map<std::string, const driver::CompiledOutput*> outputs_by_name(
    const driver::CompiledConfig& compiled) {
    std::map<std::string, const driver::CompiledOutput*> out;
    for (const driver::CompiledChannel& channel : compiled.channels) {
        for (const driver::CompiledDevice& device : channel.devices) {
            for (const driver::CompiledOutput& output : device.outputs) {
                out[output.name] = &output;
            }
        }
    }
    return out;
}

// The validator's actions for one output (its fail-safe row and the
// `at_start` on its target's line) against the compiled ones.
void expect_same_actions(const conf::FailSafeActions& row,
                         const driver::OutputFailSafe& compiled_row,
                         const std::string& at_start) {
    EXPECT_EQ(word_of(compiled_row.on_shutdown), row.on_shutdown);
    EXPECT_EQ(word_of(compiled_row.on_control_loss), row.on_control_loss);
    EXPECT_EQ(word_of(compiled_row.on_generation_change),
              row.on_generation_change);
    EXPECT_EQ(word_of(compiled_row.at_start), at_start);
}

// The validator's times and count for one output against the compiled ones.
void expect_same_limits(const conf::FailSafeActions& row,
                        const driver::OutputFailSafe& compiled_row) {
    EXPECT_EQ(nanoseconds(row.control_loss_after),
              compiled_row.control_loss_after_ns);
    EXPECT_EQ(nanoseconds(row.failsafe_retry), compiled_row.retry_ns);
    EXPECT_EQ(std::to_string(compiled_row.max_refusals),
              row.failsafe_max_refusals);
    EXPECT_EQ(std::to_string(compiled_row.latch_after), row.latch_after);
    EXPECT_EQ(nanoseconds(row.latch_window), compiled_row.latch_window_ns);
    EXPECT_EQ(nanoseconds(row.latch_clear_after),
              compiled_row.latch_clear_after_ns);
}

// Compiles `file` with the I/O HAL into `compiled`; false, with the
// failure recorded, when it does not compile.
bool compile_corpus(const conf::ExpandedConfig& file,
                    driver::CompiledConfig& compiled) {
    const Clock clock;
    const IoHal hal(clock);
    conf::Diagnostics diagnostics;
    const Status status = driver::compile_config(
        driver::CompileSource{.file = &file}, hal, compiled, diagnostics);
    conf::Report report;
    diagnostics.move_into(report);
    EXPECT_TRUE(status.ok()) << status.message() << "\n"
                             << all_of(report.errors);
    EXPECT_FALSE(compiled.channels.empty());
    return status.ok() && !compiled.channels.empty();
}

// The file's two views of each output, by the output's name.
struct FileViews {
    std::map<std::string, std::string> at_start;
    std::map<std::string, std::string> targets;
};

// One fail-safe row of the file against its compiled output.
void check_row(
    const conf::FailSafeActions& row, const FileViews& views,
    const std::map<std::string, const driver::CompiledOutput*>& by_name) {
    SCOPED_TRACE(row.output);
    const auto found = by_name.find(row.output);
    ASSERT_NE(found, by_name.end());
    // `at_start`, as the validator wrote it on the target's line.
    const auto target = views.targets.find(row.output);
    ASSERT_NE(target, views.targets.end());
    const auto line = views.at_start.find(target->second);
    ASSERT_NE(line, views.at_start.end()) << target->second;
    expect_same_actions(row, found->second->fail_safe, line->second);
    expect_same_limits(row, found->second->fail_safe);
}

void check_corpus_file(const char* name) {
    SCOPED_TRACE(name);
    const Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(corpus_file(name), "io");
    ASSERT_TRUE(file.ok()) << file.status().message();
    driver::CompiledConfig compiled;
    if (!compile_corpus(file.value(), compiled)) {
        return;
    }
    const FileViews views{.at_start = at_start_in(file.value()),
                          .targets = targets_in(file.value())};
    const std::map<std::string, const driver::CompiledOutput*> by_name =
        outputs_by_name(compiled);
    EXPECT_EQ(by_name.size(), file.value().fail_safe.size());
    for (const conf::FailSafeActions& row : file.value().fail_safe) {
        check_row(row, views, by_name);
    }
}

TEST(IoCorpus, EveryPinnedIoFileCompilesAndBothViewsOfEachOutputAgree) {
    for (const char* name : CORPUS) {
        check_corpus_file(name);
    }
}

}  // namespace
}  // namespace scada::io
