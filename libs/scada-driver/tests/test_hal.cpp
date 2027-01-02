#include "test_hal.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

using conf::Document;
using conf::NodeId;
using conf::NodeKind;

constexpr std::uint16_t CF_BINDING = 650;

// The line a point is bound to.
TestLines::Line& line_of(TestLines& lines,
                         const TestHalPoint& binding) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): describe_channels refuses a line outside 0..TEST_HAL_LINES-1, the array's size
    return lines.lines[binding.line];
}

// A channel open on the test lines: nothing of its own but the mark.
// A channel's open lines; `closed` once close_channel ran on it, so that a
// write on a closed state is seen (13.5: close_channel only after the
// channel's set_safe_state).
struct TestHalChannel final : HalChannelState {
    bool closed = false;
    // By the point's index: the level found on each output line held.
    std::vector<LineLevel> found;
    std::vector<std::uint32_t> held;  // its lines requested
    bool released = false;            // release_lines answered OK, once
};

// Counts a write call on a state already closed.
SCADA_RT void note_closed(TestLines& lines, HalChannelState& state) noexcept {
    const auto* channel = dynamic_cast<const TestHalChannel*>(&state);
    if (channel != nullptr && channel->closed) {
        ++lines.calls_after_close;
    }
}

// The value an output's `safe_state` writes on a line: ON is high, OFF
// low, a VALUE its low bit.
bool safe_level(const OrderChoice& choice) noexcept {
    if (choice.list == OrderList::ON) {
        return true;
    }
    if (choice.list == OrderList::OFF) {
        return false;
    }
    return (choice.pattern & 1U) != 0;
}

class Describer {
public:
    Describer(const Document& document, const conf::ExpandedTree* tree,
              ConfigErrors& errors)
        : document_(&document), tree_(tree), errors_(&errors) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }

    [[nodiscard]] std::optional<NodeId> child(NodeId map,
                                              std::string_view key) const {
        if (document_->kind(map) != NodeKind::MAP) {
            return std::nullopt;
        }
        return document_->find(map, key);
    }

    [[nodiscard]] std::span<const NodeId> items(NodeId map,
                                                std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SEQUENCE) {
            return {};
        }
        return document_->items(*node);
    }

    [[nodiscard]] std::string_view text(NodeId map,
                                        std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SCALAR) {
            return {};
        }
        return document_->text(*node);
    }

    void refuse(NodeId node, const std::string& message) {
        ok_ = false;
        if (tree_ != nullptr) {
            errors_->add(
                conf::expanded_diagnostic(*tree_, CF_BINDING, node, message));
        } else {
            errors_->error(CF_BINDING, document_->location(node), message);
        }
    }

    // `address: { line, direction, at_start }` of one point.
    void point(NodeId node, CompiledPoint& out) {
        auto binding = std::make_unique<TestHalPoint>();
        const std::optional<NodeId> address = child(node, "address");
        if (!address) {
            refuse(node, "a point needs an address");
            return;
        }
        const std::optional<NodeId> line = child(*address, "line");
        const Result<std::int64_t> read =
            line ? conf::to_int64(*document_, *line)
                 : Result<std::int64_t>(
                       Status{StatusCode::INVALID_ARGUMENT, "no line"});
        if (!read.ok() || read.value() < 0 ||
            read.value() >= static_cast<std::int64_t>(TEST_HAL_LINES)) {
            refuse(line.value_or(*address), "line is not 0 to 63");
            return;
        }
        binding->line = static_cast<std::uint32_t>(read.value());
        binding->output = text(*address, "direction") == "output";
        if (text(*address, "analog") == "true") {
            binding->analog = true;
            analog(*address, out);
        } else {
            // A digital line: one bit (CS B.2).
            out.rules.raw_kind = RawKind::BOOL;
            out.rules.raw_width = 1;
        }
        out.protocol = std::move(binding);
    }

    // An analog input's raw type and rule, as `io` compiles one (D-412):
    // `filter_ms` and both of `clamp_min` and `clamp_max`, each optional.
    void analog(NodeId address, CompiledPoint& out) {
        constexpr std::uint8_t FLOAT_WIDTH = 64;
        constexpr std::int64_t NS_PER_MS = 1'000'000;
        out.rules.raw_kind = RawKind::FLOAT;
        out.rules.raw_width = FLOAT_WIDTH;
        AnalogRule rule;
        if (const std::optional<NodeId> filter = child(address, "filter_ms")) {
            const Result<std::int64_t> milliseconds =
                conf::to_int64(*document_, *filter);
            if (!milliseconds.ok()) {
                refuse(*filter, "filter_ms is not an integer");
                return;
            }
            rule.filter_ns = milliseconds.value() * NS_PER_MS;
        }
        const std::optional<NodeId> low = child(address, "clamp_min");
        const std::optional<NodeId> high = child(address, "clamp_max");
        if (low && high) {
            const Result<double> min = conf::to_decimal(*document_, *low);
            const Result<double> max = conf::to_decimal(*document_, *high);
            if (!min.ok() || !max.ok()) {
                refuse(*low, "clamp_min and clamp_max are numbers");
                return;
            }
            rule.clamp = true;
            rule.min = min.value();
            rule.max = max.value();
        }
        out.rules.analog = rule;
    }

    // An output's lists: one write of its target line, the order's value,
    // or high for `on` and low for `off` (8.5).
    static void lists(const TestHalPoint& line, CompiledOutput& output,
                      bool value_list_only) {
        const auto one = [&line](WriteStep::Carries carries,
                                 std::uint64_t pattern) {
            WriteList list;
            list.steps[0] = WriteStep{.first = line.line,
                                      .carries = carries,
                                      .pattern = pattern,
                                      .width = 1};
            list.size = 1;
            return list;
        };
        output.value = one(WriteStep::Carries::VALUE, 0);
        if (!value_list_only) {
            output.on = one(WriteStep::Carries::FIXED, 1);
            output.off = one(WriteStep::Carries::FIXED, 0);
        }
    }

    // An output's `at_start`, from its target's address (CS B.2).
    void at_start(NodeId point_node, CompiledOutput& output) {
        const std::optional<NodeId> address = child(point_node, "address");
        const std::string_view given =
            address ? text(*address, "at_start") : std::string_view();
        if (given == "hold") {
            output.fail_safe.at_start = AtStart::HOLD;
        } else if (given == "safe") {
            output.fail_safe.at_start = AtStart::SAFE;
        } else {
            refuse(point_node, "an output needs at_start: hold or safe");
        }
    }

private:
    const Document* document_;
    const conf::ExpandedTree* tree_;
    ConfigErrors* errors_;
    bool ok_ = true;
};

// One device's points, and its outputs' `at_start` and lists.
void describe_device(Describer& describer, NodeId device_node,
                     CompiledDevice& device, const TestLines& script) {
    const std::span<const NodeId> points =
        describer.items(device_node, "points");
    for (std::size_t index = 0;
         index < points.size() && index < device.points.size(); ++index) {
        describer.point(points[index], device.points[index]);
    }
    for (CompiledOutput& output : device.outputs) {
        if (output.point >= points.size()) {
            continue;
        }
        if (!script.forgets_at_start) {
            describer.at_start(points[output.point], output);
        }
        if (const auto* line = dynamic_cast<const TestHalPoint*>(
                device.points[output.point].protocol.get())) {
            Describer::lists(*line, output, script.value_list_only);
        }
        if (script.holds_outputs) {
            output.held = "the test backend cannot write it";
        }
    }
}

// `channel: { scan }` of one channel item: `every_cycle` is kept, `auto`
// is the default, and the test backend knows no other (D-421).
void describe_scan(Describer& describer, NodeId item,
                   CompiledChannel& channel) {
    const std::optional<NodeId> map = describer.child(item, "channel");
    if (!map) {
        return;
    }
    const std::string_view scan = describer.text(*map, "scan");
    if (scan == "every_cycle") {
        auto binding = std::make_unique<TestHalChannelScan>();
        binding->every_cycle = true;
        channel.protocol = std::move(binding);
    } else if (!scan.empty() && scan != "auto") {
        const std::optional<NodeId> node = describer.child(*map, "scan");
        describer.refuse(node.value_or(*map),
                         "scan is auto or every_cycle for the test backend");
    }
}

Status describe(const DriverConfig& config, CompiledConfig& out,
                ConfigErrors& errors, const TestLines& script) {
    Describer describer(*config.document, config.tree, errors);
    std::size_t channel_index = 0;
    for (const NodeId item : describer.items(config.root, "channels")) {
        if (channel_index >= out.channels.size()) {
            describer.refuse(item, "the file has more channels than compiled");
            break;
        }
        CompiledChannel& channel = out.channels[channel_index++];
        describe_scan(describer, item, channel);
        std::size_t device_index = 0;
        for (const NodeId device_node : describer.items(item, "devices")) {
            if (device_index >= channel.devices.size()) {
                describer.refuse(device_node, "more devices than compiled");
                break;
            }
            describe_device(describer, device_node,
                            channel.devices[device_index++], script);
        }
    }
    if (!describer.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "a binding is refused"};
    }
    return {};
}

// The binding of `point`, or none.
const TestHalPoint* binding_of(const CompiledPoint& point) noexcept {
    return dynamic_cast<const TestHalPoint*>(point.protocol.get());
}

// The binding of the point at `index` within `channel` (13.5: the
// channel's devices in order, then each device's points), or none.
const TestHalPoint* binding_at(const CompiledChannel& channel,
                               std::uint32_t index) noexcept {
    std::size_t rest = index;
    for (const CompiledDevice& device : channel.devices) {
        if (rest < device.points.size()) {
            return binding_of(device.points[rest]);
        }
        rest -= device.points.size();
    }
    return nullptr;
}

// The level an open of `kind` places the line of `output` at, or none
// where the line keeps the level found: its safe state where opens_at_safe
// says so (START: `at_start: safe`; REOPEN: any safe value), the level
// given for LEVEL at START only (a reopen after a GONE replays nothing),
// and `hold` keeps it (13.4, 13.5; D-351, D-355).
std::optional<bool> level_at_open(const CompiledOutput& output,
                                  OpenKind kind) noexcept {
    const OutputFailSafe& fail_safe = output.fail_safe;
    // A held output is never written, `at_start` included (W1).
    if (!output.held.empty()) {
        return std::nullopt;
    }
    if (fail_safe.safe.has_value() && opens_at_safe(output, kind)) {
        return safe_level(*fail_safe.safe);
    }
    if (kind == OpenKind::START && fail_safe.at_start == AtStart::LEVEL) {
        return (fail_safe.start_level.pattern & 1U) != 0;
    }
    return std::nullopt;
}

// The lines of `device` requested, and added to `held`, but for one that the
// open leaves out (13.4; D-411).
void request_lines(TestLines& lines, const CompiledDevice& device,
                   std::vector<std::uint32_t>& held) noexcept {
    for (std::uint32_t point = 0; point < device.points.size(); ++point) {
        const TestHalPoint* binding = binding_of(device.points[point]);
        if (binding != nullptr && !leaves_line_out(device, point)) {
            TestLines::Line& line = line_of(lines, *binding);
            line.requested = true;
            line.output = binding->output;
            held.push_back(binding->line);
        }
    }
}

void release_line(TestLines& lines, std::uint32_t line) noexcept {
    TestLines::Line& each = lines.lines.at(line);
    each.requested = false;
    ++each.releases;
}

// Each point's binding, by its index within the channel; null for one of a
// disabled device, whose line is never requested.
void points_of(const CompiledChannel& channel,
               std::vector<const TestHalPoint*>& out) {
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledPoint& point : device.points) {
            out.push_back(device.enabled ? binding_of(point) : nullptr);
        }
    }
}

// Each output of `device`, whose points start at `first`, placed where
// level_at_open says so (START: `at_start: safe` or LEVEL; REOPEN: a safe
// value); else the level found is kept (13.4, 13.5; D-351, D-355), into
// `found`.
void place_outputs(TestLines& lines, const CompiledDevice& device,
                   OpenKind kind, std::size_t first,
                   std::vector<LineLevel>& found) noexcept {
    for (const CompiledOutput& output : device.outputs) {
        const TestHalPoint* binding =
            output.point < device.points.size()
                ? binding_of(device.points[output.point])
                : nullptr;
        if (binding == nullptr || !requests_line(output)) {
            continue;
        }
        TestLines::Line& line = line_of(lines, *binding);
        if (const std::optional<bool> level = level_at_open(output, kind)) {
            line.level = *level;
        } else {
            found[first + output.point] =
                line.level ? LineLevel::HIGH : LineLevel::LOW;
        }
    }
}

// The line of point `point` of `device` requested as at a START, and an
// output's level found, where it is not placed, into `found`; false if the
// line is requested already.
bool request_line(TestLines& lines, const TestHalPoint& binding,
                  const CompiledDevice& device, std::uint32_t point,
                  LineLevel& found) noexcept {
    TestLines::Line& line = line_of(lines, binding);
    if (line.requested) {
        return false;
    }
    line.requested = true;
    line.output = binding.output;
    for (const CompiledOutput& output : device.outputs) {
        if (output.point != point) {
            continue;
        }
        if (const std::optional<bool> level =
                level_at_open(output, OpenKind::START)) {
            line.level = *level;
        } else {
            found = line.level ? LineLevel::HIGH : LineLevel::LOW;
        }
    }
    return true;
}

// A line's `level` as a raw of `kind`, not the bool its point takes
// (`TestLines::wrong_kind`, D-376): SIGNED as 8 bits, else unsigned.
SCADA_RT RawValue wrong_raw(RawKind kind, bool level) noexcept {
    const unsigned bit = level ? 1U : 0U;
    constexpr unsigned SIGNED_WIDTH = 8;
    return kind == RawKind::SIGNED ? raw_signed(bit, SIGNED_WIDTH)
                                   : raw_unsigned(bit, 1);
}

// The raw value of point `point`'s sample: its line's level as a bool, or
// as `wrong_kind` for the point `wrong_kind_point` names.
SCADA_RT RawValue sample_raw(const TestLines& lines, std::uint32_t point,
                             bool level) noexcept {
    return lines.wrong_kind_point == point ? wrong_raw(lines.wrong_kind, level)
                                           : raw_bool(level);
}

}  // namespace

Status TestHal::describe_channels(const DriverConfig& config,
                                  CompiledConfig& out,
                                  ConfigErrors& errors) const noexcept {
    try {
        return describe(config, out, errors, *lines_);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

HalStatus TestHal::open_channel(
    const CompiledChannel& channel, OpenKind kind,
    std::unique_ptr<HalChannelState>& state) const noexcept {
    ++lines_->opens;
    lines_->last_open_kind = kind;
    lines_->reopens += kind == OpenKind::REOPEN ? 1U : 0U;
    if (lines_->before_open) {
        lines_->before_open();
    }
    // The strong guarantee (13.5): a failure has requested no line.
    if (lines_->absent) {
        return HalStatus::ABSENT;
    }
    if (lines_->absent_left > 0) {
        --lines_->absent_left;
        return HalStatus::ABSENT;  // the chip that went is still away
    }
    if (lines_->refused) {
        return HalStatus::REFUSED;
    }
    if (lines_->failing_open) {
        return HalStatus::FAILED;
    }
    if (lines_->failing_opens > 0) {
        --lines_->failing_opens;
        return HalStatus::FAILED;
    }
    std::size_t points = 0;
    for (const CompiledDevice& device : channel.devices) {
        points += device.points.size();
    }
    std::unique_ptr<TestHalChannel> made;
    try {
        made = std::make_unique<TestHalChannel>();
        made->found.assign(points, LineLevel::NOT_KNOWN);
        made->held.reserve(points);
    } catch (const std::bad_alloc&) {
        return HalStatus::FAILED;
    }
    std::size_t first = 0;
    for (const CompiledDevice& device : channel.devices) {
        if (device.enabled) {  // nothing is sent to a disabled one (3.5)
            request_lines(*lines_, device, made->held);
            place_outputs(*lines_, device, kind, first, made->found);
        }
        first += device.points.size();
    }
    state = std::move(made);
    return lines_->failing_open_with_state ? HalStatus::FAILED : HalStatus::OK;
}

void TestHal::close_channel(const CompiledChannel& channel,
                            HalChannelState& state) const noexcept {
    if (lines_->before_close) {
        lines_->before_close();
    }
    ++lines_->closes;
    lines_->last_close_call = ++lines_->calls;
    if (lines_->gone.exchange(false)) {
        lines_->absent_left = lines_->absent_reopens;
    }
    lines_->handover_calls.push_back("close " + channel.name);
    // What the state holds, of whichever configuration (13.5).
    if (auto* lines = dynamic_cast<TestHalChannel*>(&state)) {
        lines->closed = true;
        for (const std::uint32_t line : lines->held) {
            release_line(*lines_, line);
        }
        lines->held.clear();
    }
}

HalStatus TestHal::release_lines(const CompiledChannel& old,
                                 const CompiledChannel& next,
                                 std::span<const LineChange> changes,
                                 HalChannelState& state) const noexcept {
    lines_->handover_calls.push_back("release " + old.name);
    auto* const lines = dynamic_cast<TestHalChannel*>(&state);
    std::vector<const TestHalPoint*> before;
    std::vector<const TestHalPoint*> after;
    points_of(old, before);
    points_of(next, after);
    if (lines_->refused_release_of == old.name) {
        return HalStatus::REFUSED;  // nothing was released
    }
    if (lines == nullptr || lines_->failing_release_of == old.name ||
        changes.size() != after.size()) {
        return HalStatus::FAILED;  // nothing was released
    }
    std::vector<std::uint32_t> kept;
    kept.reserve(lines->held.size() + after.size());
    for (const LineChange& change : changes) {
        if (change.kind != LineChangeKind::REPLACE &&
            change.old_point < before.size() &&
            before[change.old_point] != nullptr) {
            kept.push_back(before[change.old_point]->line);
        }
    }
    for (const std::uint32_t line : lines->held) {
        if (std::ranges::find(kept, line) == kept.end()) {
            release_line(*lines_, line);
        }
    }
    lines->held = std::move(kept);
    lines->released = true;
    return HalStatus::OK;
}

HalStatus TestHal::reconfigure_channel(const CompiledChannel& old,
                                       const CompiledChannel& next,
                                       std::span<const LineChange> changes,
                                       HalChannelState& state) const noexcept {
    ++lines_->reconfigures;
    lines_->handover_calls.push_back("request " + old.name);
    auto* const lines = dynamic_cast<TestHalChannel*>(&state);
    if (lines == nullptr || !std::exchange(lines->released, false) ||
        lines_->failing_reconfigure) {
        return HalStatus::FAILED;
    }
    lines->found.assign(changes.size(), LineLevel::NOT_KNOWN);
    std::size_t first = 0;
    for (const CompiledDevice& device : next.devices) {
        for (std::uint32_t point = 0; point < device.points.size(); ++point) {
            const std::size_t index = first + point;
            const TestHalPoint* const binding =
                binding_of(device.points[point]);
            if (!device.enabled || binding == nullptr ||
                index >= changes.size() ||
                changes[index].kind != LineChangeKind::REPLACE) {
                continue;
            }
            if (!request_line(*lines_, *binding, device, point,
                              lines->found[index])) {
                return HalStatus::FAILED;  // still held elsewhere: EBUSY
            }
            lines->held.push_back(binding->line);
            if (lines_->failing_reconfigure_of == old.name) {
                return HalStatus::FAILED;  // part way
            }
        }
        first += device.points.size();
    }
    return HalStatus::OK;
}

HalPlacement TestHal::placement(
    const CompiledChannel& channel,
    const HalChannelState& /*state*/) const noexcept {
    HalPlacement placed = lines_->placement;
    if (const auto* const scan =
            dynamic_cast<const TestHalChannelScan*>(channel.protocol.get());
        scan != nullptr && scan->every_cycle) {
        placed.helper = false;
        placed.reason = PlacementReason::SCAN_EXPLICIT;
    }
    return placed;
}

void TestHal::found_levels(const CompiledChannel& /*channel*/,
                           const HalChannelState& state,
                           std::span<LineLevel> out) const noexcept {
    std::fill(out.begin(), out.end(), LineLevel::NOT_KNOWN);
    const auto* const lines = dynamic_cast<const TestHalChannel*>(&state);
    if (lines == nullptr || lines_->finds_no_level) {
        return;
    }
    for (std::size_t index = 0;
         index < out.size() && index < lines->found.size(); ++index) {
        out[index] = lines->found[index];
    }
}

SCADA_RT HalStatus TestHal::read_inputs(const CompiledChannel& channel,
                                        HalChannelState& state,
                                        SampleSink& out) const noexcept {
    if (lines_->forbid_calls) {
        ++lines_->forbidden_calls;
    }
    if (lines_->before_read) {
        lines_->before_read();
    }
    if (const auto* lines = dynamic_cast<const TestHalChannel*>(&state);
        lines != nullptr && lines->closed) {
        lines_->reads_on_closed.fetch_add(1);
    }
    if (lines_->gone.load()) {
        return HalStatus::GONE;
    }
    if (lines_->failing_reads > 0) {
        --lines_->failing_reads;
        return lines_->refusing_cycle ? HalStatus::REFUSED : HalStatus::FAILED;
    }
    // Each sample names its point by its index within the channel (13.5).
    std::uint32_t index = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledPoint& point : device.points) {
            const std::uint32_t this_point = index++;
            const TestHalPoint* binding = binding_of(point);
            if (!device.enabled || binding == nullptr || binding->output ||
                lines_->omitted_point == this_point) {
                continue;
            }
            const TestLines::Line& read = line_of(*lines_, *binding);
            (void)out.add(
                this_point,
                RawSample{
                    .outcome = lines_->failing_point == this_point
                                   ? Outcome::COMM_FAIL
                                   : Outcome::VALUE,
                    .raw = binding->analog
                               ? raw_float64(read.value)
                               : sample_raw(*lines_, this_point, read.level)});
        }
    }
    for (const std::uint32_t extra : lines_->extra_samples) {
        (void)out.add(
            extra, RawSample{.outcome = Outcome::VALUE, .raw = raw_bool(true)});
    }
    if (lines_->gone_after_reads > 0) {
        --lines_->gone_after_reads;
        if (lines_->gone_after_reads == 0) {
            lines_->gone.store(true);
        }
    }
    return HalStatus::OK;
}

SCADA_RT HalStatus
TestHal::write_outputs(const CompiledChannel& channel, HalChannelState& state,
                       std::span<const HalWrite> writes,
                       std::span<HalWriteResult> results) const noexcept {
    if (lines_->before_write) {
        lines_->before_write();
    }
    ++lines_->write_calls;
    lines_->last_write_call = ++lines_->calls;
    note_closed(*lines_, state);
    if (lines_->gone.load()) {
        // Nothing written, and the results left as they were, as a backend
        // might: the framework must not read an old OK (D-351).
        return HalStatus::GONE;
    }
    if (lines_->failing_writes > 0) {
        --lines_->failing_writes;
        // The results are left as they were.
        return lines_->refusing_cycle ? HalStatus::REFUSED : HalStatus::FAILED;
    }
    return write(channel, state, writes, results, false);
}

SCADA_RT HalStatus
TestHal::set_safe_state(const CompiledChannel& channel, HalChannelState& state,
                        std::span<const HalWrite> writes,
                        std::span<HalWriteResult> results) const noexcept {
    if (lines_->before_safe) {
        lines_->before_safe();
    }
    lines_->last_safe_call = ++lines_->calls;
    note_closed(*lines_, state);
    if (lines_->gone.load()) {
        return HalStatus::GONE;  // as write_outputs': the results left
    }
    if (lines_->failing_safe > 0) {
        --lines_->failing_safe;
        // The results are left as they were.
        return lines_->refusing_cycle ? HalStatus::REFUSED : HalStatus::FAILED;
    }
    return write(channel, state, writes, results, true);
}

SCADA_RT HalStatus TestHal::write(const CompiledChannel& channel,
                                  HalChannelState& /*state*/,
                                  std::span<const HalWrite> writes,
                                  std::span<HalWriteResult> results,
                                  bool safe) const noexcept {
    if (lines_->forbid_calls) {
        ++lines_->forbidden_calls;
    }
    const std::optional<std::uint32_t> gone_at =
        std::exchange(lines_->gone_at_write, std::nullopt);
    const std::optional<std::uint32_t> failed_at =
        std::exchange(lines_->failed_at_write, std::nullopt);
    bool failed = failed_at.has_value();
    for (std::size_t index = 0; index < writes.size() && index < results.size();
         ++index) {
        if (gone_at.has_value() && index >= *gone_at) {
            std::fill(results.begin() + static_cast<std::ptrdiff_t>(index),
                      results.end(), HalWriteResult::NOT_WRITTEN);
            lines_->gone.store(true);
            return HalStatus::GONE;
        }
        if (failed_at == index) {
            results[index] = HalWriteResult::UNKNOWN;
            continue;
        }
        const HalWrite& write = writes[index];
        const TestHalPoint* binding = binding_at(channel, write.point);
        if (binding == nullptr || !binding->output || lines_->unusable) {
            results[index] = HalWriteResult::NOT_WRITTEN;
            continue;
        }
        if (lines_->refusing_writes > 0) {
            --lines_->refusing_writes;
            results[index] = HalWriteResult::REFUSED;
            continue;
        }
        if (lines_->unknown_writes > 0) {
            --lines_->unknown_writes;
            results[index] = HalWriteResult::UNKNOWN;
            failed = failed || lines_->unknown_fails;
            continue;
        }
        TestLines::Line& line = line_of(*lines_, *binding);
        line.level = (write.value.pattern & 1U) != 0;
        ++(safe ? line.safe_writes : line.writes);
        results[index] = HalWriteResult::OK;
    }
    return failed ? HalStatus::FAILED : HalStatus::OK;
}

}  // namespace scada::driver::test
