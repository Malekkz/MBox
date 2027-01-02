#ifndef SCADA_DRIVER_TESTS_TEST_HAL_H
#define SCADA_DRIVER_TESTS_TEST_HAL_H

// The test HAL of #287 (driver interface contract 13.5; D-251): digital
// lines in memory, which a test sets and reads, behind the Hal interface.
// A point's `address` is `{ line: N, direction: input | output, at_start:
// hold | safe }` (CS B.2, a subset). Nothing allocates in the scan-thread
// calls, so the scan thread's allocation test (conformance test 3) can run
// on it.

#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace scada::driver::test {

inline constexpr std::uint32_t TEST_HAL_LINES = 64;

// The call bound the test HALs answer by default (13.5, `placement`).
inline constexpr std::int64_t TEST_CALL_BOUND_NS = 10'000'000;

// The simulated hardware: the test sets inputs and failures, and reads
// what the HAL wrote. One object per test, shared with the TestHal.
struct TestLines {
    struct Line {
        bool output = false;
        bool level = false;
        double value = 0.0;  // an analog point's raw value (D-412)
        bool requested = false;
        std::uint32_t writes = 0;       // write_outputs that set it
        std::uint32_t safe_writes = 0;  // set_safe_state that set it
        std::uint32_t releases = 0;     // releases by a close or a hand-over
    };
    std::array<Line, TEST_HAL_LINES> lines{};
    bool absent = false;        // open_channel answers ABSENT
    bool failing_open = false;  // open_channel answers FAILED
    bool refused = false;       // open_channel answers REFUSED (#675)
    // read_inputs, write_outputs and set_safe_state answer REFUSED, which
    // 13.5 allows only from the open: the framework takes it as FAILED.
    bool refusing_cycle = false;
    // reconfigure_channel answers FAILED (D-404's fallback); its calls.
    bool failing_reconfigure = false;
    bool not_reconfiguring = false;  // reconfigures() answers false
    // The channel, by its old name, whose release_lines or whose
    // reconfigure_channel is FAILED; the latter after its first request.
    std::string failing_release_of;
    // The channel, by its old name, whose release_lines is REFUSED (#675).
    std::string refused_release_of;
    std::string failing_reconfigure_of;
    // The main thread's calls "release c1", "request c1" and "close c1", in
    // the order made.
    std::vector<std::string> handover_calls;
    // When set, this channel is another backend's, which reconfigures too:
    // reconfigures() answers false for it with any other channel.
    const CompiledChannel* other_backend = nullptr;
    std::uint32_t reconfigures = 0;
    std::uint32_t failing_opens = 0;  // the next N open_channel are FAILED
    // Called at the start of each open_channel when set, after `opens` is
    // counted: a test changes the lines between two opens here.
    std::function<void()> before_open;
    // open_channel requests the lines, sets the state and still answers
    // FAILED: a backend that breaks 13.5's strong guarantee.
    bool failing_open_with_state = false;
    std::uint32_t failing_reads = 0;  // the next N read_inputs fail
    // read_inputs, write_outputs and set_safe_state answer GONE while set,
    // as a backend whose chip was unplugged (#525): set by a test while
    // the scan thread reads it. A
    // close of the channel clears it: the next state is a new open.
    std::atomic<bool> gone{false};
    // Sets `gone` once this many more reads have answered OK; 0: never.
    // One thread's, the one that reads: the scan thread, or the channel's
    // helper (drv-scan-test's --gone-after-reads).
    std::uint32_t gone_after_reads = 0;
    // A close of a gone channel makes this many next opens answer ABSENT,
    // as the chip is still away (drv-scan-test's --absent-reopens).
    std::uint32_t absent_reopens = 0;
    std::uint32_t absent_left = 0;
    // read_inputs calls on a state already closed (13.5 forbids them).
    std::atomic<std::uint32_t> reads_on_closed{0};
    // read_inputs leaves out the sample of the point with this index
    // within the channel, as a backend with a bug would.
    std::optional<std::uint32_t> omitted_point;
    // read_inputs gives this point's sample as COMM_FAIL.
    std::optional<std::uint32_t> failing_point;
    // read_inputs gives this point's VALUE as a raw of `wrong_kind`
    // (UNSIGNED or SIGNED), a kind its bool point does not take, as a
    // backend with a bug would (D-376).
    std::optional<std::uint32_t> wrong_kind_point;
    RawKind wrong_kind = RawKind::UNSIGNED;
    // read_inputs adds one VALUE sample naming each of these indexes after
    // its own, as a backend with a bug would (an output's point, an index
    // out of range, more samples than the channel has points).
    std::vector<std::uint32_t> extra_samples;
    // The next write call goes away at its write of this index: the writes
    // before it are written and OK, it and the rest NOT_WRITTEN, the call
    // answers GONE and `gone` is set (a chip unplugged mid-call, #525).
    std::optional<std::uint32_t> gone_at_write;
    // The next write call fails at its write of this index: that one is
    // UNKNOWN, the others are written and OK, and the call answers FAILED, as
    // a backend with a request for each line does (D-411).
    std::optional<std::uint32_t> failed_at_write;
    std::uint32_t failing_writes = 0;   // the next N write_outputs fail
    std::uint32_t failing_safe = 0;     // the next N set_safe_state fail
    std::uint32_t refusing_writes = 0;  // the next N writes are REFUSED
    std::uint32_t unknown_writes = 0;   // the next N writes are UNKNOWN
    // A call with an UNKNOWN of `unknown_writes` is FAILED, as gpio's (D-411).
    bool unknown_fails = false;
    bool unusable = false;  // every write is NOT_WRITTEN until cleared
    // describe_channels compiles no output's at_start and refuses nothing,
    // as a backend that forgot it would.
    bool forgets_at_start = false;
    // describe_channels compiles each output's value list only (no `on`
    // or `off`), so a single writes through its value list.
    bool value_list_only = false;
    // describe_channels holds every output (`CompiledOutput::held`, W1):
    // a backend that cannot write them yet. open_channel then writes no
    // `at_start` level to them, and nothing else writes them (8.2 check 3).
    bool holds_outputs = false;
    // Called at the start of each read_inputs when set: a test moves its
    // clock here to make the call slow.
    std::function<void()> before_read;
    // The same at the start of each write_outputs and of each
    // set_safe_state call (13.1's slow calls, D-410).
    std::function<void()> before_write;
    std::function<void()> before_safe;
    // Called at the start of each close_channel when set: what a test must
    // see done before the lines are released.
    std::function<void()> before_close;
    // What placement answers after an OK open (13.1, 13.5; D-359): the
    // test's choice of the scan thread or a helper, and the call bound.
    HalPlacement placement{.helper = false,
                           .call_bound_ns = TEST_CALL_BOUND_NS};
    // While set, every read_inputs, write_outputs and set_safe_state call is
    // counted in `forbidden_calls`: a test sets it around the scan of a
    // helper channel, whose calls the scan must never make (D-359).
    bool forbid_calls = false;
    std::uint32_t forbidden_calls = 0;
    std::uint32_t opens = 0;
    // The kind of each open_channel call, the last one's (D-351).
    std::optional<OpenKind> last_open_kind;
    std::uint32_t reopens = 0;  // open_channel calls of kind REOPEN
    // found_levels gives no level, as a backend that cannot read one back.
    bool finds_no_level = false;
    std::uint32_t closes = 0;
    std::uint32_t write_calls = 0;  // write_outputs calls
    // The order of the write calls: each takes the next number, and the
    // last write_outputs and set_safe_state keep theirs (13.5's order).
    std::uint32_t calls = 0;
    std::uint32_t last_write_call = 0;
    std::uint32_t last_safe_call = 0;
    // The number of the last close_channel call, and the write calls made
    // on a state already closed (13.5 forbids them).
    std::uint32_t last_close_call = 0;
    std::uint32_t calls_after_close = 0;
};

// A channel's binding: `channel: { scan: every_cycle }` asks for the scan
// thread explicitly, as a `gpio` channel's does (CS 7.5, D-421): placement
// then answers the scan thread with reason SCAN_EXPLICIT, which the
// slow-call rule never moves (D-410). Without it, placement answers the
// test's `TestLines::placement`.
struct TestHalChannelScan final : ProtocolData {
    bool every_cycle = false;
};

// A point's binding: its line and direction.
struct TestHalPoint final : ProtocolData {
    std::uint32_t line = 0;
    bool output = false;
    // `analog: true`: a float input that reads the line's `value`, with an
    // analog rule from `filter_ms`, `clamp_min` and `clamp_max` (D-412).
    bool analog = false;
};

class TestHal final : public Hal {
public:
    explicit TestHal(TestLines& lines) noexcept : lines_(&lines) {}

    [[nodiscard]] Status describe_channels(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override;
    [[nodiscard]] HalStatus open_channel(
        const CompiledChannel& channel, OpenKind kind,
        std::unique_ptr<HalChannelState>& state) const noexcept override;
    void close_channel(const CompiledChannel& channel,
                       HalChannelState& state) const noexcept override;
    [[nodiscard]] HalPlacement placement(
        const CompiledChannel& channel,
        const HalChannelState& state) const noexcept override;
    void found_levels(const CompiledChannel& channel,
                      const HalChannelState& state,
                      std::span<LineLevel> out) const noexcept override;
    // A hand-over (D-404): a point of `next` is SAME as the point of `old`
    // of its device's name and its own; every other is REPLACE with no old
    // point. No reconfiguration yet: FAILED, the framework's fallback.
    void classify_change(const CompiledChannel& old,
                         const CompiledChannel& next,
                         std::span<LineChange> out) const noexcept override {
        std::size_t index = 0;
        for (const CompiledDevice& device : next.devices) {
            for (const CompiledPoint& point : device.points) {
                if (index >= out.size()) {
                    return;
                }
                out[index] = {};
                std::uint32_t old_index = 0;
                for (const CompiledDevice& before : old.devices) {
                    for (const CompiledPoint& was : before.points) {
                        if (before.name == device.name &&
                            was.name == point.name) {
                            out[index] = {.kind = LineChangeKind::SAME,
                                          .old_point = old_index};
                        }
                        ++old_index;
                    }
                }
                ++index;
            }
        }
    }
    // As a backend that can hand its lines over (D-404): the lines
    // kept stay requested at their levels; the others are released by the
    // first call and requested by the second, which is FAILED for a line
    // still requested, as the kernel's EBUSY. Each call, and close_channel,
    // is noted in `handover_calls`.
    [[nodiscard]] HalStatus release_lines(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& state) const noexcept override;
    [[nodiscard]] HalStatus reconfigure_channel(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& state) const noexcept override;
    [[nodiscard]] bool reconfigures(
        const CompiledChannel& old,
        const CompiledChannel& next) const noexcept override {
        return !lines_->not_reconfiguring &&
               (&old == lines_->other_backend) ==
                   (&next == lines_->other_backend);
    }
    SCADA_RT [[nodiscard]] HalStatus read_inputs(
        const CompiledChannel& channel, HalChannelState& state,
        SampleSink& out) const noexcept override;
    SCADA_RT [[nodiscard]] HalStatus write_outputs(
        const CompiledChannel& channel, HalChannelState& state,
        std::span<const HalWrite> writes,
        std::span<HalWriteResult> results) const noexcept override;
    SCADA_RT [[nodiscard]] HalStatus set_safe_state(
        const CompiledChannel& channel, HalChannelState& state,
        std::span<const HalWrite> writes,
        std::span<HalWriteResult> results) const noexcept override;

private:
    // Both writes; `safe` counts in `safe_writes` instead of `writes`.
    SCADA_RT HalStatus write(const CompiledChannel& channel,
                             HalChannelState& state,
                             std::span<const HalWrite> writes,
                             std::span<HalWriteResult> results,
                             bool safe) const noexcept;

    TestLines* lines_;
};

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_TEST_HAL_H
