#ifndef SCADA_DRIVER_COMPILED_H
#define SCADA_DRIVER_COMPILED_H

// The compiled configuration of a driver (driver interface contract 3.1):
// every channel, device, point and poll group of one configuration version,
// built on the main thread by `configure` and replaced whole at a reload
// (3.2). The run-time objects (connections, device states, timers) are not
// here; they refer to the compiled form of the current configuration.
//
// This slice holds what scheduling needs (sections 6.1 to 6.6); the keys of
// failure handling, writes and diagnostics join it with their slices.

#include "scada/common/large_allocator.h"
#include "scada/common/sha256.h"
#include "scada/conf/defaults.h"
#include "scada/driver/failure.h"
#include "scada/driver/identity.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/timing.h"
#include "scada/driver/zone_table.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::driver {

// `data_plane.generation_change_limit`'s default (CS 12.5,
// `conf::defaults::GENERATION_CHANGE_LIMIT`), in nanoseconds.
inline constexpr std::int64_t DEFAULT_GENERATION_CHANGE_LIMIT_NS =
    5'000'000'000;

// A protocol's compiled form of a channel, device or point (3.1). The
// framework holds it in a std::unique_ptr inside the CompiledConfig; a
// protocol derives its own type and reads it back with `protocol_data`.
class ProtocolData {
public:
    ProtocolData() = default;
    virtual ~ProtocolData() = default;
    ProtocolData(const ProtocolData&) = delete;
    ProtocolData& operator=(const ProtocolData&) = delete;
    ProtocolData(ProtocolData&&) = delete;
    ProtocolData& operator=(ProtocolData&&) = delete;
};

// The protocol's own compiled form, as the type the protocol stored. The
// caller must name the type its `configure` created; no other type is ever
// stored, so the downcast is exact.
template <class T>
[[nodiscard]] const T& protocol_data(const ProtocolData& data) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast): only T is ever stored (above)
    return static_cast<const T&>(data);
}

// A digest of the keys of one row class of a channel, device or output
// (DI 12; D-214): the first 16 bytes of a SHA-256 of the keys as written,
// so that two configurations whose keys of that class are the same have
// the same digest. Set by the compile step; all zero for a configuration
// built in code, which therefore reloads as unchanged.
inline constexpr std::size_t ROW_DIGEST_BYTES = 16;
using RowDigest = std::array<std::uint8_t, ROW_DIGEST_BYTES>;

// The two row classes of a channel or a device: the keys applied live, and
// the keys whose change resets it (a device INITIALISING, a channel
// reconnecting).
struct RowDigests {
    RowDigest live{};
    RowDigest reset{};
};

// A poll group of a channel (CS 4.6): a period and a priority, 1 highest.
struct CompiledPollGroup {
    std::string name;
    std::int64_t period_ns = 0;
    std::uint8_t priority = 1;
};

// Point access (CS 4.7): a `wo` point is never read.
enum class Access : std::uint8_t { RO = 1, RW, WO };

// `write_limits` of a writable point (CS 7.2; DI 8.9): writes beyond them
// are refused whatever their source; a write counts when its first byte is
// sent. 0: no limit.
struct WriteLimits {
    std::int64_t min_interval_ns = 0;
    std::uint64_t max_per_day = 0;  // a uint64 in CS (D-108)
};

struct CompiledPoint {
    std::string name;
    Access access = Access::RO;
    // Index into the channel's poll groups; none for a point that is never
    // polled (`access: wo`, a report-only point).
    std::optional<std::uint32_t> poll_group;
    PointRules rules;
    WriteLimits write_limits{};
    // `storage: nvm` and `dangerous` (CS 4.7, 7.2): carried; the compile
    // gives an `nvm` point its default `write_limits` (D-185).
    bool nvm = false;
    bool dangerous = false;
    std::unique_ptr<ProtocolData> protocol;
};

// What a command on an output means (CS 7.2 `kind`; DI 8.3). `latch` is
// reserved and compiled as SINGLE.
enum class OutputKind : std::uint8_t {
    SINGLE = 1,
    DOUBLE,
    SETPOINT,
    STEP,
    PULSE,
    TRIGGER,
};

// The control model of an output (CS 7.2 `sbo`; DI 8.2 check 3).
enum class ControlModel : std::uint8_t { DIRECT = 1, SBO };

// One interval of an output's `limits.ranges`, both ends included, in
// engineering units and in the target's tag type (PR 193 M1: a bound is
// never rounded to a double).
struct ValueRange {
    TagValue lo{};
    TagValue hi{};
};

// `limits` of an output (CS 7.2), in engineering units: a value must be
// within `min` and `max`, and in one of `ranges` when there are any. Each
// bound is in the target's tag type and compared exactly; a NaN bound
// refuses every value (fail closed). `rate`, the most change per second,
// is checked by the driver for AUTO and REMOTE requests, which do not pass
// through `scada-cmd` (the lead's interim ruling, D-150); `release` is the
// fail-safe slice's.
struct OutputLimits {
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    std::optional<TagValue> min{};
    std::optional<TagValue> max{};
    std::vector<ValueRange> ranges{};
    std::optional<double> rate{};
    // NOLINTEND(readability-redundant-member-init)
};

// The raw type of a write when the point gives one (CS 4.7 `write.type`):
// both the kind and the width of the write come from it, not from the read
// type (PR 193 S5).
struct WriteType {
    RawKind kind = RawKind::UNSIGNED;
    std::uint8_t width = 0;
};

// The most writes in one output's list (8.5): a protocol's `configure`
// refuses a longer one (D-180).
inline constexpr std::size_t WRITE_STEPS_MAX = 4;

// One write of an output's list (DI 8.5), compiled by the protocol's
// `configure` from the target point's `address` (CS A.5) as data: where it
// goes and what it carries. The framework builds one WRITE Request from it
// at start, and the Attempt of each execution carries its value (D-180).
struct WriteStep {
    std::uint32_t space = 0;
    std::uint32_t unit_id = 0;
    std::uint64_t first = 0;
    std::uint64_t count = 1;  // protocol units
    // VALUE: the order's raw value (8.4); FIXED: `pattern`, `width` bits
    // (an `on` or `off` encoding, a fixed value of a list).
    enum class Carries : std::uint8_t { VALUE = 1, FIXED };
    Carries carries = Carries::VALUE;
    std::uint64_t pattern = 0;
    std::uint8_t width = 0;
};

// An ordered list of writes, sent in order as an exclusive sequence (6.6).
// Empty: the output has no such list.
struct WriteList {
    std::array<WriteStep, WRITE_STEPS_MAX> steps{};
    std::uint8_t size = 0;
};

// Which of an output's lists an order sends (8.3; CompiledOutput).
enum class OrderList : std::uint8_t { VALUE = 1, ON, OFF };

// What an order sends: one of the output's lists, and the raw value its
// VALUE steps carry (`order_choice`, command_check.h).
struct OrderChoice {
    OrderList list = OrderList::VALUE;
    std::uint64_t pattern = 0;
    std::uint8_t width = 0;
};

// A fail-safe action (CS 7.2, 7.4; DI 8.13). NOT_COMPILED until the compile
// pairs the output with its entry of the expanded file's fail-safe table:
// nothing defaults to `hold` (the committee on the 8a-2c plan), and an
// output whose actions are not compiled refuses every command (R-22).
enum class FailSafeAction : std::uint8_t {
    NOT_COMPILED = 0,
    HOLD,
    SAFE,
    RELEASE,
};

// The fail-safe data of an output (CS 7.2, 7.4; DI 8.12, 8.13): its
// actions, as the expanded file resolved them, and the orders `safe` and
// `release` send, computed as a request's are (`fixed_order`: write_rules,
// to_raw_value and order_choice, `invert` included). `safe` is set when the
// `safe_state` is not `hold`, `release` when the output has
// `limits.release`; an action whose order cannot be sent is refused at
// compile (CF-643). `refresh_ns`: CS `refresh`, 0 for none. Carried out
// from phase 5 and 6 (8.12, 8.13); until then R-22 refuses commands on
// the outputs they would act on.
// `at_start` of a local output (CS B.2; driver interface contract 13.4):
// HOLD requests the line as it is and keeps the level read, SAFE requests
// it at the output's `safe_state`. NOT_COMPILED for a remote output. LEVEL is
// never compiled: the framework sets it for the open that follows a
// generation change, so that an output both versions have is requested at
// `start_level`, the level this process wrote last (13.5; D-355).
// NOT_REQUESTED is never compiled either: the stop step sets it for each
// output it does not write, and the backend then does not request the line
// (13.4, 13.5; D-411).
enum class AtStart : std::uint8_t {
    NOT_COMPILED = 0,
    HOLD,
    SAFE,
    LEVEL,
    NOT_REQUESTED
};

struct OutputFailSafe {
    FailSafeAction on_shutdown = FailSafeAction::NOT_COMPILED;
    FailSafeAction on_control_loss = FailSafeAction::NOT_COMPILED;
    FailSafeAction on_generation_change = FailSafeAction::NOT_COMPILED;
    std::int64_t control_loss_after_ns = 0;
    std::int64_t retry_ns = 0;
    std::uint8_t max_refusals = 0;
    // The fail-safe latch of control lost (CS 7.2; D-401): after
    // `latch_after` control-loss actions within `latch_window_ns` (0 is
    // off; always 0 for HOLD), cleared by a control UP for
    // `latch_clear_after_ns` (0 never). Compiled, not yet acted on.
    std::uint8_t latch_after = 0;
    std::int64_t latch_window_ns = 0;
    std::int64_t latch_clear_after_ns = 0;
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    std::optional<OrderChoice> safe{};
    std::optional<OrderChoice> release{};
    // NOLINTEND(readability-redundant-member-init)
    // What the target's tag shows after an OK write of `safe` or `release`
    // (8.10; DI 13.5, 0.16): the value an order of the same value would
    // show (`shown_value`), or for a `{ raw }` pattern the value a read of
    // that pattern gives (the SCADA review of the 287-c2 plan; D-272).
    // Meaningful only when the order is set.
    TagValue safe_shown{};
    TagValue release_shown{};
    std::int64_t refresh_ns = 0;
    // A local output's `at_start`, compiled by its HAL's
    // `describe_channels` (13.5; D-251).
    AtStart at_start = AtStart::NOT_COMPILED;
    RawValue start_level{};  // for LEVEL only: the value as a HalWrite's
};

// The most writes per day a point may allow (PR 193 S2; on #136): the
// limiter keeps one time per write it allows in a day.
inline constexpr std::uint32_t MAX_WRITES_PER_DAY = 100'000;

// An output of a device (CS 7.2; DI 8): the configured controllable point
// that write requests name by its target's tag. Filled by the compile step
// (slice 8), and until then by `scada-drv-test --output` (D-150).
inline constexpr std::int64_t DEFAULT_SELECT_TIMEOUT_NS =
    conf::defaults::SELECT_TIMEOUT_NS;

// Why a protocol cannot write an output yet (DI 8.2 check 3, 0.15; D-258):
// text that outlives every compiled configuration. It can be built only
// from a string literal or another array of static storage, in a constant
// expression, so no reason can view text a compile or a reload frees (the
// C++ review of PR 333). Empty: the output can be written.
class HeldReason {
public:
    constexpr HeldReason() noexcept = default;
    // Takes the array's text without its final NUL.
    template <std::size_t N>
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays): a reason is written as a literal, `output.held = "...";`
    consteval HeldReason(const char (&text)[N]) noexcept
        : text_(static_cast<const char*>(text), N - 1) {}

    [[nodiscard]] constexpr std::string_view text() const noexcept {
        return text_;
    }
    [[nodiscard]] constexpr bool empty() const noexcept {
        return text_.empty();
    }
    friend constexpr bool operator==(const HeldReason&,
                                     const HeldReason&) noexcept = default;

private:
    std::string_view text_;
};

struct CompiledOutput {
    std::string name;  // the output's name: its mode tag is `<name>.mode`
    std::uint32_t point = 0;  // the target, an index into the device's points
    OutputKind kind = OutputKind::SETPOINT;
    bool on_only = false;  // "off" is refused (CS 7.2)
    ControlModel model = ControlModel::DIRECT;
    // CS `select_timeout` (1 s to 60 s, default 30 s): how long a selection
    // of an `sbo` output lives (DI 8.6, rule 5; D-184).
    std::int64_t select_timeout_ns = DEFAULT_SELECT_TIMEOUT_NS;
    OutputLimits limits{};
    // The raw width of the target's read type, for the conversion of 8.4
    // when the point gives no `write.type`.
    std::uint8_t raw_width = 0;
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    std::optional<WriteType> write_type{};
    // The output's lists of writes (8.3, 8.5), by what a request asks:
    // `value` for a setpoint, and for a single without `on` and `off`
    // encodings; `on` for a single's or a double's on (closed), a step's
    // raise, a pulse and a trigger; `off` for a single's or a double's off
    // (open) and a step's lower (D-180).
    WriteList value{};
    WriteList on{};
    WriteList off{};
    // The device of this channel whose points hold the output's feedback
    // (CS 7.2 `feedback`), when it is on this channel and not the target's
    // own device; set by the compile step (slice 8). An order drops the
    // chains on its own unit and on this device's (D-180).
    std::optional<std::uint32_t> feedback_device{};
    // The points of the read-back device (`feedback_device`, else the
    // target's own) that hold the feedback: one tag or a double point, or
    // the two of `{ on, off }` (CS 7.2). Empty: none on this channel, and no
    // read-back (8.10). `settle_ns`: CS `feedback.settle`, the wait from the
    // write's end to its read-back (the committee on 6b-3, Q3; D-183).
    std::array<std::uint32_t, 2> feedback_points{};
    std::uint8_t feedback_count = 0;
    std::int64_t settle_ns = 0;
    // `authority.local_blocks_auto` of the output's area, its
    // `local_panel.input` tag, and the value that input reads when the
    // panel is in local (`local_panel.active`; CS 7.1; DI 8.2 check 6).
    bool local_blocks_auto = false;
    // The output is a local one (`scada-io`'s, DI 13): set by the compile
    // with a HAL for every output, cleared by every other compile, never
    // from a key or a protocol's `configure`. The fail-safe of a local
    // output is carried out by the scan engine (8.13; D-272).
    bool local = false;
    std::string panel_input{};
    bool panel_active = true;
    OutputFailSafe fail_safe{};
    // Why this build's protocol cannot write the output yet, set by its
    // `configure` (DI 8.2 check 3, 0.15; D-258); empty: it can. It follows
    // from the protocol and the output's digested keys alone (D-214), and a
    // reload compares it besides, so a reload that keeps the output keeps it
    // exactly while it still applies.
    HeldReason held{};
    // The output's own keys, its fail-safe actions, its target's keys and
    // the enumerations it may read (D-214), and its area authority.
    RowDigest digest{};
    RowDigest authority_digest{};
    // NOLINTEND(readability-redundant-member-init)
};

// Whether a request to `output` sends its value list, which writes the
// target whole (8.4): a setpoint, and a single without `on` and `off`
// encodings. Such a target must be of a shape the protocol can write
// (`PointCaps::writable_shape`; D-181).
[[nodiscard]] inline bool sends_value_list(
    const CompiledOutput& output) noexcept {
    return output.kind == OutputKind::SETPOINT ||
           (output.kind == OutputKind::SINGLE && output.on.size == 0 &&
            output.off.size == 0);
}

// Pacing of a channel or a device (6.4); 0 means none.
struct Pacing {
    std::int64_t min_request_interval_ns =
        conf::defaults::MIN_REQUEST_INTERVAL_NS;
    std::int64_t min_write_interval_ns = conf::defaults::MIN_WRITE_INTERVAL_NS;
};

struct CompiledDevice {
    std::string name;
    bool enabled = conf::defaults::ENABLED;
    // The physical unit: devices of one channel with the same key are one
    // device on the wire (3.4: they share a unit id) and share its pacing
    // and exclusivity (ruling R3). The compile step sets it to the device's
    // default unit id; a device whose points name other unit ids too (X-4)
    // is keyed, and paced, by its default one. OWN_UNIT, the default, is a
    // unit of the device alone.
    static constexpr std::uint32_t OWN_UNIT =
        std::numeric_limits<std::uint32_t>::max();
    std::uint32_t unit = OWN_UNIT;
    // The failure keys of CS 4.6: timeouts, retries, demotion (7.1, 7.4).
    FailureRules failure{};
    Pacing pacing;
    // `keepalive` (6.5); 0: off.
    std::int64_t keepalive_ns = 0;
    // `idle_timeout` (CS 4.6): informative, the device's own idle time-out;
    // read only for the write-list warning CW-642 (D-385). 0: none.
    std::int64_t idle_timeout_ns = 0;
    // `identify` and `on_mismatch` (CS 4.8; 3.6), and `restart_indication`
    // (CS 4.9; 7.6), each naming a point of `points` by index (D-147).
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    std::vector<IdentityCheck> identify{};
    bool refuse_on_mismatch = true;
    std::vector<RestartRule> restart_indication{};
    // The device's `health` rules (CS 4.9) and their uses, which each
    // point's `rules.health` names; behind a pointer, so that the points'
    // view of it survives a move of the device.
    std::unique_ptr<HealthTable> health{};
    // NOLINTEND(readability-redundant-member-init)
    // A large container (D-240): its block is mapped, not from the heap.
    LargeVector<CompiledPoint> points;
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<CompiledOutput> outputs{};
    // The read rules `plan` takes (6.3): `max_values_per_request` from the
    // framework, the protocol's limits and ranges from its `configure`.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    ReadRules read_rules{};
    ReadPlan plan;
    RowDigests digests{};
    // Its own `enums` (D-214): hashed once, read by each output's digest.
    RowDigest enums_digest{};
    std::unique_ptr<ProtocolData> protocol;
};

// How a channel carries frames (CS `transport`; 7.2, 7.3).
enum class TransportKind : std::uint8_t {
    TCP = 1,       // `tcp`
    RTU_OVER_TCP,  // `rtu_over_tcp`: serial frames over a stream
    SERIAL,        // a serial line (`rtu`)
};

// The contract's defaults, from one table (D-185).
inline constexpr std::int64_t DEFAULT_RECONNECT_MIN_NS =
    conf::defaults::RECONNECT_MIN_NS;
inline constexpr std::int64_t DEFAULT_RECONNECT_MAX_NS =
    conf::defaults::RECONNECT_MAX_NS;
inline constexpr std::uint32_t DEFAULT_LOST_AFTER_TIMEOUTS =
    conf::defaults::LOST_AFTER_TIMEOUTS;
inline constexpr std::int64_t DEFAULT_CONNECT_TIMEOUT_NS =
    conf::defaults::CONNECT_TIMEOUT_NS;
inline constexpr std::size_t DEFAULT_MAX_PENDING_WRITES =
    conf::defaults::MAX_PENDING_WRITES;

// The connection keys of a channel (CS 4.5, A.1), with their defaults.
struct ConnectionRules {
    // `reconnect`: the back-off after a connection failure, doubling from
    // `min` to `max`, from `min` again after the first valid answer.
    std::int64_t reconnect_min_ns = DEFAULT_RECONNECT_MIN_NS;
    std::int64_t reconnect_max_ns = DEFAULT_RECONNECT_MAX_NS;
    // `lost_after_timeouts`: `tcp` only (7.3).
    std::uint32_t lost_after_timeouts = DEFAULT_LOST_AFTER_TIMEOUTS;
    // `connect_timeout`: `tcp` and `rtu_over_tcp`.
    std::int64_t connect_timeout_ns = DEFAULT_CONNECT_TIMEOUT_NS;
};

struct CompiledChannel {
    std::string name;
    bool enabled = conf::defaults::ENABLED;
    // Why this build's protocol cannot run the channel, set by `configure`;
    // empty: it runs. The compile then disables the channel (`state` 0, its
    // points BAD with NOT_INIT, nothing sent), and the driver logs
    // `driver-channel-not-run` with this reason at each start (DI 11.3,
    // D-244). For a channel the configuration enables but the protocol does
    // not support yet; the compile clears it on a channel the file disables.
    std::string not_run;
    TransportKind transport = TransportKind::TCP;
    // The character format of a serial line (bit rate 0 on a stream).
    LineTiming line{};
    ConnectionRules connection{};
    // `max_pending_writes` (CS 4.6): the order queue of the worker (2.4).
    std::size_t max_pending_writes = DEFAULT_MAX_PENDING_WRITES;
    Pacing pacing;
    std::vector<CompiledPollGroup> poll_groups;
    std::vector<CompiledDevice> devices;
    RowDigests digests{};
    std::unique_ptr<ProtocolData> protocol;
};

// True if the channel is enabled, is run (`not_run` empty), and has an enabled
// device with at least one output (D-411).
[[nodiscard]] inline bool serves_outputs(
    const CompiledChannel& channel) noexcept {
    return channel.enabled && channel.not_run.empty() &&
           std::ranges::any_of(
               channel.devices, [](const CompiledDevice& device) {
                   return device.enabled && !device.outputs.empty();
               });
}

// Every compiled channel of one configuration version. Move-only: the
// protocol parts are owned.
struct CompiledConfig {
    std::vector<CompiledChannel> channels;
    // The sources of write requests (DI 2.4; CS 12.3): `cmd` for
    // `scada-cmd`, a control task's short name for that task. Each has the
    // queues `cmd.<protocol>.<source>` and `result.<protocol>.<source>`.
    // None: the driver takes no request and has no command thread. Filled
    // by the compile step (slice 8), until then by `scada-drv-test
    // --source` (D-151).
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::string> sources{};
    // The zone tables the points' `device_time` rules point to (D-185),
    // one per zone named; owned here so that they live as long as the
    // rules.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::unique_ptr<ZoneTable>> zones{};
    // The `config_id` and `config_hash` of the file loaded (CS 12.7, 12.8),
    // lower-case hex; empty for a configuration built in code (8a-3).
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    std::string config_id{};
    std::string config_hash{};
    // The expanded file's identity for a live reload
    // (`conf::expanded_identity`; D-324); none for a configuration built in
    // code, or a file read without it.
    std::optional<Sha256Digest> expanded_identity{};
    // NOLINTEND(readability-redundant-member-init)
    // `data_plane.generation_change_limit` of the file (CS 12.5; reference
    // 5.5): a change of generation that takes longer is logged late (DI
    // 9.2 step 9; D-213). 5 s, the default, for a configuration built in
    // code.
    std::int64_t generation_change_limit_ns =
        DEFAULT_GENERATION_CHANGE_LIMIT_NS;
    // `data_plane.processes.<process>.control_attach_grace` of the file (CS;
    // driver interface contract 8.13.2 rule 3; D-251): 0 for a
    // configuration built in code.
    std::int64_t control_attach_grace_ns = 0;
    // `realtime.io_priority` of the file (CS 3, 13.3): the SCHED_FIFO
    // priority of `scada-io`'s scan thread, in the file of `io` only; none
    // for another process and for a configuration built in code.
    std::optional<int> io_priority;
    // `process_settings.scan_period` of the file (CS 13.3; D-317), in
    // nanoseconds: the period of `scada-io`'s scan, in the file of `io` only;
    // none for another process and for a configuration built in code.
    std::optional<std::int64_t> scan_period_ns;
    // The file's own enumerations (CS 13.3), applied live (D-214).
    RowDigest live_digest{};
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_COMPILED_H
