#ifndef SCADA_DRIVER_TESTS_DRV_SCAN_TEST_SUPPORT_H
#define SCADA_DRIVER_TESTS_DRV_SCAN_TEST_SUPPORT_H

// The parts of scada-drv-scan-test (drv_scan_test_main.cpp) that are
// logic: a driver process of local I/O, `Driver(const Hal&, ...)` in store
// mode on the test HAL (#107 slice 107-c1b1, D-305), for the integration
// tests of the scan runner (tests/integration/driver_scan_integration_test
// .cpp). The test HAL is wrapped by ScriptedHal, which adds the faults the
// command line asks for.

#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "test_hal.h"

#include <atomic>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace scada::driver::test {

// How long `--slow-read-after`'s read is held unless `--slow-read-ms` says:
// past a helper's stall bound on the test HAL (10 ms + 1 s, D-359).
inline constexpr std::uint32_t DEFAULT_SLOW_READ_MS = 1'500;

struct ScanTestOptions {
    DriverSettings settings;
    // `--input-high N`: line N reads high; every other line reads low.
    std::vector<std::uint32_t> high_lines;
    // `--fail-opens K`, `--absent-opens K`: the first K open_channel calls
    // answer FAILED, then the next K answer ABSENT, then the test HAL
    // opens.
    std::uint32_t fail_opens = 0;
    std::uint32_t absent_opens = 0;
    // `--stall-after-reads K`: read_inputs spins for good once K calls
    // have returned (0: never).
    std::uint32_t stall_after_reads = 0;
    // `--hold-reads-after K`: once K reads have returned, each read is held
    // for up to 300 ms, or until a channel is closed, before it touches its
    // state (0: never). The scan thread is then inside a read whenever the
    // stop comes, so a channel closed before its join is seen (D-305 step
    // 5 after step 3).
    std::uint32_t hold_reads_after = 0;
    // `--slow-read-after K`: the one read after the first K is held for
    // 1.5 s, or until a channel is closed: on a helper channel whose call
    // bound is the test HAL's (10 ms), past the stall bound of 1.01 s, so
    // the scan applies a stall and then takes the late result (D-359).
    std::uint32_t slow_read_after = 0;
    // `--slow-read-ms N`: how long that read is held (default 1500 ms), so
    // that a stop or a reload can find its helper still in it (D-359).
    std::uint32_t slow_read_ms = DEFAULT_SLOW_READ_MS;
    // `--slow-read-count N`: that many reads from there on are held, each
    // as long (default 1), so that 13.1's slow-call rule can hold (D-410).
    std::uint32_t slow_read_count = 1;
    // `--call-bound-ms N`: the call bound the test HAL's placement declares
    // (1 to 60000 ms); 0, the default, keeps the test HAL's 10 ms. A test
    // that holds a helper's reads declares the bound its hold needs, never
    // more (D-421).
    std::uint32_t call_bound_ms = 0;
    // `--destroy-unjoined`: a run whose threads are not joined destroys the
    // Driver anyway, then prints the HAL's counts without destroying the
    // HAL (a thread may still call it) and ends the process at once. The
    // Driver's own unjoined path is then run: it must leave what a thread
    // still uses, the scan runner's opener and its states included.
    bool destroy_unjoined = false;
    // `--fault-loads PATH`: while PATH holds a count above 0, each load
    // takes one and ends UNREADABLE, a failure that passes (D-213, D-320),
    // as scada-drv-test's option of the same name.
    std::string fault_loads;
    // `--hold-loads PATH`: while the file PATH exists, a load that ended
    // waits on the loader thread before its result is taken.
    std::string hold_loads;
    // `--hold-local-ending PATH`, `--hold-local-paused PATH`: a local
    // reload in place held in its ends, or once its scan paused, while PATH
    // exists (d2d-2).
    std::string hold_local_ending;
    std::string hold_local_paused;
    std::string hold_local_rebuilt;
    // `--fail-local-rebuild PATH`: the rebuild fails while PATH exists.
    std::string fail_local_rebuild;
    // `--hold-moves PATH`: no move to a helper is finished while PATH exists.
    std::string hold_moves;
    // `--input-file PATH`: while PATH holds "LINE LEVEL", that test line
    // reads LEVEL (0 or 1), looked at every few milliseconds (#687's tests,
    // an input changed after a reload).
    std::string input_file;
    // `--fail-local-record PATH`: the record of a local reload in place
    // counts as failed while PATH exists (C++'s condition 6; d2d-2).
    std::string fail_local_record;
    // `--gate-takes PATH`: the command thread takes no request while PATH
    // exists (D-335).
    std::string gate_takes;
    // `--gone-after-reads K`: once K reads answered OK, the reads answer
    // GONE, as a chip unplugged, until the channel is closed (0: never);
    // `--absent-reopens K`: then the next K opens answer ABSENT (#525).
    std::uint32_t gone_after_reads = 0;
    std::uint32_t absent_reopens = 0;
    // `--wrong-kind-point INDEX`: the reads give the VALUE of the point
    // with this index within its channel as an unsigned raw, a kind its
    // bool point does not take (D-376).
    std::optional<std::uint32_t> wrong_kind_point;
    // `--gone-at-held-write`: the first set_safe_state called on the main
    // thread answers GONE and makes the lines gone until the channel is
    // closed. In this process that is the write of a line held across a
    // generation change (D-355's G6): a scan thread, of any generation, never
    // takes it, so the device goes away while its lines are held, whatever
    // the timing (#636).
    bool gone_at_held_write = false;
    // `--reconfigure-same`: reconfigure_channel answers OK when every line
    // is SAME, the hand-over of a reload in place (d2d-2); FAILED otherwise.
    bool reconfigure_same = false;
    // `--helper`: the test HAL places its channel on a helper thread
    // (13.1, 13.5 `placement`; D-359).
    bool helper = false;
    bool help = false;
};

// The usage text of scada-drv-scan-test.
[[nodiscard]] std::string_view scan_test_usage() noexcept;

// Reads the command line (`args[0]` is the program); nothing on a
// malformed one, with a message on `err`. Every number is unsigned and in
// range.
[[nodiscard]] std::optional<ScanTestOptions> parse_scan_test_args(
    std::span<const char* const> args, std::ostream& err);

// The test HAL with scripted faults. Each call keeps to the thread the HAL
// contract gives it: describe_channels on the loader thread, open and close
// on the main thread, read_inputs on the scan thread; what two threads
// touch is atomic. Its destructor prints the line `scan-test: opens=A
// closes=B calls_after_close=C attempts=D start=E reopen=F level=G` on
// standard error: the states opened, those closed, the HAL calls on a state
// already closed, every open_channel call, and those calls by kind (START,
// REOPEN) and the STARTs with an output at `AtStart::LEVEL` (#636).
class ScriptedHal final : public Hal {
public:
    // `lines` is borrowed and outlives the HAL. Made on the main thread,
    // which `--gone-at-held-write` keys on.
    ScriptedHal(TestLines& lines, const ScanTestOptions& options) noexcept;
    ~ScriptedHal() override;
    ScriptedHal(const ScriptedHal&) = delete;
    ScriptedHal& operator=(const ScriptedHal&) = delete;
    ScriptedHal(ScriptedHal&&) = delete;
    ScriptedHal& operator=(ScriptedHal&&) = delete;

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
    // point. No reconfiguration: FAILED, the framework's fallback; counted.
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
    // Nothing to release: the fallback comes with the second call.
    [[nodiscard]] HalStatus release_lines(
        const CompiledChannel& /*old*/, const CompiledChannel& /*next*/,
        std::span<const LineChange> /*changes*/,
        HalChannelState& /*state*/) const noexcept override {
        return HalStatus::OK;
    }
    // FAILED, the framework's fallback; with `--reconfigure-same`, OK
    // where every line is SAME and the channel's points are as many: the
    // test HAL's state then serves the new channel as it is.
    [[nodiscard]] HalStatus reconfigure_channel(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& /*state*/) const noexcept override {
        reconfigures_.fetch_add(1, std::memory_order_relaxed);
        if (!reconfigure_same_ || old.devices.size() != next.devices.size()) {
            return HalStatus::FAILED;
        }
        std::size_t points = 0;
        for (std::size_t device = 0; device < old.devices.size(); ++device) {
            if (old.devices[device].points.size() !=
                next.devices[device].points.size()) {
                return HalStatus::FAILED;
            }
            points += next.devices[device].points.size();
        }
        if (changes.size() != points ||
            !std::ranges::all_of(changes, [](const LineChange& change) {
                return change.kind == LineChangeKind::SAME;
            })) {
            return HalStatus::FAILED;
        }
        return HalStatus::OK;
    }
    // It claims to reconfigure, so that its FAILED is the fallback's WARNING
    // path (D-404), not the quiet reopen of a backend that does not.
    [[nodiscard]] bool reconfigures(
        const CompiledChannel& /*old*/,
        const CompiledChannel& /*next*/) const noexcept override {
        return true;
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

    // Prints the `scan-test:` line, as the destructor does.
    void print_counts() const;
    // Any thread: from the next read on, test line `line` reads `level`
    // (`--input-file`). The reading thread sets the line itself, so no
    // line is written from two threads.
    void force_input(std::int32_t line, bool level) noexcept {
        forced_level_.store(level, std::memory_order_relaxed);
        forced_line_.store(line, std::memory_order_release);
    }

private:
    // The state a call is given, unwrapped; counts a call on a state that
    // was closed.
    SCADA_RT HalChannelState& inner_of(HalChannelState& state) const noexcept;
    // Spins for `hold_ns`, or until a channel is closed, whichever comes first.
    SCADA_RT void hold_open_for(std::int64_t hold_ns) const noexcept;

    TestLines* lines_;
    TestHal inner_;
    std::uint32_t stall_after_reads_;
    std::uint32_t hold_reads_after_;
    mutable std::atomic<std::uint64_t> held_reads_{0};
    std::uint32_t slow_read_after_;
    std::uint32_t slow_read_count_;
    std::int64_t slow_read_ns_;
    mutable std::atomic<std::uint64_t> slow_reads_{0};
    // Main thread only, but read by the destructor: atomics keep that
    // obviously safe whatever thread destroys the HAL.
    mutable std::atomic<std::uint32_t> fail_left_;
    mutable std::atomic<std::uint32_t> absent_left_;
    mutable std::atomic<std::uint64_t> attempts_{0};
    mutable std::atomic<std::uint64_t> start_attempts_{0};
    mutable std::atomic<std::uint64_t> reopen_attempts_{0};
    mutable std::atomic<std::uint64_t> level_attempts_{0};
    mutable std::atomic<std::uint64_t> reconfigures_{0};
    // `--gone-at-held-write`, until it has answered GONE once.
    mutable std::atomic<bool> gone_armed_;
    bool reconfigure_same_;
    mutable std::atomic<std::int32_t> forced_line_{-1};
    mutable std::atomic<bool> forced_level_{false};
    // The thread that made the HAL, `main`'s: the one that holds the lines
    // across a generation change. Set once, before any other thread runs.
    std::thread::id main_thread_;
    mutable std::atomic<std::uint64_t> opened_{0};
    mutable std::atomic<std::uint64_t> closed_{0};
    // The scan thread's.
    mutable std::atomic<std::uint64_t> reads_{0};
    mutable std::atomic<std::uint64_t> calls_after_close_{0};
    // Never set: the stalled read waits on it for good.
    mutable std::atomic<bool> released_{false};
};

// scada-drv-scan-test's whole run, as its `main`: parses `argv`, wires the
// driver on the scripted HAL and runs it; the exit status.
int scan_test_run(int argc, char** argv);

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_DRV_SCAN_TEST_SUPPORT_H
