#include "pacing_warnings.h"

#include "scada/conf/diagnostic.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/timing.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t MAX_NS = std::numeric_limits<std::int64_t>::max();

// `count` times `each_ns`, saturated.
std::int64_t times(std::uint64_t count, std::int64_t each_ns) noexcept {
    if (count == 0 || each_ns <= 0) {
        return 0;
    }
    if (count > static_cast<std::uint64_t>(MAX_NS / each_ns)) {
        return MAX_NS;
    }
    return static_cast<std::int64_t>(count) * each_ns;
}

// One unit of a channel (3.4): its devices share a unit id, and the
// scheduler paces them as one at the largest of their intervals.
struct Unit {
    std::uint32_t key = CompiledDevice::OWN_UNIT;
    std::int64_t interval_ns = 0;
    std::vector<std::uint64_t> requests;  // per poll group
};

// The units of `channel`'s enabled devices with their requests per group.
std::vector<Unit> units_of(const CompiledChannel& channel) {
    const std::size_t groups = channel.poll_groups.size();
    std::vector<Unit> units;
    for (const CompiledDevice& device : channel.devices) {
        if (!device.enabled) {
            continue;
        }
        auto found = units.end();
        if (device.unit != CompiledDevice::OWN_UNIT) {
            found = std::find_if(units.begin(), units.end(),
                                 [&device](const Unit& unit) {
                                     return unit.key == device.unit;
                                 });
        }
        if (found == units.end()) {
            units.push_back(Unit{.key = device.unit,
                                 .interval_ns = 0,
                                 .requests = std::vector<std::uint64_t>(
                                     groups, std::uint64_t{0})});
            found = std::prev(units.end());
        }
        found->interval_ns =
            std::max(found->interval_ns, device.pacing.min_request_interval_ns);
        const std::size_t planned =
            std::min(groups, device.plan.by_group.size());
        for (std::size_t group = 0; group < planned; ++group) {
            found->requests[group] += device.plan.by_group[group].size();
        }
    }
    return units;
}

// The Attempt's framing on `transport`, as the worker sets it.
Framing framing_of(TransportKind transport) noexcept {
    switch (transport) {
        case TransportKind::SERIAL:
            return Framing::SERIAL;
        case TransportKind::RTU_OVER_TCP:
            return Framing::SERIAL_OVER_STREAM;
        case TransportKind::TCP:
            break;
    }
    return Framing::STREAM;
}

// Adds each group's line time on a serial `channel` to `needs`.
void add_line_times(const CompiledChannel& channel,
                    const FrameProtocol& protocol,
                    std::vector<GroupNeed>& needs) {
    if (channel.transport != TransportKind::SERIAL ||
        channel.line.bit_rate == 0) {
        return;
    }
    const std::int64_t spacing = channel.pacing.min_request_interval_ns;
    // The silences of one exchange (CS 4.11; DI 7.2): 3.5 characters
    // before the answer, and the gap the worker keeps before the next
    // request, `turnaround` and the fixed gap above 19,200 bit/s included.
    LineTiming answer_line = channel.line;
    answer_line.turnaround_ns = 0;
    const std::int64_t silences = saturating_add(
        inter_frame_gap_ns(answer_line), inter_frame_gap_ns(channel.line));
    ChannelState state;
    std::vector<std::byte> buffer;
    for (const CompiledDevice& device : channel.devices) {
        if (!device.enabled) {
            continue;
        }
        buffer.assign(protocol.device_caps(device).max_frame_bytes,
                      std::byte{0});
        const std::size_t planned =
            std::min(needs.size(), device.plan.by_group.size());
        for (std::size_t group = 0; group < planned; ++group) {
            for (const std::uint32_t index : device.plan.by_group[group]) {
                if (index >= device.plan.requests.size()) {
                    continue;
                }
                Attempt attempt{.framing = framing_of(channel.transport)};
                TxBuffer out{.bytes = std::span(buffer)};
                const EncodeResult encoded = protocol.encode(
                    device, state, device.plan.requests[index], attempt, out);
                if (encoded.kind != EncodeResult::Kind::OK) {
                    continue;
                }
                const std::int64_t exchange = saturating_add(
                    saturating_add(
                        frame_time_ns(channel.line, encoded.length),
                        frame_time_ns(channel.line, encoded.expected_max)),
                    silences);
                needs[group].line_ns = saturating_add(
                    needs[group].line_ns, std::max(exchange, spacing));
            }
        }
    }
}

}  // namespace

std::vector<GroupNeed> group_needs(const CompiledChannel& channel,
                                   const FrameProtocol& protocol) {
    std::vector<GroupNeed> needs(channel.poll_groups.size());
    if (!channel.enabled) {
        return needs;
    }
    const std::vector<Unit> units = units_of(channel);
    for (std::size_t group = 0; group < needs.size(); ++group) {
        std::uint64_t all = 0;
        std::int64_t by_unit = 0;
        for (const Unit& unit : units) {
            all += unit.requests[group];
            by_unit = std::max(by_unit,
                               times(unit.requests[group], unit.interval_ns));
        }
        needs[group].paced_ns = std::max(
            times(all, channel.pacing.min_request_interval_ns), by_unit);
    }
    add_line_times(channel, protocol, needs);
    return needs;
}

std::string warning_duration(std::int64_t duration_ns) {
    const std::int64_t whole_ms =
        duration_ns / NS_PER_MS + (duration_ns % NS_PER_MS > 0 ? 1 : 0);
    if (whole_ms % (NS_PER_S / NS_PER_MS) == 0) {
        return std::to_string(whole_ms / (NS_PER_S / NS_PER_MS)) + "s";
    }
    return std::to_string(whole_ms) + "ms";
}

void warn_unservable_groups(const CompiledChannel& channel,
                            const FrameProtocol& protocol,
                            std::span<const conf::Diagnostic> places,
                            conf::Diagnostics& out) {
    const std::vector<GroupNeed> needs = group_needs(channel, protocol);
    const std::size_t groups = std::min(needs.size(), places.size());
    for (std::size_t group = 0; group < groups; ++group) {
        const CompiledPollGroup& poll = channel.poll_groups[group];
        const std::string period = warning_duration(poll.period_ns);
        if (needs[group].paced_ns > poll.period_ns) {
            conf::Diagnostic warning = places[group];
            warning.severity = conf::Severity::WARNING;
            warning.code = WARNING_PACING;
            warning.message = "channel " + channel.name + ": poll group " +
                              poll.name + " needs about " +
                              warning_duration(needs[group].paced_ns) +
                              " per cycle at the configured pacing, its "
                              "period is " +
                              period;
            out.add(std::move(warning));
        }
        if (needs[group].line_ns > poll.period_ns) {
            conf::Diagnostic warning = places[group];
            warning.severity = conf::Severity::WARNING;
            warning.code = WARNING_LINE_TIME;
            warning.message = "channel " + channel.name + ": poll group " +
                              poll.name + " needs " +
                              warning_duration(needs[group].line_ns) +
                              " on the line, its period is " + period;
            out.add(std::move(warning));
        }
    }
}

}  // namespace scada::driver::detail
