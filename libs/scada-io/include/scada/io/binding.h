#ifndef SCADA_IO_BINDING_H
#define SCADA_IO_BINDING_H

// The `io` keys of configuration schemas contract annex B (0.26), compiled
// by `IoHal::describe_channels` into the channel's and each point's
// ProtocolData (driver interface contract 13.5; #107, D-305). Read on the
// scan thread once compiled: plain values, nothing that allocates.

#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"
#include "scada/io/profile.h"

#include <cstdint>
#include <optional>
#include <string>

namespace scada::io {

// B.1 `backend`.
enum class Backend : std::uint8_t { SIMULATOR = 1, GPIO, IIO };

// B.1 `scan`.
enum class Scan : std::uint8_t { AUTO = 1, EVERY_CYCLE, HELPER };

// B.2 `direction`.
enum class Direction : std::uint8_t { INPUT = 1, OUTPUT };

// B.2 `bias`.
enum class Bias : std::uint8_t { NONE = 1, PULL_UP, PULL_DOWN };

// A channel's keys (B.1).
struct ChannelBinding final : driver::ProtocolData {
    Backend backend = Backend::SIMULATOR;
    std::string chip;    // `gpio`: the chip's label
    std::string device;  // `iio`: the device's name
    Scan scan = Scan::AUTO;
    // The scan period of the configuration the channel is opened with
    // (`process_settings.scan_period`, D-317), for the record of a debounce
    // in the decode (D-350). A live re-time keeps the running compiled
    // channel, so this is not the period the scan runs at after one.
    std::int64_t scan_period_ns = driver::DEFAULT_SCAN_PERIOD_NS;
};

// A point's keys (B.2, B.3). A digital line (`line`) or an analog input
// (`channel`); never both.
struct PointBinding final : driver::ProtocolData {
    bool digital = true;
    // `line` by its offset, or by its name when `line_name` is not empty.
    std::uint32_t line_offset = 0;
    std::string line_name;
    // `channel`: an analog input's IIO channel, or the simulator's.
    std::string analog_channel;
    Direction direction = Direction::INPUT;
    bool active_low = false;
    Bias bias = Bias::NONE;
    std::int64_t debounce_ns = 0;
    std::int64_t filter_ns = 0;
    std::optional<double> clamp_min;
    std::optional<double> clamp_max;
    // `backend: simulator` only (B.3): an input's profile; `constant` 0
    // when none is given.
    Profile profile;
};

// The binding `describe_channels` compiled for `channel` or `point`; null
// for one it did not compile.
[[nodiscard]] const ChannelBinding* channel_binding(
    const driver::CompiledChannel& channel) noexcept;
[[nodiscard]] const PointBinding* point_binding(
    const driver::CompiledPoint& point) noexcept;

}  // namespace scada::io

#endif  // SCADA_IO_BINDING_H
