// Fuzz target of the I/O HAL's `describe_channels` (configuration schemas
// contract annex B; driver interface conformance test 33; #107). The input
// is an expanded file of `io` (CS 13.3), loaded with scada-conf's reader
// and compiled by the framework's compile step with the I/O HAL, as
// scada-io and its check mode compile it. The seeds are the corpus's pinned
// `io` files. Aborts when a compile that succeeds leaves:
// - a channel or point without its binding;
// - two points of one channel on one line (CF-662), by offset or by name;
// - an output whose target is not a digital output line, or without its
//   `at_start` (CF-642);
// - an output line no output targets (CF-663);
// - a point whose raw kind is not its line's (BOOL of 1 bit, FLOAT of 64);
// - a profile outside B.3, or one whose value at any time is not finite or
//   (but `constant`) outside min..max.

#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/transport.h"
#include "scada/io/binding.h"
#include "scada/io/io_hal.h"
#include "scada/io/profile.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace conf = scada::conf;
namespace driver = scada::driver;
namespace io = scada::io;

constexpr std::int64_t MIN_PERIOD_NS = 10'000'000;
constexpr std::int64_t MAX_PERIOD_NS = 3'600'000'000'000;
constexpr std::uint32_t MAX_LINE = 1023;
// The width of an analog line's raw value, a binary64.
constexpr std::uint8_t FLOAT_WIDTH = 64;

class Clock final : public driver::Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return 0;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return 0;
    }
};

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

void check_profile(const io::Profile& profile, bool digital) {
    if (profile.type != io::ProfileType::CONSTANT) {
        require(profile.period_ns >= MIN_PERIOD_NS &&
                profile.period_ns <= MAX_PERIOD_NS);
        require(profile.phase_ns >= 0 && profile.phase_ns <= profile.period_ns);
        require(std::isfinite(profile.min) && std::isfinite(profile.max) &&
                profile.min < profile.max);
        require(profile.duty > 0 && profile.duty < 1);
    }
    require(std::isfinite(profile.value));
    if (digital) {
        require(profile.type == io::ProfileType::CONSTANT ||
                profile.type == io::ProfileType::SQUARE);
        require(profile.type != io::ProfileType::CONSTANT ||
                profile.value == 0 || profile.value == 1);
        require(profile.type != io::ProfileType::SQUARE ||
                (profile.min == 0 && profile.max == 1));
    }
    // Times across and beyond a period, both ends included.
    for (const std::int64_t elapsed :
         {std::int64_t{0}, profile.period_ns / 3, profile.period_ns - 1,
          profile.period_ns, MAX_PERIOD_NS * 24}) {
        const double value = io::profile_value(profile, elapsed);
        require(std::isfinite(value));
        if (profile.type != io::ProfileType::CONSTANT) {
            require(value >= profile.min && value <= profile.max);
        }
    }
}

// `gpiochip` and one or more digits.
bool numbered_chip(std::string_view chip) {
    constexpr std::string_view PREFIX = "gpiochip";
    return chip.size() > PREFIX.size() && chip.starts_with(PREFIX) &&
           chip.find_first_not_of("0123456789", PREFIX.size()) ==
               std::string_view::npos;
}

void check_channel(const driver::CompiledChannel& channel) {
    const io::ChannelBinding* binding = io::channel_binding(channel);
    require(binding != nullptr);
    // CF-666: a compiled gpio chip is named by its label.
    require(
        binding->backend != io::Backend::GPIO ||
        (!binding->chip.starts_with("/dev/") && !numbered_chip(binding->chip)));
    std::set<std::uint32_t> offsets;
    std::set<std::string> names;
    std::set<std::string> channels;
    for (const driver::CompiledDevice& device : channel.devices) {
        std::vector<bool> targeted(device.points.size(), false);
        for (const driver::CompiledOutput& output : device.outputs) {
            require(output.point < device.points.size());
            const io::PointBinding* line =
                io::point_binding(device.points[output.point]);
            require(line != nullptr && line->digital &&
                    line->direction == io::Direction::OUTPUT);
            require(output.fail_safe.at_start != driver::AtStart::NOT_COMPILED);
            targeted[output.point] = true;
        }
        for (std::size_t index = 0; index < device.points.size(); ++index) {
            const driver::CompiledPoint& point = device.points[index];
            const io::PointBinding* line = io::point_binding(point);
            require(line != nullptr);
            if (line->digital) {
                require(point.rules.raw_kind == driver::RawKind::BOOL &&
                        point.rules.raw_width == 1);
                if (line->line_name.empty()) {
                    require(line->line_offset <= MAX_LINE);
                    require(offsets.insert(line->line_offset).second);
                } else {
                    require(names.insert(line->line_name).second);
                }
                require(line->direction != io::Direction::OUTPUT ||
                        targeted[index]);
            } else {
                require(point.rules.raw_kind == driver::RawKind::FLOAT &&
                        point.rules.raw_width == FLOAT_WIDTH);
                require(!line->analog_channel.empty());
                require(channels.insert(line->analog_channel).second);
            }
            if (binding->backend == io::Backend::SIMULATOR &&
                line->direction != io::Direction::OUTPUT) {
                check_profile(line->profile, line->digital);
            }
        }
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    std::string text;
    text.reserve(size);
    for (const std::uint8_t byte : std::span(data, size)) {
        text.push_back(static_cast<char>(byte));
    }
    scada::Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(text, "io");
    if (!file.ok()) {
        return 0;
    }
    const Clock clock;
    const io::IoHal hal(clock);
    driver::CompiledConfig compiled;
    conf::Diagnostics errors;
    const scada::Status status = driver::compile_config(
        driver::CompileSource{.file = &file.value()}, hal, compiled, errors);
    if (!status.ok()) {
        return 0;
    }
    for (const driver::CompiledChannel& channel : compiled.channels) {
        check_channel(channel);
    }
    return 0;
}
