// scada-drv-scan-test's logic (drv_scan_test_support.h).

#include "drv_scan_test_support.h"

#include "scada/common/cpu_relax.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/driver.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "test_hal.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace scada::driver::test {
namespace {

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::uint32_t MAX_COUNT = 1'000'000;
constexpr std::uint32_t MAX_HEARTBEAT_MS = 10'000;
constexpr std::uint32_t MAX_SCAN_PERIOD_MS = 1'000;
constexpr std::uint32_t MAX_FAILING_WARNING_MS = 3'600'000;
constexpr std::uint32_t MAX_SLOW_READ_MS = 60'000;
constexpr std::uint32_t MAX_CALL_BOUND_MS = 60'000;
constexpr std::int64_t MAX_UID = 0xFFFF'FFFE;

constexpr std::string_view USAGE =
    "usage: scada-drv-scan-test --store DIR --base-dir DIR [--retain-dir DIR]\n"
    "           [--tagd-uid N] [--process NAME] [--heartbeat-ms N]\n"
    "           [--scan-period-ms N] [--input-high LINE]...\n"
    "           [--fail-opens K] [--absent-opens K] [--stall-after-reads K]\n"
    "           [--hold-reads-after K] [--slow-read-after K]\n"
    "           [--slow-read-ms N] [--slow-read-count N]\n"
    "           [--call-bound-ms N]\n"
    "           [--destroy-unjoined]\n"
    "           [--fault-loads PATH] [--hold-loads PATH]\n"
    "           [--hold-local-ending PATH] [--hold-local-paused PATH]\n"
    "           [--fail-local-record PATH] [--hold-local-rebuilt PATH]\n"
    "           [--fail-local-rebuild PATH] [--hold-moves PATH]\n"
    "           [--input-file PATH]\n"
    "           [--gate-takes PATH] [--failing-warning-ms N]\n"
    "           [--gone-after-reads K] [--absent-reopens K] [--helper]\n"
    "           [--wrong-kind-point INDEX]\n"
    "           [--gone-at-held-write] [--assume-realtime]\n"
    "           [--reconfigure-same]\n"
    "A driver of local I/O on the test HAL (D-305), for the integration\n"
    "tests of the scan runner. It loads the configuration of the process\n"
    "(--process, by default io) from the version store DIR.\n"
    "--input-high makes the test line LINE (0 to 63) read high.\n"
    "--fail-opens makes the first K channel opens answer FAILED, and\n"
    "--absent-opens the next K answer ABSENT, before the test HAL opens.\n"
    "--stall-after-reads makes every read after the first K spin for good:\n"
    "the scan stalls.\n"
    "--hold-reads-after holds every read after the first K for up to 300 ms,\n"
    "or until a channel is closed, before it touches its channel.\n"
    "--slow-read-after holds the one read after the first K for 1.5 s, or\n"
    "--slow-read-ms N ms (1 to 60000), or until a channel is closed;\n"
    "--slow-read-count holds N such reads (1 or more), one after another.\n"
    "--call-bound-ms makes the test HAL declare a call bound of N ms (1 to\n"
    "60000) in place of 10 ms: a helper's stall is then N ms plus 1 s.\n"
    "--destroy-unjoined destroys the driver of a run whose threads are not\n"
    "joined, prints the counts below without destroying the HAL, and ends\n"
    "the process at once.\n"
    "--fault-loads makes a load end as one of files not readable now while\n"
    "PATH holds a count above 0, taking one each time.\n"
    "--hold-local-ending and --hold-local-paused hold a reload in place of\n"
    "the local channels in its ends, or once its scan paused, while the\n"
    "file PATH exists, and --hold-local-rebuilt once its rebuilt scan\n"
    "runs; a stop never waits for them. --fail-local-rebuild makes the\n"
    "scan's rebuild fail while the file PATH exists. --hold-moves keeps a\n"
    "channel the scan set MOVING so, unmoved, while the file PATH exists.\n"
    "--input-file makes test line LINE read LEVEL while the file PATH holds\n"
    "\"LINE LEVEL\", looked at every few milliseconds.\n"
    "--fail-local-record makes the running record of such a reload fail\n"
    "while the file PATH exists: the reload is rolled back.\n"
    "--hold-loads keeps the result of a load back while the file PATH\n"
    "exists.\n"
    "--gate-takes makes the command thread take no request while PATH\n"
    "exists.\n"
    "--failing-warning-ms repeats the WARNING of a load that keeps failing\n"
    "every N ms instead of every 10 min.\n"
    "--gone-after-reads makes the reads answer GONE once K have answered OK,\n"
    "as a chip unplugged, until the channel is closed; --absent-reopens\n"
    "then makes the next K opens answer ABSENT, the chip still away.\n"
    "--helper places the channel on a helper thread (D-359); a channel\n"
    "whose configuration gives `scan: every_cycle` stays on the scan\n"
    "thread, placed explicitly, which the slow-call rule never moves\n"
    "(D-421).\n"
    "--wrong-kind-point gives the point INDEX of its channel as an unsigned\n"
    "raw, a kind its bool point does not take (D-376).\n"
    "--gone-at-held-write makes the first set_safe_state on the main\n"
    "thread, the write of a line held across a generation change, answer\n"
    "GONE, and the reads too until the channel is closed.\n"
    "--assume-realtime arms the slow-call rule of 13.1 as if the scan ran\n"
    "under SCHED_FIFO, its scheduling unchanged (D-410). This program's\n"
    "only; scada-io and the drivers refuse it.\n"
    "At the end of a run whose threads are joined, the line `scan-test:\n"
    "opens=A closes=B calls_after_close=C attempts=D start=E reopen=F\n"
    "level=G reconfigures=H` is printed on standard error once the HAL is\n"
    "destroyed, before the tag database is detached: E and F count the opens\n"
    "by kind, G the STARTs with an output at the level written last, H the\n"
    "calls of reconfigure_channel (each answered FAILED, but with\n"
    "--reconfigure-same one whose lines are all SAME, answered OK).\n"
    "Exit status: 0 stopped, 1 failed, 2 usage, 4 stall.\n";

// The state of a channel the scripted HAL opened: the test HAL's, and
// whether it was closed, which the scan thread reads.
struct ScriptedState final : HalChannelState {
    explicit ScriptedState(std::unique_ptr<HalChannelState> state) noexcept
        : inner(std::move(state)) {}
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
    std::unique_ptr<HalChannelState> inner;
    std::atomic<bool> closed{false};
    // NOLINTEND(misc-non-private-member-variables-in-classes)
};

template <class T>
std::optional<T> number(std::string_view text, T limit) {
    // from_chars takes a minus for a signed type: a sign is refused here.
    if (text.empty() || text.front() == '-' || text.front() == '+') {
        return std::nullopt;
    }
    T value{};
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() ||
        value > limit) {
        return std::nullopt;
    }
    return value;
}

class Parser {
public:
    Parser(std::span<const char* const> args, std::ostream& err)
        : args_(args), err_(&err) {}

    std::optional<ScanTestOptions> parse() {
        options_.settings.process = "io";
        // The first argument is the program.
        at_ = 1;
        while (at_ < args_.size()) {
            const std::string_view arg = next();
            if (arg == "--help") {
                options_.help = true;
                return options_;
            }
            if (!option(arg)) {
                *err_ << "scada-drv-scan-test: bad argument " << arg << "\n"
                      << USAGE;
                return std::nullopt;
            }
        }
        if (options_.settings.store_dir.empty() ||
            options_.settings.base_dir.empty()) {
            *err_ << "scada-drv-scan-test: --store and --base-dir are "
                     "required\n"
                  << USAGE;
            return std::nullopt;
        }
        return options_;
    }

private:
    std::string_view next() {
        if (at_ >= args_.size() || args_[at_] == nullptr) {
            ++at_;
            return {};
        }
        return args_[at_++];
    }

    bool count(std::uint32_t& out, std::uint32_t limit) {
        const std::optional<std::uint32_t> value = number(next(), limit);
        if (!value) {
            return false;
        }
        out = *value;
        return true;
    }

    bool optional_count(std::optional<std::uint32_t>& out,
                        std::uint32_t limit) {
        std::uint32_t value = 0;
        if (!count(value, limit)) {
            return false;
        }
        out = value;
        return true;
    }

    bool millis(std::int64_t& out, std::uint32_t limit) {
        std::uint32_t value = 0;
        if (!count(value, limit) || value == 0) {
            return false;
        }
        out = std::int64_t{value} * NS_PER_MS;
        return true;
    }

    bool text(std::string& out) {
        out = std::string(next());
        return !out.empty();
    }

    // The options that script the reads (D-305, D-359): nullopt for any
    // other, else whether it was taken.
    std::optional<bool> read_option(std::string_view arg) {
        if (arg == "--stall-after-reads") {
            return count(options_.stall_after_reads, MAX_COUNT);
        }
        if (arg == "--hold-reads-after") {
            return count(options_.hold_reads_after, MAX_COUNT);
        }
        if (arg == "--slow-read-after") {
            return count(options_.slow_read_after, MAX_COUNT);
        }
        if (arg == "--slow-read-ms") {
            return count(options_.slow_read_ms, MAX_SLOW_READ_MS) &&
                   options_.slow_read_ms > 0;
        }
        if (arg == "--call-bound-ms") {
            return count(options_.call_bound_ms, MAX_CALL_BOUND_MS) &&
                   options_.call_bound_ms > 0;
        }
        if (arg == "--slow-read-count") {
            return count(options_.slow_read_count, MAX_COUNT) &&
                   options_.slow_read_count > 0;
        }
        if (arg == "--wrong-kind-point") {
            return optional_count(options_.wrong_kind_point, MAX_COUNT);
        }
        if (arg == "--assume-realtime") {
            options_.settings.assume_realtime_for_tests = true;
            return true;
        }
        if (arg == "--reconfigure-same") {
            options_.reconfigure_same = true;
            return true;
        }
        return std::nullopt;
    }

    // The holds and faults of a local reload in place (d2d-2).
    std::optional<bool> reload_option(std::string_view arg) {
        for (const auto& [flag, path] :
             {std::pair<std::string_view, std::string*>{
                  "--hold-local-ending", &options_.hold_local_ending},
              {"--hold-local-paused", &options_.hold_local_paused},
              {"--hold-local-rebuilt", &options_.hold_local_rebuilt},
              {"--fail-local-rebuild", &options_.fail_local_rebuild},
              {"--fail-local-record", &options_.fail_local_record},
              {"--hold-moves", &options_.hold_moves},
              {"--input-file", &options_.input_file}}) {
            if (arg == flag) {
                return text(*path);
            }
        }
        return std::nullopt;
    }

    bool option(std::string_view arg) {
        if (const std::optional<bool> taken = read_option(arg)) {
            return *taken;
        }
        if (const std::optional<bool> taken = reload_option(arg)) {
            return *taken;
        }
        DriverSettings& settings = options_.settings;
        if (arg == "--store") {
            return text(settings.store_dir);
        }
        if (arg == "--base-dir") {
            return text(settings.base_dir);
        }
        if (arg == "--retain-dir") {
            return text(settings.retain_dir);
        }
        if (arg == "--process") {
            return text(settings.process);
        }
        if (arg == "--tagd-uid") {
            const std::optional<std::int64_t> uid = number(next(), MAX_UID);
            settings.tagd_uid = uid.value_or(-1);
            return uid.has_value();
        }
        if (arg == "--heartbeat-ms") {
            return millis(settings.heartbeat_period_ns, MAX_HEARTBEAT_MS);
        }
        if (arg == "--scan-period-ms") {
            std::int64_t period_ns = 0;
            if (!millis(period_ns, MAX_SCAN_PERIOD_MS)) {
                return false;
            }
            settings.scan_period_ns = period_ns;
            return true;
        }
        if (arg == "--input-high") {
            std::uint32_t line = 0;
            if (!count(line, TEST_HAL_LINES - 1)) {
                return false;
            }
            options_.high_lines.push_back(line);
            return true;
        }
        if (arg == "--fail-opens") {
            return count(options_.fail_opens, MAX_COUNT);
        }
        if (arg == "--absent-opens") {
            return count(options_.absent_opens, MAX_COUNT);
        }
        if (arg == "--destroy-unjoined") {
            options_.destroy_unjoined = true;
            return true;
        }
        if (arg == "--fault-loads") {
            return text(options_.fault_loads);
        }
        if (arg == "--hold-loads") {
            return text(options_.hold_loads);
        }
        if (arg == "--gate-takes") {
            return text(options_.gate_takes);
        }
        if (arg == "--gone-after-reads") {
            return count(options_.gone_after_reads, MAX_COUNT);
        }
        if (arg == "--absent-reopens") {
            return count(options_.absent_reopens, MAX_COUNT);
        }
        if (arg == "--gone-at-held-write") {
            options_.gone_at_held_write = true;
            return true;
        }
        if (arg == "--helper") {
            options_.helper = true;
            return true;
        }
        if (arg == "--failing-warning-ms") {
            return millis(settings.failing_warning_period_ns,
                          MAX_FAILING_WARNING_MS);
        }
        return false;
    }

    std::span<const char* const> args_;
    std::ostream* err_;
    std::size_t at_ = 0;
    ScanTestOptions options_;
};

// Takes one from the count in the file at `path`; false if it is missing,
// unreadable or 0 (as scada-drv-test's `take_fault`).
bool take_fault(const std::string& path) {
    std::uint64_t left = 0;
    {
        std::ifstream count(path);
        if (!(count >> left) || left == 0) {
            return false;
        }
    }
    std::ofstream(path, std::ios::trunc) << (left - 1) << '\n';
    return true;
}

// Takes one from `left` if it is above 0.
bool take_one(std::atomic<std::uint32_t>& left) noexcept {
    std::uint32_t now = left.load(std::memory_order_relaxed);
    while (now > 0 && !left.compare_exchange_weak(now, now - 1,
                                                  std::memory_order_relaxed)) {
    }
    return now > 0;
}

// Whether `channel` has an output whose open is at the level written last
// (D-355's `AtStart::LEVEL`).
bool opens_at_level(const CompiledChannel& channel) noexcept {
    return std::ranges::any_of(
        channel.devices, [](const CompiledDevice& device) {
            return std::ranges::any_of(
                device.outputs, [](const CompiledOutput& output) {
                    return output.fail_safe.at_start == AtStart::LEVEL;
                });
        });
}

}  // namespace

std::string_view scan_test_usage() noexcept {
    return USAGE;
}

std::optional<ScanTestOptions> parse_scan_test_args(
    std::span<const char* const> args, std::ostream& err) {
    return Parser(args, err).parse();
}

ScriptedHal::ScriptedHal(TestLines& lines,
                         const ScanTestOptions& options) noexcept
    : lines_(&lines),
      inner_(lines),
      stall_after_reads_(options.stall_after_reads),
      hold_reads_after_(options.hold_reads_after),
      slow_read_after_(options.slow_read_after),
      slow_read_count_(options.slow_read_count),
      slow_read_ns_(std::int64_t{options.slow_read_ms} * NS_PER_MS),
      fail_left_(options.fail_opens),
      absent_left_(options.absent_opens),
      gone_armed_(options.gone_at_held_write),
      reconfigure_same_(options.reconfigure_same),
      main_thread_(std::this_thread::get_id()) {}

ScriptedHal::~ScriptedHal() {
    print_counts();
}

void ScriptedHal::print_counts() const {
    // One string, so that the line is one write beside the logger's.
    const std::string line =
        "scan-test: opens=" +
        std::to_string(opened_.load(std::memory_order_relaxed)) +
        " closes=" + std::to_string(closed_.load(std::memory_order_relaxed)) +
        " calls_after_close=" +
        std::to_string(calls_after_close_.load(std::memory_order_relaxed) +
                       lines_->calls_after_close) +
        " attempts=" +
        std::to_string(attempts_.load(std::memory_order_relaxed)) + " start=" +
        std::to_string(start_attempts_.load(std::memory_order_relaxed)) +
        " reopen=" +
        std::to_string(reopen_attempts_.load(std::memory_order_relaxed)) +
        " level=" +
        std::to_string(level_attempts_.load(std::memory_order_relaxed)) +
        " reconfigures=" +
        std::to_string(reconfigures_.load(std::memory_order_relaxed)) + "\n";
    std::cerr << line << std::flush;
}

Status ScriptedHal::describe_channels(const DriverConfig& config,
                                      CompiledConfig& out,
                                      ConfigErrors& errors) const noexcept {
    return inner_.describe_channels(config, out, errors);
}

HalStatus ScriptedHal::open_channel(
    const CompiledChannel& channel, OpenKind kind,
    std::unique_ptr<HalChannelState>& state) const noexcept {
    attempts_.fetch_add(1, std::memory_order_relaxed);
    (kind == OpenKind::REOPEN ? reopen_attempts_ : start_attempts_)
        .fetch_add(1, std::memory_order_relaxed);
    // LEVEL is used at START only: a REOPEN never replays it (D-351).
    const bool at_level = kind == OpenKind::START && opens_at_level(channel);
    if (at_level) {
        level_attempts_.fetch_add(1, std::memory_order_relaxed);
    }
    // 13.5's strong guarantee: a scripted failure leaves `state` empty.
    if (take_one(fail_left_)) {
        return HalStatus::FAILED;
    }
    if (take_one(absent_left_)) {
        return HalStatus::ABSENT;
    }
    std::unique_ptr<HalChannelState> opened;
    const HalStatus status = inner_.open_channel(channel, kind, opened);
    if (status != HalStatus::OK || !opened) {
        return status;
    }
    try {
        state = std::make_unique<ScriptedState>(std::move(opened));
    } catch (const std::bad_alloc&) {
        // The test HAL's lines go with its state: nothing stays requested.
        return HalStatus::FAILED;
    }
    opened_.fetch_add(1, std::memory_order_relaxed);
    return HalStatus::OK;
}

void ScriptedHal::close_channel(const CompiledChannel& channel,
                                HalChannelState& state) const noexcept {
    closed_.fetch_add(1, std::memory_order_relaxed);
    auto* const scripted = dynamic_cast<ScriptedState*>(&state);
    if (scripted == nullptr) {
        return;  // not a state this HAL made: never closed twice
    }
    scripted->closed.store(true, std::memory_order_release);
    inner_.close_channel(channel, *scripted->inner);
}

HalPlacement ScriptedHal::placement(
    const CompiledChannel& channel,
    const HalChannelState& state) const noexcept {
    const auto* const scripted = dynamic_cast<const ScriptedState*>(&state);
    return scripted == nullptr
               ? HalPlacement{.helper = false,
                              .call_bound_ns = TEST_CALL_BOUND_NS}
               : inner_.placement(channel, *scripted->inner);
}

void ScriptedHal::found_levels(const CompiledChannel& channel,
                               const HalChannelState& state,
                               std::span<LineLevel> out) const noexcept {
    if (const auto* const scripted =
            dynamic_cast<const ScriptedState*>(&state)) {
        inner_.found_levels(channel, *scripted->inner, out);
    }
}

SCADA_RT HalChannelState& ScriptedHal::inner_of(
    HalChannelState& state) const noexcept {
    // Counted by the HAL's own counts too, before the state is touched: a
    // state closed is freed by the framework, so its own flag may be gone
    // (the tests have one channel, so no open state means none at all).
    if (opened_.load(std::memory_order_acquire) <=
        closed_.load(std::memory_order_acquire)) {
        calls_after_close_.fetch_add(1, std::memory_order_relaxed);
    }
    auto* const scripted = dynamic_cast<ScriptedState*>(&state);
    if (scripted == nullptr) {
        return state;
    }
    if (scripted->closed.load(std::memory_order_acquire)) {
        calls_after_close_.fetch_add(1, std::memory_order_relaxed);
    }
    return *scripted->inner;
}

namespace {

SCADA_RT std::int64_t monotonic_now_ns() noexcept {
    timespec now{};
    (void)::clock_gettime(CLOCK_MONOTONIC, &now);
    constexpr std::int64_t NS_PER_S = 1'000'000'000;
    return (static_cast<std::int64_t>(now.tv_sec) * NS_PER_S) + now.tv_nsec;
}

}  // namespace

SCADA_RT void ScriptedHal::hold_open_for(std::int64_t hold_ns) const noexcept {
    const std::int64_t until = monotonic_now_ns() + hold_ns;
    while (opened_.load(std::memory_order_acquire) >
               closed_.load(std::memory_order_acquire) &&
           monotonic_now_ns() < until) {
        scada::cpu_relax();
    }
}

SCADA_RT HalStatus ScriptedHal::read_inputs(const CompiledChannel& channel,
                                            HalChannelState& state,
                                            SampleSink& out) const noexcept {
    if (const std::int32_t line = forced_line_.load(std::memory_order_acquire);
        line >= 0 && static_cast<std::size_t>(line) < lines_->lines.size()) {
        std::next(lines_->lines.begin(), line)->level =
            forced_level_.load(std::memory_order_relaxed);
    }
    if (hold_reads_after_ > 0 &&
        held_reads_.fetch_add(1, std::memory_order_relaxed) >=
            hold_reads_after_) {
        // Held, not stalled (300 ms is below the stall limit of 3 periods
        // plus 1 s): it ends at its bound, or once a channel is closed, and
        // then touches the state as any read does.
        constexpr std::int64_t HOLD_NS = 300'000'000;
        hold_open_for(HOLD_NS);
    }
    if (slow_read_after_ > 0) {
        const std::uint64_t read =
            slow_reads_.fetch_add(1, std::memory_order_relaxed);
        if (read >= slow_read_after_ &&
            read - slow_read_after_ < slow_read_count_) {
            hold_open_for(slow_read_ns_);
        }
    }
    HalChannelState& inner = inner_of(state);
    if (stall_after_reads_ > 0 &&
        reads_.fetch_add(1, std::memory_order_relaxed) >= stall_after_reads_) {
        // A scan that stops cycling without a system call: the stall check
        // of the main thread must see its progress counter stand still.
        while (!released_.load(std::memory_order_acquire)) {
            scada::cpu_relax();
        }
    }
    return inner_.read_inputs(channel, inner, out);
}

SCADA_RT HalStatus ScriptedHal::write_outputs(
    const CompiledChannel& channel, HalChannelState& state,
    std::span<const HalWrite> writes,
    std::span<HalWriteResult> results) const noexcept {
    return inner_.write_outputs(channel, inner_of(state), writes, results);
}

SCADA_RT HalStatus ScriptedHal::set_safe_state(
    const CompiledChannel& channel, HalChannelState& state,
    std::span<const HalWrite> writes,
    std::span<HalWriteResult> results) const noexcept {
    // Keyed on the main thread, not on "not the scan thread": a scan thread
    // of the next generation has another id, and its first write must not
    // take the fault the held write was meant to.
    if (std::this_thread::get_id() == main_thread_ &&
        gone_armed_.exchange(false, std::memory_order_acq_rel)) {
        // As the test HAL's own GONE: nothing written, the results left as
        // they were, and every call GONE until the close (13.5, D-351).
        (void)inner_of(state);
        lines_->gone.store(true);
        return HalStatus::GONE;
    }
    return inner_.set_safe_state(channel, inner_of(state), writes, results);
}

// The holds and faults of a local reload in place, from `options` (d2d-2):
// each looks at its file while it exists.
void wire_local_reload(ScanTestOptions& options) {
    const auto exists = [](const std::string& path) {
        std::error_code error;
        return !path.empty() && std::filesystem::exists(path, error);
    };
    if (!options.hold_local_ending.empty() ||
        !options.hold_local_paused.empty() ||
        !options.hold_local_rebuilt.empty()) {
        options.settings.local_reload_hold =
            [exists, ending = options.hold_local_ending,
             paused = options.hold_local_paused,
             rebuilt =
                 options.hold_local_rebuilt](DriverSettings::LocalHold place) {
                switch (place) {
                    case DriverSettings::LocalHold::ENDING:
                        return exists(ending);
                    case DriverSettings::LocalHold::PAUSED:
                        return exists(paused);
                    case DriverSettings::LocalHold::REBUILT:
                        return exists(rebuilt);
                }
                return false;
            };
    }
    if (!options.fail_local_rebuild.empty()) {
        options.settings.local_rebuild_fault =
            [exists, path = options.fail_local_rebuild] {
                return exists(path);
            };
    }
    if (!options.hold_moves.empty()) {
        options.settings.move_hold = [exists, path = options.hold_moves] {
            return exists(path);
        };
    }
    if (!options.fail_local_record.empty()) {
        options.settings.local_record_fault =
            [exists, path = options.fail_local_record] { return exists(path); };
    }
}

namespace {

// The placement the test HAL gives every channel: `--helper` or, as
// `scan: auto` on the platform bus, a local channel's default, which the
// slow-call rule may move (13.1; D-410); and `--call-bound-ms` (D-421).
void place_lines(TestLines& lines, const ScanTestOptions& options) {
    lines.placement.helper = options.helper;
    if (options.call_bound_ms > 0) {
        lines.placement.call_bound_ns =
            std::int64_t{options.call_bound_ms} * NS_PER_MS;
    }
    lines.placement.reason = options.helper ? PlacementReason::HELPER_EXPLICIT
                                            : PlacementReason::AUTO_PLATFORM;
}

}  // namespace

int scan_test_run(int argc, char** argv) {
    // First, before the logger's thread (driver.h).
    if (!block_stop_signals().ok()) {
        return EXIT_ERROR;
    }
    std::optional<ScanTestOptions> options = parse_scan_test_args(
        std::span<const char* const>(argv, static_cast<std::size_t>(argc)),
        std::cerr);
    if (!options) {
        return EXIT_USAGE;
    }
    if (options->help) {
        std::cout << USAGE;
        return EXIT_OK;
    }
    Result<std::unique_ptr<LogSink>> sink = make_default_sink();
    if (!sink.ok()) {
        return EXIT_ERROR;
    }
    Result<Logger> logger = Logger::create(
        std::move(sink).value(), {.component = "scada-drv-scan-test"});
    if (!logger.ok()) {
        return EXIT_ERROR;
    }
    SystemClock clock;
    // Before any thread reads them, so that no line is written while the
    // scan reads it.
    TestLines lines;
    lines.gone_after_reads = options->gone_after_reads;
    lines.absent_reopens = options->absent_reopens;
    lines.wrong_kind_point = options->wrong_kind_point;
    place_lines(lines, *options);
    for (const std::uint32_t line : options->high_lines) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): the parser takes 0 to TEST_HAL_LINES - 1 only
        lines.lines[line].level = true;
    }
    if (!options->fault_loads.empty()) {
        options->settings.load_fault = [path = options->fault_loads] {
            return take_fault(path);
        };
    }
    if (!options->gate_takes.empty()) {
        options->settings.take_gate = [path = options->gate_takes] {
            std::error_code error;
            return !std::filesystem::exists(path, error);
        };
    }
    wire_local_reload(*options);
    if (!options->hold_loads.empty()) {
        options->settings.load_hold = [path = options->hold_loads] {
            // Looked at each millisecond until the test removes it.
            std::error_code error;
            while (std::filesystem::exists(path, error)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };
    }
    std::optional<ScriptedHal> hal;
    hal.emplace(lines, *options);
    // `--input-file`: the file looked at every few milliseconds, its line
    // and level given to the HAL; stopped before the HAL is destroyed.
    std::jthread input_watch;
    if (!options->input_file.empty()) {
        input_watch = std::jthread(
            [path = options->input_file, &hal](const std::stop_token& stop) {
                constexpr auto LOOK = std::chrono::milliseconds(5);
                while (!stop.stop_requested()) {
                    std::ifstream file(path);
                    std::int32_t line = -1;
                    int level = 0;
                    if (file >> line >> level) {
                        hal->force_input(line, level != 0);
                    }
                    std::this_thread::sleep_for(LOOK);
                }
            });
    }
    std::optional<Driver> process;
    process.emplace(*hal, clock, options->settings, &logger.value());
    const RunEnd end = process->run();
    if (end == RunEnd::FAILED) {
        std::cerr << "scada-drv-scan-test: " << process->failure_detail()
                  << "\n";
    }
    if (!process->joined()) {
        // A thread still runs and may still call the HAL (coding standard
        // 7): the log is flushed, and the process ends without destroying
        // anything.
        constexpr std::chrono::milliseconds FLUSH_LIMIT{1000};
        // A flush that times out loses only records: the exit goes on.
        (void)logger.value().flush(FLUSH_LIMIT);
        if (options->destroy_unjoined) {
            // The Driver's unjoined path (driver.h): it leaves what a thread
            // still runs on. The HAL stays, as a thread may still call it;
            // its counts say whether a channel was closed under the scan.
            process.reset();
            hal->print_counts();
        }
        std::_Exit(exit_status(end));
    }
    // D-305's stop order: every channel is closed, then the HAL is
    // destroyed (step 6), then the Driver detaches (step 7). A Driver that
    // still called the HAL here would use a HAL already gone, which the
    // sanitizer builds report.
    input_watch = {};  // stopped and joined
    hal.reset();
    process.reset();
    return exit_status(end);
}

}  // namespace scada::driver::test
