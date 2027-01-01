#include "scada/driver/channel_engine.h"

#include "element.h"

#include "scada/common/large_allocator.h"
#include "scada/common/static_string.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/identity.h"
#include "scada/driver/identity_setup.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/scheduler.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/timing.h"
#include "scada/driver/transport.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <vector>

namespace scada::driver {

namespace {

constexpr std::int64_t NEVER = std::numeric_limits<std::int64_t>::max();

// A probe waits for its device's timeout, but at most 1 s (7.4).
constexpr std::int64_t PROBE_TIMEOUT_MAX_NS = 1'000'000'000;

std::int64_t later(std::int64_t time, std::int64_t interval) noexcept {
    if (interval <= 0) {
        return time;
    }
    return time > NEVER - interval ? NEVER : time + interval;
}

Framing framing_of(TransportKind kind) noexcept {
    switch (kind) {
        case TransportKind::SERIAL:
            return Framing::SERIAL;
        case TransportKind::RTU_OVER_TCP:
            return Framing::SERIAL_OVER_STREAM;
        case TransportKind::TCP:
            break;
    }
    return Framing::STREAM;
}

std::vector<FailureTracker::Device> tracked_devices(
    const CompiledChannel& channel) {
    std::vector<FailureTracker::Device> out;
    out.reserve(channel.devices.size());
    for (const CompiledDevice& device : channel.devices) {
        const bool polls = std::any_of(
            device.plan.by_group.begin(), device.plan.by_group.end(),
            [](const LargeVector<std::uint32_t>& group) {
                return !group.empty();
            });
        out.push_back({.unit_id = device.unit,
                       .own_unit = device.unit == CompiledDevice::OWN_UNIT,
                       .rules = device.failure,
                       .enabled = device.enabled,
                       .has_poll_group = polls,
                       .identify = !device.identify.empty(),
                       .probeable = probeable(device.plan),
                       .identity_wait_ns =
                           identity_wait_ns(device.failure.startup_grace_ns,
                                            device.plan, channel.poll_groups),
                       .full_period_ns = full_period_ns(channel.poll_groups)});
    }
    return out;
}

std::uint32_t lost_after(const CompiledChannel& channel) noexcept {
    // Read time-outs close only a `tcp` connection (7.3).
    return channel.transport == TransportKind::TCP
               ? channel.connection.lost_after_timeouts
               : 0;
}

Status invalid(StaticString what) noexcept {
    return {StatusCode::INVALID_ARGUMENT, what};
}

// The points of identity checks and restart rules are read on their own and
// processed first, so they have no companions (ruling item 6), and they are
// points of the device.
Status check_identity_points(const CompiledDevice& device) noexcept {
    const auto usable = [&](std::uint32_t point) {
        return point < device.points.size() &&
               device.points[point].rules.companions.empty();
    };
    for (const IdentityCheck& check : device.identify) {
        if (!usable(check.point)) {
            return invalid(
                "an identity check reads no point of its device, or one with "
                "companions");
        }
        // The compile step checks the keys; the engine again on what it
        // is given (D-147, S3).
        if (Status status = validate_identity_check(
                check, device.points[check.point].rules.tag_type);
            !status.ok()) {
            return status;
        }
    }
    for (const RestartRule& rule : device.restart_indication) {
        if (!usable(rule.point)) {
            return invalid(
                "a restart rule reads no point of its device, or one with "
                "companions");
        }
        const PointRules& rules = device.points[rule.point].rules;
        if (Status status = validate_restart_rule(
                rule, rules.tag_type, rules.raw_kind == RawKind::TIME);
            !status.ok()) {
            return status;
        }
    }
    return {};
}

// When a point next goes STALE, or a held value BAD (7.5, D-131), after
// `now_ns`; NEVER without `max_age`. The worker wakes for it even when
// idle. `check_stale` compares strictly: the first time past counts.
std::int64_t stale_due(const PointRules& rules, const PointState& state,
                       std::int64_t now_ns) noexcept {
    if (rules.max_age_ns <= 0) {
        return NEVER;
    }
    std::int64_t next = NEVER;
    const std::int64_t confirmed =
        later(state.confirmed_mono_ns, rules.max_age_ns + 1);
    if (confirmed > now_ns) {
        next = confirmed;
    }
    if (state.holding) {
        const std::int64_t held =
            later(state.valid_mono_ns, rules.max_age_ns + 1);
        if (held > now_ns) {
            next = std::min(next, held);
        }
    }
    return next;
}

// The compiled keys the engine relies on (CS refuses the rest; checked once
// here, Q13): a back-off and a deadline above 0, a sane line.
Status check_keys(const CompiledChannel& channel) noexcept {
    const ConnectionRules& connection = channel.connection;
    if (connection.reconnect_min_ns <= 0 ||
        connection.reconnect_max_ns < connection.reconnect_min_ns ||
        connection.connect_timeout_ns <= 0) {
        return invalid("reconnect or connect_timeout not above 0");
    }
    // CS: `baud` 300 to 4,000,000 (0 is a stream), `turnaround` 0 to 1 s.
    constexpr std::uint32_t MIN_BIT_RATE = 300;
    constexpr std::uint32_t MAX_BIT_RATE = 4'000'000;
    constexpr std::int64_t MAX_TURNAROUND_NS = 1'000'000'000;
    const LineTiming& line = channel.line;
    if (line.bits_per_char == 0 || line.turnaround_ns < 0 ||
        line.turnaround_ns > MAX_TURNAROUND_NS ||
        (line.bit_rate != 0 &&
         (line.bit_rate < MIN_BIT_RATE || line.bit_rate > MAX_BIT_RATE))) {
        return invalid(
            "a line without bits per character, a bit rate outside 300 to "
            "4,000,000, or a turnaround outside 0 to 1 s");
    }
    for (const CompiledDevice& device : channel.devices) {
        const FailureRules& rules = device.failure;
        if (rules.timeout_ns <= 0 || rules.write_timeout_ns <= 0 ||
            rules.backoff_ns <= 0 || rules.backoff_max_ns < rules.backoff_ns ||
            rules.startup_grace_ns < 0 || rules.demote_after == 0) {
            return invalid("a device's failure keys out of range");
        }
    }
    return {};
}

}  // namespace

namespace {

// The requests of `device`'s longest chain (5.5) that holds a STRING
// point: a chain is a run of `chained` requests of a group's list and the
// request that ends it. 0 when no chain holds one.
std::size_t string_chain_requests(const CompiledDevice& device) noexcept {
    const ReadPlan& plan = device.plan;
    const auto has_string = [&](std::uint32_t request) {
        return std::ranges::any_of(
            plan.requests[request].points, [&](std::uint32_t point) {
                return point < device.points.size() &&
                       device.points[point].rules.raw_kind == RawKind::STRING;
            });
    };
    std::size_t longest = 0;
    for (const auto& list : plan.by_group) {
        std::size_t length = 0;
        bool strings = false;
        for (const std::uint32_t request : list) {
            if (request >= plan.requests.size()) {
                continue;
            }
            ++length;
            strings = strings || has_string(request);
            if (!plan.requests[request].chained) {
                if (length > 1 && strings) {
                    longest = std::max(longest, length);
                }
                length = 0;
                strings = false;
            }
        }
    }
    return longest;
}

// True when `part` lies inside `whole`, compared with std::less so that
// pointers into unrelated objects compare without undefined behaviour
// (5.1).
bool inside(std::span<const std::byte> part,
            std::span<const std::byte> whole) noexcept {
    const std::less<> before;
    const std::byte* const first = part.data();
    const std::byte* const begin = whole.data();
    const std::byte* const end = whole.data() + whole.size();
    return !whole.empty() && !before(first, begin) && !before(end, first) &&
           part.size() <= static_cast<std::size_t>(end - first);
}

std::vector<DeviceCaps> caps_of(const CompiledChannel& channel,
                                const FrameProtocol& protocol) {
    std::vector<DeviceCaps> caps;
    caps.reserve(channel.devices.size());
    for (const CompiledDevice& device : channel.devices) {
        caps.push_back(protocol.device_caps(device));
    }
    return caps;
}

}  // namespace

ChannelEngine::ChannelEngine(const CompiledChannel& channel,
                             const FrameProtocol& protocol,
                             Transport& transport, Clock& clock, TagSink& tags)
    : ChannelEngine(channel, protocol, transport, clock, tags,
                    caps_of(channel, protocol)) {}

ChannelEngine::ChannelEngine(const CompiledChannel& channel,
                             const FrameProtocol& protocol,
                             Transport& transport, Clock& clock, TagSink& tags,
                             std::span<const DeviceCaps> caps, bool publish)
    : channel_(&channel),
      protocol_(&protocol),
      transport_(&transport),
      clock_(&clock),
      tags_(&tags),
      // One more than the writes: the read-back handed to it (B3).
      scheduler_(channel, channel.max_pending_writes + 1, clock.monotonic_ns()),
      failures_(tracked_devices(channel), lost_after(channel)),
      devices_(channel.devices.size()),
      backoff_ns_(channel.connection.reconnect_min_ns) {
    status_ = scheduler_.status();
    if (status_.ok()) {
        status_ = check_keys(channel);
    }
    if (status_.ok() && caps.size() < channel.devices.size()) {
        status_ = invalid("fewer device caps than devices");
    }
    const std::int64_t now = clock.monotonic_ns();
    std::size_t frame = 0;
    std::size_t text_buffer = 0;
    std::size_t device_points = 0;
    std::size_t companions = 0;
    for (std::size_t index = 0; index < channel.devices.size(); ++index) {
        const CompiledDevice& device = channel.devices[index];
        DeviceRun& run = devices_[index];
        run.max_frame = index < caps.size() ? caps[index].max_frame_bytes : 0;
        if (device.enabled && run.max_frame == 0 && status_.ok()) {
            status_ = invalid("a device's protocol gives no frame size");
        }
        run.text_bound = index < caps.size() ? decoded_text_bound(caps[index])
                                             : run.max_frame;
        if (run.text_bound > MAX_DECODED_TEXT_BYTES && status_.ok()) {
            status_ = invalid("a device's decoded-text bound is over 1 MiB");
        }
        frame = std::max(frame, run.max_frame);
        // The decode text buffer is for bounds above the frame (2.2).
        if (run.text_bound > run.max_frame) {
            text_buffer = std::max(text_buffer, run.text_bound);
        }
        run.points.resize(device.points.size());
        for (std::size_t point = 0; point < device.points.size(); ++point) {
            const CompiledPoint& compiled = device.points[point];
            PointRun& point_run = run.points[point];
            init_point_state(point_run.state, compiled.rules.tag_type);
            reset_point_state(point_run.state, compiled.rules.tag_type, now);
            point_run.polled = compiled.poll_group.has_value();
            companions = std::max(companions, compiled.rules.companions.size());
        }
        device_points = std::max(device_points, device.points.size());
        run.chain.reserve(device.points.size());
        if (status_.ok()) {
            run.chain_text.resize(
                std::min(run.text_bound, MAX_DECODED_TEXT_BYTES) *
                string_chain_requests(device));
        }
        run.rests.resize(device.plan.requests.size());
        // One pass over the plan, not one per point (8a-2c-1).
        run.read_now = read_now_requests(device.plan, device.points.size());
        set_up_identity(static_cast<std::uint32_t>(index), now);
        run.published =
            device.enabled ? DeviceStatus::CONNECTING : DeviceStatus::DISABLED;
        if (publish) {
            tags.device_state(static_cast<std::uint32_t>(index), run.published);
        }
    }
    tx_.resize(frame);
    rx_.resize(frame);
    text_.resize(std::min(text_buffer, MAX_DECODED_TEXT_BYTES));
    // One figure for the sink and the tag writer's pending STRING writes
    // (D-237).
    sink_storage_.resize(delivery_capacity(channel));
    batch_.reserve(device_points);
    companions_.reserve(companions);
    // The order path builds nothing: its Requests, its queue and the list
    // of orders a reconnect ends are made here (D-180).
    build_writes();
    orders_.reserve(channel.max_pending_writes);
    ended_.resize(channel.devices.size());
    set_up_read_backs();
}

void ChannelEngine::seed_point(std::uint32_t device, std::uint32_t point,
                               const TagValue& stored,
                               bool substituted) noexcept {
    if (device < devices_.size() && point < devices_[device].points.size()) {
        seed_point_state(devices_[device].points[point].state, stored,
                         substituted);
    }
}

std::size_t delivery_capacity(const CompiledChannel& channel) noexcept {
    std::size_t request_points = 0;
    std::size_t device_points = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const Request& request : device.plan.requests) {
            request_points = std::max(request_points, request.points.size());
        }
        device_points = std::max(device_points, device.points.size());
    }
    return std::max(request_points, device_points);
}

std::int64_t ChannelEngine::step() noexcept {
    if (taken_) {
        return NEVER;  // its state went to the engine that took it over
    }
    stepped_ = true;
    const std::int64_t now = clock_->monotonic_ns();
    const std::int64_t stale_due =
        std::min(check_staleness(now), check_verdicts(now));
    if (!status_.ok()) {
        return NEVER;
    }
    const std::int64_t own_deadline =
        later(own_close_ns_, channel_->connection.connect_timeout_ns);
    if (!connected_ && own_close_ && now > own_deadline) {
        // A close of our own not followed by a reconnect within
        // `connect_timeout`: the rules of a lost connection apply now,
        // whatever the connect does after (7.3, R-17; review P1).
        apply_loss(CloseReason::NOT_RESUMED);
    }
    if (!connected_) {
        std::int64_t next =
            std::min({try_connect(now), stale_due, expire_unconnected(now)});
        if (own_close_) {
            next = std::min(next, later(own_deadline, 1));
        }
        return next;
    }
    if (transport_->closed_by_peer()) {
        lose(now);  // an idle close (7.3)
        return std::min(next_connect_ns_, stale_due);
    }
    sync_scheduler();
    if (now < quiet_until_ns_) {
        return quiet_until_ns_;  // a serial line's silence (7.2)
    }
    if (discard_before_send_ && !settle(now)) {
        return quiet_until_ns_;  // bytes came during the quiet time (G3)
    }
    // A read-back that is due goes to the scheduler as a read (8.10; B3).
    const std::int64_t read_back_due = finishing_ ? NEVER : hand_read_back(now);
    hold_failing_orders();  // D-283: orders to a failing target wait in 3b
    const Choice choice =
        finishing_ ? scheduler_.take_started(now) : scheduler_.take(now);
    switch (choice.kind) {
        case Choice::Kind::IDLE:
            return std::min(stale_due, read_back_due);
        case Choice::Kind::WAIT:
            return std::min({choice.wake_ns, stale_due, read_back_due});
        case Choice::Kind::ORDER:
            run_order(choice);
            publish_states();
            return clock_->monotonic_ns();
        case Choice::Kind::IDENTITY:
        case Choice::Kind::POLL:
        case Choice::Kind::KEEPALIVE:
        case Choice::Kind::PROBE:
            break;
    }
    exchange(choice);
    publish_states();
    return clock_->monotonic_ns();
}

bool ChannelEngine::settle(std::int64_t now_ns) noexcept {
    if (!transport_->discard_input()) {
        noisy_ = false;
        jammed_ = false;
        return true;
    }
    if (!noisy_) {
        noisy_ = true;
        noisy_since_ns_ = now_ns;
    }
    if (jammed_) {
        return true;  // jammed: counted once, sent all the same
    }
    if (now_ns - noisy_since_ns_ >= JAM_NS) {
        jammed_ = true;
        ++counts_.jams;
        return true;
    }
    quiet_until_ns_ = later(now_ns, quiet_time_ns(channel_->line));
    return false;
}

void ChannelEngine::next_connect_after_backoff(std::int64_t now_ns) noexcept {
    const ConnectionRules& rules = channel_->connection;
    next_connect_ns_ = later(now_ns, backoff_ns_);
    backoff_ns_ = std::min(backoff_ns_ > rules.reconnect_max_ns / 2
                               ? rules.reconnect_max_ns
                               : backoff_ns_ * 2,
                           rules.reconnect_max_ns);
}

std::int64_t ChannelEngine::try_connect(std::int64_t now_ns) noexcept {
    if (now_ns < next_connect_ns_) {
        return next_connect_ns_;
    }
    const ConnectionRules& rules = channel_->connection;
    set_link(ChannelLink::CONNECTING);
    const IoStatus status =
        transport_->connect(later(now_ns, rules.connect_timeout_ns));
    const std::int64_t now = clock_->monotonic_ns();
    if (status == IoStatus::ABANDONED) {
        // A stop gave up the connect: no failure, no back-off (DI 10).
        return now;
    }
    if (status == IoStatus::OK) {
        if (own_close_ &&
            now <= later(own_close_ns_, rules.connect_timeout_ns)) {
            // Back within `connect_timeout` of a close of our own: states,
            // counts and tags are kept (7.3, R-17).
            failures_.resumed();
            ++counts_.resumed;
        } else {
            if (own_close_) {
                // back, but too late (review P1)
                apply_loss(CloseReason::NOT_RESUMED);
            }
            failures_.connected(now);  // keeps counts and demotion
        }
        ++counts_.connects;
        if (channel_->transport == TransportKind::SERIAL) {
            note_serial_opened();  // each open (11.3; 0.27)
        }
        begin_connection();
        return now;
    }
    set_link(ChannelLink::DISCONNECTED);
    if (status == IoStatus::REFUSED) {
        ++counts_.refused;
    }
    // Every failed connect is logged, not only a refused one, so that a
    // channel that never connects is not silent (D-149).
    note_channel_event(ChannelEvent::REFUSED, connect_failure(status));
    if (!own_close_) {
        // CONNECTING with COMM_FAIL (conformance test 16).
        for (std::uint32_t device = 0; device < devices_.size(); ++device) {
            if (channel_->devices[device].enabled) {
                fail_points(device);
            }
        }
    }
    next_connect_after_backoff(now);
    publish_states();
    return next_connect_ns_;
}

void ChannelEngine::begin_connection() noexcept {
    own_close_ = false;
    connected_ = true;
    exchange_open_ = false;
    for (DeviceRun& run : devices_) {
        run.absent_noted = false;  // a summary per connection (11.3)
    }
    set_link(ChannelLink::CONNECTED);
    channel_state_.reset();
    answered_since_connect_ = false;
    quiet_until_ns_ = 0;
    discard_before_send_ = false;
    noisy_ = false;
    jammed_ = false;
    carry_ = 0;
    for (DeviceRun& run : devices_) {
        drop_chain(run);  // a chain never spans a connect (P9)
        // `reconnect` ends every rest: dead blocks are tried again.
        std::fill(run.rests.begin(), run.rests.end(), RequestRest{});
        run.any_resting = false;
    }
    end_reconnected(scheduler_.reconnect(ended_));
    sync_scheduler();
    publish_states();
}

bool ChannelEngine::idle_connection() const noexcept {
    return connected_ && !exchange_open_ && carry_ == 0 && !order_in_progress();
}

bool ChannelEngine::start_connected(const KeptState& kept) noexcept {
    if (stepped_ || connected_ || taken_ || !status_.ok()) {
        return false;
    }
    const std::int64_t now = clock_->monotonic_ns();
    failures_.connected(now);
    counts_.connects = kept.connects;
    counts_.refused = kept.refused;
    begin_connection();
    channel_state_ = kept.channel_state;
    // What came since the earlier engine's last answer is nobody's: a late
    // or repeated answer, which a framing without a transaction id would
    // take for the answer of the first request (the committee's B1).
    drain_kept_ = true;
    if (channel_->transport != TransportKind::TCP) {
        // Serial frames, on a line or over a stream: the first send follows
        // the rule of the send after a bad frame (`after_bad_frame`). It
        // waits the quiet time and discards again before it, so that a
        // device still sending, or a late answer a gateway forwards, is not
        // taken for the first reply (7.2, 7.3; D-229).
        discard_before_send_ = true;
        quiet_until_ns_ = later(now, quiet_time_ns(channel_->line));
    }
    return true;
}

void ChannelEngine::drain_kept() noexcept {
    if (drain_kept_) {
        drain_kept_ = false;
        (void)transport_->discard_input();
    }
}

CloseReason ChannelEngine::connect_failure(IoStatus status) const noexcept {
    switch (status) {
        case IoStatus::REFUSED:
            return CloseReason::REFUSED;
        case IoStatus::TIMEOUT:
            return CloseReason::TIMED_OUT;
        default:
            if (channel_->transport != TransportKind::SERIAL) {
                return CloseReason::UNREACHABLE;
            }
            return transport_->denied() ? CloseReason::NO_ACCESS
                                        : CloseReason::OPEN_FAILED;
    }
}

void ChannelEngine::apply_loss(CloseReason reason) noexcept {
    own_close_ = false;
    ++counts_.losses;
    note_channel_event(ChannelEvent::LOST, reason);
    failures_.lost();
    end_reconnected(scheduler_.reconnect(ended_));
    for (DeviceRun& run : devices_) {
        drop_chain(run);
        run.attempts = 0;
        run.verdict_pending = false;
    }
    // Every device is CONNECTING: `publish_states` writes their points BAD
    // with COMM_FAIL, all at once (conformance test 16).
    publish_states();
}

void ChannelEngine::lose(std::int64_t now_ns) noexcept {
    transport_->close(false);
    end_in_progress();  // after the close, before anything else (7.3)
    drop_read_backs();  // the reconnect's polls read afresh (B3)
    connected_ = false;
    set_link(ChannelLink::DISCONNECTED);
    carry_ = 0;
    apply_loss(CloseReason::PEER);
    next_connect_after_backoff(now_ns);
}

void ChannelEngine::close_own(std::int64_t now_ns, bool lost,
                              CloseReason reason) noexcept {
    transport_->close(true);
    end_in_progress();  // after the close, before anything else (7.3)
    drop_read_backs();  // the reconnect's polls read afresh (B3)
    connected_ = false;
    set_link(ChannelLink::DISCONNECTED);
    carry_ = 0;
    ++counts_.own_closes;
    note_channel_event(ChannelEvent::CLOSED, reason);
    for (DeviceRun& run : devices_) {
        drop_chain(run);  // a chain cut by the close publishes nothing
        run.attempts = 0;
        run.verdict_pending = false;
    }
    if (lost) {
        // The run of time-outs found the connection lost (7.3, R-15): its
        // rules apply at once, and the values go bad (review P1, D-139).
        apply_loss(reason);
    } else {
        own_close_ = true;
        own_close_ns_ = now_ns;
    }
    // At once, but a second close before any valid answer waits for the
    // back-off (7.3).
    if (answered_since_connect_) {
        next_connect_ns_ = now_ns;
        return;
    }
    next_connect_after_backoff(now_ns);
}

void ChannelEngine::sync_scheduler() noexcept {
    for (std::uint32_t device = 0; device < devices_.size(); ++device) {
        const CompiledDevice& compiled = channel_->devices[device];
        if (!compiled.enabled) {
            continue;
        }
        DeviceRun& run = devices_[device];
        // The mode from the tracker's state (D-147, ruling item 2); a round
        // of the identity check starts as the device enters IDENTITY.
        const DeviceMode mode = mode_of(device);
        if (mode == DeviceMode::IDENTITY && !run.identity_round) {
            start_identity_round(device);
        } else if (mode != DeviceMode::IDENTITY) {
            run.identity_round = false;
        }
        scheduler_.set_mode(device, mode);
        if (run.any_resting) {
            // A resting block is polled again at the end of its back-off;
            // a further failure rests it again, for twice as long (G8).
            const std::int64_t now = clock_->monotonic_ns();
            run.any_resting = false;
            for (std::uint32_t request = 0; request < run.rests.size();
                 ++request) {
                RequestRest& rest = run.rests[request];
                if (rest.resting && now >= rest.until_ns) {
                    rest.resting = false;
                    scheduler_.rest(device, request, false);
                }
                run.any_resting = run.any_resting || rest.resting;
            }
        }
        // One probe for every demoted device of a unit (Q5).
        if (failures_.probes_for_unit(device)) {
            scheduler_.set_probe(
                device, failures_.probe_due_ns(device),
                std::min(compiled.failure.timeout_ns, PROBE_TIMEOUT_MAX_NS));
        } else {
            scheduler_.clear_probe(device);
        }
    }
}

void ChannelEngine::cut_chain(std::uint32_t device, bool more) noexcept {
    DeviceRun& run = devices_[device];
    // Only the COMM_FAIL samples of failed parts are kept, in place and
    // without allocation; nothing a part read is published (P9, K4).
    const auto failed_end = std::partition(
        run.chain.begin(), run.chain.end(), [](const DeliveredSample& sample) {
            return sample.sample.outcome == Outcome::COMM_FAIL;
        });
    run.chain.erase(failed_end, run.chain.end());
    if (more) {
        run.chain_cut = true;  // the parts that follow are read, not published
        return;
    }
    process(device, run.chain);
    drop_chain(run);
}

void ChannelEngine::drop_order_chains(const Choice& choice) noexcept {
    // Exactly the chains the scheduler dropped (D-180): each publishes
    // nothing. A chain on another unit goes on, and what it holds is kept,
    // so that it is published whole or not at all (5.5).
    if (!choice.chain_dropped) {
        return;
    }
    for (std::uint32_t device = 0; device < devices_.size(); ++device) {
        if (scheduler_.chain_dropped_on(choice, device)) {
            drop_chain(devices_[device]);
        }
    }
}

void ChannelEngine::drop_chain(DeviceRun& run) noexcept {
    run.chain.clear();
    run.chain_text_used = 0;
    run.chain_overflow = false;
    run.chain_cut = false;
}

void ChannelEngine::publish_states() noexcept {
    for (std::uint32_t device = 0; device < devices_.size(); ++device) {
        DeviceRun& run = devices_[device];
        const DeviceStatus state = failures_.state(device);
        note_transitions(device, state);
        if (state == run.published) {
            continue;
        }
        run.published = state;
        tags_->device_state(device, state);
        if (state == DeviceStatus::DEMOTED ||
            state == DeviceStatus::CONNECTING) {
            // What a chain held from before is never published (P9).
            drop_chain(run);
            fail_points(device);  // BAD with COMM_FAIL (7.4, 7.3)
        }
    }
}

void ChannelEngine::note_transitions(std::uint32_t device,
                                     DeviceStatus state) noexcept {
    DeviceRun& run = devices_[device];
    // A demotion and the recovery that ends it, once each: a demoted device
    // is DEMOTED again after every reconnect, which is not a new demotion
    // (11.3; D-149). A recovery by a probe answered with a refusal of
    // service is no "recovered" (D-278): the episode stays open until the
    // device serves, or ends in REFUSING, whose record says what happened.
    const bool away =
        state == DeviceStatus::CONNECTING || state == DeviceStatus::DISABLED;
    if (state == DeviceStatus::DEMOTED && !run.logged_demoted) {
        run.logged_demoted = true;
        note_event(device, DeviceEvent::DEMOTED, 0, 0, {});
    } else if (run.logged_demoted && state == DeviceStatus::REFUSING) {
        run.logged_demoted = false;
    } else if (run.logged_demoted && state != DeviceStatus::DEMOTED && !away &&
               failures_.served(device)) {
        run.logged_demoted = false;
        note_event(device, DeviceEvent::RECOVERED, 0, 0, {});
    }
    // A refusal of service and the answer that ends it, once each, in the
    // same way: REFUSING is kept across a reconnect (7.4; D-278).
    if (state == DeviceStatus::REFUSING && !run.logged_refusing) {
        run.logged_refusing = true;
        note_event(device, DeviceEvent::REFUSING, 0, 0, {});
    } else if (run.logged_refusing && state != DeviceStatus::REFUSING &&
               !away) {
        run.logged_refusing = false;
        note_event(device, DeviceEvent::SERVING, 0, 0, {});
    }
}

void ChannelEngine::fail_points(std::uint32_t device) noexcept {
    DeviceRun& run = devices_[device];
    if (run.comm_failed) {
        return;
    }
    run.comm_failed = true;
    const CompiledDevice& compiled = channel_->devices[device];
    const SampleTimes times{.receive_time_ns = clock_->realtime_ns(),
                            .receive_mono_ns = clock_->monotonic_ns()};
    const RawSample failure{.outcome = Outcome::COMM_FAIL};
    for (std::uint32_t point = 0; point < run.points.size(); ++point) {
        if (!run.points[point].polled) {
            continue;
        }
        process_sample(compiled.points[point].rules, run.points[point].state,
                       failure, {}, times, processed_);
        tags_->write_point(device, point, processed_);
    }
}

void ChannelEngine::fail_request(const Choice& choice) noexcept {
    // The points of a request that failed go bad (5.2, annex A; review P2),
    // and in a chain the points that depend on them too (5.5, review G1).
    const Request& request =
        channel_->devices[choice.device].plan.requests[choice.request];
    sink_count_ = 0;
    for (const std::uint32_t point : request.points) {
        if (sink_count_ < sink_storage_.size()) {
            sink_storage_[sink_count_++] = DeliveredSample{
                .point = point,
                .sample = RawSample{.outcome = Outcome::COMM_FAIL}};
        }
    }
    deliver(choice, std::span(sink_storage_).first(sink_count_));
}

std::int64_t ChannelEngine::check_verdicts(std::int64_t now_ns) noexcept {
    std::int64_t next = NEVER;
    for (std::uint32_t device = 0; device < devices_.size(); ++device) {
        DeviceRun& run = devices_[device];
        if (!run.verdict_pending) {
            continue;
        }
        if (now_ns < run.verdict_ns) {
            next = std::min(next, run.verdict_ns);
            continue;
        }
        // Retries still waiting for their turn: the points go bad now, and the
        // retries go on as attempts to recover (J2). Demotion still counts the
        // request once, when its attempts end.
        run.verdict_pending = false;
        fail_points_of(
            device,
            channel_->devices[device].plan.requests[run.verdict_request]);
        ++counts_.early_verdicts;
    }
    return next;
}

std::int64_t ChannelEngine::check_staleness(std::int64_t now_ns) noexcept {
    std::int64_t next = NEVER;
    for (std::uint32_t device = 0; device < devices_.size(); ++device) {
        const CompiledDevice& compiled = channel_->devices[device];
        if (!compiled.enabled) {
            continue;
        }
        DeviceRun& run = devices_[device];
        if (mode_of(device) == DeviceMode::IDENTITY) {
            continue;  // no point tag is written while the check is pending
        }
        for (std::uint32_t point = 0; point < run.points.size(); ++point) {
            const PointRules& rules = compiled.points[point].rules;
            PointState& state = run.points[point].state;
            if (!run.points[point].polled) {
                continue;
            }
            if (check_stale(rules, state, now_ns, processed_)) {
                tags_->write_point(device, point, processed_);
            }
            next = std::min(next, stale_due(rules, state, now_ns));
        }
    }
    return next;
}

ChannelEngine::End ChannelEngine::attempt(const Choice& choice,
                                          DecodeResult& decoded) noexcept {
    const CompiledDevice& device = channel_->devices[choice.device];
    DeviceRun& run = devices_[choice.device];
    const Request& request = device.plan.requests[choice.request];
    Attempt sent{.framing = framing_of(channel_->transport)};
    TxBuffer out{.bytes = std::span(tx_).first(run.max_frame)};
    const EncodeResult encoded =
        protocol_->encode(device, channel_state_, request, sent, out);
    if (encoded.kind != EncodeResult::Kind::OK ||
        encoded.length > out.bytes.size()) {
        return End::NOT_SENT;
    }
    // `settle` dropped what came during the quiet time in this same step,
    // just before this send (7.2, G3).
    discard_before_send_ = false;
    attempt_sent_ = false;
    attempt_silent_ = false;
    if (transport_->closed_by_peer()) {
        return End::CLOSED;  // checked before a write (7.3)
    }
    drain_kept();
    const std::int64_t sent_ns = clock_->monotonic_ns();
    exchange_open_ = true;  // until its whole answer is read (D-226)
    const IoStatus status =
        transport_->send(std::span(tx_).first(encoded.length));
    ++counts_.requests;
    ++run.diag.requests;
    request_rate_.add(sent_ns);
    if (status == IoStatus::PARTIAL) {
        attempt_sent_ = true;
        return End::PARTIAL;
    }
    if (status != IoStatus::OK) {
        return End::CLOSED;  // nothing sent: the connection failed
    }
    attempt_sent_ = true;
    std::int64_t timeout = device.failure.timeout_ns;
    if (choice.kind == Choice::Kind::PROBE) {
        // At most 1 s (7.4), and ended when the next poll falls due (G7).
        timeout = std::min(timeout, PROBE_TIMEOUT_MAX_NS);
    }
    if ((choice.kind == Choice::Kind::PROBE ||
         choice.kind == Choice::Kind::ORDER) &&
        choice.timeout_ns > 0) {
        // A probe's window (G7); a READ_NOW's expiry (8.7).
        timeout = std::min(timeout, choice.timeout_ns);
    }
    std::size_t have = 0;
    std::size_t frame_bytes = 0;
    const End end =
        wait_answer(choice.device, request, sent, encoded.length,
                    encoded.expected_max, timeout, have, frame_bytes);
    if (end != End::ANSWER) {
        return end;
    }
    // A complete frame: its time to the first byte (`response_ms`). Bytes
    // carried from before the send count as 0.
    run.response.add(first_byte_ns_ - sent_ns);
    if (channel_->transport == TransportKind::SERIAL) {
        // The silence before the next request, from the last byte (7.2).
        quiet_until_ns_ =
            later(clock_->monotonic_ns(), inter_frame_gap_ns(channel_->line));
    }
    SampleSink sink(sink_storage_, text_);
    decoded = protocol_->decode(device, run.protocol, request, sent,
                                std::span(rx_).first(frame_bytes), sink);
    if (decoded.kind == DecodeResult::Kind::ECHO_MISMATCH) {
        // Not an answer a read has: a broken one (DI 0.20, D-285).
        decoded.kind = DecodeResult::Kind::BROKEN;
    }
    sink_count_ = sink.samples().size();
    check_text(run, std::span(rx_).first(frame_bytes), sink);
    count_answer(run, decoded);
    // Bytes after the frame: on a stream the start of the next one, kept;
    // on a serial line noise, discarded by the quiet-time rule (Q12).
    if (have > frame_bytes && channel_->transport != TransportKind::SERIAL) {
        std::copy(rx_.begin() + static_cast<std::ptrdiff_t>(frame_bytes),
                  rx_.begin() + static_cast<std::ptrdiff_t>(have), rx_.begin());
        carry_ = have - frame_bytes;
    } else if (have > frame_bytes) {
        discard_before_send_ = true;
    }
    if (decoded.kind == DecodeResult::Kind::BROKEN) {
        return End::BROKEN;
    }
    // Either gateway answer is an unreachable unit for the reads (7.4);
    // a write tells them apart (write_outcome.h; R-19). TARGET_SILENT is
    // kept aside: on a side-effect read it is a loss (7.3, D-386).
    attempt_silent_ = decoded.kind == DecodeResult::Kind::TARGET_SILENT;
    return decoded.kind == DecodeResult::Kind::UNREACHABLE || attempt_silent_
               ? End::UNREACHABLE
               : End::ANSWER;
}

ChannelEngine::End ChannelEngine::wait_answer(
    std::uint32_t device, const Request& request, const Attempt& sent,
    std::size_t request_bytes, std::size_t expected_max,
    std::int64_t timeout_ns, std::size_t& have, std::size_t& frame_bytes,
    std::int64_t cap_ns) noexcept {
    const LineTiming& line = channel_->line;
    // A gateway forwards the serial line's answer as it arrives, in pieces
    // further apart than the margin: the rest of an answer on
    // `rtu_over_tcp` has the request's time-out too (7.1; D-372).
    const std::int64_t forwarded =
        channel_->transport == TransportKind::RTU_OVER_TCP ? timeout_ns : 0;
    const std::int64_t first_deadline =
        std::min(first_byte_deadline_ns(line, clock_->monotonic_ns(),
                                        request_bytes, timeout_ns),
                 cap_ns);
    // The latest the answer may end: begun at the last instant of the first
    // stage. A stale frame never moves the wait past it (P3), nor does
    // anything move it past `cap_ns` (8.7).
    const std::int64_t latest = std::min(
        answer_deadline_ns(line, first_deadline, expected_max, forwarded),
        cap_ns);
    std::int64_t deadline = first_deadline;
    bool started = false;  // bytes that may start this request's answer
    have = carry_;  // bytes a stream delivered after the last frame (Q12)
    carry_ = 0;
    first_byte_ns_ = clock_->monotonic_ns();
    for (;;) {
        if (have > 0) {
            switch (scan(device, request, sent, have, frame_bytes)) {
                case Scan::COMPLETE:
                    exchange_open_ = false;
                    return End::ANSWER;
                case Scan::BROKEN:
                    return End::BROKEN;
                case Scan::MORE:
                    break;
            }
        }
        // Only bytes left after stale frames are dropped start the second
        // stage; when all were stale, the first deadline holds again.
        if (have == 0) {
            started = false;
            deadline = first_deadline;
        } else if (!started) {
            started = true;
            deadline = std::min(answer_deadline_ns(line, clock_->monotonic_ns(),
                                                   expected_max, forwarded),
                                latest);
        }
        if (have >= rx_.size()) {
            return End::BROKEN;  // more than `max_frame_bytes` (7.1)
        }
        std::size_t got = 0;
        const IoStatus status =
            transport_->receive(std::span(rx_).subspan(have), deadline, got);
        if (status == IoStatus::ABANDONED) {
            return End::ABANDONED;
        }
        if (status == IoStatus::TIMEOUT) {
            return started ? End::BROKEN : End::TIMEOUT;
        }
        if (status != IoStatus::OK || got == 0) {
            // Closed or failed; OK with nothing read is a transport fault,
            // taken as a failed connection (Q8, Q14).
            return End::CLOSED;
        }
        if (have == 0) {
            // The first byte of this answer, stale frames dropped (11.1,
            // `response_ms`).
            first_byte_ns_ = clock_->monotonic_ns();
        }
        have += got;
    }
}

ChannelEngine::Scan ChannelEngine::scan(std::uint32_t device,
                                        const Request& request,
                                        const Attempt& sent, std::size_t& have,
                                        std::size_t& frame_bytes) noexcept {
    while (have > 0) {
        const FrameState state =
            protocol_->frame_state(request, sent, std::span(rx_).first(have));
        if (state.kind == FrameState::Kind::NEED_MORE) {
            return Scan::MORE;
        }
        if (state.kind == FrameState::Kind::BROKEN || state.length == 0 ||
            state.length > have) {
            return Scan::BROKEN;
        }
        if (state.kind == FrameState::Kind::COMPLETE) {
            frame_bytes = state.length;
            return Scan::COMPLETE;
        }
        // STALE: an answer to an earlier request; drop it and wait on to the
        // same deadline (7.2, 7.3), noted for the log (11.3; DI 0.26).
        ++counts_.stale_frames;
        note_stale_frame(device, request.unit_id, state.received_unit);
        std::copy(rx_.begin() + static_cast<std::ptrdiff_t>(state.length),
                  rx_.begin() + static_cast<std::ptrdiff_t>(have), rx_.begin());
        have -= state.length;
    }
    return Scan::MORE;
}

void ChannelEngine::exchange(const Choice& choice) noexcept {
    drop_order_chains(choice);
    DecodeResult decoded;
    const End end = attempt(choice, decoded);
    const std::int64_t now = clock_->monotonic_ns();
    switch (end) {
        case End::NOT_SENT:
            // The protocol cannot encode it: the request ends failed
            // without I/O, and the engine moves on (Q11).
            if (choice.kind == Choice::Kind::PROBE) {
                failures_.probe_ended(choice.device, false, now);
                scheduler_.probe_done();
            } else if (choice.kind == Choice::Kind::IDENTITY ||
                       choice.identity_keepalive) {
                identity_failed(choice, End::NOT_SENT);
            } else {
                fail_request(choice);
            }
            return;
        case End::CLOSED:
            // A side-effect read sent whole may have cleared its flags
            // (7.3, D-386); then every device of the channel at once, no
            // retries.
            if (attempt_sent_) {
                note_side_effect_lost(choice.device,
                                      channel_->devices[choice.device]
                                          .plan.requests[choice.request],
                                      End::CLOSED);
            }
            lose(now);
            return;
        case End::ABANDONED:
            // A stop gave up the read in flight: nothing is counted and
            // nothing written, its points keep their values (DI 9.2, 10,
            // R-14). The worker stops at this boundary.
            return;
        case End::PARTIAL:
            if (channel_->transport == TransportKind::SERIAL) {
                failed(choice, End::TIMEOUT);  // as a time-out (7.2, Q7)
            } else {
                // a frame not taken whole (7.3)
                close_own(now, false, CloseReason::PARTIAL);
            }
            return;
        case End::ANSWER:
            answered(choice, decoded);
            return;
        case End::TIMEOUT:
        case End::BROKEN:
        case End::UNREACHABLE:
            failed(choice, end);
            return;
    }
}

void ChannelEngine::answered(const Choice& choice,
                             const DecodeResult& decoded) noexcept {
    const std::uint32_t device = choice.device;
    DeviceRun& run = devices_[device];
    const CompiledDevice& compiled = channel_->devices[device];
    const Request& request = compiled.plan.requests[choice.request];
    const std::int64_t now = clock_->monotonic_ns();
    if (choice.kind == Choice::Kind::IDENTITY || choice.identity_keepalive) {
        // An identity keep-alive is an identity read (D-147, S8): its
        // samples go to the check, never to the tags.
        identity_answered(choice, decoded);
        return;
    }
    // An answer of another request does not end the attempts and verdict of
    // a failing request whose retry waits in 3b (D-283): its device's other
    // requests go meanwhile.
    if (!scheduler_.retry_pending(device) ||
        scheduler_.retry_request(device) == choice.request) {
        run.attempts = 0;
        run.verdict_pending = false;
    }
    if (choice.kind == Choice::Kind::PROBE) {
        // The device answered, busy or not: it is alive (7.4). While no
        // unit is eligible, when its time-out would add to the run, the
        // answer empties the run and counts as the connection's valid
        // answer (D-375); otherwise it does neither (R10).
        if (failures_.probe_answer_seen()) {
            probe_proves_connection();
        }
        failures_.probe_ended(device, true, now, refuses_service(decoded));
        scheduler_.probe_done();
        // The device answered: none of its requests is failing (D-283).
        scheduler_.clear_failing(device);
        if (choice.identity_probe) {
            // A probe by the identity cycle (D-147, S4): the device is
            // alive, its samples are dropped, and the check that the
            // recovery starts reads its cycle. The probe was the cycle's
            // first request and the scheduler is in IDENTITY already, so
            // the next cycle is asked for here; nothing else would.
            if (!scheduler_.identity_running(device)) {
                scheduler_.identity_again(
                    device, now, Scheduler::IdentityFloor::FASTEST_PERIOD);
            }
            return;
        }
        if (choice.cycle && decoded.kind == DecodeResult::Kind::BUSY) {
            // A busy part cuts its chain, as a poll's does (H4).
            cut_chain(device, request.chained);
        } else if (choice.cycle) {
            // A whole poll cycle as a probe (R8): published as a poll.
            if (decoded.kind == DecodeResult::Kind::DEVICE_INVALID) {
                request_samples(request, Outcome::DEVICE_INVALID);
            } else if (decoded.kind == DecodeResult::Kind::ABSENT) {
                // As a poll's (the review of PR 366): whatever the
                // protocol left in the sink is not published.
                request_samples(request, Outcome::ABSENT);
            }
            deliver(choice, std::span(sink_storage_).first(sink_count_));
        }
        return;
    }
    // A valid answer to a poll: the reconnect back-off starts from `min`
    // again, and the run of time-outs is empty (7.3).
    answered_since_connect_ = true;
    backoff_ns_ = channel_->connection.reconnect_min_ns;
    failures_.answer_seen();
    // A valid answer, busy too, ends the request's failing (D-283).
    scheduler_.set_failing(device, choice.request, false);
    if (decoded.kind == DecodeResult::Kind::BUSY) {
        // Busy never counts and is never retried (7.4, annex A, test 19;
        // the lead's ruling on D-12): the points keep their values, STALE
        // by `max_age`.
        (void)failures_.request_ended(device, RequestEnd::NOT_COUNTED, now);
        // A busy part cuts its chain: nothing it read is published, and the
        // parts that follow are read but not published (P9); its failed
        // parts still go bad (K4).
        cut_chain(device, request.chained);
        return;
    }
    if (refuses_service(decoded)) {
        // An answer that refuses service: no RUNNING by it, and a full
        // period of them makes the device REFUSING (3.5, 7.4; D-278).
        (void)failures_.refused_service(device, now);
    } else {
        (void)failures_.request_ended(device, RequestEnd::ANSWERED, now);
    }
    if (choice.kind == Choice::Kind::POLL) {
        run.rests[choice.request] = RequestRest{};  // its block answers (G8)
        ++run.answers;
    }
    if (whole_answer(choice, decoded)) {
        deliver(choice, std::span(sink_storage_).first(sink_count_));
    }
}

bool ChannelEngine::whole_answer(const Choice& choice,
                                 const DecodeResult& decoded) noexcept {
    const std::uint32_t device = choice.device;
    DeviceRun& run = devices_[device];
    const Request& request =
        channel_->devices[device].plan.requests[choice.request];
    const bool refused = decoded.kind == DecodeResult::Kind::SPLIT;
    if ((refused && !scheduler_.refused(device, choice.request)) ||
        decoded.kind == DecodeResult::Kind::ABSENT) {
        // Not on this device: its points are ABSENT (5.2, 6.3), logged
        // once per connection (11.3).
        if (!run.absent_noted) {
            run.absent_noted = true;
            note_event(device, DeviceEvent::POINT_ABSENT, 0,
                       static_cast<std::uint32_t>(request.points.size()), {});
        }
        request_samples(request, Outcome::ABSENT);
    } else if (refused) {
        return false;  // its split form follows
    } else if (decoded.kind == DecodeResult::Kind::DEVICE_INVALID) {
        // The device answered that it cannot serve the request's values
        // now (2.2, 5.2 row 4, annex A): every point is written
        // DEVICE_INVALID, BAD without COMM_FAIL, and counted in `invalid`
        // (#364, D-278).
        request_samples(request, Outcome::DEVICE_INVALID);
    }
    return true;
}

void ChannelEngine::request_samples(const Request& request,
                                    Outcome outcome) noexcept {
    // Whatever the protocol put in the sink is replaced.
    sink_count_ = 0;
    for (const std::uint32_t point : request.points) {
        if (sink_count_ < sink_storage_.size()) {
            sink_storage_[sink_count_++] = DeliveredSample{
                .point = point, .sample = RawSample{.outcome = outcome}};
        }
    }
}

void ChannelEngine::after_bad_frame(const Request& request, End end) noexcept {
    if (end == End::UNREACHABLE) {
        return;  // a valid frame: only its unit failed
    }
    const std::int64_t now = clock_->monotonic_ns();
    if (channel_->transport == TransportKind::TCP) {
        // A broken frame on a stream, or a lost side-effect read, closes
        // the connection (7.3).
        if (end == End::BROKEN || request.side_effect) {
            close_own(now, false,
                      end == End::BROKEN ? CloseReason::BROKEN
                                         : CloseReason::SIDE_EFFECT);
        }
        return;
    }
    if (channel_->transport == TransportKind::RTU_OVER_TCP &&
        request.side_effect && end != End::BROKEN) {
        // A lost side-effect read closes the stream to the gateway too
        // (7.3, D-322): request bytes not yet taken may still reach the
        // device, whose flags a late read would clear with no one to
        // receive them. The reconnect discards whatever was in flight.
        close_own(now, false, CloseReason::SIDE_EFFECT);
        return;
    }
    // A serial line, or serial frames over a stream: discard input and keep
    // the quiet time before the next request to any device, and discard
    // again before that request (7.2, 7.3; review P6).
    (void)transport_->discard_input();
    discard_before_send_ = true;
    quiet_until_ns_ = later(now, quiet_time_ns(channel_->line));
}

void ChannelEngine::probe_proves_connection() noexcept {
    // As a poll's answer does (7.3): the next close reconnects at once, and
    // the back-off starts from `min` again.
    answered_since_connect_ = true;
    backoff_ns_ = channel_->connection.reconnect_min_ns;
}

void ChannelEngine::probe_failed(const Choice& choice, DeviceRun& run, End end,
                                 std::int64_t now) noexcept {
    const std::uint32_t device = choice.device;
    bool lost = false;
    if (end == End::UNREACHABLE) {
        // A gateway's exception is a valid frame: with no unit eligible it
        // empties the run, as its time-out would have added to it, and
        // counts as the connection's valid answer (7.3; D-375). With a unit
        // eligible it does neither (R10).
        if (failures_.probe_answer_seen()) {
            probe_proves_connection();
        }
        failures_.probe_ended(device, false, now);
    } else if (end != End::TIMEOUT) {
        failures_.probe_ended(device, false, now);
    } else if (!choice.windowed) {
        // No byte by its time-out: with no unit eligible, it adds to the
        // run, which may lose the connection (7.3; D-375).
        lost = failures_.probe_timed_out(device, now).lost;
    }
    // A probe cut short to a window and not answered in it is no failed
    // probe: the device may only be slower than the window. The due time
    // stands, and the floor probe with the whole time-out follows (review
    // J1).
    scheduler_.probe_done();
    drop_chain(run);
    if (lost && connected_) {
        close_own(now, true, CloseReason::TIMEOUTS);
    }
}

void ChannelEngine::failed(const Choice& choice, End end) noexcept {
    const std::uint32_t device = choice.device;
    DeviceRun& run = devices_[device];
    const CompiledDevice& compiled = channel_->devices[device];
    const Request& request = compiled.plan.requests[choice.request];
    const bool probe = choice.kind == Choice::Kind::PROBE;
    if (end == End::BROKEN) {
        ++counts_.broken;
        ++run.diag.errors;  // a broken answer (D-146)
    } else {
        ++counts_.timeouts;
        if (end == End::TIMEOUT) {
            ++run.diag.timeouts;
        }
    }
    after_bad_frame(request, end);
    note_side_effect_lost(device, request, end);
    const std::int64_t now = clock_->monotonic_ns();
    // The lead's ruling on D-12: a time-out is retried, and on a serial
    // line a broken frame; an exception answer never (a gateway has waited
    // already); never a side-effect read, a probe, or over a closed
    // connection (7.1, 6.6).
    const bool retryable =
        end == End::TIMEOUT ||
        (end == End::BROKEN && channel_->transport != TransportKind::TCP);
    if (retryable && connected_ && !probe && !request.side_effect &&
        run.attempts < compiled.failure.retries) {
        if (run.attempts == 0 && !choice.identity_keepalive &&
            (choice.kind == Choice::Kind::POLL ||
             choice.kind == Choice::Kind::KEEPALIVE)) {
            // The verdict does not wait for retries that wait for their
            // turn: one period of the group, or the retries' time-outs if
            // longer (J2), whether the first attempt was a poll or a
            // keep-alive (review M1).
            const std::int64_t period =
                channel_->poll_groups[request.poll_group].period_ns;
            run.verdict_pending = true;
            run.verdict_request = choice.request;
            run.verdict_ns =
                later(now, std::max(period, compiled.failure.timeout_ns *
                                                static_cast<std::int64_t>(
                                                    compiled.failure.retries)));
        }
        ++run.attempts;
        ++counts_.retries;
        scheduler_.retry(device, choice.request, now,
                         choice.identity_keepalive);
        return;
    }
    if (choice.kind == Choice::Kind::IDENTITY || choice.identity_keepalive) {
        identity_failed(choice, end);
        return;
    }
    run.attempts = 0;
    run.verdict_pending = false;
    if (probe) {
        probe_failed(choice, run, end, now);
        return;
    }
    // A failed part of a chain is part of the chain: the points that depend
    // on it go bad through their companions' outcome when the chain's last
    // request is in (5.5, test 8; G1). Its own points go bad now, not at the
    // chain's end (J2: the verdict does not wait for the other parts).
    if (request.chained) {
        fail_points_of(device, request);
    }
    fail_request(choice);
    // Whether 7.4 counts this failure: a request is failing only then
    // (D-283; not within startup_grace, nor a time-out that loses the
    // connection).
    const std::uint32_t counted = failures_.failure_count(device);
    if (end == End::BROKEN) {
        (void)failures_.request_ended(device, RequestEnd::FAILED, now);
        mark_failing(choice, counted);
        rest_if_dead_block(choice);
        return;
    }
    if (end == End::UNREACHABLE) {
        // The lead's revised ruling on D-12: the gateway's "did not
        // respond" counts toward its unit's demotion, without a retry, but
        // is a valid frame from the gateway: it proves the connection and
        // empties the run of time-outs like any valid answer (7.3).
        answered_since_connect_ = true;
        backoff_ns_ = channel_->connection.reconnect_min_ns;
        failures_.answer_seen();
        (void)failures_.request_ended(device, RequestEnd::FAILED, now);
        mark_failing(choice, counted);
        rest_if_dead_block(choice);
        return;
    }
    // A time-out counts toward demotion and adds to the run (7.3, 7.4).
    const FailureTracker::TimeoutEnd timed_out =
        failures_.read_timed_out(device, now);
    if (timed_out.lost && connected_) {
        // the run spans every live unit (7.3)
        close_own(now, true, CloseReason::TIMEOUTS);
        return;
    }
    mark_failing(choice, counted);
    rest_if_dead_block(choice);
}

bool ChannelEngine::order_target_failing(
    const EngineOrder& order) const noexcept {
    // The order's own point: a READ_NOW's point, else the output's
    // feedback point(s), else its written point (D-283, DI 8.13.4).
    const CompiledDevice& compiled = channel_->devices[order.device];
    std::uint32_t device = order.device;
    std::array<std::uint32_t, 2> points{order.point, order.point};
    std::size_t count = 1;
    if (!order.read_now) {
        if (order.output >= compiled.outputs.size()) {
            return false;
        }
        const CompiledOutput& output = compiled.outputs[order.output];
        if (output.feedback_count > 0) {
            device = output.feedback_device.value_or(order.device);
            points = output.feedback_points;
            count = output.feedback_count;
        } else {
            points[0] = output.point;
        }
    }
    bool read = false;
    for (std::size_t index = 0; index < count; ++index) {
        if (device >= devices_.size() ||
            points.at(index) >= devices_[device].points.size()) {
            continue;
        }
        const PointRun& point = devices_[device].points[points.at(index)];
        if (!point.polled) {
            continue;
        }
        read = true;
        if ((point.state.flags &
             static_cast<std::uint16_t>(tag::QualityFlag::COMM_FAIL)) != 0) {
            return true;
        }
    }
    // A point that is never read (a write-only output with no feedback)
    // follows its unit's failure count (7.4).
    return !read && failures_.failure_count(order.device) > 0;
}

void ChannelEngine::hold_failing_orders() noexcept {
    const std::int64_t now = clock_->monotonic_ns();
    for (const PendingOrder& pending : orders_) {
        if (!pending.sent) {
            scheduler_.set_order_held(pending.order.ticket,
                                      order_target_failing(pending.order), now);
        }
    }
}

void ChannelEngine::mark_failing(const Choice& choice,
                                 std::uint32_t counted_before) noexcept {
    // A poll or keep-alive whose failure 7.4 counted, after its retries: it
    // waits in 3b until it answers (D-283). The count only rises with it.
    if ((choice.kind == Choice::Kind::POLL ||
         choice.kind == Choice::Kind::KEEPALIVE) &&
        failures_.failure_count(choice.device) > counted_before) {
        scheduler_.set_failing(choice.device, choice.request, true);
    }
}

void ChannelEngine::rest_if_dead_block(const Choice& choice) noexcept {
    if (choice.kind != Choice::Kind::POLL) {
        return;
    }
    const std::uint32_t device = choice.device;
    DeviceRun& run = devices_[device];
    const FailureRules& rules = channel_->devices[device].failure;
    RequestRest& rest = run.rests[choice.request];
    if (rest.failures == 0) {
        rest.answers_mark = run.answers;
    }
    if (rest.failures < UINT8_MAX) {
        ++rest.failures;
    }
    // The device answered other requests since this one began to fail: a
    // dead block of a live device, which demotion never ends (G8).
    // A part of a chain never rests: the chain is read whole every period,
    // and with J2 its points go bad on time (the lead's ruling K1).
    if (rest.failures < rules.demote_after ||
        run.answers == rest.answers_mark || !failures_.polled(device) ||
        scheduler_.in_chain(device, choice.request)) {
        return;
    }
    const std::int64_t now = clock_->monotonic_ns();
    rest.backoff_ns = rest.backoff_ns == 0
                          ? rules.backoff_ns
                          : std::min(rest.backoff_ns > rules.backoff_max_ns / 2
                                         ? rules.backoff_max_ns
                                         : rest.backoff_ns * 2,
                                     rules.backoff_max_ns);
    rest.until_ns = later(now, rest.backoff_ns);
    rest.resting = true;
    run.any_resting = true;
    scheduler_.rest(device, choice.request, true);
    ++counts_.rests;
}

void ChannelEngine::fail_points_of(std::uint32_t device,
                                   const Request& request) noexcept {
    sink_count_ = 0;
    for (const std::uint32_t point : request.points) {
        if (sink_count_ < sink_storage_.size()) {
            sink_storage_[sink_count_++] = DeliveredSample{
                .point = point,
                .sample = RawSample{.outcome = Outcome::COMM_FAIL}};
        }
    }
    process(device, std::span(sink_storage_).first(sink_count_));
}

void ChannelEngine::deliver(const Choice& choice,
                            std::span<const DeliveredSample> samples) noexcept {
    DeviceRun& run = devices_[choice.device];
    const Request& request =
        channel_->devices[choice.device].plan.requests[choice.request];
    const bool poll = choice.kind == Choice::Kind::POLL || choice.cycle;
    if (poll && (request.chained || !run.chain.empty() || run.chain_overflow ||
                 run.chain_cut)) {
        // A chain of companions is published when its last request is in
        // (5.5): held until then. A chain that does not fit its buffer, or
        // one with a failed part, is published not at all, never in part
        // (P9); an overflow is counted.
        // A held answer's text is copied into the chain text room: the
        // frame and the text buffer hold one answer only (5.5, #302).
        for (const DeliveredSample& sample : samples) {
            if (run.chain.size() == run.chain.capacity()) {
                run.chain_overflow = true;
                break;
            }
            DeliveredSample held = sample;
            if (request.chained && !run.chain_cut && !hold_text(run, held)) {
                run.chain_overflow = true;
                break;
            }
            run.chain.push_back(held);
        }
        if (request.chained) {
            return;
        }
        if (run.chain_cut) {
            cut_chain(choice.device, false);  // its end: the failures only
            return;
        }
        if (run.chain_overflow) {
            ++counts_.chain_overflows;
        } else {
            process(choice.device, run.chain);
        }
        drop_chain(run);
        return;
    }
    process(choice.device, samples);
}

void ChannelEngine::set_up_identity(std::uint32_t device_index,
                                    std::int64_t now_ns) {
    const CompiledDevice& device = channel_->devices[device_index];
    DeviceRun& run = devices_[device_index];
    if (!device.identify.empty() || !device.restart_indication.empty()) {
        if (status_.ok()) {
            status_ = check_identity_points(device);
        }
        // The processing of identity and restart samples in an identity
        // round, apart from the points' own states (ruling item 2).
        run.scratch.resize(device.points.size());
        for (std::size_t point = 0; point < device.points.size(); ++point) {
            init_point_state(run.scratch[point],
                             device.points[point].rules.tag_type);
            reset_point_state(run.scratch[point],
                              device.points[point].rules.tag_type, now_ns);
        }
    }
    if (!device.identify.empty()) {
        run.identity.emplace(device.identify);
    }
    if (!device.restart_indication.empty()) {
        run.restart.emplace(device.restart_indication);
    }
}

bool ChannelEngine::is_restart_point(const CompiledDevice& device,
                                     std::uint32_t point) noexcept {
    return std::any_of(
        device.restart_indication.begin(), device.restart_indication.end(),
        [&](const RestartRule& rule) { return rule.point == point; });
}

void ChannelEngine::order_batch(
    std::uint32_t device, std::span<const DeliveredSample> samples) noexcept {
    const DeviceRun& run = devices_[device];
    const CompiledDevice& compiled = channel_->devices[device];
    // The points of restart rules first, so that a restart drops the rest
    // of the answer (ruling item 6); then points without companions, so
    // that a dependent point sees what its companions' own processing gave
    // them (5.5, D-131): three passes into the engine's own storage,
    // nothing allocated (P8).
    const auto pass_of = [&](std::uint32_t point) {
        if (run.restart.has_value() && is_restart_point(compiled, point)) {
            return 0;
        }
        return compiled.points[point].rules.companions.empty() ? 1 : 2;
    };
    batch_.clear();
    for (const int pass : {0, 1, 2}) {
        for (const DeliveredSample& sample : samples) {
            if (sample.point < run.points.size() &&
                pass_of(sample.point) == pass &&
                batch_.size() < batch_.capacity()) {
                batch_.push_back(sample);
            }
        }
    }
}

void ChannelEngine::gather_companions(std::uint32_t device,
                                      std::size_t index) noexcept {
    const DeviceRun& run = devices_[device];
    const PointRules& rules =
        channel_->devices[device].points[batch_[index].point].rules;
    companions_.clear();
    for (const std::uint32_t companion : rules.companions) {
        CompanionInput input{};
        for (std::size_t other = 0; other < index; ++other) {
            if (batch_[other].point == companion) {
                const PointState& state = run.points[companion].state;
                input = CompanionInput{
                    .outcome = batch_[other].sample.outcome,
                    .raw = batch_[other].sample.raw,
                    .mark = {.quality = state.quality, .flags = state.flags},
                    .stale = false};
            }
        }
        if (companions_.size() < companions_.capacity()) {
            companions_.push_back(input);
        }
    }
}

std::size_t ChannelEngine::text_bytes(const DeliveredSample& sample) noexcept {
    if (sample.sample.outcome != Outcome::VALUE) {
        return TagSink::NO_TEXT;
    }
    // A raw value that is not a string leaves the text (take_string); its
    // size here is 0, so a sink copies at most an empty text.
    return sample.sample.raw.kind == RawKind::STRING
               ? sample.sample.raw.bytes.size()
               : 0;
}

void ChannelEngine::check_text(DeviceRun& run, std::span<const std::byte> frame,
                               const SampleSink& sink) noexcept {
    run.diag.text_faults += sink.text_faults();
    const std::span<const std::byte> used = sink.used_text();
    // The text from the first `text_used` past the free part on (2.2).
    const std::span<const std::byte> trusted =
        sink.text_faults() == 0 ? used : used.first(sink.text_fault_at());
    for (DeliveredSample& sample :
         std::span(sink_storage_).first(sink_count_)) {
        const RawValue& raw = sample.sample.raw;
        if (sample.sample.outcome != Outcome::VALUE ||
            raw.kind != RawKind::STRING || raw.bytes.empty() ||
            inside(raw.bytes, frame) || inside(raw.bytes, trusted)) {
            continue;
        }
        // A protocol pointing into its own or freed memory, or text
        // written past the buffer's free part: never read (5.1, 2.2).
        sample.sample =
            RawSample{.outcome = Outcome::DEVICE_INVALID,
                      .mark = {.quality = tag::Quality::BAD,
                               .flags = static_cast<std::uint16_t>(
                                   tag::QualityFlag::OUT_OF_RANGE)}};
    }
}

bool ChannelEngine::hold_text(DeviceRun& run,
                              DeliveredSample& sample) noexcept {
    RawValue& raw = sample.sample.raw;
    if (sample.sample.outcome != Outcome::VALUE ||
        raw.kind != RawKind::STRING || raw.bytes.empty()) {
        return true;
    }
    const std::size_t free = run.chain_text.size() - run.chain_text_used;
    if (raw.bytes.size() > free) {
        return false;
    }
    const std::span<std::byte> room =
        std::span(run.chain_text)
            .subspan(run.chain_text_used, raw.bytes.size());
    std::copy(raw.bytes.begin(), raw.bytes.end(), room.begin());
    run.chain_text_used += room.size();
    raw.bytes = room;
    return true;
}

void ChannelEngine::bound_text(std::uint32_t device) noexcept {
    DeviceRun& run = devices_[device];
    const CompiledDevice& compiled = channel_->devices[device];
    // In the samples' order, an empty string counting as one byte: the
    // sample that would pass the bound, and each later STRING VALUE sample
    // of the answer, is BAD with OUT_OF_RANGE; the others are written as
    // usual (DI 5.1, D-238).
    std::size_t used = 0;
    bool over = false;
    for (DeliveredSample& sample : batch_) {
        if (sample.sample.outcome != Outcome::VALUE ||
            compiled.points[sample.point].rules.tag_type !=
                tag::TagType::STRING) {
            continue;
        }
        const std::size_t cost = std::max<std::size_t>(text_bytes(sample), 1);
        if (!over && cost <= run.text_bound - used) {
            used += cost;
            continue;
        }
        over = true;
        sample.sample =
            RawSample{.outcome = Outcome::DEVICE_INVALID,
                      .mark = {.quality = tag::Quality::BAD,
                               .flags = static_cast<std::uint16_t>(
                                   tag::QualityFlag::OUT_OF_RANGE)}};
        ++run.diag.text_over_bound;
    }
    if (over && !run.text_noted) {
        run.text_noted = true;
        note_event(device, DeviceEvent::TEXT_OVER_BOUND, 0,
                   static_cast<std::uint32_t>(
                       std::min<std::size_t>(run.text_bound, UINT32_MAX)),
                   {});
    }
}

void ChannelEngine::sample_kind(std::uint32_t device,
                                const DeliveredSample& sample) noexcept {
    DeviceRun& run = devices_[device];
    ++run.diag.sample_kind;
    ++run.diag.invalid;
    if (!run.kind_noted) {
        run.kind_noted = true;
        note_event(device, DeviceEvent::SAMPLE_KIND,
                   static_cast<std::uint8_t>(sample.sample.raw.kind),
                   sample.point, {});
    }
}

void ChannelEngine::process(std::uint32_t device,
                            std::span<const DeliveredSample> samples) noexcept {
    DeviceRun& run = devices_[device];
    const CompiledDevice& compiled = channel_->devices[device];
    const SampleTimes times{.receive_time_ns = clock_->realtime_ns(),
                            .receive_mono_ns = clock_->monotonic_ns()};
    order_batch(device, samples);
    if (answer_restarted(device, times)) {
        // No value of the answer is written: every point gets the NOT_INIT
        // withhold, and the check starts (the lead's ruling on PR 177 M2).
        restarted(device);
        return;
    }
    bound_text(device);
    tags_->delivery_begins();
    for (std::size_t index = 0; index < batch_.size(); ++index) {
        const DeliveredSample& sample = batch_[index];
        gather_companions(device, index);
        const PointRules& rules = compiled.points[sample.point].rules;
        if (rules.tag_type == tag::TagType::STRING) {
            tags_->sample_begins(device, sample.point, text_bytes(sample));
        }
        process_sample(compiled.points[sample.point].rules,
                       run.points[sample.point].state, sample.sample,
                       companions_, times, processed_);
        if (processed_.counts.sentinel) {
            ++run.diag.sentinels;
        }
        if (processed_.counts.invalid) {
            ++run.diag.invalid;
        }
        if (processed_.counts.kind_mismatch) {
            sample_kind(device, sample);
        }
        tags_->write_point(device, sample.point, processed_);
    }
    tags_->delivery_ends();
    run.comm_failed = false;
}

bool ChannelEngine::answer_restarted(std::uint32_t device,
                                     const SampleTimes& times) noexcept {
    DeviceRun& run = devices_[device];
    if (!run.restart.has_value()) {
        return false;
    }
    const CompiledDevice& compiled = channel_->devices[device];
    // Every rule sees the whole answer, so that each keeps its baseline
    // when one fires; the points of the rules are first in the batch
    // (order_batch). Each is processed on a copy of its state, so that
    // nothing is written or kept before the verdict.
    bool restarted = false;
    for (std::size_t index = 0; index < batch_.size(); ++index) {
        const std::uint32_t point = batch_[index].point;
        if (!is_restart_point(compiled, point)) {
            break;
        }
        PointState& copy = run.scratch[point];
        copy = run.points[point].state;  // capacity reserved: no allocation
        gather_companions(device, index);
        process_sample(compiled.points[point].rules, copy, batch_[index].sample,
                       companions_, times, processed_);
        restarted = watch_restart(device, point, processed_) || restarted;
    }
    return restarted;
}

void ChannelEngine::set_link(ChannelLink link) noexcept {
    if (link == link_) {
        return;
    }
    link_ = link;
    tags_->channel_link(link);
}

void ChannelEngine::count_answer(DeviceRun& run,
                                 const DecodeResult& decoded) noexcept {
    // Every answer with a protocol code, whatever it decoded to, for the
    // record of its code (11.3; DI 0.28, D-306).
    if (decoded.raw != 0) {
        ExceptionCount& slot =
            detail::element(run.codes, exception_slot(decoded.raw));
        slot.code = decoded.raw;
        ++slot.count;
    }
    switch (decoded.kind) {
        case DecodeResult::Kind::SAMPLES:
        case DecodeResult::Kind::WRITE_OK:
            run.diag.last_ok_time_ns = clock_->realtime_ns();
            return;
        case DecodeResult::Kind::BUSY:
        case DecodeResult::Kind::UNREACHABLE:
        case DecodeResult::Kind::TARGET_SILENT:
            ++run.diag.refusals;
            break;
        case DecodeResult::Kind::SPLIT:
        case DecodeResult::Kind::ABSENT:
        case DecodeResult::Kind::DEVICE_INVALID:
        case DecodeResult::Kind::REFUSED:
            ++run.diag.exceptions;
            break;
        case DecodeResult::Kind::BROKEN:
        case DecodeResult::Kind::ECHO_MISMATCH:
            return;  // counted with the other broken answers, in `failed`
    }
    ++run.diag.errors;
    run.diag.last_status = decoded.raw;
}

const DeviceCounts& ChannelEngine::device_counts(
    std::uint32_t device) const noexcept {
    // No device: the counts of none (coding standard 4; review S5).
    static constexpr DeviceCounts NONE{};
    return device < devices_.size() ? devices_[device].diag : NONE;
}

double ChannelEngine::response_ms(std::uint32_t device) const noexcept {
    return device < devices_.size() ? devices_[device].response.average_ms()
                                    : 0.0;
}

std::uint64_t ChannelEngine::points_absent(
    std::uint32_t device) const noexcept {
    if (device >= devices_.size()) {
        return 0;
    }
    std::uint64_t absent = 0;
    for (const PointRun& point : devices_[device].points) {
        if (point.state.absent) {
            ++absent;
        }
    }
    return absent;
}

}  // namespace scada::driver
