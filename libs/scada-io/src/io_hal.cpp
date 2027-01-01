#include "scada/io/io_hal.h"

#include "describe.h"
#include "gpio_backend.h"
#include "handover.h"
#include "iio_backend.h"
#include "open_level.h"
#include "scada/common/cpu_relax.h"
#include "scada/common/log.h"
#include "scada/common/mapped_region.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"
#include "scada/io/binding.h"
#include "scada/io/debounce.h"
#include "scada/io/files_estimate.h"
#include "scada/io/gpio_kernel.h"
#include "scada/io/iio_sysfs.h"
#include "scada/io/profile.h"
#include "scada/io/sim_command.h"
#include "scada/io/sim_state.h"
#include "simulator.h"

#include <sys/resource.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io {

namespace {

using driver::CompiledChannel;
using driver::CompiledDevice;
using driver::CompiledOutput;
using driver::CompiledPoint;
using driver::HalChannelState;
using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;

// A point with no line in the shared state: an output never written, an
// input never overridden.
constexpr std::uint32_t NO_LINE = UINT32_MAX;
// RLIM_INFINITY, which the C library defines with a C-style cast.
constexpr rlim_t NO_RLIMIT = ~rlim_t{0};
constexpr std::int64_t NS_PER_MS = 1'000'000;
// The REMEDY of a record of an open answered REFUSED (13.5; #675).
constexpr std::string_view REFUSED_REMEDY =
    "fix the configuration or the unit, then commit or restart scada-io";

// The record's note when a duration debounced in the decode is shorter than
// the scan period (D-350, the committee's Q6).
constexpr std::string_view DEBOUNCE_BELOW_SCAN =
    "a debounce shorter than the scan period: bounces shorter than the scan "
    "period are not seen";

// A simulator channel: the time of the open, which `t` of B.3 counts from,
// and its lines. Without `SCADA_IO_SIM_STATE`, the level of each output
// line in the process's own memory, by the point's index within the
// channel; with it, the shared state, the channel's index there and each
// point's line (DI 14).
struct SimulatorChannel final : HalChannelState {
    std::int64_t opened_ns = 0;
    std::vector<std::uint8_t> levels;
    std::shared_ptr<const sim::SimState> shared;
    std::uint32_t shared_channel = 0;
    sim::SimWriter writer = sim::SimWriter::IO;  // the report's, from the HAL
    std::vector<std::uint32_t> line_of_point;
    // Each digital input's debounce, by the point's index: a simulator has
    // no kernel, so every `debounce` is done in the decode (DI 13.1; the
    // committee's Q5 on #524, D-350). Sized at the open.
    std::vector<LineDebounce> debounce;
    // What `release_lines` made ready for `reconfigure_channel`: the channel
    // as `next` has it, its REPLACE outputs not placed yet. Null but between
    // the two.
    std::unique_ptr<SimulatorChannel> prepared;
    // By the point's index: the level the open or the last hand-over found
    // on each output line it holds (DI 13.5; D-411).
    std::vector<driver::LineLevel> found;
};

// The level of each line of the channel now, by its place there; empty
// without the shared state. A line no write reached yet is low (D-307).
std::vector<bool> shared_levels(const SimulatorChannel& lines) {
    std::vector<bool> levels;
    if (lines.shared != nullptr) {
        for (const sim::SimLevel& each :
             lines.shared->levels(lines.shared_channel)) {
            levels.push_back(each.level.value_or(false));
        }
    }
    return levels;
}

// Each digital input of an enabled device with a `debounce` gets its
// debounce in the decode; the others pass their samples as they are.
void debounce_inputs(const CompiledChannel& channel, SimulatorChannel& lines) {
    std::size_t points = 0;
    for (const CompiledDevice& device : channel.devices) {
        points += device.points.size();
    }
    lines.debounce.assign(points, LineDebounce{});
    std::size_t index = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledPoint& point : device.points) {
            const PointBinding* binding = point_binding(point);
            if (device.enabled && binding != nullptr && binding->digital &&
                binding->direction == Direction::INPUT) {
                lines.debounce[index] = LineDebounce(binding->debounce_ns);
            }
            ++index;
        }
    }
}

// The key that names a point's line in the shared state: a `line`'s name,
// or else its offset in decimal; an analog input's `channel`.
std::string line_key(const PointBinding& binding) {
    if (!binding.digital) {
        return binding.analog_channel;
    }
    return binding.line_name.empty() ? std::to_string(binding.line_offset)
                                     : binding.line_name;
}

// The point's line in the shared state, NO_LINE if the point has none.
SCADA_RT std::uint32_t shared_line(const SimulatorChannel& lines,
                                   std::uint32_t point) noexcept {
    return point < lines.line_of_point.size() ? lines.line_of_point[point]
                                              : NO_LINE;
}

// The shared state's settings that come before every call: FAILED if the
// tool made every call fail, else the call's delay, waited by reading the
// clock (13.3's one system call) so that a call takes the time the tool set
// (13.1's slow call). Nothing without the shared state.
SCADA_RT HalStatus before_call(const SimulatorChannel& lines, sim::Call call,
                               const driver::Clock& clock) noexcept {
    if (lines.shared == nullptr) {
        return HalStatus::OK;
    }
    if (lines.shared->calls_failed(lines.shared_channel)) {
        return HalStatus::FAILED;
    }
    const std::int64_t delay_ns =
        std::int64_t{lines.shared->delay_ms(lines.shared_channel, call)} *
        NS_PER_MS;
    if (delay_ns > 0) {
        const std::int64_t until = clock.monotonic_ns() + delay_ns;
        while (clock.monotonic_ns() < until) {
            cpu_relax();
        }
    }
    return HalStatus::OK;
}

// The level on the wire of a digital line for the point's `level`: its
// inverse where the line is `active_low`, as the kernel inverts a gpio
// line on reads and writes alike (#664). An analog point is not inverted.
SCADA_RT bool on_wire(const PointBinding* binding, bool level) noexcept {
    return binding != nullptr && binding->digital && binding->active_low
               ? !level
               : level;
}

// The point at `index` within `channel` (13.5: the channel's devices in
// order, then each device's points); null past the last, and for a point of
// a disabled device, whose lines are not requested (3.5).
SCADA_RT const CompiledPoint* point_at(const CompiledChannel& channel,
                                       std::uint32_t index) noexcept {
    std::size_t rest = index;
    for (const CompiledDevice& device : channel.devices) {
        if (rest < device.points.size()) {
            return device.enabled ? &device.points[rest] : nullptr;
        }
        rest -= device.points.size();
    }
    return nullptr;
}

SCADA_RT bool simulated(const CompiledChannel& channel) noexcept {
    const ChannelBinding* binding = channel_binding(channel);
    return binding != nullptr && binding->backend == Backend::SIMULATOR;
}

SCADA_RT bool on_gpio(const CompiledChannel& channel) noexcept {
    const ChannelBinding* binding = channel_binding(channel);
    return binding != nullptr && binding->backend == Backend::GPIO;
}

SCADA_RT bool on_iio(const CompiledChannel& channel) noexcept {
    const ChannelBinding* binding = channel_binding(channel);
    return binding != nullptr && binding->backend == Backend::IIO;
}

// The writes of either call: each level stored, REFUSED for a write that
// names no output line of the channel; with the shared state, each also
// reported, and REFUSED, reported as refused, if the tool set its line to
// refuse.
SCADA_RT HalStatus store(const CompiledChannel& channel, HalChannelState& state,
                         std::span<const HalWrite> writes,
                         std::span<HalWriteResult> results, sim::Call call,
                         const driver::Clock& clock) noexcept {
    auto* lines = dynamic_cast<SimulatorChannel*>(&state);
    if (lines == nullptr || !simulated(channel) ||
        results.size() != writes.size()) {
        return HalStatus::FAILED;
    }
    if (const HalStatus before = before_call(*lines, call, clock);
        before != HalStatus::OK) {
        return before;
    }
    for (std::size_t each = 0; each < writes.size(); ++each) {
        const HalWrite& write = writes[each];
        const CompiledPoint* point = point_at(channel, write.point);
        const PointBinding* line =
            point != nullptr ? point_binding(*point) : nullptr;
        if (line == nullptr || !line->digital ||
            line->direction != Direction::OUTPUT ||
            write.point >= lines->levels.size()) {
            results[each] = HalWriteResult::REFUSED;
            continue;
        }
        // The pattern: a list's fixed value and every fail-safe value carry
        // nothing else (8.4, `fail_safe_raw`).
        // The level on the wire: an `active_low` line inverted (#664).
        const bool level = on_wire(line, (write.value.pattern & 1U) != 0);
        if (lines->shared != nullptr) {
            bool refused = false;
            const std::uint32_t shared = shared_line(*lines, write.point);
            if (shared == NO_LINE ||
                !lines->shared->write(lines->shared_channel, shared, call,
                                      level, clock.monotonic_ns(),
                                      lines->writer, refused) ||
                refused) {
                results[each] = HalWriteResult::REFUSED;
                continue;
            }
        }
        lines->levels[write.point] = static_cast<std::uint8_t>(level);
        results[each] = HalWriteResult::OK;
    }
    return HalStatus::OK;
}

// The output's level on the wire for an open of `kind`: the rule every
// backend shares (`detail::level_at_start`), inverted where the line is
// `active_low`, its safe state's meaning kept (#664). The kernel does that for
// a `gpio` line, so its backend takes the rule's level as it is.
std::optional<bool> wire_at_start(const CompiledDevice& device,
                                  const CompiledOutput& output,
                                  driver::OpenKind kind, std::size_t first,
                                  std::size_t points,
                                  std::size_t& index) noexcept {
    const std::optional<bool> level =
        detail::level_at_start(device, output, kind, first, points, index);
    return level.has_value()
               ? std::optional(on_wire(
                     point_binding(device.points[output.point]), *level))
               : std::nullopt;
}

// In the shared state, each `safe` output whose line the tool set to
// refuse: the attempt is reported, refused, and nothing is stored. True if
// there was one: the open then fails (DI 13.5: the safe level is part of
// the line request, so a refused one is an open not made).
bool refused_at_start(const CompiledChannel& channel, driver::OpenKind kind,
                      const SimulatorChannel& lines,
                      const driver::Clock& clock) noexcept {
    bool any = false;
    std::size_t first = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledOutput& output : device.outputs) {
            std::size_t index = 0;
            const std::optional<bool> level = wire_at_start(
                device, output, kind, first, lines.levels.size(), index);
            const std::uint32_t line =
                shared_line(lines, static_cast<std::uint32_t>(index));
            if (!level || line == NO_LINE ||
                !lines.shared->refuses(lines.shared_channel, line)) {
                continue;
            }
            bool refused = false;
            (void)lines.shared->write(
                lines.shared_channel, line, sim::Call::SAFE, *level,
                clock.monotonic_ns(), lines.writer, refused);
            any = true;
        }
        first += device.points.size();
    }
    return any;
}

// The level found on the line of `output`, held as it is, at `index` of
// `lines`: `now` is `shared_levels`. Nothing for a line not requested.
void note_found(const CompiledDevice& device, const CompiledOutput& output,
                std::size_t index, const std::vector<bool>& now,
                SimulatorChannel& lines) noexcept {
    if (!device.enabled || !driver::requests_line(output) ||
        index >= lines.found.size()) {
        return;
    }
    bool high = lines.levels[index] != 0;
    if (lines.shared != nullptr) {
        const std::uint32_t line =
            shared_line(lines, static_cast<std::uint32_t>(index));
        if (line >= now.size()) {
            return;
        }
        high = now[line];
        lines.levels[index] = static_cast<std::uint8_t>(high);
    }
    // As a write's value, so inverted where the line is `active_low`, as the
    // kernel gives a `gpio` line's (#664).
    high = on_wire(point_binding(device.points[output.point]), high);
    lines.found[index] =
        high ? driver::LineLevel::HIGH : driver::LineLevel::LOW;
}

// Each output's `at_start`: `safe` at its safe state; `hold` keeps the
// level found, 0 in a channel's fresh private memory. In the shared state a
// safe level is a SAFE write, reported, so that a test sees it placed.
// False at the first placement the shared state refused, with no line
// placed after it: the tool can set a line to refuse between
// `refused_at_start` and this write, and the write's own result is what
// counts (the lead's note on PR 479; D-307). The open then fails.
[[nodiscard]] bool place_at_start(const CompiledChannel& channel,
                                  driver::OpenKind kind,
                                  SimulatorChannel& lines,
                                  const driver::Clock& clock) {
    lines.found.assign(lines.levels.size(), driver::LineLevel::NOT_KNOWN);
    const std::vector<bool> now = shared_levels(lines);
    std::size_t first = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledOutput& output : device.outputs) {
            std::size_t index = 0;
            const std::optional<bool> level = wire_at_start(
                device, output, kind, first, lines.levels.size(), index);
            if (!level) {
                note_found(device, output, index, now, lines);
                continue;
            }
            lines.levels[index] = static_cast<std::uint8_t>(*level);
            const std::uint32_t line =
                shared_line(lines, static_cast<std::uint32_t>(index));
            bool refused = false;
            if (lines.shared != nullptr && line != NO_LINE) {
                (void)lines.shared->write(
                    lines.shared_channel, line, sim::Call::SAFE, *level,
                    clock.monotonic_ns(), lines.writer, refused);
                if (refused) {
                    return false;
                }
            }
        }
        first += device.points.size();
    }
    return true;
}

// Each point's line in the shared state of `lines`, for `channel`, into
// `lines.line_of_point`: NO_LINE for a point of a disabled device, whose
// lines are not looked for (3.5), and for the line of an output that is not
// requested (13.4). False for a point whose key names no line there.
[[nodiscard]] bool shared_lines(const CompiledChannel& channel,
                                SimulatorChannel& lines) {
    lines.line_of_point.clear();
    for (const CompiledDevice& device : channel.devices) {
        for (std::uint32_t point = 0; point < device.points.size(); ++point) {
            const PointBinding* binding =
                device.enabled && !driver::leaves_line_out(device, point)
                    ? point_binding(device.points[point])
                    : nullptr;
            std::uint32_t line = NO_LINE;
            if (binding != nullptr) {
                const std::optional<std::uint32_t> found =
                    lines.shared->find_line(lines.shared_channel,
                                            line_key(*binding));
                if (!found) {
                    return false;
                }
                line = *found;
            }
            lines.line_of_point.push_back(line);
        }
    }
    return true;
}

// At a hand-over (D-404), each output of `channel` whose line is REPLACE:
// placed by its `at_start` as a START open places it. False at the first
// placement the shared state refused.
[[nodiscard]] bool place_replaced(const CompiledChannel& channel,
                                  std::span<const driver::LineChange> changes,
                                  SimulatorChannel& lines,
                                  const driver::Clock& clock) {
    lines.found.assign(lines.levels.size(), driver::LineLevel::NOT_KNOWN);
    const std::vector<bool> now = shared_levels(lines);
    std::size_t first = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledOutput& output : device.outputs) {
            std::size_t index = 0;
            const std::optional<bool> level =
                wire_at_start(device, output, driver::OpenKind::START, first,
                              lines.levels.size(), index);
            if (index >= changes.size() ||
                changes[index].kind != driver::LineChangeKind::REPLACE) {
                continue;
            }
            if (!level) {
                note_found(device, output, index, now, lines);
                continue;
            }
            lines.levels[index] = static_cast<std::uint8_t>(*level);
            const std::uint32_t line =
                shared_line(lines, static_cast<std::uint32_t>(index));
            bool refused = false;
            if (lines.shared != nullptr && line != NO_LINE) {
                (void)lines.shared->write(
                    lines.shared_channel, line, sim::Call::SAFE, *level,
                    clock.monotonic_ns(), lines.writer, refused);
                if (refused) {
                    return false;
                }
            }
        }
        first += device.points.size();
    }
    return true;
}

// The state of a channel for `next`, into `fresh`, from `lines`, opened for
// the configuration `changes` compares it with: each line kept has its level
// and its debounce. False if a line of `next` is not in the shared state.
// May throw std::bad_alloc.
[[nodiscard]] bool carry_over(const CompiledChannel& next,
                              std::span<const driver::LineChange> changes,
                              const SimulatorChannel& lines,
                              SimulatorChannel& fresh) {
    fresh.shared = lines.shared;
    fresh.shared_channel = lines.shared_channel;
    fresh.writer = lines.writer;
    if (fresh.shared != nullptr && !shared_lines(next, fresh)) {
        return false;
    }
    fresh.levels.assign(changes.size(), 0);
    debounce_inputs(next, fresh);
    for (std::size_t index = 0; index < changes.size(); ++index) {
        const driver::LineChange& change = changes[index];
        if (change.kind == driver::LineChangeKind::REPLACE ||
            change.old_point >= lines.levels.size()) {
            continue;
        }
        fresh.levels[index] = lines.levels[change.old_point];
        if (change.old_point < lines.debounce.size()) {
            // SAME: as it was; RECONFIGURE: its state, the stable level and
            // a change pending, with the new duration.
            const LineDebounce& was = lines.debounce[change.old_point];
            fresh.debounce[index] =
                change.kind == driver::LineChangeKind::SAME
                    ? was
                    : was.with_period(fresh.debounce[index].period_ns());
        }
    }
    return true;
}

}  // namespace

std::optional<bool> detail::simulator_level(const HalChannelState& state,
                                            std::uint32_t point) noexcept {
    const auto* lines = dynamic_cast<const SimulatorChannel*>(&state);
    if (lines == nullptr || point >= lines->levels.size()) {
        return std::nullopt;
    }
    return lines->levels[point] != 0;
}

const ChannelBinding* channel_binding(
    const driver::CompiledChannel& channel) noexcept {
    return dynamic_cast<const ChannelBinding*>(channel.protocol.get());
}

const PointBinding* point_binding(const driver::CompiledPoint& point) noexcept {
    return dynamic_cast<const PointBinding*>(point.protocol.get());
}

IoHal::IoHal(const driver::Clock& clock, Logger* logger, sim::SimWriter writer,
             const gpio::Kernel* gpio, const iio::Sysfs* iio) noexcept
    : clock_(&clock),
      logger_(logger),
      writer_(writer),
      gpio_(gpio),
      iio_(iio != nullptr ? iio : &iio::system_sysfs()) {
#if SCADA_IO_GPIO_V2
    if (gpio_ == nullptr) {
        gpio_ = &gpio::system_kernel();
    }
#endif
}

IoHal::IoHal(const driver::Clock& clock, CheckMode /*check*/) noexcept
    : IoHal(clock, nullptr) {
    checking_ = true;
}

Status IoHal::admit(const driver::CompiledConfig* running,
                    const driver::CompiledConfig& next) const noexcept {
    std::uint64_t limit = files_limit_;
    if (limit == 0) {
        rlimit files{};
        limit = ::getrlimit(RLIMIT_NOFILE, &files) == 0 &&
                        files.rlim_cur != NO_RLIMIT
                    ? static_cast<std::uint64_t>(files.rlim_cur)
                    : std::numeric_limits<std::uint64_t>::max();
    }
    try {
        const std::uint64_t needed = total(estimate_files(running, next));
        if (needed <= limit) {
            return {};
        }
        const std::string estimate = std::to_string(needed);
        const std::string allowed = std::to_string(limit);
        if (logger_ != nullptr) {
            logger_->log(LogLevel::ERROR,
                         "the configuration needs more file descriptors than "
                         "the process may hold",
                         {{"MESSAGE_ID", "io-files-short"},
                          {"ESTIMATE", estimate},
                          {"LIMIT", allowed},
                          {"FIRST", running == nullptr ? "yes" : "no"}});
        }
        // ESTIMATE and LIMIT are in the record above; the refusal's reason
        // names it.
        return {StatusCode::RESOURCE_EXHAUSTED,
                "io-files-short: the configuration needs more file "
                "descriptors than the limit"};
    } catch (const std::bad_alloc&) {
        if (logger_ != nullptr) {
            logger_->log(LogLevel::WARNING,
                         "the file descriptors were not estimated: out of "
                         "memory",
                         {{"MESSAGE_ID", "io-files-not-estimated"}});
        }
        return {};
    }
}

Status IoHal::describe_channels(const driver::DriverConfig& config,
                                driver::CompiledConfig& out,
                                driver::ConfigErrors& errors) const noexcept {
    try {
        return detail::describe(config, out, errors, checking_);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

void IoHal::refuse(const CompiledChannel& channel,
                   std::string_view why) const noexcept {
    if (logger_ != nullptr) {
        logger_->log(LogLevel::ERROR, "simulator state: channel not opened",
                     {{"MESSAGE_ID", "io-sim-channel-not-opened"},
                      {"CHANNEL", channel.name},
                      {"REASON", why}});
    }
}

HalStatus IoHal::open_shared(const CompiledChannel& channel,
                             driver::OpenKind kind,
                             std::unique_ptr<HalChannelState>& state,
                             const std::string& path) const noexcept {
    try {
        if (shared_ == nullptr) {
            Result<sim::SimState> opened =
                sim::SimState::open(path, MapAccess::READ_WRITE);
            if (!opened.ok()) {
                refuse(channel, opened.status().message());
                return HalStatus::FAILED;
            }
            if (const Status locked = opened.value().lock(); !locked.ok()) {
                refuse(channel, locked.message());
                return HalStatus::FAILED;
            }
            shared_ =
                std::make_shared<sim::SimState>(std::move(opened).value());
        }
        const std::optional<std::uint32_t> index =
            shared_->find_channel(channel.name);
        if (!index) {
            // The configuration names what the state does not hold (#675).
            refuse(channel, "no channel of this name");
            return HalStatus::REFUSED;
        }
        if (const sim::OpenFault fault = shared_->open_fault(*index);
            fault != sim::OpenFault::NONE) {
            // The tool's doing: the opener records the open's outcome.
            switch (fault) {
                case sim::OpenFault::ABSENT:
                    return HalStatus::ABSENT;
                case sim::OpenFault::REFUSED:
                    return HalStatus::REFUSED;  // #675
                case sim::OpenFault::NONE:
                case sim::OpenFault::FAILED:
                    break;
            }
            return HalStatus::FAILED;
        }
        auto lines = std::make_unique<SimulatorChannel>();
        lines->shared = shared_;
        lines->shared_channel = *index;
        if (!shared_lines(channel, *lines)) {
            refuse(channel, "no line of a point's key");
            return HalStatus::REFUSED;
        }
        lines->writer = writer_;
        lines->levels.assign(lines->line_of_point.size(), 0);
        debounce_inputs(channel, *lines);
        if (refused_at_start(channel, kind, *lines, *clock_)) {
            // The tool's doing, as an open fault: the opener records it.
            return HalStatus::FAILED;
        }
        if (!place_at_start(channel, kind, *lines, *clock_)) {
            // Refused after the check above: FAILED as well, never OK with a
            // safe level ignored.
            return HalStatus::FAILED;
        }
        lines->opened_ns = clock_->monotonic_ns();
        state = std::move(lines);
    } catch (const std::bad_alloc&) {
        return HalStatus::FAILED;  // nothing was requested
    }
    return HalStatus::OK;
}

#if SCADA_IO_GPIO_V2
void IoHal::note_decode(const CompiledChannel& channel,
                        const detail::GpioOpened& opened) const {
    if (opened.decode_points.empty()) {
        gpio_decodes_.erase(channel.name);
        return;
    }
    // Once per change of the reason and points, not at every reopen.
    std::string& last = gpio_decodes_[channel.name];
    std::string now = opened.decode_reason + "|" + opened.decode_points;
    if (last == now) {
        return;
    }
    last = std::move(now);
    if (logger_ == nullptr) {
        return;
    }
    const ChannelBinding* binding = channel_binding(channel);
    const std::int64_t scan_ns = binding != nullptr
                                     ? binding->scan_period_ns
                                     : driver::DEFAULT_SCAN_PERIOD_NS;
    const std::string scan = std::to_string(scan_ns / NS_PER_MS) + "ms";
    if (opened.decode_below_scan) {
        logger_->log(LogLevel::NOTICE, "gpio debounce in the decode",
                     {{"MESSAGE_ID", "io-gpio-debounce-in-decode"},
                      {"CHANNEL", channel.name},
                      {"POINTS", opened.decode_points},
                      {"REASON", opened.decode_reason},
                      {"PERIOD", opened.decode_periods},
                      {"SCAN_PERIOD", scan},
                      {"NOTE", DEBOUNCE_BELOW_SCAN}});
    } else {
        logger_->log(LogLevel::NOTICE, "gpio debounce in the decode",
                     {{"MESSAGE_ID", "io-gpio-debounce-in-decode"},
                      {"CHANNEL", channel.name},
                      {"POINTS", opened.decode_points},
                      {"REASON", opened.decode_reason},
                      {"PERIOD", opened.decode_periods},
                      {"SCAN_PERIOD", scan}});
    }
}
#endif

HalStatus IoHal::open_gpio(
    const CompiledChannel& channel, driver::OpenKind kind,
    std::unique_ptr<HalChannelState>& state) const noexcept {
#if SCADA_IO_GPIO_V2
    const detail::GpioOpened opened =
        detail::gpio_open(*gpio_, channel, kind, state);
    try {
        if (!opened.unserved_output.empty()) {
            note_unserved(channel, opened);
            return opened.status;
        }
        note_open(channel, opened.status, "gpio", opened.reason, opened.points);
        if (opened.status == HalStatus::OK) {
            note_decode(channel, opened);
        }
    } catch (const std::bad_alloc&) {
        // The record is lost; the outcome stands.
        return opened.status;
    }
    return opened.status;
#else
    (void)channel;
    (void)kind;
    (void)state;
    return HalStatus::FAILED;  // the backend is not in this build
#endif
}

#if SCADA_IO_GPIO_V2
void IoHal::note_unserved(const CompiledChannel& channel,
                          const detail::GpioOpened& refused) const {
    if (!new_reason(channel, refused.reason) || logger_ == nullptr) {
        return;
    }
    std::vector<LogField> fields{{"MESSAGE_ID", "io-outputs-not-served"},
                                 {"OUTPUT", refused.unserved_output},
                                 {"CHANNEL", channel.name},
                                 {"REASON", refused.reason}};
    if (refused.status == HalStatus::REFUSED) {
        fields.push_back({"REMEDY", REFUSED_REMEDY});  // #675
    }
    logger_->log(LogLevel::ERROR,
                 "an output of this channel is not served: its lines are not "
                 "driven",
                 fields);
}
#endif

bool IoHal::new_reason(const CompiledChannel& channel, std::string now) const {
    std::string& last = open_reasons_[channel.name];
    if (last == now) {
        return false;
    }
    last = std::move(now);
    return true;
}

void IoHal::note_open(const CompiledChannel& channel, HalStatus status,
                      std::string_view backend, const std::string& reason,
                      const std::string& points) const {
    if (status == HalStatus::OK) {
        open_reasons_.erase(channel.name);
        return;
    }
    // Once per change of the reason, not at every retry (13.5).
    if (!new_reason(channel, reason + "|" + points) || logger_ == nullptr) {
        return;
    }
    const std::string message = std::string(backend) + " channel not opened";
    const std::string message_id =
        "io-" + std::string(backend) + "-channel-not-opened";
    // REFUSED (#675) is no passing trouble: an ERROR, once, with its remedy.
    const bool refused = status == HalStatus::REFUSED;
    const LogLevel level = refused ? LogLevel::ERROR : LogLevel::WARNING;
    std::vector<LogField> fields{{"MESSAGE_ID", message_id},
                                 {"CHANNEL", channel.name},
                                 {"REASON", reason}};
    if (!points.empty()) {
        fields.push_back({"POINTS", points});
    }
    if (refused) {
        fields.push_back({"REMEDY", REFUSED_REMEDY});
    }
    logger_->log(level, message, fields);
}

HalStatus IoHal::open_iio(
    const CompiledChannel& channel,
    std::unique_ptr<HalChannelState>& state) const noexcept {
    const detail::IioOpened opened = detail::iio_open(*iio_, channel, state);
    try {
        note_open(channel, opened.status, "iio", opened.reason, opened.points);
    } catch (const std::bad_alloc&) {
        // The record is lost; the outcome stands.
        return opened.status;
    }
    return opened.status;
}

HalStatus IoHal::open_channel(
    const CompiledChannel& channel, driver::OpenKind kind,
    std::unique_ptr<HalChannelState>& state) const noexcept {
    if (on_gpio(channel)) {
        return open_gpio(channel, kind, state);
    }
    if (on_iio(channel)) {
        return open_iio(channel,
                        state);  // inputs only: the kind changes nothing
    }
    if (!simulated(channel)) {
        return HalStatus::FAILED;  // its backend is not in this build
    }
    // Read here only, for a simulator channel, off the scan thread (DI 14).
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the main thread's call; no thread of a service sets the environment
    const char* const path = std::getenv(SIM_STATE_VARIABLE);
    if (path != nullptr && *path != '\0') {
        try {
            return open_shared(channel, kind, state, std::string(path));
        } catch (const std::bad_alloc&) {
            return HalStatus::FAILED;
        }
    }
    try {
        auto lines = std::make_unique<SimulatorChannel>();
        std::size_t points = 0;
        for (const CompiledDevice& device : channel.devices) {
            points += device.points.size();
        }
        lines->levels.assign(points, 0);
        debounce_inputs(channel, *lines);
        // Private memory refuses nothing.
        (void)place_at_start(channel, kind, *lines, *clock_);
        lines->opened_ns = clock_->monotonic_ns();
        state = std::move(lines);
    } catch (const std::bad_alloc&) {
        return HalStatus::FAILED;  // nothing was requested
    }
    return HalStatus::OK;
}

void IoHal::close_channel(const CompiledChannel& channel,
                          HalChannelState& state) const noexcept {
    if (on_iio(channel)) {
        detail::iio_close(state);  // the attributes are closed
        return;
    }
#if SCADA_IO_GPIO_V2
    if (on_gpio(channel)) {
        detail::gpio_close(state);  // the lines are released
        return;
    }
#else
    (void)channel;
    (void)state;
#endif
    // A simulator's private memory goes with the state, which the framework
    // frees.
}

void IoHal::classify_change(const CompiledChannel& old,
                            const CompiledChannel& next,
                            std::span<driver::LineChange> out) const noexcept {
    detail::classify_lines(old, next, out);
}

bool IoHal::reconfigures(const CompiledChannel& old,
                         const CompiledChannel& next) const noexcept {
#if SCADA_IO_GPIO_V2
    if (on_gpio(old) && on_gpio(next)) {
        return true;
    }
#endif
    return simulated(old) && simulated(next);
}

#if SCADA_IO_GPIO_V2
HalStatus IoHal::note_hand_over(
    const CompiledChannel& next,
    const detail::GpioOpened& outcome) const noexcept {
    if (outcome.status == HalStatus::OK) {
        try {
            if (!outcome.decode_points.empty()) {
                note_decode(next, outcome);
            }
        } catch (const std::bad_alloc&) {
            return HalStatus::OK;  // the record is lost; the outcome stands
        }
        return HalStatus::OK;
    }
    if (!outcome.unserved_output.empty()) {
        try {
            // The fallback's open is refused for the same reason, and then
            // adds no record.
            note_unserved(next, outcome);
        } catch (const std::bad_alloc&) {
            return outcome.status;  // the record is lost; the outcome stands
        }
        // REFUSED (#675): no line was released, and no fallback is counted.
        return outcome.status == HalStatus::REFUSED ? HalStatus::REFUSED
                                                    : HalStatus::FAILED;
    }
    if (logger_ != nullptr) {
        const std::string_view message = "gpio channel not handed over";
        const std::string_view message_id = "io-gpio-channel-not-handed-over";
        if (outcome.points.empty()) {
            logger_->log(LogLevel::WARNING, message,
                         {{"MESSAGE_ID", message_id},
                          {"CHANNEL", next.name},
                          {"REASON", outcome.reason}});
        } else {
            logger_->log(LogLevel::WARNING, message,
                         {{"MESSAGE_ID", message_id},
                          {"CHANNEL", next.name},
                          {"REASON", outcome.reason},
                          {"POINTS", outcome.points}});
        }
    }
    // ABSENT, a chip or a line that is not there, is a hand-over's FAILED;
    // REFUSED stays REFUSED (13.5; #675).
    return outcome.status == HalStatus::REFUSED ? HalStatus::REFUSED
                                                : HalStatus::FAILED;
}
#endif

HalStatus IoHal::release_lines(const CompiledChannel& old,
                               const CompiledChannel& next,
                               std::span<const driver::LineChange> changes,
                               HalChannelState& state) const noexcept {
#if SCADA_IO_GPIO_V2
    if (on_gpio(old) && on_gpio(next)) {
        return note_hand_over(next, detail::gpio_release(next, changes, state));
    }
#endif
    auto* const lines = dynamic_cast<SimulatorChannel*>(&state);
    if (lines == nullptr || !simulated(old) || !simulated(next) ||
        changes.size() != detail::points_of(next)) {
        return HalStatus::FAILED;
    }
    try {
        // Built aside, and kept for `reconfigure_channel`: a FAILED leaves
        // `state` as it was. A simulated line has no holder, so nothing is
        // released.
        auto fresh = std::make_unique<SimulatorChannel>();
        if (!carry_over(next, changes, *lines, *fresh)) {
            return HalStatus::FAILED;
        }
        lines->prepared = std::move(fresh);
    } catch (const std::bad_alloc&) {
        return HalStatus::FAILED;
    }
    return HalStatus::OK;
}

HalStatus IoHal::reconfigure_channel(
    const CompiledChannel& old, const CompiledChannel& next,
    std::span<const driver::LineChange> changes,
    HalChannelState& state) const noexcept {
#if SCADA_IO_GPIO_V2
    if (on_gpio(old) && on_gpio(next)) {
        // REFUSED is release_lines' answer only (13.5; #675).
        const HalStatus status =
            note_hand_over(next, detail::gpio_reconfigure(state));
        return status == HalStatus::REFUSED ? HalStatus::FAILED : status;
    }
#endif
    auto* const lines = dynamic_cast<SimulatorChannel*>(&state);
    if (lines == nullptr || !simulated(old) || !simulated(next)) {
        return HalStatus::FAILED;
    }
    // Taken, so that a second call finds none.
    const std::unique_ptr<SimulatorChannel> fresh = std::move(lines->prepared);
    if (fresh == nullptr || changes.size() != fresh->levels.size()) {
        return HalStatus::FAILED;
    }
    // A placement the shared state refuses may follow others it took, so on
    // that FAILED the levels are not known (DI 13.5).
    try {
        if (!place_replaced(next, changes, *fresh, *clock_)) {
            return HalStatus::FAILED;
        }
    } catch (const std::bad_alloc&) {
        return HalStatus::FAILED;  // the levels found are read first
    }
    lines->levels = std::move(fresh->levels);
    lines->line_of_point = std::move(fresh->line_of_point);
    lines->debounce = std::move(fresh->debounce);
    lines->found = std::move(fresh->found);
    return HalStatus::OK;
}

driver::HalPlacement IoHal::placement(
    const CompiledChannel& channel,
    [[maybe_unused]] const HalChannelState& state) const noexcept {
    const ChannelBinding* const binding = channel_binding(channel);
    const bool every_cycle =
        binding != nullptr && binding->scan == Scan::EVERY_CYCLE;
#if SCADA_IO_GPIO_V2
    if (on_gpio(channel)) {
        // What the open found, kept with the state: the thread from `scan`,
        // the call bound from the chip's bus (DI 13.1; D-407).
        return detail::gpio_placement(state);
    }
#endif
    if (on_iio(channel)) {
        // Every IIO channel is a helper's in phase 2 (DI 13.1): a read waits
        // for the converter (D-403).
        return driver::HalPlacement{.helper = true,
                                    .call_bound_ns = IIO_CALL_BOUND_NS,
                                    .reason = driver::PlacementReason::IIO};
    }
    // A simulator channel by its `scan` (B.1): only an explicit `helper`
    // runs on a helper; `auto` is the scan thread's, as a memory-mapped
    // chip's would be. A call waits at most the delay the tool may set.
    const bool helper = binding != nullptr && binding->scan == Scan::HELPER;
    driver::PlacementReason reason = driver::PlacementReason::AUTO_PLATFORM;
    if (helper) {
        reason = driver::PlacementReason::HELPER_EXPLICIT;
    } else if (every_cycle) {
        reason = driver::PlacementReason::SCAN_EXPLICIT;
    }
    return driver::HalPlacement{
        .helper = helper, .call_bound_ns = SIM_CALL_BOUND_NS, .reason = reason};
}

void IoHal::found_levels(const CompiledChannel& channel,
                         const HalChannelState& state,
                         std::span<driver::LineLevel> out) const noexcept {
    std::fill(out.begin(), out.end(), driver::LineLevel::NOT_KNOWN);
    std::span<const driver::LineLevel> found;
#if SCADA_IO_GPIO_V2
    if (on_gpio(channel)) {
        found = detail::gpio_found(state);
    }
#endif
    if (const auto* const lines = dynamic_cast<const SimulatorChannel*>(&state);
        lines != nullptr && simulated(channel)) {
        found = lines->found;
    }
    std::copy_n(found.begin(), std::min(found.size(), out.size()), out.begin());
}

SCADA_RT HalStatus IoHal::read_inputs(const CompiledChannel& channel,
                                      HalChannelState& state,
                                      driver::SampleSink& out) const noexcept {
#if SCADA_IO_GPIO_V2
    if (on_gpio(channel)) {
        return detail::gpio_read(state, *clock_, out);
    }
#endif
    if (on_iio(channel)) {
        return detail::iio_read(state, out);
    }
    auto* lines = dynamic_cast<SimulatorChannel*>(&state);
    if (lines == nullptr || !simulated(channel)) {
        return HalStatus::FAILED;
    }
    if (const HalStatus before = before_call(*lines, sim::Call::READ, *clock_);
        before != HalStatus::OK) {
        // As at the open: the next good sample is taken at once (D-350).
        for (LineDebounce& line : lines->debounce) {
            line.reset();
        }
        return before;
    }
    // One read of the clock: the profiles' time and the debounce's.
    const std::int64_t now_ns = clock_->monotonic_ns();
    const std::int64_t elapsed = now_ns - lines->opened_ns;
    std::uint32_t index = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledPoint& point : device.points) {
            const std::uint32_t this_point = index++;
            const PointBinding* binding = point_binding(point);
            if (!device.enabled || binding == nullptr ||
                binding->direction == Direction::OUTPUT) {
                continue;
            }
            const std::optional<double> set =
                lines->shared != nullptr &&
                        shared_line(*lines, this_point) != NO_LINE
                    ? lines->shared->input(lines->shared_channel,
                                           shared_line(*lines, this_point))
                    : std::nullopt;
            const double value =
                set.value_or(profile_value(binding->profile, elapsed));
            // The line's level as read, inverted where it is `active_low`,
            // as the kernel does for a gpio line (#664).
            bool level = on_wire(binding, value != 0);
            if (binding->digital && this_point < lines->debounce.size()) {
                level = lines->debounce[this_point].apply(level, now_ns);
            }
            const driver::RawValue raw = binding->digital
                                             ? driver::raw_bool(level)
                                             : driver::raw_float64(value);
            (void)out.add(this_point,
                          driver::RawSample{.outcome = driver::Outcome::VALUE,
                                            .raw = raw});
        }
    }
    return HalStatus::OK;
}

SCADA_RT HalStatus
IoHal::write_outputs(const CompiledChannel& channel, HalChannelState& state,
                     std::span<const HalWrite> writes,
                     std::span<HalWriteResult> results) const noexcept {
#if SCADA_IO_GPIO_V2
    if (on_gpio(channel)) {
        return detail::gpio_write(state, writes, results);
    }
#endif
    return store(channel, state, writes, results, sim::Call::WRITE, *clock_);
}

SCADA_RT HalStatus
IoHal::set_safe_state(const CompiledChannel& channel, HalChannelState& state,
                      std::span<const HalWrite> writes,
                      std::span<HalWriteResult> results) const noexcept {
#if SCADA_IO_GPIO_V2
    if (on_gpio(channel)) {
        return detail::gpio_write(state, writes, results);
    }
#endif
    return store(channel, state, writes, results, sim::Call::SAFE, *clock_);
}

}  // namespace scada::io
