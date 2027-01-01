#include "scada/driver/driver.h"

#include "active_watch.h"
#include "channel_end.h"
#include "channel_thread.h"
#include "command_core.h"
#include "command_link.h"
#include "command_thread.h"
#include "element.h"
#include "event_log.h"
#include "kept_lines.h"
#include "last_served.h"
#include "loader_thread.h"
#include "local_stop.h"
#include "log_limit.h"
#include "pending_texts.h"
#include "running_config.h"
#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/panic.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/driver/carry.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/load.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/reload.h"
#include "scada/driver/timing.h"
#include "scada/driver/transport.h"
#include "scada/service/notify.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/testing.h"
#include "scada/tag/types.h"
#include "scan_engine.h"
#include "scan_runner.h"
#include "siphash.h"
#include "stall_watch.h"
#include "start_wait.h"
#include "system_tags.h"
#include "tag_host.h"
#include "tag_writer.h"
#include "worker.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/signalfd.h>
#include <sys/types.h>
#include <unistd.h>

namespace scada::driver {
namespace {

// The errno text of opening the store as Store::open does, for the record
// of a store that cannot be opened: Store::open's status keeps the code,
// not the errno (#437). A second open, made only after the first failed;
// it may find the store usable by then.
std::string store_open_reason(const std::string& store_dir) {
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd probe(::open(store_dir.c_str(), FLAGS));
    const int error = errno;
    if (probe.valid()) {
        return "it opens now";
    }
    return std::generic_category().message(error);
}

using detail::ChannelSignal;
using detail::ChannelThread;
using detail::DeviceSignal;
using detail::PointHandles;
using detail::ProtocolThread;
using detail::SystemSlot;
using detail::SystemTagHandles;

constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t NS_PER_US = 1'000;
constexpr std::int64_t MAX_NS = std::numeric_limits<std::int64_t>::max();
// While tags are resolved, a heartbeat after this many (as scada-sim).
constexpr std::size_t HEARTBEAT_EVERY_TAGS = 256;
// The service manager's status text while the driver runs, and while a
// reload that failed for a reason that passes waits for its retry (D-292).
constexpr std::string_view RUNNING_STATUS = "running";
constexpr std::string_view RELOAD_RETRYING_STATUS =
    "running; a reload is retrying";
// How long the workers may take to write the tags of 9.1 and build their
// engines before the run fails.
constexpr std::int64_t START_LIMIT_NS = 10 * NS_PER_S;
// After a stall, the other workers stop within their request deadline
// plus this (2.6).
constexpr std::int64_t STOP_GRACE_NS = NS_PER_S;
// A change of a channel's refused tag writes is logged at the heartbeat
// step, at most this often per channel (review M9; 5b-3 replaces it).
constexpr std::int64_t REFUSED_LOG_PERIOD_NS = NS_PER_S;
// The main thread's log queue, in records of about 1.5 KiB each: 1.5 MiB,
// so that the start's records, a few per channel and device, fit before
// the Logger's thread first drains it (PR 182 S5, D-148). Each worker's is
// `worker_log_queue_size`.
constexpr std::size_t MAIN_LOG_QUEUE = 1024;
// The command thread's: a record per selection ended unasked, rate-limited
// per output and cause (D-184).
constexpr std::size_t COMMAND_LOG_QUEUE = 256;
// "process paused" is logged at most this often, with the pauses since.
constexpr std::int64_t PAUSE_LOG_PERIOD_NS = 10 * NS_PER_S;
// How often the main thread looks whether the scan has written the ends of
// its outputs (13.4): half the shortest scan period.
constexpr std::int64_t LOCAL_END_STEP_NS = 5 * NS_PER_MS;
// What the ends of local outputs leave of the stop budget for the scan
// thread to return in: five of its longest periods (100 ms, CS 13.3). A
// line that refuses its write until the end of the budget would otherwise
// make every stop an overrun, whose channels are not closed (D-355).
constexpr std::int64_t LOCAL_JOIN_RESERVE_NS = 500 * NS_PER_MS;
constexpr std::chrono::milliseconds LOG_FLUSH_LIMIT{1000};

std::int64_t add(std::int64_t left, std::int64_t right) noexcept {
    return left > MAX_NS - right ? MAX_NS : left + right;
}

timespec to_timespec(std::int64_t duration_ns) noexcept {
    const std::int64_t clamped = std::max<std::int64_t>(duration_ns, 0);
    return timespec{.tv_sec = static_cast<time_t>(clamped / NS_PER_S),
                    .tv_nsec = static_cast<long>(clamped % NS_PER_S)};
}

// A bounded pause of the main thread.
void pause_for(std::int64_t duration_ns) noexcept {
    const timespec pause = to_timespec(duration_ns);
    // An interrupted pause only ends early: every caller loops on a time.
    (void)::ppoll(nullptr, 0, &pause, nullptr);
}

bool stop_signals(sigset_t& out) noexcept {
    return ::sigemptyset(&out) == 0 && ::sigaddset(&out, SIGTERM) == 0 &&
           ::sigaddset(&out, SIGINT) == 0 && ::sigaddset(&out, SIGHUP) == 0;
}

Status validate(const DriverSettings& settings, bool from_store) noexcept {
    if (from_store && settings.store_dir.empty()) {
        return {StatusCode::INVALID_ARGUMENT, "no version store"};
    }
    if (settings.process.empty()) {
        return {StatusCode::INVALID_ARGUMENT, "no process name"};
    }
    if (settings.heartbeat_period_ns <= 0 ||
        settings.heartbeat_period_ns > MAX_HEARTBEAT_PERIOD_NS) {
        return {StatusCode::INVALID_ARGUMENT,
                "the heartbeat period is out of range"};
    }
    if (settings.worker_log_queue > LOG_MAX_QUEUE_CAPACITY) {
        return {StatusCode::INVALID_ARGUMENT,
                "the worker log queue size is out of range"};
    }
    if (settings.reload_fallback_bytes == 0) {
        return {StatusCode::INVALID_ARGUMENT,
                "the reload's memory bound is out of range"};
    }
    if (settings.scan_period_ns.has_value() &&
        (*settings.scan_period_ns <= 0 ||
         *settings.scan_period_ns > MAX_SCAN_PERIOD_NS)) {
        return {StatusCode::INVALID_ARGUMENT,
                "the scan period is out of range"};
    }
    if (settings.failing_warning_period_ns <= 0) {
        return {StatusCode::INVALID_ARGUMENT,
                "the failing load's warning period is out of range"};
    }
    for (const ScanRetime& retime : settings.scan_retimes) {
        if (retime.period_ns <= 0 || retime.period_ns > MAX_SCAN_PERIOD_NS) {
            return {StatusCode::INVALID_ARGUMENT,
                    "a scan re-time's period is out of range"};
        }
    }
    return {};
}

// The `config_hash` of the generation `ctx` is attached to (tag database
// contract 2.1, `scada_tag_config_hash`; D-209), in lower-case hex as the
// expanded files carry it (CS 13.5).
Result<std::string> generation_hash(scada_ctx* ctx) {
    std::array<std::uint8_t, SCADA_CONFIG_HASH_SIZE> hash{};
    if (scada_tag_config_hash(ctx, hash.data()) != SCADA_OK) {
        return Status(StatusCode::UNAVAILABLE,
                      "the generation's config_hash cannot be read");
    }
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned HIGH_SHIFT = 4;
    constexpr std::uint8_t LOW = 0x0FU;
    std::string text;
    text.reserve(hash.size() * 2);
    for (const std::uint8_t byte : hash) {
        text += DIGITS[byte >> HIGH_SHIFT];
        text += DIGITS[byte & LOW];
    }
    return text;
}

// A NUL-terminated name of the tag library's fixed-size fields, as text;
// never past the field, NUL or not.
std::string text_of(std::span<const char> field) {
    return {field.begin(), std::find(field.begin(), field.end(), '\0')};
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

namespace {

// The steps of `list` (6.6).
std::span<const WriteStep> steps_of(const WriteList& list) noexcept {
    return std::span(list.steps)
        .first(std::min<std::size_t>(list.size, list.steps.size()));
}

// The whole wait of one request to a device of the channel whose frames
// are at most `frame` bytes, with `timeout_ns` for its first answer byte
// (7.1): the request on the wire, the time-out, the answer on the wire and
// the margin, or on `rtu_over_tcp` the time-out again if that is longer
// (D-372). Saturates.
std::int64_t request_wait_ns(const CompiledChannel& channel, std::size_t frame,
                             std::int64_t timeout_ns) noexcept {
    const std::int64_t forwarded =
        channel.transport == TransportKind::RTU_OVER_TCP ? timeout_ns : 0;
    return answer_deadline_ns(
        channel.line,
        first_byte_deadline_ns(channel.line, 0, frame, timeout_ns), frame,
        forwarded);
}

}  // namespace

std::int64_t stall_limit_ns(const CompiledChannel& channel,
                            const FrameProtocol& protocol) noexcept {
    std::int64_t longest = channel.connection.connect_timeout_ns;
    for (const CompiledDevice& device : channel.devices) {
        if (!device.enabled) {
            continue;
        }
        const std::size_t frame = protocol.device_caps(device).max_frame_bytes;
        // A write step's whole wait, `write_timeout_per_value` included,
        // for the largest step of any of its lists (the committee's MUST 3;
        // D-181): the worker does not leave a write for the stop.
        std::uint64_t units = 0;
        for (const CompiledOutput& output : device.outputs) {
            for (const WriteList* list :
                 {&output.value, &output.on, &output.off}) {
                for (const WriteStep& step : steps_of(*list)) {
                    units = std::max(units, step.count);
                }
            }
        }
        const std::int64_t wait = std::max(
            device.failure.timeout_ns, write_timeout_ns(device.failure, units));
        longest = std::max(longest, request_wait_ns(channel, frame, wait));
    }
    const std::int64_t limit = longest > MAX_NS / 3 ? MAX_NS : longest * 3;
    return std::max(limit, MIN_STALL_LIMIT_NS);
}

Status check_writable_outputs(const CompiledConfig& config,
                              const FrameProtocol& protocol,
                              const CompiledOutput** refused) noexcept {
    for (const CompiledChannel& channel : config.channels) {
        for (const CompiledDevice& device : channel.devices) {
            for (const CompiledOutput& output : device.outputs) {
                const bool by_value = sends_value_list(output);
                const bool unwritable =
                    output.point >= device.points.size() ||
                    (by_value &&
                     !protocol.point_caps(device.points[output.point])
                          .writable_shape);
                if (unwritable) {
                    if (refused != nullptr) {
                        *refused = &output;
                    }
                    return {StatusCode::INVALID_ARGUMENT,
                            "an output's target cannot be written without "
                            "an encoding"};
                }
            }
        }
    }
    return {};
}

namespace {

// The worst the write lists of `device` can take once begun (D-181): each
// step's whole wait after the longest pacing that may hold it (6.4), a
// list within the longest request lifetime, since no step waits past its
// order's expiry (8.7). Its longest list of more than one step and its
// longest single write apart (D-286); both 0 for a disabled device.
struct DeviceLists {
    std::int64_t several_ns = 0;
    std::int64_t single_ns = 0;
};

DeviceLists device_lists(const CompiledChannel& channel,
                         const CompiledDevice& device,
                         const FrameProtocol& protocol) noexcept {
    constexpr std::int64_t LIFETIME_NS =
        std::int64_t{SCADA_REQUEST_LIFETIME_MAX_MS} * NS_PER_MS;
    DeviceLists out;
    if (!device.enabled) {
        return out;
    }
    const std::size_t frame = protocol.device_caps(device).max_frame_bytes;
    const std::int64_t gap =
        std::max({channel.pacing.min_request_interval_ns,
                  channel.pacing.min_write_interval_ns,
                  device.pacing.min_request_interval_ns,
                  device.pacing.min_write_interval_ns, std::int64_t{0}});
    for (const CompiledOutput& output : device.outputs) {
        for (const WriteList* list : {&output.value, &output.on, &output.off}) {
            std::int64_t total = 0;
            std::size_t steps = 0;
            for (const WriteStep& step : steps_of(*list)) {
                total = add(add(total, gap),
                            request_wait_ns(
                                channel, frame,
                                write_timeout_ns(device.failure, step.count)));
                ++steps;
            }
            std::int64_t& longest = steps > 1 ? out.several_ns : out.single_ns;
            longest = std::max(longest, std::min(total, LIFETIME_NS));
        }
    }
    return out;
}

// True when devices `one` and `other` are one unit on the wire (3.4).
bool same_unit(const CompiledDevice& one,
               const CompiledDevice& other) noexcept {
    return one.unit != CompiledDevice::OWN_UNIT && one.unit == other.unit;
}

}  // namespace

namespace {

// Calls `each(first, longest)` for every unit of `channel`, by the index
// of its first device, with the longest write list of more than one step
// of its devices. A unit has at most one list in progress, but the worker
// completes the lists of several units in turn (the committee's re-check
// of PR 214): those lists add up. One walk for `stop_budget_ns` and
// `stop_budget_parts`, so that validation and the stop count alike (D-286).
template <class Each>
void for_each_unit(const CompiledChannel& channel,
                   const FrameProtocol& protocol, const Each& each) {
    const std::span<const CompiledDevice> devices(channel.devices);
    for (std::size_t first = 0; first < devices.size(); ++first) {
        const CompiledDevice& device = devices[first];
        const auto before = devices.first(first);
        if (std::any_of(before.begin(), before.end(),
                        [&device](const CompiledDevice& earlier) {
                            return same_unit(device, earlier);
                        })) {
            continue;  // counted with the unit's first device
        }
        std::int64_t longest = 0;
        for (const CompiledDevice& other : devices.subspan(first)) {
            if (&other == &device || same_unit(device, other)) {
                longest = std::max(
                    longest, device_lists(channel, other, protocol).several_ns);
            }
        }
        each(first, longest);
    }
}

// The device of `channel` with its longest single write, and that write
// (the owner's amended ruling, D-286): a stop finishes only the orders
// already sent, one step on the wire per channel, so of all the single
// writes one at most is in flight. 0 when the channel has none.
UnitBudget longest_single(const CompiledChannel& channel,
                          const FrameProtocol& protocol) noexcept {
    UnitBudget out{.device = 0, .longest_ns = 0, .single = true};
    const std::span<const CompiledDevice> devices(channel.devices);
    for (std::size_t index = 0; index < devices.size(); ++index) {
        const std::int64_t single =
            device_lists(channel, devices[index], protocol).single_ns;
        if (single > out.longest_ns) {
            out.device = index;
            out.longest_ns = single;
        }
    }
    return out;
}

}  // namespace

std::int64_t stop_budget_ns(const CompiledChannel& channel,
                            const FrameProtocol& protocol) noexcept {
    std::int64_t units = 0;
    for_each_unit(channel, protocol,
                  [&units](std::size_t /*first*/, std::int64_t longest) {
                      units = add(units, longest);
                  });
    return add(add(units, longest_single(channel, protocol).longest_ns),
               STOP_BUDGET_NS);
}

std::vector<UnitBudget> stop_budget_parts(const CompiledChannel& channel,
                                          const FrameProtocol& protocol) {
    std::vector<UnitBudget> parts;
    for_each_unit(
        channel, protocol, [&](std::size_t first, std::int64_t longest) {
            if (longest > 0) {
                parts.push_back(UnitBudget{
                    .device = first, .longest_ns = longest, .single = false});
            }
        });
    if (const UnitBudget single = longest_single(channel, protocol);
        single.longest_ns > 0) {
        parts.push_back(single);
    }
    return parts;
}

Status block_stop_signals() noexcept {
    sigset_t stops{};
    // SIGPIPE too, never taken: a write to a standard error or a socket
    // nobody reads any more fails with EPIPE instead of ending the process
    // (delta 2; as scada-sim, while scada-tagd leaves it at its default).
    if (!stop_signals(stops) || ::sigaddset(&stops, SIGPIPE) != 0 ||
        ::pthread_sigmask(SIG_BLOCK, &stops, nullptr) != 0) {
        return {StatusCode::INTERNAL, "cannot block the stop signals"};
    }
    return {};
}

std::size_t worker_log_queue_size(std::size_t setting,
                                  std::size_t devices) noexcept {
    if (setting != 0) {
        return setting;
    }
    // Two per device, without overflow for any count of devices.
    const std::size_t two = devices > LOG_MAX_QUEUE_CAPACITY / 2
                                ? LOG_MAX_QUEUE_CAPACITY
                                : devices * 2;
    return std::clamp(two, MIN_WORKER_LOG_QUEUE, LOG_MAX_QUEUE_CAPACITY);
}

int exit_status(RunEnd end) noexcept {
    switch (end) {
        case RunEnd::STOPPED:
            return EXIT_OK;
        case RunEnd::STALLED:
            return EXIT_STALL;
        case RunEnd::LIMIT_SHORT:
            return EXIT_LIMIT;
        case RunEnd::FAILED:
            break;
    }
    return EXIT_ERROR;
}

std::string point_tag_name(const CompiledDevice& device,
                           const CompiledPoint& point) {
    return device.name + "." + point.name;
}

// A generation change under way (DI 9.2; D-213). At namespace scope: a
// nested class with default member initializers is not default
// constructible inside the class that encloses it.
struct GenerationChangeState {
    std::int64_t retiring_ns = 0;
    std::int64_t limit_ns = DEFAULT_GENERATION_CHANGE_LIMIT_NS;
    // The outputs of the configuration left, for the late change's and
    // the removed outputs' records once it is freed.
    std::vector<OutputShutdown> outputs;
    bool late = false;
    // The removed outputs' records were logged (8.13.1).
    bool removed_logged = false;
};

class Driver::Impl {
public:
    // `config` null: loaded from `settings.store_dir` (8a-3b).
    Impl(const CompiledConfig* config, const FrameProtocol& protocol,
         TransportFactory transports, Clock& clock, DriverSettings settings,
         Logger* logger)
        : config_(config),
          from_store_(config == nullptr),
          protocol_(&protocol),
          space_names_(protocol),
          transports_(std::move(transports)),
          clock_(&clock),
          settings_(std::move(settings)),
          settings_status_(validate(settings_, from_store_)),
          logger_(logger) {}

    // Local I/O (107-c1b1, D-305): loaded from `settings.store_dir`, every
    // channel served by the scan thread through `hal`.
    Impl(const Hal& hal, Clock& clock, DriverSettings settings, Logger* logger)
        : config_(nullptr),
          from_store_(true),
          protocol_(nullptr),
          hal_(&hal),
          clock_(&clock),
          settings_(std::move(settings)),
          settings_status_(validate(settings_, from_store_)),
          logger_(logger),
          // The period of a scan thread until its configuration is loaded;
          // `assign_local` then gives the file's.
          scan_(std::make_unique<detail::ScanRunner>(
              hal, settings_.scan_period_ns.value_or(DEFAULT_SCAN_PERIOD_NS))),
          runner_(scan_.get()) {
        // Before any scan thread is made (D-410): set by a test's command
        // line only.
        scan_->assume_realtime_for_tests(settings_.assume_realtime_for_tests);
    }

    ~Impl() {
        // The command thread first (DI 10): bounded, it closes its queues
        // before the context is detached.
        command_.reset();
        for (const std::unique_ptr<ChannelThread>& worker : writers_) {
            worker->request_stop();
        }
        if (!all_joined()) {
            // A worker still runs: it is never freed and the context never
            // detached under it, nor its link to the command thread.
            // `main` ends the process at once (driver.h), so nothing is
            // leaked for long.
            for (std::unique_ptr<ChannelThread>& worker : writers_) {
                if (!worker->returned()) {
                    [[maybe_unused]] const ChannelThread* left =
                        worker.release();
                }
            }
            for (std::unique_ptr<detail::OrderLink>& link : links_) {
                [[maybe_unused]] const detail::OrderLink* left = link.release();
            }
            // The scan thread may still read the opener's slots and the
            // states it took over: never closed or freed under it.
            [[maybe_unused]] const detail::ScanRunner* runner = scan_.release();
            return;
        }
        workers_.clear();
        writers_.clear();
        if (ctx_ != nullptr) {
            scada_tag_detach(ctx_);
        }
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    RunEnd run(Status& failure) noexcept;
    [[nodiscard]] const std::string& detail() const noexcept { return detail_; }
    [[nodiscard]] bool joined() const noexcept {
        return std::all_of(writers_.begin(), writers_.end(),
                           [](const auto& worker) {
                               return !worker || worker->returned();
                           }) &&
               joined_ && loader_.joined();
    }

private:
    // What the heartbeat said.
    enum class Beat : std::uint8_t { OK = 1, RETIRING, REFUSED };

    // The main thread's records go into its own queue (11.3, D-148): a
    // push never waits for the logger. Before the queue exists, at the
    // very start, and if it could not be made, the Logger's own path.
    void log(LogLevel level, std::string_view message,
             std::initializer_list<LogField> fields = {}) noexcept {
        if (main_queue_) {
            (void)main_queue_->push(level, scada::realtime_ns(), message,
                                    fields);
        } else if (logger_ != nullptr) {
            logger_->log(level, message, fields);
        }
    }
    // Every queue to the journal, the workers' included, once they have
    // returned and before the Logger stops (11.3, D-148), and then the last
    // `log_dropped`, so that it counts the drain's refusals too (PR 182
    // S1). A flush that times out loses only records, and those it left
    // undelivered count as dropped (S5).
    void drain_logs() noexcept;
    // One WARNING per process the first time a thread had to keep the
    // process's own scheduling policy, because the kernel refused the
    // normal one (SCHED_IDLE that may not be left; D-349). `thread` names
    // it: `main` for the main thread, checked first (D-360).
    void note_policy(ThreadPolicy policy, std::string_view thread) noexcept {
        if (policy != ThreadPolicy::INHERITED || policy_noted_) {
            return;
        }
        policy_noted_ = true;
        log(LogLevel::WARNING,
            "a thread runs under the process's own scheduling policy",
            {{"MESSAGE_ID", "driver-thread-policy-inherited"},
             {"THREAD", thread},
             {"REASON",
              "the normal scheduler was refused: the process runs under "
              "SCHED_IDLE and may not leave it"}});
    }
    // The queues: the main thread's, and one per worker given before its
    // start. Without a logger, none.
    [[nodiscard]] Status make_log_queues() noexcept;
    // Records dropped on the way to the journal (11.1, 11.3): by a full
    // queue, the logger's own or a thread's, or refused by the sink.
    [[nodiscard]] std::uint64_t log_dropped() const noexcept {
        return logger_ == nullptr
                   ? 0
                   : logger_->dropped() + logger_->sink_failures();
    }
    [[nodiscard]] Status fail_start(Status status, std::string detail) {
        detail_ = std::move(detail);
        return status;
    }
    // Signals, the service manager, attach, the workers: everything before
    // the loop.
    [[nodiscard]] Status start() noexcept;
    // The loop of a running driver: heartbeat, stall check, stop; in the
    // store mode, the poll of `active` too (Q2). Nothing when the
    // generation retires in the store mode: the generation change follows
    // (DI 9.2; D-213).
    std::optional<RunEnd> run_loop(Status& failure) noexcept;

    // The store mode (8a-3b; the review of 8a-3, Q1, Q2, Q6, B1 to B3).
    enum class StorePhase : std::uint8_t {
        CONNECTING = 1,  // waiting for the tag database, with the back-off
        IDLE,            // no file or not in the table: tried at the poll
        LOADING,         // attached; the loader thread loads
        REFUSED,         // attached; the load refused: waits for a change
        RETRYING,        // attached; the load unreadable: tried again after
                         // the back-off (D-213)
    };
    RunEnd run_store(Status& failure) noexcept;
    // The steps of the store mode's loop: each returns the run's end, or
    // nothing to go on.
    RunEnd start_failed(RunEnd end, Status& failure) noexcept;
    std::optional<RunEnd> store_beat(std::int64_t now,
                                     Status& failure) noexcept;
    std::optional<RunEnd> connect_step(std::int64_t now,
                                       Status& failure) noexcept;
    std::optional<RunEnd> loading_step(std::int64_t now,
                                       Status& failure) noexcept;
    std::optional<RunEnd> refused_step(std::int64_t now,
                                       Status& failure) noexcept;
    std::optional<RunEnd> retry_step(std::int64_t now,
                                     Status& failure) noexcept;
    // A load past its checks, admitted by the HAL (DI 0.75), then refused
    // or run (`run_loaded`).
    std::optional<RunEnd> admit_and_run(std::int64_t now,
                                        detail::LoadResult result,
                                        Status& failure) noexcept;
    // A checked load, started and run (`start_loaded`, then `run_loop`).
    std::optional<RunEnd> run_loaded(std::int64_t now,
                                     detail::LoadResult result,
                                     Status& failure) noexcept;
    // The generation change of DI 9.2 (D-213): the command thread drains
    // and ends its selections, the workers stop at their next boundary
    // within the stop budget, and the driver detaches and attaches again,
    // with no back-off. A worker that does not stop ends the run as at a
    // stop.
    std::optional<RunEnd> change_generation(Status& failure) noexcept;
    // Records the change's start at its first RETIRING: a generation that
    // retires again during the change keeps the first time (D-213).
    void begin_change(std::int64_t now) noexcept;
    // Once past the old configuration's limit: the late change's records,
    // once per change (the lead's ruling on slice 9, Q2).
    void check_late(std::int64_t now) noexcept;
    // The wait before the next attach while a change is under way: one
    // heartbeat period until the limit, then the back-off.
    [[nodiscard]] std::int64_t change_retry_ns(std::int64_t now) noexcept;
    // The configuration of the generation left, reused when the new one
    // is of the same version, `config_id` and `config_hash`: its expanded
    // file has the same bytes (D-213). Otherwise it is freed here, before
    // the new load (B1 of the lead's ruling).
    [[nodiscard]] std::optional<detail::LoadResult> reuse_kept() noexcept;
    // Whether `kept_` is the new generation's configuration: the same
    // version, `config_id` and `config_hash`, and the same zone files.
    // Reads the store and the zone directory; may throw std::bad_alloc.
    [[nodiscard]] bool reusable();
    // Frees `kept_`, if any, and logs `driver-config-released` with
    // `reason` (B1; the committee on PR 265).
    void release_kept(std::string_view reason) noexcept;
    // Detaches and attaches again: a retired generation, or a load dropped.
    std::optional<RunEnd> reconnect(std::int64_t now, Status& failure) noexcept;
    // The generation retired during a wait of the start (`start_retired_`):
    // detached, and attached again after the back-off.
    std::optional<RunEnd> retired_at_start(std::int64_t now,
                                           Status& failure) noexcept;
    // Logs the drop of a load's result, now taken, and why.
    void drop_load(std::string_view reason) noexcept;
    // READY=1 to the service manager at once, with a status text (Q1).
    [[nodiscard]] Status report_waiting() noexcept;
    // Says what the store mode waits for, to the service manager and, when
    // it changed, to the log at `level`.
    // What the attach just made did with retained values (TD 12), once
    // per attach: the record `driver-retained` (D-266). Not real-time.
    void log_retained() noexcept;
    // Tests only: the settings' clock check interval, if any, given to the
    // context just attached (D-331).
    void apply_clock_check_interval() noexcept;
    void waiting_for(std::string_view text, LogLevel level,
                     std::string_view message_id) noexcept;
    // The service manager's status text, once it changed; nothing logged.
    // True if it changed. While a load keeps failing, what is sent starts
    // with "load failing since <UTC>; " (D-320); the change is judged on
    // `text` alone.
    bool status_text(std::string_view text) noexcept;
    // Sends the status text again, as the failing episode began or ended.
    void notify_status() noexcept;
    // D-320 (#432): a load or reload failed for a reason that passes, or
    // idles for a store open that may pass; counted in the failing
    // episode, which begins at the first.
    void load_failed(std::string_view reason,
                     std::string_view config_id) noexcept;
    // D-320: a load reached an outcome (`applied`, `refused`, `cleared`):
    // the episode ends, its end logged if its WARNING was.
    void load_settled(std::string_view outcome) noexcept;
    // The episode's WARNING when it is due at `now`.
    void warn_if_failing(std::int64_t now) noexcept;
    // D-327 (#502): asks the tag library whether scada-tagd is down, at
    // most once in TAGD_LOOK_PERIOD_NS, on the main thread only (never on
    // a worker's or the scan's path). While it is, `driver-tagd-down` is
    // logged at once and then every period; when it is back,
    // `driver-tagd-back`, if a WARNING was logged. Sets `tagd_looked_`.
    void watch_tagd(std::int64_t now) noexcept;
    // `systemctl status` says "running" again once no reload is under way
    // and none is to be retried (the systems review of PR 429; D-320).
    void show_running_when_settled() noexcept;
    // The refusal of a store present but unusable at the start (D-320,
    // #442). Allocates.
    [[nodiscard]] detail::LoadResult unusable_result() const;
    // B1, then the attach, then the main thread's owner and the writers'
    // 9.1 (B3). FAULT sets `failure`.
    detail::AttachVerdict connect(Status& failure) noexcept;
    // connect's idle on a store that cannot be opened and is not refused
    // (D-320): its WARNING once, and the failing episode for a failure
    // that may pass. Allocates.
    void idle_on_store(StatusCode code);
    // Starts a load of the generation's file on the loader thread.
    [[nodiscard]] Status begin_load() noexcept;
    // The refusal of a damaged `active` found before the attach (B1), and
    // its records logged. The first allocates.
    [[nodiscard]] detail::LoadResult damaged_result() const;
    void log_damaged() noexcept;
    // B2: the generation attached to is still current and running, and the
    // load is of its `config_hash` (CURRENT); or so, but scada-tagd is down
    // (TAGD_DOWN: held, D-327); or not (NOT_CURRENT).
    enum class Currency : std::uint8_t { CURRENT = 1, TAGD_DOWN, NOT_CURRENT };
    [[nodiscard]] Currency still_current(
        const detail::LoadResult& result) noexcept;
    // A load that ended without a configuration: `config_state` 2 with its
    // `config_id`, the refused records (Q3); for one that passes
    // (UNREADABLE), state 0 and `driver-load-retrying` instead (D-292).
    void refuse(const detail::LoadResult& result) noexcept;
    // A checked load: the channels to their writers, the workers, the
    // command thread, `config_id` and `config_state` 1, then the driver's
    // READY (the start log and `driver-running`).
    [[nodiscard]] Status start_loaded(detail::LoadResult result) noexcept;
    // A load's result for a configuration compiled before (kept for a
    // fallback or reused at a generation change), with its file's size,
    // which the memory bound needs: a parameter, so it cannot be left out
    // (the committee on PR 277).
    static detail::LoadResult loaded_result(
        std::unique_ptr<CompiledConfig> config, LoadContext context,
        std::uint64_t file_bytes);
    // The end of a generation change, if one is under way, once the new
    // one runs: the removed outputs' records and `driver-generation-changed`
    // (D-213).
    void changed() noexcept;
    // Once per change: the outputs of the configuration left that `now`
    // lacks, with their `on_shutdown` (8.13.1). A refused new generation
    // runs none, so every output counts (the committee on PR 265).
    void log_removed(const CompiledConfig& now) noexcept;
    // Once per process, at its first start of a configuration: the outputs
    // the one last served left without a writer (13.5, D-355).
    void log_last_served(const detail::LastServed& last) noexcept;
    // The same for a start with no file of this process, on the loader
    // thread; `connect_step` takes the result. The record stays, so each
    // start reports them until a configuration is served.
    void compare_with_none() noexcept;
    // The `active` version's number, or nothing.
    [[nodiscard]] std::optional<confstore::VersionNumber> active_number()
        const noexcept;
    // What made the driver look at `active` while running (D-222): the
    // watch, the 5 s poll, or the look after a reload that deferred a move.
    // RETRY: the back-off of a reload whose load failed for a reason that
    // passes ran out (D-292).
    enum class Trigger : std::uint8_t { WATCH, POLL, AFTER_RELOAD, RETRY };
    [[nodiscard]] static std::string_view trigger_name(
        Trigger trigger) noexcept;
    // At a look while running: `config_state` 3 for an `active` of
    // another hash, 1 for one of the `config_id` running (DI 10), a reload
    // for one of the same hash and another `config_id` (DI 12).
    void poll_running(Trigger trigger) noexcept;
    // At such a look, a reload's retry (D-292): false while it waits out
    // its back-off for this `active`; true otherwise, with `trigger` RETRY
    // when it is due, and the retry dropped when `active` moved.
    [[nodiscard]] bool take_reload_retry(confstore::VersionNumber active,
                                         Trigger& trigger) noexcept;
    // The watch of `active` (D-222), set up once for a driver run from the
    // store; without it the 5 s poll alone serves, logged once.
    void open_watch() noexcept;
    // The watch ended (`ActiveWatch::take` could not set it up again):
    // logged once; `open_watch` at the next 5 s look tries again.
    void watch_lost() noexcept;
    // In the run loop: true when a reload through the detach is due (the
    // loop ends for the drain, the stop and the detach, and the attach
    // starts from the reload's configuration); otherwise the look the
    // watch asked for, at once rather than at the next poll (D-222).
    [[nodiscard]] bool fallback_or_look() noexcept;
    // How the run loop ends between two beats: with a run's end, or with
    // nothing for the detach (a generation change or a reload through it).
    struct LoopEnd {
        std::optional<RunEnd> end;
    };
    // At each wake of the run loop: the reload's step, then the reload
    // through the detach or the watch's look; the loop's end, if any.
    [[nodiscard]] std::optional<LoopEnd> between_beats(
        std::int64_t now) noexcept;

    // --- The live reload (DI 12; D-218) ------------------------------------
    // A new active of the running `config_hash` under another `config_id`:
    // loaded aside, planned, built aside, handed to the command thread and
    // the workers, acknowledged, then the old side freed.
    struct LiveReload {
        // The LOCAL steps (d2d-2; D-404), between HOLDING and HANDING for
        // local channels: the ends, the pause and the lines kept, the
        // record, the rebuild in place.
        enum class Step : std::uint8_t {
            LOADING,
            HOLDING,
            LOCAL_ENDING,
            LOCAL_JOINING,
            LOCAL_REBUILDING,
            HANDING,
            RELEASING
        };
        Step step = Step::LOADING;
        std::uint64_t epoch = 0;
        std::int64_t started_ns = 0;
        // When the load aside ended, and when both sides were built and
        // offered (D-223: the build aside is timed).
        std::int64_t loaded_ns = 0;
        std::int64_t built_ns = 0;
        std::int64_t deadline_ns = 0;  // the bound of the current wait
        confstore::VersionNumber active = 0;
        std::string config_id;
        std::unique_ptr<CompiledConfig> config;
        LoadContext context;
        // The new expanded file's size: the running size once it applies,
        // for the memory bound of the next reload (D-223).
        std::uint64_t file_bytes = 0;
        ReloadPlan plan;
        // Per new channel: its worker, and the hand-over before it is
        // offered.
        std::vector<ChannelThread*> workers;
        std::vector<std::unique_ptr<detail::EngineHandover>> handovers;
        std::vector<detail::OrderLink*> links;
        std::unique_ptr<detail::CommandReload> command;
        std::vector<detail::CappedPendingWrites> capped;
        // A newer active seen during the hand-over, logged once; every
        // worker's acknowledgement, logged once.
        bool deferred = false;
        bool handed = false;
        // Local channels (D-404): what ends at step 1, the lines handed
        // over, and what the rebuilt engine takes over.
        detail::ChannelEnd local_end;
        std::unique_ptr<detail::KeptLines> kept;
        std::vector<detail::EngineCarry> carry;
        bool paused_logged = false;
        bool rebuilt_logged = false;
        // The record failed after the ends (C++'s condition 6): the scan is
        // rebuilt on the running configuration, and the channels of the
        // outputs that ended (`reopens`) open again as reopens.
        bool rolling_back = false;
        std::vector<std::size_t> reopens;
    };
    void begin_reload(confstore::VersionNumber active,
                      const std::string& config_id, Trigger trigger) noexcept;
    // The main loop's next wake: the heartbeat's, or sooner while a reload
    // hands over.
    [[nodiscard]] std::int64_t next_wake(std::int64_t next_beat) const noexcept;
    // One step of the reload at `now`; a run's end when a thread did not
    // acknowledge within its bound (a stall: the restart takes the new
    // configuration, the lead's C).
    [[nodiscard]] std::optional<RunEnd> reload_step(std::int64_t now) noexcept;
    // The HANDING step: the workers' acknowledgements, then the release.
    [[nodiscard]] std::optional<RunEnd> reload_handing(
        std::int64_t now) noexcept;
    // driver-reload-applied with its counts, and the capped channels.
    void log_applied(std::int64_t now) noexcept;

    // --- The reload through the detach and reattach (D-222) ---------------
    // Why the plan cannot be carried live, or nothing: a channel enabled or
    // disabled changes its worker's loop (the owner's (b)).
    [[nodiscard]] std::optional<std::string_view> fallback_reason(
        const ReloadPlan& plan) noexcept;
    // The reload loaded, checked and planned goes through slice 9's path:
    // its configuration is kept, and the run loop ends for the drain, the
    // stop and the detach; the attach starts from it (`take_fallback`).
    void begin_fallback(std::string_view reason) noexcept;
    // At the attach: the kept configuration, if the generation and the
    // active version are still the ones it was loaded for; otherwise it is
    // dropped and the usual load runs.
    [[nodiscard]] std::optional<detail::LoadResult> take_fallback() noexcept;
    // Frees the kept configuration, if any, logging why.
    void drop_fallback(std::string_view reason) noexcept;
    // After the start from it: driver-reload-applied with FALLBACK=1.
    void fallback_applied() noexcept;
    // A reload of the version `active` (its `meta.json` in `version`): live,
    // or through the detach when the two expanded files together reach the
    // memory bound (the owner's (a); D-223).
    void begin_reload_of(const confstore::Store& store,
                         const confstore::Version& version, Trigger trigger);
    // The memory bound reached: no load aside; the detach and reattach,
    // and the attach loads the new version from the store.
    void begin_memory_fallback(confstore::VersionNumber active,
                               const std::string& config_id, Trigger trigger,
                               std::uint64_t bytes) noexcept;
    // Opens the running version's expanded file and holds it until the
    // reload through the detach has ended (D-223); if it cannot be, why
    // and whether that passes (D-292).
    [[nodiscard]] detail::HoldVerdict hold_running() noexcept;
    // Whether a failure of the new configuration after the detach goes
    // back to the held running one.
    [[nodiscard]] bool recovery_armed() const noexcept {
        return held_running_ != nullptr && !recovering_;
    }
    // The new configuration failed after the detach (`why`): its
    // `config_id` refused (state 2, FALLBACK=1), and the held running
    // configuration loaded again; attached.
    // `passes`: the failure passes (D-292, ruling 11B): state 0 and a
    // NOTICE in place of the refusal; never retried until `active` moves.
    void start_recovery(std::string_view why, bool passes) noexcept;
    // The load of the held running configuration on the loader thread.
    [[nodiscard]] Status begin_held_load() noexcept;
    // After a start: the recovery's record, and the held file let go.
    void reload_settled() noexcept;
    void reload_loaded(detail::LoadResult result) noexcept;
    // The HAL's admission of a loaded version (DI 0.75), `running` being
    // the configuration served or null; OK when there is no HAL or nothing
    // was loaded.
    [[nodiscard]] Status admit_loaded(
        const CompiledConfig* running,
        const detail::LoadResult& result) const noexcept;
    void refuse_reload(std::string_view reason) noexcept;
    // A reload of `active` (`config_id`) that failed for a reason that
    // passes (D-292): not a refusal. The running configuration stays,
    // `config_state` 0 with the new `config_id`, one `driver-load-retrying`
    // per reason, and the load is tried again after the back-off unless
    // `active` moves.
    void pass_reload(confstore::VersionNumber active,
                     const std::string& config_id,
                     std::string_view reason) noexcept;
    // The reload in progress failed with `status`: passed if it passes,
    // otherwise refused.
    void pass_or_refuse_reload(const Status& status) noexcept;
    [[nodiscard]] Status build_reload() noexcept;
    // May throw std::bad_alloc (caught by `build_reload`).
    [[nodiscard]] Status build_handover(std::size_t channel);
    void add_reload_target(const CompiledDevice& owner,
                           detail::TargetRef target);
    [[nodiscard]] Status build_command_reload() noexcept;
    void offer_workers(std::int64_t now) noexcept;
    // The reload of local channels in place (d2d-2; D-404, C++'s six
    // conditions). At the load: what ends (step 0), what each channel takes
    // over, and the lines planned to stay. Then, once the command thread
    // holds: the ends; the pause; the record, the lines kept and the rest
    // closed; the rebuild on the new configuration; the hand-over of the
    // lines kept, before the rebuilt scan opens. Each sub-step polled, with
    // its bound: past it, `reload_stalled`.
    [[nodiscard]] Status prepare_local_reload() noexcept;
    void begin_local_reload(std::int64_t now) noexcept;
    [[nodiscard]] std::optional<RunEnd> reload_local(std::int64_t now) noexcept;
    // reload_local's parts: whether a test holds it at `place`; a sub-step's
    // INFO record, once; the ends (true once paused, or held); the rebuild
    // (true once it ran, with `ended` set, or failed).
    [[nodiscard]] bool held_at(DriverSettings::LocalHold place) const noexcept;
    void log_local_step(bool& logged, std::string_view message,
                        std::string_view message_id) noexcept;
    [[nodiscard]] bool local_ending(std::int64_t now,
                                    const ChannelThread* scan) noexcept;
    [[nodiscard]] bool local_rebuilding(std::int64_t now, ChannelThread* scan,
                                        std::optional<RunEnd>& ended) noexcept;
    [[nodiscard]] std::optional<RunEnd> local_paused(std::int64_t now) noexcept;
    // In a rebuild, between its prepared opener and its start: the lines
    // kept handed over to `target`'s channels, and the channels `reopened`
    // (a rollback's) opened as reopens.
    void hand_kept_over(const CompiledConfig& target,
                        std::span<const std::size_t> reopened) noexcept;
    [[nodiscard]] std::optional<RunEnd> local_rebuilt(
        std::int64_t now) noexcept;
    // Whether a reload of local channels is past its ends and before its
    // rebuilt scan took the lines over: the scan opens nothing and its
    // watch does not count (C++'s condition 5).
    [[nodiscard]] bool local_reloading() const noexcept;
    // At a stop (`finish`), before its end: a local reload still ending its
    // outputs that go is abandoned, the old engine running on, and the
    // stop's end writes every output's `on_shutdown`, those already ended
    // included, under the old record. One past its pause is driven to its
    // rebuilt engine, by its own bounds, and adopted without the command
    // thread: the record already names it, and the stop's end runs on it.
    // The thread that did not get there in time, or null.
    [[nodiscard]] ChannelThread* settle_local_reload(
        std::int64_t until) noexcept;
    // C++'s condition 6: the record of the new version failed once its
    // outputs that go had ended. The command thread's side is withdrawn,
    // and the scan is rebuilt on the running configuration: each channel
    // with no output ended is handed back as it was, each with one is
    // closed and opens again as a reopen (SCADA: safe, else as found,
    // UNCERTAIN, journalled), logged at ERROR; then the reload passes.
    [[nodiscard]] std::optional<RunEnd> roll_back_local(
        std::int64_t now) noexcept;
    // The rebuild of a local reload, on `target`, once the lines that stay
    // are in `reload_->kept`: the rest closed, the lines handed over to
    // `target`, the scan rebuilt with `carry`.
    [[nodiscard]] std::optional<RunEnd> rebuild_local(
        std::int64_t now, CompiledConfig& target,
        std::span<detail::OrderLink* const> links, std::uint64_t epoch,
        std::vector<detail::EngineCarry> carry) noexcept;
    void finish_reload(std::int64_t now) noexcept;
    // A reload of local I/O whose expanded file has the running file's
    // identity (`conf::expanded_identity`: the same text but for the outer
    // `config_id` and `process_settings.scan_period`; D-324). False for a
    // protocol driver, and for a file without one.
    [[nodiscard]] bool identical_local_reload() const noexcept;
    // The live path of such a reload (D-324): the running configuration
    // stays `config_`, which the scan's engine points into, and only the
    // new version is adopted (`config_id`, its context and size, and
    // `config_state` 1). The copy just loaded is dropped. No thread is told:
    // none runs anything new, so the configuration epoch stays.
    // A new `scan_period` is asked of the running scan (`retime_scan`).
    void adopt_identical(std::int64_t now) noexcept;
    // The period local I/O scans `config` at: the settings' (tests only),
    // else the file's (13.1, D-317).
    [[nodiscard]] std::int64_t scan_period_of(
        const CompiledConfig& config) const noexcept;
    // Asks the running scan for `new_period_ns` from its next cycle boundary
    // on (D-323), and logs `io-scan-retimed` (13.1).
    void retime_scan(std::int64_t old_period_ns,
                     std::int64_t new_period_ns) noexcept;
    // The end every applied reload shares, both the hand-over's and the
    // identical file's (D-324): the new version adopted (`config_id`, its
    // context and size, `config_state` 1, one notify), `driver-reload-
    // applied`, the failing episode settled and the status "running"
    // (D-320), and an active that moved meanwhile looked at.
    void adopt_applied(std::int64_t now) noexcept;
    [[nodiscard]] RunEnd reload_stalled(ChannelThread* worker,
                                        std::string_view what) noexcept;
    // The reload is dropped at a generation change: whatever it holds is
    // freed with the rest by `release`.
    void drop_reload() noexcept;
    // Withdraws the command side of a reload offered and not released.
    void withdraw_command_reload() noexcept;
    // Stops the writers and detaches, so that a new attach can follow.
    // False if a writer did not stop within the stop budget.
    [[nodiscard]] bool release() noexcept;
    // The store phase `phase`, one that waits (IDLE, REFUSED, RETRYING, or
    // CONNECTING after an attach that must wait): no start follows soon,
    // so the connections kept are closed (D-226).
    void wait_in(StorePhase phase) noexcept;
    // Takes each stopped worker's kept connection (D-226), by its
    // channel's name and reconnect row. Before the workers go.
    void collect_kept() noexcept;
    // Closes every kept connection, in order (a FIN, 7.3).
    void close_kept() noexcept;
    // At a start, before any connection opens: closes each kept connection
    // the new configuration does not keep (D-226), so that a device that
    // takes one connection has it free, and a serial line its lock.
    void close_unkept() noexcept;
    // The kept connection of `channel`, enabled, with its counts in
    // `counts`; null when none is kept for it.
    std::unique_ptr<Transport> kept_for(
        const CompiledChannel& channel,
        std::optional<KeptState>& counts) noexcept;
    // The transport of enabled `channel`: its kept connection (`counts`
    // set), or else a new one from the factory; null when none can be had.
    std::unique_ptr<Transport> transport_for(
        const CompiledChannel& channel,
        std::optional<KeptState>& counts) noexcept;
    // A start record, at its level, with its fields (load.h).
    void log_record(const StartRecord& record) noexcept;
    [[nodiscard]] Status take_signals() noexcept;
    [[nodiscard]] Status take_notify() noexcept;
    [[nodiscard]] Status attach() noexcept;
    // The owner of the channel's tags, from its first tag (none without a
    // tag), checked to be this process's.
    [[nodiscard]] Status owner_of(const CompiledChannel& channel,
                                  std::optional<std::uint16_t>& owner) noexcept;
    // The writer threads of the process's owners, started right after the
    // attach (B3).
    [[nodiscard]] Status make_writers() noexcept;
    // Waits until every writer has written 9.1, with the heartbeat going.
    [[nodiscard]] Status await_written() noexcept;
    // Gives each channel of the loaded configuration to its owner's writer.
    [[nodiscard]] Status assign_channels() noexcept;
    // `assign_channels` for local I/O (107-c1b1): every channel to the scan
    // thread, the writer of its owner, after reporting each output that a
    // channel not run leaves without a writer (D-305).
    [[nodiscard]] Status assign_local() noexcept;
    // `assign_channels` for protocol channels: each to its owner's writer.
    [[nodiscard]] Status assign_protocol() noexcept;
    // Logs, at ERROR, each channel not run that has an output, naming its
    // first: that output has no writer and no stop step (D-305). The start
    // goes on; every other channel runs.
    void report_unserved_outputs() noexcept;
    // The one owner every local channel writes, if any channel writes one;
    // fails the start for the main thread's owner or a second owner.
    [[nodiscard]] Status scan_owner_of(
        std::optional<std::uint16_t>& scan_owner) noexcept;
    // The scan thread's log queue, made once and handed over on reuse;
    // null without a logger. Allocates.
    [[nodiscard]] Status scan_log_queue(
        std::shared_ptr<LogQueue>& queue) noexcept;
    // Records that `channel` writes `owner`; two channels on one owner
    // would be two writers (review M3). Allocates.
    [[nodiscard]] Status claim(
        std::map<std::uint16_t, const CompiledChannel*>& claimed,
        std::optional<std::uint16_t> owner, const CompiledChannel& channel);
    // The transport the factory makes for `channel`; null if it makes none
    // or throws.
    [[nodiscard]] std::unique_ptr<Transport> transport_of(
        const CompiledChannel& channel) noexcept;
    // At the stop: a load still running leaves the run not joined.
    void abandon_load() noexcept;
    // The writer of `owner`; for none, a new thread of a channel without a
    // tag. Null if there is none, or it cannot start. Allocates.
    [[nodiscard]] ChannelThread* writer_of(std::optional<std::uint16_t> owner);
    // `thread` as a protocol driver's thread, for the calls only it has
    // (channel_thread.h). Every path that reaches here serves a protocol
    // driver; a runner whose threads have none never takes them, so a null
    // is a broken invariant and the process ends (coding standard 7).
    [[nodiscard]] ProtocolThread& protocol_of(
        ChannelThread& thread) const noexcept;
    // "channel c", or the owner of a writer not given a channel, for a log.
    [[nodiscard]] std::string name_of(const ChannelThread& worker) const;
    // Every owner of this process is the owner of one channel.
    [[nodiscard]] Status every_owner_claimed(
        const std::map<std::uint16_t, const CompiledChannel*>&
            claimed) noexcept;
    [[nodiscard]] Status resolve(const CompiledChannel& channel,
                                 std::optional<std::uint16_t> owner,
                                 PointHandles& out) noexcept;
    // The bit tags of one point, counted towards the heartbeat as `count`.
    [[nodiscard]] Status resolve_bits(const CompiledChannel& channel,
                                      std::optional<std::uint16_t> owner,
                                      const CompiledDevice& device,
                                      const CompiledPoint& point,
                                      std::size_t& count,
                                      PointHandles& out) noexcept;
    // One tag of the channel: it exists, has `type` and the channel's owner.
    [[nodiscard]] Status resolve_owned(const CompiledChannel& channel,
                                       std::optional<std::uint16_t> owner,
                                       const std::string& name,
                                       tag::TagType type,
                                       std::uint32_t& handle) noexcept;
    // The system tags of the channel and its devices (11.1, D-146), with
    // the same checks as the point tags.
    [[nodiscard]] Status resolve_system(const CompiledChannel& channel,
                                        std::optional<std::uint16_t> owner,
                                        SystemTagHandles& out) noexcept;
    // One system tag of `owner`, of `type`; `whose` names the writer for
    // a message ("channel c", "the main thread").
    [[nodiscard]] Status resolve_one(const std::string& whose,
                                     std::optional<std::uint16_t> owner,
                                     const std::string& name, std::uint8_t type,
                                     std::uint32_t& handle) noexcept;
    // The owner named like the process, the main thread's (CS 12.5): its
    // 9.1 walk, its `sys.proc` tags resolved and written (D-146).
    [[nodiscard]] Status take_process_owner() noexcept;
    [[nodiscard]] Status begin_workers() noexcept;
    // `begin_workers` for local I/O: the handles of every channel to the
    // scan thread.
    [[nodiscard]] Status begin_local() noexcept;
    // For the scan thread: each output's `<output>.failsafe`, which it
    // writes, and what control lost is read from (8.13.2; D-353). May throw
    // std::bad_alloc.
    // The handles of every channel of `config` for the scan (its owner's
    // tags), each with its order link from `links` (by channel; none past
    // its end) and orders of `epoch`. May throw std::bad_alloc.
    [[nodiscard]] Status scan_begins(const CompiledConfig& config,
                                     std::optional<std::uint16_t> owner,
                                     std::span<detail::OrderLink* const> links,
                                     std::uint64_t epoch,
                                     std::vector<detail::ScanBegin>& out);
    // `control_attach_grace` of `config` as the scan's fail-safe table takes
    // it, counted from the making of the scan's first engine.
    [[nodiscard]] std::int64_t scan_grace_ns(
        const CompiledConfig& config) const noexcept;
    [[nodiscard]] Status resolve_outputs(const CompiledChannel& channel,
                                         std::optional<std::uint16_t> owner,
                                         detail::ScanBegin& out);
    // The process that owns the tag `name`, resolved for scada_proc_status;
    // nothing, logged, when the tag or its process is not found.
    [[nodiscard]] std::optional<std::uint16_t> controller_of(
        const std::string& name) noexcept;
    // Records the running configuration for the stop step (13.4, D-354), if
    // it is not recorded yet and the settings name a directory. True when no
    // line needs to wait for it: a failure is logged and tried again at the
    // next call.
    [[nodiscard]] bool running_recorded(std::int64_t now) noexcept;
    // Replaces the record with version `config_id` of the running
    // `config_hash`, at once. False when it could not, logged.
    [[nodiscard]] bool record_running(const std::string& config_id,
                                      std::int64_t now) noexcept;
    // Local I/O, after the scan thread is joined (D-305 step 5): the
    // channels are closed, and the opener freed with them.
    // False when a helper of a local channel was given up on (D-359).
    [[nodiscard]] bool close_local() noexcept;
    // Whether the configuration run has a local output that is served.
    [[nodiscard]] bool serves_local_outputs() const noexcept;
    // Waits, with the heartbeat and the stall check going on, until the end
    // begun on the scan (ScanRunner::begin_stop, begin_end) is done or
    // `until` has passed; the scan thread if it stalled meanwhile.
    [[nodiscard]] ChannelThread* await_local_end(std::int64_t until) noexcept;
    // Which outputs end when the running configuration is left while the
    // process goes on: every one, and those the reload's new configuration no
    // longer serves are gone.
    [[nodiscard]] detail::ChannelEnd local_end() const noexcept;
    // At a generation change (13.5): reads the new version's file on the
    // loader thread and says which outputs end. The read is begun by
    // `begin_new_read` and waited for by `new_version_end`, with the
    // heartbeat going on, until GENERATION_READ_BOUND_NS after `retiring_ns`;
    // past it, or for a file that cannot be used, every output ends.
    struct NewRead {
        bool begun = false;    // the loader has it
        bool same = false;     // the configuration run: nothing ends
        bool none = false;     // no file of this process: every output is gone
        std::string_view why;  // not begun: the reason
    };
    [[nodiscard]] NewRead begin_new_read() noexcept;
    [[nodiscard]] detail::ChannelEnd new_version_end(
        const NewRead& read, std::int64_t retiring_ns) noexcept;
    // Every output ends since the new version's file is not known: logged.
    [[nodiscard]] detail::ChannelEnd unread_end(
        std::string_view reason, std::string_view detail) noexcept;
    // Makes room for the lines of the outputs that stay, before any output
    // ends. False without memory: then every output ends.
    [[nodiscard]] bool plan_kept() noexcept;
    // Moves those lines from the scan, whose thread is joined, to
    // `kept_lines_`.
    void keep_lines() noexcept;
    // Once per heartbeat period while running: the local channels' opens and
    // retries, outside the cycle (13.5); their back-off is at least that
    // period.
    void poll_local(std::int64_t now) noexcept;
    // The summaries due of the outputs whose ends failed (11.3).
    void log_end_failures() noexcept;
    // With sources: one link per channel and the command thread, made
    // before the workers start, and each worker given its link (D-151).
    [[nodiscard]] Status make_links() noexcept;
    // With sources: the queues opened, every point and output resolved
    // for the checks, and the command thread started, once the workers
    // run (D-151).
    [[nodiscard]] Status start_commands() noexcept;
    // Resolves `name`, a tag another process may own, for a read; none
    // (SCADA_INVALID_HANDLE) when it is not found, which fails closed.
    [[nodiscard]] std::uint32_t read_handle(const std::string& name) noexcept;
    // The handle of `target`'s point tag for the command thread, and the
    // tags of its output, if any. Allocates.
    void add_target(detail::TargetRef target);
    // The process's counts in `sys.proc` (11.1), if they changed.
    void publish_counts() noexcept;
    [[nodiscard]] Status await_running() noexcept;
    // One heartbeat of a wait at the start: UNAVAILABLE if refused, and
    // with `start_retired_` set if the generation retired.
    [[nodiscard]] Status start_beat() noexcept;
    // One heartbeat and watchdog notification.
    Beat beat() noexcept;
    void feed_watchdog() noexcept;
    // The worker that has stalled, if any (2.6).
    [[nodiscard]] ChannelThread* stalled(std::int64_t now) noexcept;
    // For tests only: the re-times of DriverSettings::scan_retimes whose
    // progress the scan thread has reached, asked for in order (D-323).
    void apply_scan_retimes() noexcept;
    // Waits, with the heartbeat going, until the workers have stopped and
    // their outcomes are answered (null), or one stalls or passes `until`
    // (that one).
    [[nodiscard]] ChannelThread* await_stopped(std::int64_t until) noexcept;
    // A stall of `stalled`, or of the command thread when null.
    RunEnd after_stall(ChannelThread* stalled) noexcept;
    // The record of a stall: of the command thread for null, else of the
    // scan thread or of `stalled`'s channel.
    void log_stall(const ChannelThread* stalled) noexcept;
    // The bounded stop of every end but a stall (DI 10, review M1).
    RunEnd finish(RunEnd end) noexcept;
    // True when every worker has stopped and the command thread holds no
    // order and no result for a retry, or `until` has passed (D-181).
    bool stopped_and_answered(std::int64_t until) noexcept;
    // A worker that did not stop within the stop's budget (D-181).
    RunEnd overrun(ChannelThread& stuck, RunEnd end) noexcept;
    // Waits for a signal or the watch of `active` up to `until`; true when
    // a stop signal came. An event of the watch sets `watch_look_`.
    bool signalled(std::int64_t until) noexcept;
    void stop_all() noexcept;
    bool all_joined() noexcept;
    void log_refused(std::int64_t now) noexcept;
    // The settings' write of the system tags, or the library's.
    [[nodiscard]] detail::TagWriteFn system_write() const noexcept {
        return settings_.system_write != nullptr ? settings_.system_write
                                                 : &scada_tag_write;
    }
    // Logs the refused writes of the process's own tags if their count
    // changed since it was last logged (review M4).
    void log_process_refused() noexcept;
    // The regions of other processes this one could not map (TD 2.2;
    // D-271): logged when `refused_now` rose.
    void log_map_refusals() noexcept;
    // At the stop, once every worker returned: `config_state` LOADING
    // again (review M3), and the refused writes of the stop logged.
    void process_stopped() noexcept;

    const CompiledConfig* config_;
    const bool from_store_;
    // The configuration loaded from the store, which `config_` then names.
    std::unique_ptr<CompiledConfig> owned_;
    detail::LoaderThread loader_;
    // What the store mode said last to the service manager and the log, so
    // that a wait logs only its changes.
    std::string waiting_for_;
    // `active` when the running or refused load began, for the poll (Q2).
    std::optional<confstore::VersionNumber> active_at_load_;
    // The `config_id` and `config_hash` running, for `config_state` 3.
    std::string running_id_;
    std::string running_hash_;
    detail::ConfigState running_state_ = detail::ConfigState::LOADING;
    // The store mode's loop.
    StorePhase store_phase_ = StorePhase::CONNECTING;
    // A load still running, or its result not taken, of a generation the
    // driver detached from: its result is dropped when it comes (item 3 of
    // the review of PR 254).
    bool stale_load_ = false;
    // A thread's inherited policy was logged (note_policy).
    bool policy_noted_ = false;
    // The generation retired during the start: the heartbeat of the wait
    // for the 9.1 writes or for the workers said RETIRING. The store mode
    // detaches and attaches again; it never ends the run (Q1).
    bool start_retired_ = false;
    std::int64_t backoff_ = 0;
    std::int64_t next_try_ = 0;
    std::int64_t next_beat_ = 0;
    std::int64_t next_poll_ = 0;
    // The reason `active` is damaged, found before the attach (B1): once
    // attached, `config_state` 2 with that record (item 4 of the review of
    // PR 254).
    std::optional<std::string> damaged_;
    // The errno text of a store present but unusable, found before the
    // attach (D-320, #442): once attached, `config_state` 2 with CASE
    // `store_unusable`, and the store opened again at each poll.
    std::optional<std::string> unusable_;
    // The test-only block of `pin_small_block_at_attach` (D-240).
    static constexpr std::size_t PINNED_BYTES = 24;
    std::unique_ptr<std::array<std::byte, PINNED_BYTES>> pinned_;
    void pin_small_block() noexcept {
        if (!settings_.pin_small_block_at_attach) {
            return;
        }
        try {
            // The new block before the old one goes: a block stays alive.
            pinned_ = std::make_unique<std::array<std::byte, PINNED_BYTES>>();
        } catch (const std::bad_alloc&) {
            // A test hook: without memory there is nothing to pin.
            pinned_.reset();
        }
    }
    // The workers' log queues, by the name of the channel, kept across an
    // attach again: a Logger keeps every queue it made (log.h).
    std::map<std::string, std::shared_ptr<LogQueue>, std::less<>>
        worker_queues_;
    // The command thread's, kept the same way (D-213).
    std::shared_ptr<LogQueue> command_queue_;
    // A generation change under way (DI 9.2; D-213), from the first
    // RETIRING until a new generation runs.
    std::optional<GenerationChangeState> change_;
    // When `config_state` 1 was last written: the end of a change's
    // DURATION_MS.
    std::int64_t applied_ns_ = 0;
    // When the process attached to the generation, by `clock_`.
    std::int64_t attached_ns_ = 0;
    // What of `control_attach_grace` the load had used when the scan's first
    // engine was given it; a rebuild keeps that engine's attach (D-404).
    std::int64_t grace_used_ns_ = 0;
    // The configuration left, until the new generation's `config_hash` is
    // known (`reuse_kept`), and the start log's context of the one running.
    // The connections the workers kept at the last stop of a generation
    // change (D-226), until the next start hands each to its channel's
    // worker or closes it, or the driver waits or ends.
    struct KeptConnection {
        std::string channel;
        RowDigest reset{};
        std::unique_ptr<Transport> transport;
        KeptState counts;
    };
    std::vector<KeptConnection> kept_connections_;
    std::unique_ptr<CompiledConfig> kept_;
    LoadContext kept_context_;
    std::uint64_t kept_bytes_ = 0;  // its expanded file's size
    LoadContext running_context_;
    // The last unreadable load's reason, logged once until it changes.
    std::string unreadable_;
    // A reload whose load failed for a reason that passes (D-292): the
    // version, tried again at `due_ns` unless `active` moves first.
    struct ReloadRetry {
        confstore::VersionNumber active = 0;
        std::int64_t due_ns = 0;
    };
    std::optional<ReloadRetry> reload_retry_;
    // The reload's back-off (the start's, `next_backoff_ns`) and the last
    // passing reason logged; both start again at a reload not a retry.
    std::int64_t reload_backoff_ = 0;
    std::string reload_passing_;
    // The counts of the command threads of earlier generations, so that
    // `answers_dropped` and `stale_outcomes` never go back (D-213).
    std::uint64_t answers_base_ = 0;
    std::uint64_t stale_base_ = 0;
    // One of the two: a protocol driver's frame protocol, or the HAL of
    // local I/O (107-c1b1). Both borrowed.
    const FrameProtocol* protocol_;
    // The protocol's names of its address spaces, read once here and
    // shared by every channel's log (D-322); none for local I/O.
    detail::SpaceNames space_names_;
    const Hal* hal_ = nullptr;
    // The fallbacks of a hand-over taken in this process (D-404; 11.3).
    std::uint64_t handover_failures_ = 0;
    // A stop settles a local reload (`settle_local_reload`): no test hold.
    bool settling_ = false;
    // The next of DriverSettings::scan_retimes to ask for (tests only).
    std::size_t next_retime_ = 0;
    TransportFactory transports_;
    Clock* clock_;
    DriverSettings settings_;
    Status settings_status_;
    Logger* logger_;
    bool ran_ = false;
    bool joined_ = true;
    // A look the watch of `active` asked for that the loop has not made
    // yet, and a reload through the detach due (D-222).
    bool watch_look_ = false;
    bool fallback_due_ = false;
    // A version activated during a reload through the detach, looked at
    // once it runs; and a watch of `active` lost or never set up, logged
    // once until it is set up again (D-222).
    bool look_after_fallback_ = false;
    bool watch_warned_ = false;
    // A reload through the detach that loads its version at the attach
    // (the memory bound), and the recovery onto the held file (D-223).
    bool fallback_memory_ = false;
    bool recovering_ = false;
    // A configuration has been served since the process started: a later
    // admission refused is a refused version, not a refused start.
    bool served_once_ = false;
    // A load that keeps failing for a reason that passes (D-320), and an
    // episode kept through the recovery of 11B, which applies the running
    // configuration, not the one failing.
    detail::FailingEpisode failing_{settings_.failing_warning_period_ns};
    // scada-tagd seen down (D-327): its WARNING at once, then every period,
    // and at most once a period across episodes.
    detail::FailingEpisode tagd_down_{settings_.failing_warning_period_ns, 0};
    std::int64_t next_tagd_look_ = 0;
    // A load of the start or after an attach, current but for scada-tagd
    // being down: held until it is back (D-327).
    std::optional<detail::LoadResult> held_load_;
    bool failing_until_moved_ = false;
    // A look at scada-tagd happened since a held load was judged last.
    bool tagd_looked_ = false;
    bool recover_after_attach_ = false;
    bool retry_after_attach_ = false;
    // The start that failed after the detach failed in a way that passes
    // (out of memory; D-292, 11B, and the review of PR 429): its recovery
    // publishes state 0, not a refusal.
    bool recovery_passes_ = false;
    // The largest stop budget of the channels (D-181), set by `start`.
    std::int64_t stop_budget_ns_ = STOP_BUDGET_NS;
    std::optional<service::Notifier> notifier_;
    std::optional<std::chrono::microseconds> watchdog_interval_;
    std::int64_t last_watchdog_ns_ = 0;
    bool feeding_ = true;
    bool ready_ = false;  // READY=1 was sent (or there is no service manager)
    bool heartbeat_logged_ = false;
    // `driver-digest-key-weak` was logged (D-214).
    bool weak_key_logged_ = false;
    // The configuration last served was compared with the first one started.
    bool last_served_compared_ = false;
    bool comparing_ = false;  // the loader has `compare_with_none`'s request
    // The process stop of local outputs joined it first (D-305): no outcome
    // is waited for any more.
    bool commands_joined_ = false;
    // The running configuration is in the runtime directory (D-354).
    bool recorded_ = false;
    Fd signals_;
    // The watch of the store's `active` (D-222), and a look it asked for
    // that the loop has not made yet.
    detail::ActiveWatch active_watch_;
    scada_ctx* ctx_ = nullptr;
    // Before the workers, so that they are freed after them.
    std::vector<std::unique_ptr<detail::OrderLink>> links_;  // per channel
    // Local I/O's runner (107-c1b1, D-305), null for a protocol driver. It
    // holds the channel opener, whose slots the scan thread reads, so it is
    // declared before the threads: freed after every one of them.
    std::unique_ptr<detail::ScanRunner> scan_;
    // What makes the threads of `writers_` (channel_thread.h; D-305).
    const detail::ChannelRunner* runner_ = &detail::worker_runner();
    // One per owner of the process but the main thread's, started at the
    // attach (B3), and one more per channel without a tag; they own the
    // threads.
    std::vector<std::unique_ptr<ChannelThread>> writers_;
    // The writers given a channel, in the order of the channels.
    std::vector<ChannelThread*> workers_;
    // After the workers: freed first, before them and the links.
    std::unique_ptr<detail::CommandThread> command_;
    // The outputs that end with the configuration left, borrowed by the scan
    // runner until its `release`; and the limit of their failures' records,
    // kept across the ends (11.3).
    detail::ChannelEnd local_end_;
    detail::EndFailureLimit end_failures_;
    // The lines of the outputs that stay, between the scan thread's join at
    // a generation change and the open under the new configuration (13.5).
    std::unique_ptr<detail::KeptLines> planned_lines_;  // before the join
    std::unique_ptr<detail::KeptLines> kept_lines_;
    std::optional<std::uint16_t> process_owner_;  // the main thread's
    // The generation the orders are of, set by `make_links` (DI 9.2 step 7).
    std::uint32_t order_generation_ = 0;
    std::optional<detail::ProcessTags> process_tags_;
    // After the workers and the command thread, so that it is freed first
    // (its hand-overs borrow them); `release` frees it after them when a
    // thread may hold its new configuration.
    // A reload in progress; null for none. Held by pointer: clang judges a
    // nested class with member initializers not default-constructible
    // until the enclosing class is complete, which std::optional asks.
    std::unique_ptr<LiveReload> reload_;
    std::uint64_t config_epoch_ = 1;
    // When the next `io-running-not-recorded` may be logged (D-354).
    std::int64_t record_log_ns_ = 0;
    // A reload going through the detach and reattach (D-222): the
    // configuration loaded for it, kept until the attach; when the reload
    // began, until it is applied (0: none); and the run loop's cue to end.
    std::optional<detail::LoadResult> fallback_;
    std::int64_t fallback_started_ns_ = 0;
    std::string fallback_id_;
    // The running configuration's expanded file, held from before the
    // detach until the reload through it has ended (D-223); its size when
    // it was loaded; the recovery onto it, under way; and a start that
    // failed after the detach, recovered at the next attach.
    std::shared_ptr<const HeldFile> held_running_;
    std::uint64_t running_bytes_ = 0;
    std::string recovery_reason_;
    // The reason that recovery logs: a view of `recovery_reason_`, or of the
    // failure's literal when there was no memory to build it.
    std::string_view recovery_why_;
    // Per worker: the progress last seen and when it last moved.
    // After the settings, whose period it takes once they are valid.
    detail::StallWatch watch_{settings_status_.ok()
                                  ? settings_.heartbeat_period_ns
                                  : DEFAULT_HEARTBEAT_PERIOD_NS};
    std::vector<detail::Watched> watched_;  // the workers at a check
    std::uint64_t pauses_ = 0;              // pauses not yet logged
    std::int64_t next_pause_log_ns_ = 0;
    // Per worker: the refused writes last logged.
    std::vector<std::uint64_t> logged_refused_;
    // The main thread's log queue, shared with the Logger (D-148).
    std::shared_ptr<LogQueue> main_queue_;
    std::uint64_t logged_process_refused_ = 0;  // the main thread's tags
    std::int64_t next_refused_log_ns_ = 0;
    // scada_tag_map_status at the last publish_counts; the status at the
    // latest rise of `refused_now` not yet logged, and how many rises
    // since the last log; `refused_now` at the last sample (D-271).
    scada_map_status map_status_{};
    scada_map_status rose_status_{};
    std::uint64_t unlogged_rises_ = 0;
    std::uint64_t sampled_refused_now_ = 0;  // 64 bits: no padding
    std::string detail_;  // what failed, with names, for the log
};

Status Driver::Impl::take_signals() noexcept {
    // The stop signals are blocked on every thread (block_stop_signals, here
    // again in case `main` did not); this thread takes them synchronously
    // from a signalfd, so a stop never interrupts a worker's wait (DI 2.4).
    Status blocked = block_stop_signals();
    if (!blocked.ok()) {
        return blocked;
    }
    sigset_t stops{};
    if (!stop_signals(stops)) {
        return {StatusCode::INTERNAL, "cannot build the signal set"};
    }
    signals_ = Fd(::signalfd(-1, &stops, SFD_CLOEXEC | SFD_NONBLOCK));
    if (!signals_.valid()) {
        return {StatusCode::UNAVAILABLE, "no signalfd"};
    }
    return {};
}

Status Driver::Impl::take_notify() noexcept {
    // As scada-tagd: an environment that names a service manager wrongly
    // fails the start, so that READY and the watchdog are never silently
    // lost (review M10).
    Result<service::NotifySettings> notify = service::parse_notify_environment(
        service::read_notify_environment(), ::getpid());
    if (!notify.ok()) {
        return fail_start(
            notify.status(),
            "invalid environment: " + std::string(notify.status().message()));
    }
    watchdog_interval_ = notify.value().watchdog_interval;
    notifier_.emplace(notify.value());
    return {};
}

Status Driver::Impl::attach() noexcept {
    const scada_attach_opts options{
        .base_dir =
            settings_.base_dir.empty() ? nullptr : settings_.base_dir.c_str(),
        .retain_dir = settings_.retain_dir.empty()
                          ? nullptr
                          : settings_.retain_dir.c_str(),
        .tagd_uid = settings_.tagd_uid};
    const int code =
        scada_tag_attach_opts(settings_.process.c_str(), &options, &ctx_);
    if (code != SCADA_OK) {
        ctx_ = nullptr;
        return fail_start({StatusCode::UNAVAILABLE, "attach failed"},
                          "attach as " + settings_.process +
                              " failed with code " + std::to_string(code));
    }
    apply_clock_check_interval();
    log_retained();
    return {};
}

void Driver::Impl::apply_clock_check_interval() noexcept {
    if (settings_.clock_check_interval_ns > 0) {
        scada::tag::testing::set_clock_check_interval(
            ctx_, settings_.clock_check_interval_ns);
    }
}

Status Driver::Impl::owner_of(const CompiledChannel& channel,
                              std::optional<std::uint16_t>& owner) noexcept {
    owner.reset();
    // The first point tag, or, for a channel without one, its own state tag
    // (11.1, D-146): every channel has system tags.
    std::string name = detail::channel_tag_name(
        channel.name, detail::channel_signal(ChannelSignal::STATE).name);
    for (const CompiledDevice& device : channel.devices) {
        const auto tagged = std::find_if(
            device.points.begin(), device.points.end(),
            [](const CompiledPoint& point) { return point.rules.has_tag; });
        if (tagged != device.points.end()) {
            name = point_tag_name(device, *tagged);
            break;
        }
    }
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    scada_tag_info_t info{};
    if (scada_tag_resolve(ctx_, name.c_str(), &handle) != SCADA_OK ||
        scada_tag_info(ctx_, handle, &info) != SCADA_OK) {
        return fail_start({StatusCode::NOT_FOUND, "a channel's tag is missing"},
                          "the tag set has no tag " + name);
    }
    if (info.owned == 0) {
        return fail_start({StatusCode::FAILED_PRECONDITION,
                           "a channel's tag is not this process's"},
                          "tag " + name + " is owned by " +
                              text_of(info.owner) + ", not a thread of " +
                              settings_.process);
    }
    owner = info.owner_index;
    return {};
}

Status Driver::Impl::every_owner_claimed(
    const std::map<std::uint16_t, const CompiledChannel*>& claimed) noexcept {
    // An owner of this process that no channel writes would keep the
    // values of the previous life, GOOD, for as long as the driver runs:
    // the start fails, naming it (the lead's ruling, delta 3). The main
    // thread's own owner, for the `sys.proc` tags, is the exception (D-146).
    scada_status status{};
    if (scada_tag_status(ctx_, &status) != SCADA_OK &&
        status.owner_count == 0) {
        return fail_start({StatusCode::UNAVAILABLE, "no tag status"},
                          "the tag library gave no status");
    }
    for (std::uint16_t owner = 0; owner < status.owner_count; ++owner) {
        scada_owner_info_t info{};
        if (scada_owner_info(ctx_, owner, &info) != SCADA_OK) {
            return fail_start({StatusCode::UNAVAILABLE, "no owner information"},
                              "the tag library gave no information on owner " +
                                  std::to_string(owner));
        }
        if (info.owned != 0 && !claimed.contains(owner) &&
            owner != process_owner_) {
            return fail_start({StatusCode::FAILED_PRECONDITION,
                               "an owner of the process has no channel"},
                              "owner " + text_of(info.name) +
                                  " of this process is written by no channel");
        }
    }
    return {};
}

Status Driver::Impl::make_writers() noexcept {
    // One writer per owner of the process but the main thread's, right
    // after the attach and before any configuration is loaded: each writes
    // 9.1 for its owner at once, so that no tag keeps a GOOD value of the
    // previous life while the load runs or is refused (the review of 8a-3,
    // B3; D-142 as amended by 8a-3b).
    scada_status status{};
    if (scada_tag_status(ctx_, &status) != SCADA_OK &&
        status.owner_count == 0) {
        return fail_start({StatusCode::UNAVAILABLE, "no tag status"},
                          "the tag library gave no status");
    }
    try {
        for (std::uint16_t owner = 0; owner < status.owner_count; ++owner) {
            scada_owner_info_t info{};
            if (scada_owner_info(ctx_, owner, &info) != SCADA_OK) {
                return fail_start(
                    {StatusCode::UNAVAILABLE, "no owner information"},
                    "the tag library gave no information on owner " +
                        std::to_string(owner));
            }
            if (info.owned == 0 || owner == process_owner_) {
                continue;
            }
            writers_.push_back(
                runner_->make_writer(ctx_, owner, *clock_, system_write()));
            const Status started = writers_.back()->start();
            if (!started.ok()) {
                return fail_start(started, "the writer of owner " +
                                               text_of(info.name) + ": " +
                                               std::string(started.message()));
            }
            note_policy(writers_.back()->policy(), "channel");
        }
    } catch (const std::bad_alloc&) {
        return fail_start({StatusCode::RESOURCE_EXHAUSTED, "out of memory"},
                          "no memory for the writer threads");
    }
    return {};
}

Status Driver::Impl::await_written() noexcept {
    const std::int64_t limit = add(scada::monotonic_ns(), START_LIMIT_NS);
    for (;;) {
        // The heartbeat first, as in `await_running`: a generation that
        // retired during the writes is always seen here.
        const Status beaten = start_beat();
        if (!beaten.ok()) {
            return beaten;
        }
        bool waiting = false;
        for (const std::unique_ptr<ChannelThread>& writer : writers_) {
            const ChannelThread::Phase phase = writer->phase();
            if (phase == ChannelThread::Phase::FAILED) {
                return fail_start(writer->failure(),
                                  name_of(*writer) + ": " +
                                      std::string(writer->failure().message()));
            }
            waiting = waiting || phase == ChannelThread::Phase::STARTING;
        }
        if (!waiting) {
            return {};
        }
        if (scada::monotonic_ns() > limit) {
            return fail_start({StatusCode::TIMEOUT, "9.1 was not written"},
                              "the writers did not write 9.1 within 10 s");
        }
        pause_for(settings_.heartbeat_period_ns);
    }
}

ChannelThread* Driver::Impl::writer_of(std::optional<std::uint16_t> owner) {
    if (owner.has_value()) {
        const auto found = std::find_if(
            writers_.begin(), writers_.end(),
            [&](const auto& writer) { return writer->owner() == owner; });
        return found == writers_.end() ? nullptr : found->get();
    }
    // A channel without a tag writes nothing at 9.1: a thread of its own.
    writers_.push_back(
        runner_->make_writer(ctx_, std::nullopt, *clock_, system_write()));
    if (!writers_.back()->start().ok()) {
        return nullptr;
    }
    note_policy(writers_.back()->policy(), "channel");
    return writers_.back().get();
}

ProtocolThread& Driver::Impl::protocol_of(
    ChannelThread& thread) const noexcept {
    ProtocolThread* const found = runner_->protocol(thread);
    if (found == nullptr) {
        panic("a protocol-only call on a thread without a protocol");
    }
    return *found;
}

std::string Driver::Impl::name_of(const ChannelThread& worker) const {
    if (worker.assigned()) {
        return "channel " + worker.channel().name;
    }
    scada_owner_info_t info{};
    const std::optional<std::uint16_t> owner = worker.owner();
    if (owner.has_value() &&
        scada_owner_info(ctx_, *owner, &info) == SCADA_OK) {
        return "the writer of owner " + text_of(info.name);
    }
    return "a writer";
}

std::unique_ptr<Transport> Driver::Impl::transport_of(
    const CompiledChannel& channel) noexcept {
    // The factory is the caller's code: an exception from it ends here,
    // never crossing the library boundary.
    try {
        return transports_(channel, *clock_);
    } catch (...) {
        return nullptr;
    }
}

void Driver::Impl::abandon_load() noexcept {
    if (loader_.joined()) {
        return;
    }
    // A load still running is never waited for: the run is not joined, and
    // `main` ends the process at once (driver.h).
    log(LogLevel::NOTICE, "load abandoned at the stop",
        {{"MESSAGE_ID", "driver-load-abandoned"}});
    joined_ = false;
}

Status Driver::Impl::claim(
    std::map<std::uint16_t, const CompiledChannel*>& claimed,
    std::optional<std::uint16_t> owner, const CompiledChannel& channel) {
    if (!owner.has_value()) {
        return {};
    }
    const auto [at, fresh] = claimed.emplace(*owner, &channel);
    if (fresh) {
        return {};
    }
    scada_owner_info_t info{};
    (void)scada_owner_info(ctx_, *owner, &info);  // for the name
    return fail_start(
        {StatusCode::FAILED_PRECONDITION, "two channels share an owner"},
        "channels " + at->second->name + " and " + channel.name +
            " both write owner " + text_of(info.name));
}

Status Driver::Impl::assign_channels() noexcept {
    return scan_ ? assign_local() : assign_protocol();
}

Status Driver::Impl::assign_protocol() noexcept {
    // Each channel to the writer of its owner, disabled ones too: every tag
    // has one writing thread (TD 13.2), the one that wrote its 9.1. Two
    // channels on one owner would be two writers: refused before either is
    // given its channel (review M3).
    std::map<std::uint16_t, const CompiledChannel*> claimed;
    close_unkept();
    for (const CompiledChannel& channel : config_->channels) {
        // The operator's signal for a channel this build cannot run: one
        // record at each start; a load that changes it takes the detach
        // and reattach, so it starts again (DI 11.3, D-244).
        if (!channel.not_run.empty()) {
            log(LogLevel::WARNING, "channel not run",
                {{"MESSAGE_ID", "driver-channel-not-run"},
                 {"CHANNEL", channel.name},
                 {"REASON", channel.not_run}});
        }
        std::optional<std::uint16_t> owner;
        Status found = owner_of(channel, owner);
        if (!found.ok()) {
            return found;
        }
        if (owner.has_value() && owner == process_owner_) {
            return fail_start({StatusCode::FAILED_PRECONDITION,
                               "a channel writes the main thread's owner"},
                              "channel " + channel.name + " writes owner " +
                                  settings_.process +
                                  ", the main thread's (CS 12.5)");
        }
        found = claim(claimed, owner, channel);
        if (!found.ok()) {
            return found;
        }
        ChannelThread* worker = nullptr;
        try {
            worker = writer_of(owner);
        } catch (const std::bad_alloc&) {
            worker = nullptr;
        }
        if (worker == nullptr) {
            return fail_start({StatusCode::UNAVAILABLE, "no writer thread"},
                              "no writer thread for channel " + channel.name);
        }
        std::unique_ptr<Transport> transport;
        std::optional<KeptState> kept;
        if (channel.enabled) {
            transport = transport_for(channel, kept);
            if (transport == nullptr) {
                return fail_start(
                    {StatusCode::INVALID_ARGUMENT, "no transport"},
                    "no transport for channel " + channel.name);
            }
        }
        stop_budget_ns_ =
            std::max(stop_budget_ns_, stop_budget_ns(channel, *protocol_));
        ProtocolThread& thread = protocol_of(*worker);
        thread.assign(channel, *protocol_, space_names_, std::move(transport),
                      caps_of(channel, *protocol_),
                      stall_limit_ns(channel, *protocol_), kept);
        thread.set_config_epoch(config_epoch_);
        // The process's records per period shared out over its channels,
        // disabled ones too (DI 11.3, D-314). A live reload keeps the
        // channels one for one (reload.cpp refuses a channel added or removed),
        // so the share holds until
        // the next start.
        worker->set_record_budget(
            detail::channel_record_budget(config_->channels.size()));
        thread.set_ignore_offers(settings_.reload_ignore_offers);
        thread.set_offer_with_strings_pending(
            settings_.offer_with_strings_pending);
        thread.set_offer_gate(settings_.offer_gate);
        workers_.push_back(worker);
    }
    Status every = every_owner_claimed(claimed);
    if (!every.ok()) {
        return every;
    }
    // The watchdog's clock starts here for the workers and for its own
    // checks alike, so that a pause before the first check is credited as
    // any other (delta, Linux review).
    watch_.start(workers_.size(), scada::monotonic_ns());
    watched_.reserve(workers_.size());
    logged_refused_.assign(workers_.size(), 0);
    const Status queues = make_log_queues();
    if (!queues.ok()) {
        return fail_start(queues, "cannot make the log queues");
    }
    const Status linked = make_links();
    if (!linked.ok()) {
        return linked;
    }
    for (ChannelThread* worker : workers_) {
        const Status prepared = protocol_of(*worker).prepare();
        if (!prepared.ok()) {
            return fail_start(prepared, "channel " + worker->channel().name +
                                            ": " +
                                            std::string(prepared.message()));
        }
    }
    return {};
}

Status Driver::Impl::resolve(const CompiledChannel& channel,
                             std::optional<std::uint16_t> owner,
                             PointHandles& out) noexcept {
    // The panel handles (R-21) take their room once, before the point
    // handles grow: grown a device at a time between the reallocations of
    // `handles`, their small blocks pinned the heap, and a later compile
    // reused none of the room freed below them (+36 MiB at the worst tree's
    // fixed version, GenerationChangeMemory; D-233).
    std::size_t outputs = 0;
    std::size_t points = 0;
    std::size_t bit_rules = 0;
    for (const CompiledDevice& device : channel.devices) {
        outputs += device.outputs.size();
        points += device.points.size();
        for (const CompiledPoint& point : device.points) {
            bit_rules += point.rules.bits.size();
        }
    }
    out.panel_first.reserve(channel.devices.size());
    out.panels.reserve(outputs);
    // The point and bit handles reserved whole too (D-240): large
    // containers, mapped once rather than grown.
    out.first.reserve(channel.devices.size());
    out.handles.reserve(points);
    out.bit_first.reserve(points);
    out.bits.reserve(bit_rules);
    // Every device, disabled ones too: their tags are the channel's.
    std::size_t count = 0;
    for (const CompiledDevice& device : channel.devices) {
        out.first.push_back(out.handles.size());
        for (const CompiledPoint& point : device.points) {
            if (++count % HEARTBEAT_EVERY_TAGS == 0) {
                (void)beat();  // a retiring generation is seen by the loop
            }
            const Status bits =
                resolve_bits(channel, owner, device, point, count, out);
            if (!bits.ok()) {
                return bits;
            }
            std::uint32_t handle = SCADA_INVALID_HANDLE;
            if (point.rules.has_tag) {
                const Status found =
                    resolve_owned(channel, owner, point_tag_name(device, point),
                                  point.rules.tag_type, handle);
                if (!found.ok()) {
                    return found;
                }
            }
            out.handles.push_back(handle);
        }
        // Resolved as the command thread resolves them (add_target): a
        // panel tag the set lacks fails closed at the re-check (R-21).
        out.panel_first.push_back(out.panels.size());
        for (const CompiledOutput& output : device.outputs) {
            out.panels.push_back(output.local_blocks_auto
                                     ? read_handle(output.panel_input)
                                     : SCADA_INVALID_HANDLE);
        }
    }
    return {};
}

Status Driver::Impl::resolve_bits(const CompiledChannel& channel,
                                  std::optional<std::uint16_t> owner,
                                  const CompiledDevice& device,
                                  const CompiledPoint& point,
                                  std::size_t& count,
                                  PointHandles& out) noexcept {
    out.bit_first.push_back(out.bits.size());
    for (const BitRule& bit : point.rules.bits) {
        // A bit's tag is resolved like a point's: it counts too.
        if (++count % HEARTBEAT_EVERY_TAGS == 0) {
            (void)beat();
        }
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        if (!bit.name.empty()) {
            // CS 5.4: a bit's tag is `<device>.<name>`, a BOOL.
            const Status found =
                resolve_owned(channel, owner, device.name + "." + bit.name,
                              tag::TagType::BOOL, handle);
            if (!found.ok()) {
                return found;
            }
        }
        out.bits.push_back(handle);
    }
    return {};
}

Status Driver::Impl::resolve_owned(const CompiledChannel& channel,
                                   std::optional<std::uint16_t> owner,
                                   const std::string& name, tag::TagType type,
                                   std::uint32_t& handle) noexcept {
    scada_tag_info_t info{};
    if (scada_tag_resolve(ctx_, name.c_str(), &handle) != SCADA_OK ||
        scada_tag_info(ctx_, handle, &info) != SCADA_OK) {
        return fail_start({StatusCode::NOT_FOUND, "a point has no tag"},
                          "the tag set has no tag " + name);
    }
    if (info.type != static_cast<std::uint8_t>(type)) {
        return fail_start({StatusCode::FAILED_PRECONDITION,
                           "a point's tag is not of its type"},
                          "tag " + name + " is not of the point's type");
    }
    // Every tag of a channel has the channel's owner (review M3).
    if (!owner.has_value() || info.owner_index != *owner) {
        return fail_start({StatusCode::FAILED_PRECONDITION,
                           "a channel's tags have two owners"},
                          "tag " + name + " of channel " + channel.name +
                              " is owned by " + text_of(info.owner) +
                              ", not by the channel's owner");
    }
    return {};
}

Status Driver::Impl::resolve_one(const std::string& whose,
                                 std::optional<std::uint16_t> owner,
                                 const std::string& name, std::uint8_t type,
                                 std::uint32_t& handle) noexcept {
    scada_tag_info_t info{};
    if (scada_tag_resolve(ctx_, name.c_str(), &handle) != SCADA_OK ||
        scada_tag_info(ctx_, handle, &info) != SCADA_OK) {
        return fail_start({StatusCode::NOT_FOUND, "a system tag is missing"},
                          "the tag set has no tag " + name);
    }
    if (info.type != type) {
        return fail_start({StatusCode::FAILED_PRECONDITION,
                           "a system tag is not of its type"},
                          "tag " + name + " is not of its type (11.1)");
    }
    // Its writer is the owner's only thread (CS 12.5, TD 13.2).
    if (!owner.has_value() || info.owner_index != *owner) {
        return fail_start(
            {StatusCode::FAILED_PRECONDITION, "a system tag has another owner"},
            "tag " + name + " of " + whose + " is owned by " +
                text_of(info.owner) + ", not by the owner of " + whose);
    }
    return {};
}

Status Driver::Impl::take_process_owner() noexcept {
    scada_status status{};
    if (scada_tag_status(ctx_, &status) != SCADA_OK &&
        status.owner_count == 0) {
        return fail_start({StatusCode::UNAVAILABLE, "no tag status"},
                          "the tag library gave no status");
    }
    for (std::uint16_t owner = 0; owner < status.owner_count; ++owner) {
        scada_owner_info_t info{};
        if (scada_owner_info(ctx_, owner, &info) == SCADA_OK &&
            info.owned != 0 && text_of(info.name) == settings_.process) {
            process_owner_ = owner;
            break;
        }
    }
    if (!process_owner_.has_value()) {
        return fail_start(
            {StatusCode::NOT_FOUND, "the process has no owner of its own"},
            "the tag set has no owner " + settings_.process +
                " for the sys.proc tags (CS 12.5)");
    }
    // 9.1 by owner slot, on the main thread before any worker starts: it is
    // this owner's first, and only, writer (TD 13.2). The library's own
    // write: a test's refusal of a `sys.proc` tag aims at the writes that
    // follow (publish_start, the stop), not at this walk.
    const Status walked =
        detail::write_owner_not_initialised(ctx_, *process_owner_);
    if (!walked.ok()) {
        return fail_start(walked, "the writes of 9.1 for owner " +
                                      settings_.process + " were refused");
    }
    detail::ProcessTags::Slots slots{};
    for (std::size_t signal = 0; signal < detail::PROCESS_SIGNALS; ++signal) {
        const detail::SignalSpec& spec =
            detail::process_signal(static_cast<detail::ProcessSignal>(signal));
        SystemSlot& slot = detail::element(slots, signal);
        slot.type = spec.type;
        const Status resolved =
            resolve_one("the main thread", process_owner_,
                        detail::process_tag_name(settings_.process, spec.name),
                        spec.type, slot.handle);
        if (!resolved.ok()) {
            return resolved;
        }
    }
    process_tags_.emplace(ctx_, slots, system_write());
    const bool wrote = process_tags_->publish_start();
    // As a refused write of 9.1 (D-142): the tags would keep the previous
    // life's values (review M4).
    if (process_tags_->refused() != 0) {
        return fail_start(
            {StatusCode::IO_ERROR, "a write of the process's tags was refused"},
            "the writes of the sys.proc tags of " + settings_.process +
                " were refused");
    }
    if (wrote) {
        // A refused notify only delays the readers to their next wake.
        (void)scada_tag_notify(ctx_);
    }
    return {};
}

Status Driver::Impl::resolve_system(const CompiledChannel& channel,
                                    std::optional<std::uint16_t> owner,
                                    SystemTagHandles& out) noexcept {
    out.groups = channel.poll_groups.size();
    out.devices = channel.devices.size();
    try {
        out.identity_texts.resize(out.devices);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED,
                "out of memory for the identity texts"};
    }
    out.write = system_write();
    const auto add = [&](const std::string& name, std::uint8_t type) {
        SystemSlot slot{.type = type};
        Status status = resolve_one("channel " + channel.name, owner, name,
                                    type, slot.handle);
        out.slots.push_back(slot);
        if (out.slots.size() % HEARTBEAT_EVERY_TAGS == 0) {
            (void)beat();  // a retiring generation is seen by the loop
        }
        return status;
    };
    for (std::size_t signal = 0; signal < detail::CHANNEL_SIGNALS; ++signal) {
        const detail::SignalSpec& spec =
            detail::channel_signal(static_cast<ChannelSignal>(signal));
        Status status =
            add(detail::channel_tag_name(channel.name, spec.name), spec.type);
        if (!status.ok()) {
            return status;
        }
    }
    for (const CompiledPollGroup& group : channel.poll_groups) {
        Status status =
            add(detail::channel_tag_name(channel.name, "period." + group.name),
                SCADA_TYPE_FLOAT64);
        if (!status.ok()) {
            return status;
        }
    }
    // Every device, disabled ones too: CS 12.5 gives each its set; the
    // identity tags only to a device with `identify` (11.1).
    for (const CompiledDevice& device : channel.devices) {
        for (std::size_t signal = 0; signal < detail::DEVICE_SIGNALS;
             ++signal) {
            const auto which = static_cast<DeviceSignal>(signal);
            const detail::SignalSpec& spec = detail::device_signal(which);
            if (device.identify.empty() &&
                (which == DeviceSignal::IDENTITY_OK ||
                 which == DeviceSignal::IDENTITY)) {
                out.slots.push_back(SystemSlot{.type = spec.type});
                continue;
            }
            Status status =
                add(detail::device_tag_name(device.name, spec.name), spec.type);
            if (!status.ok()) {
                return status;
            }
        }
    }
    return {};
}

Status Driver::Impl::begin_workers() noexcept {
    if (scan_) {
        return begin_local();
    }
    for (ChannelThread* each : workers_) {
        ChannelThread& worker = *each;
        PointHandles handles;
        Status resolved = resolve(worker.channel(), worker.owner(), handles);
        if (!resolved.ok()) {
            return resolved;
        }
        SystemTagHandles system;
        resolved = resolve_system(worker.channel(), worker.owner(), system);
        if (!resolved.ok()) {
            return resolved;
        }
        protocol_of(worker).begin(std::move(handles), std::move(system));
    }
    return {};
}

Status Driver::Impl::assign_local() noexcept {
    report_unserved_outputs();
    if (config_->channels.empty()) {
        return {};
    }
    std::optional<std::uint16_t> scan_owner;
    if (Status found = scan_owner_of(scan_owner); !found.ok()) {
        return found;
    }
    std::map<std::uint16_t, const CompiledChannel*> claimed;
    if (scan_owner.has_value()) {
        claimed.emplace(*scan_owner, &config_->channels.front());
    }
    if (Status every = every_owner_claimed(claimed); !every.ok()) {
        return every;
    }
    ChannelThread* scan = nullptr;
    try {
        scan = writer_of(scan_owner);
    } catch (const std::bad_alloc&) {
        scan = nullptr;
    }
    if (scan == nullptr) {
        return fail_start({StatusCode::UNAVAILABLE, "no scan thread"},
                          "no scan thread for the local channels");
    }
    workers_.push_back(scan);
    watch_.start(workers_.size(), scada::monotonic_ns());
    watched_.reserve(workers_.size());
    logged_refused_.assign(workers_.size(), 0);
    const Status queues = make_log_queues();
    if (!queues.ok()) {
        return fail_start(queues, "cannot make the log queues");
    }
    std::shared_ptr<LogQueue> scan_queue;
    if (const Status made = scan_log_queue(scan_queue); !made.ok()) {
        return fail_start(made, "cannot make the log queues");
    }
    // Before the thread builds its worker, so that its first sleep already
    // has the file's period (13.1, D-317).
    if (const Status timed =
            detail::ScanRunner::retime(*scan, scan_period_of(*config_));
        !timed.ok()) {
        return fail_start(timed, "cannot set the scan period");
    }
    const Status assigned = scan_->assign(*scan, config_->channels, *clock_,
                                          config_->io_priority.value_or(0),
                                          main_queue_, std::move(scan_queue));
    if (!assigned.ok()) {
        return fail_start(assigned, "cannot assign the local channels");
    }
    return make_links();
}

void Driver::Impl::report_unserved_outputs() noexcept {
    // Outputs are served on the simulator only, on the scan thread. A channel
    // its backend does not run (`gpio`, `iio`, a helper's) is not opened, so
    // an output there has no writer and no stop step: its lines are left to
    // the hardware. That is said once per channel at each start, at ERROR,
    // and the start goes on with that channel not run, as a disabled one,
    // and every other channel running (D-305, amended by the committee's
    // ruling on 107-e2 Q5; D-355; #525). Stage 7 refuses each such output
    // (CF-671), so only a tree active before an upgrade reaches here.
    for (const CompiledChannel& channel : config_->channels) {
        if (channel.not_run.empty()) {
            continue;
        }
        for (const CompiledDevice& device : channel.devices) {
            if (!device.outputs.empty()) {
                log(LogLevel::ERROR,
                    "an output of this channel is not served: its lines are "
                    "not driven",
                    {{"MESSAGE_ID", "io-outputs-not-served"},
                     {"OUTPUT", device.outputs.front().name},
                     {"CHANNEL", channel.name},
                     {"REASON", channel.not_run}});
                break;
            }
        }
    }
}

Status Driver::Impl::scan_owner_of(
    std::optional<std::uint16_t>& scan_owner) noexcept {
    // Every channel on the scan thread: one writer, so every tag a channel
    // writes is of its owner, `io.scan` (13.1; scada_tag.h: one thread per
    // owner). A channel without a tag writes none.
    for (const CompiledChannel& channel : config_->channels) {
        if (!channel.not_run.empty()) {
            log(LogLevel::WARNING, "channel not run",
                {{"MESSAGE_ID", "driver-channel-not-run"},
                 {"CHANNEL", channel.name},
                 {"REASON", channel.not_run}});
        }
        std::optional<std::uint16_t> owner;
        const Status found = owner_of(channel, owner);
        if (!found.ok()) {
            return found;
        }
        if (!owner.has_value()) {
            continue;
        }
        if (owner == process_owner_) {
            return fail_start({StatusCode::FAILED_PRECONDITION,
                               "a channel writes the main thread's owner"},
                              "channel " + channel.name + " writes owner " +
                                  settings_.process +
                                  ", the main thread's (CS 12.5)");
        }
        if (scan_owner.has_value() && owner != scan_owner) {
            return fail_start(
                {StatusCode::FAILED_PRECONDITION,
                 "local channels of two owners"},
                "channel " + channel.name +
                    " writes another owner than the scan thread's: every "
                    "local channel is the scan thread's (13.1)");
        }
        scan_owner = owner;
    }
    return {};
}

Status Driver::Impl::scan_log_queue(std::shared_ptr<LogQueue>& queue) noexcept {
    if (logger_ != nullptr) {
        std::shared_ptr<LogQueue>& own = worker_queues_["scan"];
        if (!own) {
            Result<std::shared_ptr<LogQueue>> made =
                logger_->make_queue(MIN_WORKER_LOG_QUEUE, "scan");
            if (!made.ok()) {
                return made.status();
            }
            own = std::move(made).value();
        } else {
            // Kept from the attach before, whose scan thread was joined in
            // `release` before this attach began (#324, D-260).
            own->hand_over();
        }
        queue = own;
    }
    return {};
}

bool Driver::Impl::running_recorded(std::int64_t now) noexcept {
    if (recorded_ || settings_.running_dir.empty()) {
        return true;
    }
    return record_running(running_id_, now);
}

bool Driver::Impl::record_running(const std::string& config_id,
                                  std::int64_t now) noexcept {
    recorded_ = false;
    std::string why;
    try {
        scada_status status{};
        if (scada_tag_status(ctx_, &status) == SCADA_OK) {
            recorded_ = detail::write_running(settings_.running_dir,
                                              {.config_id = config_id,
                                               .config_hash = running_hash_,
                                               .generation = status.generation},
                                              why)
                            .ok();
        } else {
            why = "the generation's number cannot be read";
        }
    } catch (const std::bad_alloc&) {
        recorded_ = false;  // `why` is empty, or what failed before it
    }
    if (!recorded_ && now >= record_log_ns_) {
        record_log_ns_ = add(now, detail::LOG_LIMIT_PERIOD_NS);
        log(LogLevel::ERROR,
            "the running configuration cannot be recorded for the stop step: "
            "no local channel is opened and no reload applied until it is",
            {{"MESSAGE_ID", "io-running-not-recorded"},
             {"REASON", why.empty() ? std::string_view("out of memory")
                                    : std::string_view(why)}});
    }
    return recorded_;
}

Status Driver::Impl::begin_local() noexcept {
    // Before any channel of this configuration is opened (13.4); nothing of
    // the last one is open any more.
    recorded_ = false;
    if (workers_.empty()) {
        return {};
    }
    auto* const scan = dynamic_cast<detail::ScanThread*>(workers_.front());
    if (scan == nullptr) {
        panic("local I/O's worker is not its scan thread");
    }
    std::vector<detail::ScanBegin> begins;
    try {
        std::vector<detail::OrderLink*> links;
        links.reserve(links_.size());
        for (const std::unique_ptr<detail::OrderLink>& link : links_) {
            links.push_back(link.get());
        }
        const Status resolved =
            scan_begins(*config_, scan->owner(), links, config_epoch_, begins);
        if (!resolved.ok()) {
            return resolved;
        }
    } catch (const std::bad_alloc&) {
        return fail_start({StatusCode::RESOURCE_EXHAUSTED, "out of memory"},
                          "no memory for the scan thread's handles");
    }
    // The grace runs from the attach (8.13.2, rule 3): the load since then
    // is a part of it.
    grace_used_ns_ = clock_->monotonic_ns() - attached_ns_;
    scan->begin(std::move(begins), scan_grace_ns(*config_));
    return {};
}

std::int64_t Driver::Impl::scan_grace_ns(
    const CompiledConfig& config) const noexcept {
    return std::max<std::int64_t>(
        config.control_attach_grace_ns - grace_used_ns_, 0);
}

Status Driver::Impl::scan_begins(const CompiledConfig& config,
                                 std::optional<std::uint16_t> owner,
                                 std::span<detail::OrderLink* const> links,
                                 std::uint64_t epoch,
                                 std::vector<detail::ScanBegin>& out) {
    out.clear();
    out.reserve(config.channels.size());
    std::size_t index = 0;
    for (const CompiledChannel& channel : config.channels) {
        detail::ScanBegin each;
        Status resolved = resolve(channel, owner, each.points);
        if (!resolved.ok()) {
            return resolved;
        }
        resolved = resolve_system(channel, owner, each.system);
        if (!resolved.ok()) {
            return resolved;
        }
        resolved = resolve_outputs(channel, owner, each);
        if (!resolved.ok()) {
            return resolved;
        }
        if (index < links.size()) {  // none without sources
            each.link = links[index];
            each.generation = order_generation_;
            each.config_epoch = epoch;
        }
        ++index;
        out.push_back(std::move(each));
    }
    return {};
}

Status Driver::Impl::resolve_outputs(const CompiledChannel& channel,
                                     std::optional<std::uint16_t> owner,
                                     detail::ScanBegin& out) {
    for (const CompiledDevice& device : channel.devices) {
        out.watch.first.push_back(out.watch.outputs.size());
        for (const CompiledOutput& output : device.outputs) {
            std::uint32_t shown = SCADA_INVALID_HANDLE;
            detail::OutputWatch watch;
            // The tag exists for an output with a `safe` or `release` key
            // only (CS 12.5), and only such an output has a row.
            if (output.fail_safe.safe || output.fail_safe.release) {
                const Status found =
                    resolve_owned(channel, owner, output.name + ".failsafe",
                                  tag::TagType::INT64, shown);
                if (!found.ok()) {
                    return found;
                }
                watch.mode = read_handle(output.name + ".mode");
                watch.controller = controller_of(output.name + ".req_auto");
            }
            out.points.fail_safes.push_back(shown);
            out.watch.outputs.push_back(watch);
        }
    }
    return {};
}

std::optional<std::uint16_t> Driver::Impl::controller_of(
    const std::string& name) noexcept {
    const std::uint32_t handle = read_handle(name);
    scada_tag_info_t info{};
    if (handle == SCADA_INVALID_HANDLE ||
        scada_tag_info(ctx_, handle, &info) != SCADA_OK) {
        return std::nullopt;
    }
    // An unresolved process still gives its name, by which it is resolved.
    scada_proc_status_t status{};
    (void)scada_proc_status(ctx_, info.process_index, &status);
    std::uint16_t process = 0;
    const std::span<const char> field = status.name;
    const std::string_view text(field.data(), field.size());
    try {
        const std::string process_name(text.substr(0, text.find('\0')));
        if (scada_proc_resolve(ctx_, process_name.c_str(), &process) ==
            SCADA_OK) {
            return process;
        }
    } catch (const std::bad_alloc&) {
        return std::nullopt;  // reads DOWN: the safe side (rule 2)
    }
    log(LogLevel::WARNING, "the process of an output's auto request is missing",
        {{"MESSAGE_ID", "driver-check-tag-missing"}, {"TAG", name}});
    return std::nullopt;
}

bool Driver::Impl::close_local() noexcept {
    if (!scan_) {
        return true;
    }
    scan_->stop_opening();
    // The write, the journal, the release (13.5): the writes were made by the
    // scan's last cycles. A state the scan thread never took over is closed
    // as it is.
    (void)scan_->close_all();
    scan_->release();
    if (scan_->helpers_joined()) {
        return true;
    }
    // A helper still in a call (DI 13.1; D-359): its thread is never joined,
    // so the process ends with the stall's status and without destructors
    // (the systems review of the f1b plan: `main` flushes the log and calls
    // std::_Exit when `joined()` is false).
    joined_ = false;
    return false;
}

bool Driver::Impl::serves_local_outputs() const noexcept {
    if (!scan_ || config_ == nullptr) {
        return false;
    }
    return std::ranges::any_of(config_->channels, serves_outputs);
}

ChannelThread* Driver::Impl::await_local_end(std::int64_t until) noexcept {
    for (;;) {
        const std::int64_t now = scada::monotonic_ns();
        // The journal and the demotions of the end's cycles; opens nothing.
        (void)scan_->poll(now, false);
        if (scan_->step_end(now) || now >= until) {
            return nullptr;
        }
        if (ChannelThread* const stuck = stalled(now); stuck != nullptr) {
            return stuck;
        }
        if (ctx_ != nullptr) {
            (void)beat();
        }
        check_late(now);
        pause_for(std::min(until - now, LOCAL_END_STEP_NS));
    }
}

void Driver::Impl::publish_counts() noexcept {
    if (!process_tags_.has_value()) {
        return;
    }
    const bool logs = process_tags_->log_dropped(log_dropped());
    // The regions this process cannot map, which read as a process that is
    // down (TD 3.3, 2.2; D-271). Not real-time: the main thread, once a
    // heartbeat period.
    bool regions = false;
    const int looked = scada_tag_map_status(ctx_, &map_status_);
    if (scan_) {
        scan_->feed_refusal(looked, map_status_);
    }
    if (looked == SCADA_OK) {
        regions = process_tags_->regions_refused(map_status_.refused_now);
        // A rise is kept until log_map_refusals logs it, so that one
        // between two of its looks, even 0 to 1 to 0, is logged (the C++
        // review of PR 355).
        if (map_status_.refused_now > sampled_refused_now_) {
            rose_status_ = map_status_;
            ++unlogged_rises_;
        }
        sampled_refused_now_ = map_status_.refused_now;
    }
    const bool answers = process_tags_->answers_dropped(
        answers_base_ + (command_ ? command_->answers_dropped() : 0));
    const bool stale = process_tags_->stale_outcomes(
        stale_base_ + (command_ ? command_->stale_outcomes() : 0));
    if (logs || answers || stale || regions) {
        // A refused notify only delays the readers to their next wake.
        (void)scada_tag_notify(ctx_);
    }
}

Status Driver::Impl::make_links() noexcept {
    if (config_->sources.empty()) {
        return {};
    }
    try {
        std::vector<detail::OrderLink*> borrowed;
        for (const CompiledChannel& channel : config_->channels) {
            links_.push_back(std::make_unique<detail::OrderLink>(
                channel.max_pending_writes, channel.devices.size()));
            borrowed.push_back(links_.back().get());
        }
        // Every order carries the number of the generation attached to,
        // never 0 (DI 9.2 step 7; the lead's ruling on slice 9, Q4).
        scada_status status{};
        const std::optional<std::uint32_t> generation =
            scada_tag_status(ctx_, &status) == SCADA_OK
                ? detail::order_generation(status.generation)
                : std::nullopt;
        if (!generation.has_value()) {
            return fail_start(
                {StatusCode::FAILED_PRECONDITION, "no generation number"},
                "the generation's number cannot stamp the orders");
        }
        command_ = std::make_unique<detail::CommandThread>(
            ctx_, *config_, std::move(borrowed), *clock_);
        order_generation_ = *generation;
        command_->set_generation(order_generation_);
        command_->set_config_epoch(config_epoch_);
        command_->set_take_gate(settings_.take_gate);
        command_->set_drain_hold(settings_.drain_hold);
        if (logger_ != nullptr && !command_queue_) {
            // The command thread's own queue: the ends of selections nobody
            // asked for (Q6; D-184). Made once and kept across a
            // generation change, as the workers' are (D-213).
            Result<std::shared_ptr<LogQueue>> command =
                logger_->make_queue(COMMAND_LOG_QUEUE, "command");
            if (!command.ok()) {
                return command.status();
            }
            command_queue_ = std::move(command).value();
        }
        if (command_queue_) {
            // Kept from the attach before, whose command thread was joined
            // in `release` (`command_.reset()`: CommandThread::stop joins)
            // after its last push, the flush at the end of its run. This
            // command thread is made later, in `start_commands`, and its
            // creation orders this call before its first push: the queue
            // passes to it (#324, D-260). A queue just made has had no
            // producer, and is unchanged.
            command_queue_->hand_over();
            command_->set_log(command_queue_);
        }
        for (std::size_t index = 0; index < links_.size(); ++index) {
            // The scan looks at its links every cycle: no order wake (13.3).
            const Status opened = links_[index]->open(
                command_->outcome_wake(),
                scan_ ? detail::OrderWake::POLLED : detail::OrderWake::EVENTFD);
            if (!opened.ok()) {
                // The message is made here, in the try: it allocates.
                return fail_start(
                    opened, "channel " + config_->channels[index].name + ": " +
                                std::string(opened.message()));
            }
            if (!scan_) {
                protocol_of(*workers_[index]).set_link(links_[index].get());
            }  // the scan thread is given its links at its begin
        }
    } catch (const std::bad_alloc&) {
        return fail_start({StatusCode::RESOURCE_EXHAUSTED, "out of memory"},
                          "no memory for the command thread's links");
    }
    return {};
}

void Driver::Impl::add_target(detail::TargetRef target) {
    const CompiledDevice& owner =
        config_->channels[target.channel].devices[target.device];
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    if (scada_tag_resolve(
            ctx_, point_tag_name(owner, owner.points[target.point]).c_str(),
            &handle) != SCADA_OK) {
        return;  // a point without a tag: no request names it
    }
    for (std::uint32_t output = 0; output < owner.outputs.size(); ++output) {
        if (owner.outputs[output].point == target.point) {
            target.output = output;
        }
    }
    command_->add_target(handle, target);
    if (target.output == detail::NO_OUTPUT) {
        return;
    }
    const CompiledOutput& out = owner.outputs[target.output];
    command_->add_output(
        out, detail::OutputHandles{.mode = read_handle(out.name + ".mode"),
                                   .panel = out.local_blocks_auto
                                                ? read_handle(out.panel_input)
                                                : SCADA_INVALID_HANDLE,
                                   .target = handle});
}

std::uint32_t Driver::Impl::read_handle(const std::string& name) noexcept {
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    if (scada_tag_resolve(ctx_, name.c_str(), &handle) != SCADA_OK) {
        log(LogLevel::WARNING, "a tag of the checks is missing",
            {{"MESSAGE_ID", "driver-check-tag-missing"}, {"TAG", name}});
        return SCADA_INVALID_HANDLE;
    }
    return handle;
}

Status Driver::Impl::start_commands() noexcept {
    if (!command_) {
        return {};
    }
    std::string detail;
    const Status opened =
        command_->open(settings_.process, config_->sources, detail);
    if (!opened.ok()) {
        return fail_start(opened, detail);
    }
    try {
        for (std::uint32_t channel = 0; channel < config_->channels.size();
             ++channel) {
            const CompiledChannel& compiled = config_->channels[channel];
            for (std::uint32_t device = 0; device < compiled.devices.size();
                 ++device) {
                for (std::uint32_t point = 0;
                     point < compiled.devices[device].points.size(); ++point) {
                    add_target(detail::TargetRef{.channel = channel,
                                                 .device = device,
                                                 .point = point,
                                                 .scanned = scan_ != nullptr});
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return fail_start({StatusCode::RESOURCE_EXHAUSTED, "out of memory"},
                          "no memory for the command thread's targets");
    }
    const Status started = command_->start();
    if (!started.ok()) {
        return fail_start(started, "cannot start the command thread");
    }
    note_policy(command_->policy(), "commands");
    log(LogLevel::INFO, "command thread running",
        {{"MESSAGE_ID", "driver-commands-running"},
         {"SOURCES", std::to_string(config_->sources.size())}});
    return {};
}

Status Driver::Impl::await_running() noexcept {
    const std::int64_t limit = add(scada::monotonic_ns(), START_LIMIT_NS);
    for (;;) {
        // The heartbeat first: a generation that retired before the workers
        // began is seen here, before the command thread starts (item 2 of
        // the review of PR 254).
        const Status beaten = start_beat();
        if (!beaten.ok()) {
            return beaten;
        }
        bool waiting = false;
        for (const ChannelThread* worker : workers_) {
            const ChannelThread::Phase phase = worker->phase();
            if (phase == ChannelThread::Phase::FAILED) {
                return fail_start(worker->failure(),
                                  "channel " + worker->channel().name + ": " +
                                      std::string(worker->failure().message()));
            }
            waiting = waiting || phase != ChannelThread::Phase::RUNNING;
        }
        if (!waiting) {
            return {};
        }
        if (scada::monotonic_ns() > limit) {
            return fail_start(
                {StatusCode::TIMEOUT, "the workers did not start"},
                "the workers did not start within 10 s");
        }
        pause_for(settings_.heartbeat_period_ns);
    }
}

Status Driver::Impl::start_beat() noexcept {
    const Beat said = beat();
    if (said == Beat::RETIRING) {
        start_retired_ = true;
        return fail_start({StatusCode::UNAVAILABLE, "the generation retired"},
                          "the generation retired during the start");
    }
    if (said != Beat::OK) {
        return fail_start(
            {StatusCode::UNAVAILABLE, "the heartbeat was refused at the start"},
            "the heartbeat was refused at the start");
    }
    return {};
}

void Driver::Impl::feed_watchdog() noexcept {
    // Not before READY=1: the service manager's watchdog runs from then on.
    if (!ready_ || !notifier_.has_value() || !watchdog_interval_.has_value()) {
        return;
    }
    // At half the interval, the usual period (notify.h).
    const std::int64_t now = scada::monotonic_ns();
    const std::int64_t half =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            *watchdog_interval_)
            .count() /
        2;
    if (now - last_watchdog_ns_ < half) {
        return;
    }
    last_watchdog_ns_ = now;
    const bool fed = notifier_->watchdog().ok();
    if (!fed && feeding_) {
        // As scada-tagd: keep running; if feeding stays broken the service
        // manager restarts the process, which is its job. Logged once.
        log(LogLevel::ERROR, "cannot feed the watchdog",
            {{"MESSAGE_ID", "driver-watchdog-refused"}});
    }
    feeding_ = fed;
}

Driver::Impl::Beat Driver::Impl::beat() noexcept {
    const int code = scada_tag_heartbeat(ctx_);
    feed_watchdog();
    watch_tagd(scada::monotonic_ns());
    if (code == SCADA_OK) {
        return Beat::OK;
    }
    if (code == SCADA_E_RETIRING) {
        return Beat::RETIRING;
    }
    if (!heartbeat_logged_) {
        heartbeat_logged_ = true;
        log(LogLevel::ERROR, "heartbeat refused",
            {{"MESSAGE_ID", "driver-heartbeat-refused"},
             {"CODE", std::to_string(code)}});
    }
    return Beat::REFUSED;
}

void Driver::Impl::apply_scan_retimes() noexcept {
    const std::vector<ScanRetime>& retimes = settings_.scan_retimes;
    for (const std::unique_ptr<ChannelThread>& writer : writers_) {
        while (
            next_retime_ < retimes.size() &&
            writer->progress() >= retimes[next_retime_].after_progress &&
            detail::ScanRunner::retime(*writer, retimes[next_retime_].period_ns)
                .ok()) {
            ++next_retime_;
        }
    }
}

ChannelThread* Driver::Impl::stalled(std::int64_t now) noexcept {
    if (local_reloading()) {
        // No scan runs between the pause and the rebuild's first cycle
        // (C++'s condition 5): its progress is measured from the rebuild,
        // and the reload's own bounds hold meanwhile.
        watch_.start(workers_.size(), now);
        return nullptr;
    }
    watched_.clear();  // keeps its capacity: one entry per worker
    for (const ChannelThread* worker : workers_) {
        watched_.push_back(detail::Watched{.progress = worker->progress(),
                                           .limit_ns = worker->stall_limit_ns(),
                                           .returned = worker->returned()});
    }
    const std::optional<std::size_t> stuck = watch_.check(now, watched_);
    if (watch_.last_pause_ns() > 0) {
        ++pauses_;
        if (now >= next_pause_log_ns_) {
            next_pause_log_ns_ = add(now, PAUSE_LOG_PERIOD_NS);
            log(LogLevel::NOTICE, "process paused",
                {{"MESSAGE_ID", "driver-paused"},
                 {"PAUSE_MS",
                  std::to_string(watch_.last_pause_ns() / NS_PER_MS)},
                 {"PAUSES", std::to_string(pauses_)}});
            pauses_ = 0;
        }
    }
    return stuck.has_value() ? workers_[*stuck] : nullptr;
}

void Driver::Impl::log_stall(const ChannelThread* stalled) noexcept {
    if (stalled == nullptr) {
        log(LogLevel::ERROR, "command thread stalled",
            {{"MESSAGE_ID", "driver-stall"}, {"THREAD", "command thread"}});
    } else if (scan_) {
        // One thread serves every local channel (13.1).
        log(LogLevel::ERROR, "scan thread stalled",
            {{"MESSAGE_ID", "driver-stall"}, {"THREAD", "scan thread"}});
    } else {
        log(LogLevel::ERROR, "channel stalled",
            {{"MESSAGE_ID", "driver-stall"},
             {"CHANNEL", stalled->channel().name}});
    }
}

RunEnd Driver::Impl::after_stall(ChannelThread* stalled) noexcept {
    // The command thread is the one that did not answer when `stalled` is
    // null: not stopped, which joins it (the committee on PR 271).
    if (stalled != nullptr && command_) {
        command_->stop();  // bounded; no request is taken any more
    }
    log_stall(stalled);
    if (logger_ != nullptr) {
        // A flush that times out loses only records: the exit goes on.
        (void)logger_->flush(LOG_FLUSH_LIMIT);
    }
    joined_ = false;  // the stalled thread is never joined
    // No heartbeat and no watchdog notification from here: the tags read
    // OWNER_DOWN, and the service manager restarts the process (2.6).
    std::int64_t grace = 0;
    for (const std::unique_ptr<ChannelThread>& worker : writers_) {
        if (worker.get() != stalled) {
            worker->request_stop();
            grace = std::max(grace, worker->stall_limit_ns() / 3);
        }
    }
    const std::int64_t until =
        add(scada::monotonic_ns(), add(grace, STOP_GRACE_NS));
    for (;;) {
        std::size_t stopped = 0;
        bool waiting = false;
        for (const std::unique_ptr<ChannelThread>& worker : writers_) {
            if (worker.get() == stalled) {
                continue;
            }
            if (worker->join_if_returned()) {
                ++stopped;
            } else {
                waiting = true;
            }
        }
        const std::int64_t now = scada::monotonic_ns();
        if (!waiting || now >= until) {
            // The workers that stopped logged what their limits held into
            // their queues; the flush below hands those to the journal. A
            // stalled worker's held counts are lost with it (D-148).
            log(LogLevel::INFO, "workers stopped after a stall",
                {{"MESSAGE_ID", "driver-stall-stopped"},
                 {"STOPPED", std::to_string(stopped)}});
            if (logger_ != nullptr) {
                // A flush that times out loses only records.
                (void)logger_->flush(LOG_FLUSH_LIMIT);
            }
            return RunEnd::STALLED;
        }
        pause_for(std::min(until - now, settings_.heartbeat_period_ns));
    }
}

bool Driver::Impl::stopped_and_answered(std::int64_t until) noexcept {
    // Every worker stopped, and each outcome it posted answered (or the
    // budget spent retrying a full result queue; D-181).
    return all_joined() &&
           (!command_ || commands_joined_ || command_->held_by_workers() == 0 ||
            scada::monotonic_ns() >= until);
}

RunEnd Driver::Impl::overrun(ChannelThread& stuck, RunEnd end) noexcept {
    if (command_) {
        // What the workers answered is posted; an order the stuck worker
        // holds stays unanswered (9.3; D-181).
        command_->stop();
    }
    // As at a clean stop: no heartbeat follows (the committee's note on PR
    // 214).
    publish_counts();
    log(LogLevel::ERROR, "channel did not stop",
        {{"MESSAGE_ID", "driver-stop-overrun"},
         {stuck.assigned() ? "CHANNEL" : "WRITER",
          stuck.assigned() ? stuck.channel().name : name_of(stuck)}});
    if (logger_ != nullptr) {
        // A flush that times out loses only records.
        (void)logger_->flush(LOG_FLUSH_LIMIT);
    }
    joined_ = false;
    return end == RunEnd::STOPPED ? RunEnd::STALLED : end;
}

RunEnd Driver::Impl::finish(RunEnd end) noexcept {
    // DI 10 (D-181): the command thread first takes no new request and
    // answers every order not started ABORTED; the workers then complete
    // the orders they hold, each bounded by its deadline, while the command
    // thread answers their outcomes; then it stops, before the detach.
    // Its result is logged, and the stop goes on either way: a command
    // thread late to its first part still takes nothing once it runs, and
    // `stop` ends it (the committee's note on PR 214). Logged once the
    // workers are told too.
    // The drain first, then the withdraw: a draining thread neither takes
    // a reload over nor takes a request, so nothing runs between the two
    // (the committee on PR 271).
    const bool began = !command_ || command_->begin_stop();
    withdraw_command_reload();
    const std::int64_t until = add(scada::monotonic_ns(), stop_budget_ns_);
    // A reload of local channels in progress is settled first, so that the
    // stop's end below runs on an engine that cycles and writes every
    // output's `on_shutdown` (the lead: a pause never skips a fail-safe
    // path).
    if (ChannelThread* const stuck = settle_local_reload(until);
        stuck != nullptr) {
        return overrun(*stuck, end);
    }
    if (serves_local_outputs()) {
        // D-305: the command thread is joined first, so that no order is
        // admitted any more; then the scan writes each output's
        // `on_shutdown`, and ends every order it still gets. What is left in
        // flight has no one to answer it: counted (9.3).
        if (command_) {
            command_->stop();
            commands_joined_ = true;
            log(LogLevel::INFO, "command thread stopped",
                {{"MESSAGE_ID", "driver-commands-stopped"},
                 {"UNANSWERED", std::to_string(command_->unanswered())}});
        }
        const std::int64_t now = scada::monotonic_ns();
        const std::int64_t written_by = until - LOCAL_JOIN_RESERVE_NS;
        if (scan_->begin_stop(now, written_by - now)) {
            if (ChannelThread* const stuck = await_local_end(written_by);
                stuck != nullptr) {
                return overrun(*stuck, end);
            }
        }
    }
    stop_all();
    if (!command_) {
        // No command thread: nothing to say.
    } else if (began) {
        log(LogLevel::INFO, "requests no longer taken",
            {{"MESSAGE_ID", "driver-commands-stopping"}});
    } else {
        log(LogLevel::WARNING, "command thread late to the stop",
            {{"MESSAGE_ID", "driver-commands-stop-late"}});
    }
    ChannelThread* stuck = await_stopped(until);
    if (stuck != nullptr) {
        return overrun(*stuck, end);
    }
    if (command_) {
        command_->stop();
    }
    // Every thread is joined: the local channels are closed (D-305 step
    // 5), before `main` destroys the HAL (6) and the Driver detaches (7).
    // A helper given up on makes the stop a stall (D-359).
    if (!close_local() && end == RunEnd::STOPPED) {
        end = RunEnd::STALLED;
    }
    // Lines held across a generation change the process did not finish.
    kept_lines_.reset();
    // The answers dropped during the stop: no heartbeat publishes them
    // after it (found by the test of SHOULD 9 on PR 214).
    publish_counts();
    close_kept();
    process_stopped();
    abandon_load();
    drain_logs();
    return end;
}

ChannelThread* Driver::Impl::await_stopped(std::int64_t until) noexcept {
    for (;;) {
        if (stopped_and_answered(until)) {
            return nullptr;
        }
        const std::int64_t now = scada::monotonic_ns();
        // The stall check goes on while stopping: a worker stuck in its
        // stop ends the run as a stall would (review M1).
        ChannelThread* stuck = stalled(now);
        if (stuck == nullptr && now >= until) {
            for (const std::unique_ptr<ChannelThread>& worker : writers_) {
                if (!worker->returned()) {
                    stuck = worker.get();
                    break;
                }
            }
        }
        if (stuck != nullptr) {
            return stuck;
        }
        if (ctx_ != nullptr) {
            // The heartbeat goes on until the workers are stopped; what it
            // says no longer changes the end.
            (void)beat();
        }
        check_late(now);
        pause_for(std::min(until - now, settings_.heartbeat_period_ns));
    }
}

void Driver::Impl::begin_change(std::int64_t now) noexcept {
    if (change_.has_value()) {
        return;
    }
    try {
        change_.emplace();
        change_->retiring_ns = now;
        if (config_ != nullptr) {
            change_->limit_ns = config_->generation_change_limit_ns;
            change_->outputs = output_shutdowns(*config_);
        }
    } catch (const std::bad_alloc&) {
        // Without the outputs: the late change's records count none.
        change_->outputs.clear();
    }
    log(LogLevel::NOTICE, "generation retiring: changing generation",
        {{"MESSAGE_ID", "driver-generation-retiring"},
         {"LIMIT_MS", std::to_string(change_->limit_ns / NS_PER_MS)}});
}

void Driver::Impl::check_late(std::int64_t now) noexcept {
    if (!change_.has_value() || change_->late ||
        now - change_->retiring_ns <= change_->limit_ns) {
        return;
    }
    change_->late = true;
    // G6 (CS 13.5): every output that stays goes safe, by the scan while it
    // runs, else by this thread, which then holds the lines alone.
    if (kept_lines_) {
        kept_lines_->limit_passed();
    } else if (scan_) {
        scan_->generation_limit();
    }
    try {
        for (const StartRecord& record :
             late_change_records(change_->outputs, change_->limit_ns)) {
            log_record(record);
        }
    } catch (const std::bad_alloc&) {
        log(LogLevel::WARNING, "the generation change passed its limit",
            {{"MESSAGE_ID", "driver-generation-change-late"}});
    }
}

std::int64_t Driver::Impl::change_retry_ns(std::int64_t now) noexcept {
    if (change_.has_value() &&
        now - change_->retiring_ns <= change_->limit_ns) {
        backoff_ = 0;
        return settings_.heartbeat_period_ns;
    }
    backoff_ = detail::next_backoff_ns(backoff_);
    return backoff_;
}

std::optional<RunEnd> Driver::Impl::change_generation(
    Status& failure) noexcept {
    const std::int64_t now = scada::monotonic_ns();
    if (!fallback_.has_value() && !fallback_memory_) {
        // A reload through the detach and reattach is not a generation
        // change: no retirement, no limit (D-222, D-223).
        begin_change(now);
    }
    // The connections idle at the stop are kept for the next generation
    // (D-226): a generation change, an enable fallback and a memory
    // fallback alike. Asked before the drain: the stop begins there (DI 9.2
    // step 1), so an order answered during the drain, before the workers
    // are asked to stop, does not leave its connection kept (#379).
    // A local channel keeps nothing: it is closed and opened again.
    if (!scan_) {
        for (ChannelThread* worker : workers_) {
            protocol_of(*worker).keep_connection_at_stop();
        }
    }
    // Steps 1 to 5: no new request is dispatched, what is queued or taken
    // and not started is answered ABORTED, selections end; step 6: the
    // workers stop at their next boundary, a write in flight completing
    // within its deadline, a read abandoned; their outcomes are answered
    // before the detach (DI 9.2).
    const bool reading = change_.has_value() && serves_local_outputs();
    const NewRead read = reading ? begin_new_read() : NewRead{};
    const bool began = !command_ || command_->begin_retire();
    withdraw_command_reload();
    if (settings_.stop_hold) {
        settings_.stop_hold(add(now, stop_budget_ns_));
    }
    if (serves_local_outputs()) {
        // Every output ends (13.5) before its line is released: written once,
        // then journalled. The command thread still runs, so every order in
        // flight is answered (9.2 step 3).
        local_end_ = reading ? new_version_end(read, now) : local_end();
        if (reading && !local_end_.every && !plan_kept()) {
            local_end_ = unread_end("unreadable", "out of memory");
        }
        const std::int64_t began_ns = scada::monotonic_ns();
        const std::int64_t until =
            add(now, stop_budget_ns_) - LOCAL_JOIN_RESERVE_NS;
        if (scan_->begin_end(began_ns, until - began_ns, local_end_,
                             end_failures_)) {
            if (ChannelThread* const stalled_scan = await_local_end(until);
                stalled_scan != nullptr) {
                return overrun(*stalled_scan, RunEnd::STALLED);
            }
        }
    }
    stop_all();
    if (command_ && !began) {
        log(LogLevel::WARNING, "command thread late to the generation change",
            {{"MESSAGE_ID", "driver-commands-stop-late"}});
    }
    ChannelThread* stuck = await_stopped(add(now, stop_budget_ns_));
    if (stuck != nullptr) {
        return overrun(*stuck, RunEnd::STALLED);
    }
    if (command_) {
        command_->stop();
    }
    publish_counts();
    return reconnect(scada::monotonic_ns(), failure);
}

Driver::Impl::NewRead Driver::Impl::begin_new_read() noexcept {
    try {
        const Result<confstore::Store> store =
            confstore::Store::open(settings_.store_dir);
        if (!store.ok()) {
            return {.why = "the version store cannot be opened"};
        }
        Result<std::optional<HeldFile>> held =
            hold_active_file(store.value(), settings_.process);
        if (!held.ok()) {
            return {.why = "the active version's file cannot be opened"};
        }
        std::optional<HeldFile> file = std::move(held).value();
        if (!file.has_value()) {
            return {.none = true, .why = {}};
        }
        if (file->config_id == running_id_) {
            return {.same = true, .why = {}};
        }
        if (loader_.busy()) {
            // A reload's load, cut short by this change: its result is of no
            // use any more. Taken if it is done, else it keeps the loader.
            if (!loader_.take().has_value()) {
                return {.why = "the loader is still busy with a reload"};
            }
        }
        detail::LoadRequest request{
            .store_dir = settings_.store_dir,
            .process = settings_.process,
            .config_hash = file->config_hash,
            .zone_dir = settings_.zone_dir.empty()
                            ? std::string(zone_directory())
                            : settings_.zone_dir,
            .protocol = protocol_,
            .hal = hal_,
            .hold = settings_.load_hold,
            .open_hold = settings_.load_open_hold,
            .fault = settings_.load_fault,
            .held = std::make_shared<const HeldFile>(std::move(*file))};
        if (!loader_.begin(std::move(request)).ok()) {
            return {.why = "the loader cannot start"};
        }
        return {.begun = true, .why = {}};
    } catch (const std::bad_alloc&) {
        return {.why = "out of memory"};
    }
}

detail::ChannelEnd Driver::Impl::unread_end(std::string_view reason,
                                            std::string_view detail) noexcept {
    log(LogLevel::ERROR,
        "the new version's file is not known: every output takes its "
        "on_shutdown",
        {{"MESSAGE_ID", "io-generation-unread"},
         {"REASON", reason},
         {"DETAIL", detail}});
    detail::ChannelEnd end{.every = true, .gone = {}, .handovers = {}};
    try {
        end.gone = detail::served_outputs(*config_);
    } catch (const std::bad_alloc&) {
        end.gone.clear();  // written all the same; only Q3's records are lost
    }
    return end;
}

detail::ChannelEnd Driver::Impl::new_version_end(
    const NewRead& read, std::int64_t retiring_ns) noexcept {
    if (read.same) {
        detail::ChannelEnd end{.every = false, .gone = {}, .handovers = {}};
        if (hal_ == nullptr) {
            return end;
        }
        // The same file: each channel hands its lines over to itself, as
        // the backend classifies them (D-404), which ends no output.
        try {
            end.gone =
                detail::gone_lines(*config_, *config_, *hal_, end.handovers);
        } catch (const std::bad_alloc&) {
            return unread_end("unreadable", "out of memory");
        }
        return end;
    }
    if (read.none) {
        // The process has no channel in the new version (13.7).
        detail::ChannelEnd end{.every = true, .gone = {}, .handovers = {}};
        try {
            end.gone = detail::served_outputs(*config_);
        } catch (const std::bad_alloc&) {
            end.gone.clear();
        }
        return end;
    }
    if (!read.begun) {
        return unread_end("unreadable", read.why);
    }
    const std::int64_t until =
        add(retiring_ns, detail::GENERATION_READ_BOUND_NS);
    std::optional<detail::LoadResult> result = loader_.take();
    std::int64_t now = scada::monotonic_ns();
    while (!result.has_value()) {
        if (now >= until) {
            // The load goes on, and is dropped when it ends (`stale_load_`).
            return unread_end("timeout", "not read within the bound");
        }
        if (ctx_ != nullptr) {
            (void)beat();
        }
        pause_for(std::min(until - now, LOCAL_END_STEP_NS));
        result = loader_.take();
        now = scada::monotonic_ns();
    }
    const std::int64_t took_ns = now - retiring_ns;
    log(took_ns > detail::GENERATION_READ_BOUND_NS / 2 ? LogLevel::WARNING
                                                       : LogLevel::INFO,
        "the new version's file was read",
        {{"MESSAGE_ID", "io-generation-read"},
         {"DURATION_MS", std::to_string(took_ns / NS_PER_MS)}});
    if (result->loaded.outcome != LoadOutcome::LOADED ||
        result->loaded.config == nullptr) {
        return unread_end("unreadable", result->loaded.reason);
    }
    if (hal_ != nullptr) {
        // The HAL's admission, before D-404's step 0: a version the process
        // cannot run cannot be used, and every output takes its on_shutdown
        // (13.5's rule for a file that cannot be used; DI 0.75).
        if (const Status admitted =
                hal_->admit(config_, *result->loaded.config);
            !admitted.ok()) {
            return unread_end("refused", admitted.message());
        }
    }
    try {
        detail::ChannelEnd end{.every = false, .gone = {}, .handovers = {}};
        if (hal_ != nullptr) {
            // Classified now, before any output ends (D-404's step 0): an
            // output whose line is REPLACE, or that no line of the new
            // channel keeps, ends with the gone ones under the old record,
            // so that no crash leaves its line undriven by the stop step.
            end.gone = detail::gone_lines(*config_, *result->loaded.config,
                                          *hal_, end.handovers);
        } else {
            end.gone = detail::gone_outputs(*config_, *result->loaded.config);
        }
        return end;
    } catch (const std::bad_alloc&) {
        return unread_end("unreadable", "out of memory");
    }
}

bool Driver::Impl::plan_kept() noexcept {
    if (owned_ == nullptr || config_ != owned_.get() || hal_ == nullptr) {
        return true;  // `--config`: the process ends with its generation
    }
    try {
        std::vector<OutputAt> staying = detail::served_outputs(*config_);
        std::erase_if(staying, [this](const OutputAt& place) {
            return std::ranges::find(local_end_.gone, place) !=
                   local_end_.gone.end();
        });
        auto planned =
            std::make_unique<detail::KeptLines>(*hal_, *clock_, main_queue_);
        planned->plan(*config_, staying);
        planned->correspond(std::move(local_end_.handovers));
        planned_lines_ = std::move(planned);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

void Driver::Impl::keep_lines() noexcept {
    std::unique_ptr<detail::KeptLines> planned =
        std::exchange(planned_lines_, nullptr);
    if (planned == nullptr || !scan_) {
        return;
    }
    scan_->keep(*planned);
    if (!planned->empty()) {
        kept_lines_ = std::move(planned);
    }
}

void Driver::Impl::poll_local(std::int64_t now) noexcept {
    if (!scan_) {
        return;
    }
    // No line opens before the stop step can know whose it is.
    const bool recorded = running_recorded(now);
    if (recorded && kept_lines_) {
        // After the running record (D-354; D-404's step 5), back to back
        // with the open below (13.5): each channel held is handed over,
        // or takes the fallback and opens as a reopen.
        kept_lines_->reconfigure(*config_, handover_failures_);
        for (const std::size_t index : kept_lines_->reopens()) {
            scan_->reopen_next(index);
        }
        // The seeds before the states (hazard 5 of D-404): the scan reads
        // them once it sees a state handed over.
        for (const detail::KeptLines::SeedAt& seeded :
             kept_lines_->take_seeds()) {
            scan_->seed(seeded.place, seeded.seed);
        }
        for (detail::KeptLines::Handed& handed : kept_lines_->take_handed()) {
            std::unique_ptr<HalChannelState> left =
                scan_->adopt_handed(handed.index, std::move(handed.state));
            if (left != nullptr && handed.index < config_->channels.size()) {
                // Not taken: its lines are released, never leaked (13.5).
                hal_->close_channel(config_->channels[handed.index], *left);
            }
        }
        kept_lines_->close();
        kept_lines_.reset();
    }
    // Tests only: a move held, so that a reload finds it MOVING (d2d-2).
    const bool moves = !settings_.move_hold || !settings_.move_hold();
    (void)scan_->poll(now, recorded && !local_reloading(), moves);
    log_end_failures();
    apply_scan_retimes();
}

void Driver::Impl::log_end_failures() noexcept {
    try {
        while (const std::optional<detail::EndFailureLimit::Held> held =
                   end_failures_.due(clock_->monotonic_ns())) {
            detail::log_end_failed(main_queue_.get(), *clock_, held->output,
                                   held->count);
        }
    } catch (const std::bad_alloc&) {
        return;  // the summary is lost; the first record was logged
    }
}

detail::ChannelEnd Driver::Impl::local_end() const noexcept {
    detail::ChannelEnd end{.every = true, .gone = {}, .handovers = {}};
    if (!fallback_.has_value() || fallback_->loaded.config == nullptr) {
        return end;
    }
    try {
        end.gone = detail::gone_outputs(*config_, *fallback_->loaded.config);
    } catch (const std::bad_alloc&) {
        end.gone.clear();  // written all the same; only Q3's records are lost
    }
    return end;
}

bool Driver::Impl::signalled(std::int64_t until) noexcept {
    std::array<pollfd, 2> entries{
        pollfd{.fd = signals_.get(), .events = POLLIN, .revents = 0},
        pollfd{.fd = active_watch_.fd(), .events = POLLIN, .revents = 0}};
    // A watch that is not set up (-1) is skipped by poll.
    const timespec left = to_timespec(until - scada::monotonic_ns());
    if (::ppoll(entries.data(), entries.size(), &left, nullptr) <= 0) {
        return false;  // the time came, or an interruption: the loop decides
    }
    if ((entries[1].revents & POLLIN) != 0) {
        if (active_watch_.take().look) {
            watch_look_ = true;
        }
        watch_lost();
    }
    if ((entries[0].revents & POLLIN) == 0) {
        return false;
    }
    signalfd_siginfo info{};
    bool stop = false;
    while (::read(signals_.get(), &info, sizeof(info)) ==
           static_cast<ssize_t>(sizeof(info))) {
        // SIGHUP: no signal triggers a reload (ruling O-13; the watch of
        // `active` does, D-222). Taken and ignored, so that it never stops
        // the process.
        if (info.ssi_signo == SIGHUP) {
            log(LogLevel::INFO, "reload signal ignored",
                {{"MESSAGE_ID", "driver-reload-ignored"}});
        } else {
            stop = true;
        }
    }
    return stop;
}

void Driver::Impl::stop_all() noexcept {
    if (scan_) {
        scan_->stop_opening();  // no channel opens during the stop
    }
    for (const std::unique_ptr<ChannelThread>& worker : writers_) {
        worker->request_stop();
    }
}

bool Driver::Impl::all_joined() noexcept {
    bool all = true;
    for (const std::unique_ptr<ChannelThread>& worker : writers_) {
        all = worker->join_if_returned() && all;
    }
    return all;
}

void Driver::Impl::log_refused(std::int64_t now) noexcept {
    if (now < next_refused_log_ns_) {
        return;
    }
    next_refused_log_ns_ = add(now, REFUSED_LOG_PERIOD_NS);
    // A start that failed before the counts were set up has none to log:
    // the stop logs from `finish` in every end (review M4).
    const std::size_t workers =
        std::min(workers_.size(), logged_refused_.size());
    for (std::size_t index = 0; index < workers; ++index) {
        const std::uint64_t refused = workers_[index]->refused_writes();
        if (refused != logged_refused_[index]) {
            log(LogLevel::WARNING, "tag writes refused",
                {{"MESSAGE_ID", "driver-writes-refused"},
                 {"CHANNEL", workers_[index]->channel().name},
                 {"COUNT", std::to_string(refused)}});
            logged_refused_[index] = refused;
        }
    }
    log_process_refused();
    log_map_refusals();
}

void Driver::Impl::log_map_refusals() noexcept {
    // Logged once for the rises since the last log, not at every refused
    // look: a region that stays refused is looked at again once a second
    // and counts in `refused` each time (TD 3.3). The record describes the
    // latest rise; NOW is `refused_now` at that rise.
    if (unlogged_rises_ == 0) {
        return;
    }
    const scada_map_status& rose = rose_status_;
    const std::uint64_t rises = unlogged_rises_;
    unlogged_rises_ = 0;
    // The region by its file name and the process that writes it, from
    // the header (TD 2.7, scada_region_info; D-291): every kind, a queue
    // this driver never opened included. Empty only when the library
    // cannot name it (no refusal yet, or a kind it does not know).
    scada_region_info_t info{};
    std::string region;
    std::string process;
    if (scada_region_info(ctx_, rose.last_kind, rose.last_index, &info) ==
        SCADA_OK) {
        const auto text_of = [](std::span<const char> field) {
            return std::string(field.begin(), std::ranges::find(field, '\0'));
        };
        region = text_of(info.name);
        process = text_of(info.process);
    }
    log(LogLevel::WARNING, "regions refused",
        {{"MESSAGE_ID", "driver-regions-refused"},
         {"NOW", std::to_string(rose.refused_now)},
         {"RISES", std::to_string(rises)},
         {"COUNT", std::to_string(rose.refused)},
         {"REGION", region},
         {"PROCESS", process},
         {"KIND", std::to_string(rose.last_kind)},
         {"INDEX", std::to_string(rose.last_index)},
         {"ERRNO", std::to_string(rose.last_errno)}});
}

Status Driver::Impl::make_log_queues() noexcept {
    if (logger_ == nullptr) {
        return {};
    }
    // A Logger keeps every queue it made, so an attach again after a
    // retired generation reuses those made before (item 2 of the review of
    // PR 254): the main thread's, and a channel's of the same size.
    std::shared_ptr<LogQueue> main = main_queue_;
    if (!main) {
        Result<std::shared_ptr<LogQueue>> made =
            logger_->make_queue(MAIN_LOG_QUEUE, "main");
        if (!made.ok()) {
            return made.status();
        }
        main = std::move(made).value();
    }
    if (scan_) {
        // The scan thread's queue is given at its assign (`assign_local`).
        main_queue_ = std::move(main);
        return {};
    }
    try {
        for (ChannelThread* worker : workers_) {
            const std::string& name = worker->channel().name;
            const std::size_t size = worker_log_queue_size(
                settings_.worker_log_queue, worker->channel().devices.size());
            std::shared_ptr<LogQueue>& own = worker_queues_[name];
            if (!own || own->capacity() != size) {
                // Named for its channel, which a drop notice names (S2).
                Result<std::shared_ptr<LogQueue>> made =
                    logger_->make_queue(size, name);
                if (!made.ok()) {
                    return made.status();
                }
                own = std::move(made).value();
            } else {
                // Kept from the attach before: its producer was that
                // attach's worker of this channel, a thread of its own,
                // joined in `release` (`all_joined`, `join_if_returned`)
                // before this attach began; its last push, the flush at
                // the end of `Worker::serve`, came before the join. The
                // new worker's thread already runs, but pushes only after
                // `Worker::begin`'s start signal, given after this call:
                // the join, then the start signal. The queue passes to it
                // (#324, D-260).
                own->hand_over();
            }
            protocol_of(*worker).set_log(own);
        }
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
    // The main thread's last, so that a failure above still logs through
    // the Logger's own path.
    main_queue_ = std::move(main);
    return {};
}

void Driver::Impl::log_process_refused() noexcept {
    if (!process_tags_.has_value() ||
        process_tags_->refused() == logged_process_refused_) {
        return;
    }
    logged_process_refused_ = process_tags_->refused();
    log(LogLevel::WARNING, "tag writes refused",
        {{"MESSAGE_ID", "driver-writes-refused"},
         {"OWNER", settings_.process},
         {"COUNT", std::to_string(logged_process_refused_)}});
}

void Driver::Impl::process_stopped() noexcept {
    if (!process_tags_.has_value()) {
        return;
    }
    if (process_tags_->stopped()) {
        // A refused notify only delays the readers to their next wake.
        (void)scada_tag_notify(ctx_);
    }
    // The workers' refused writes of their stop, and this one's, at once:
    // no heartbeat follows (review M4).
    next_refused_log_ns_ = 0;
    log_refused(scada::monotonic_ns());
}

void Driver::Impl::drain_logs() noexcept {
    if (logger_ == nullptr) {
        return;
    }
    const bool drained = logger_->flush(LOG_FLUSH_LIMIT).ok();
    if (!process_tags_.has_value()) {
        return;
    }
    // After a time-out the Logger's destructor may still deliver some of
    // them: the count can be high, never low.
    const std::uint64_t left = drained ? 0 : logger_->pending();
    if (process_tags_->log_dropped(log_dropped() + left)) {
        // A refused notify only delays the readers to their next wake.
        (void)scada_tag_notify(ctx_);
    }
}

Status Driver::Impl::start() noexcept {
    // Before anything is attached or started (D-181).
    const CompiledOutput* refused = nullptr;
    Status status = protocol_ == nullptr ? Status{}
                                         : check_writable_outputs(
                                               *config_, *protocol_, &refused);
    if (!status.ok()) {
        const std::string name =
            refused == nullptr ? std::string() : refused->name;
        status = fail_start(status, "output " + name +
                                        ": its target cannot be written "
                                        "without an encoding (8.4)");
    }
    if (status.ok()) {
        status = take_signals();
    }
    if (status.ok()) {
        status = take_notify();
    }
    if (status.ok()) {
        status = attach();
    }
    if (status.ok()) {
        status = take_process_owner();
    }
    if (status.ok()) {
        status = make_writers();
    }
    if (status.ok()) {
        status = await_written();
    }
    if (status.ok()) {
        status = assign_channels();
    }
    if (status.ok()) {
        status = begin_workers();
    }
    if (status.ok()) {
        status = await_running();
    }
    if (status.ok()) {
        status = start_commands();
    }
    if (status.ok() && notifier_.has_value() && notifier_->enabled() &&
        !notifier_->ready().ok()) {
        status =
            fail_start({StatusCode::IO_ERROR, "the notification was not sent"},
                       "cannot report readiness to the service manager");
    }
    ready_ = status.ok();
    if (ready_ && process_tags_.has_value() && process_tags_->applied()) {
        // A refused notify only delays the readers to their next wake.
        (void)scada_tag_notify(ctx_);
    }
    return status;
}

Status Driver::Impl::report_waiting() noexcept {
    // Readiness to the service manager at once, so that a long wait for
    // the tag database never trips its start time-out; its watchdog runs
    // from here (Q1; D-142 as amended by 8a-3b). The driver's own READY
    // comes after a checked load.
    if (notifier_.has_value() && notifier_->enabled() &&
        !notifier_->ready().ok()) {
        return fail_start(
            {StatusCode::IO_ERROR, "the notification was not sent"},
            "cannot report readiness to the service manager");
    }
    ready_ = true;
    return {};
}

void Driver::Impl::log_retained() noexcept {
    scada_retain_status_t status{};
    if (scada_tag_retain_status(ctx_, &status) != SCADA_OK) {
        return;
    }
    try {
        log(detail::retained_log_level(status), "retained values restored",
            {{"MESSAGE_ID", "driver-retained"},
             {"VALUES_RESTORED", std::to_string(status.values_restored)},
             {"FINAL_WAITS_EXPIRED",
              std::to_string(status.final_waits_expired)},
             {"FILES_REJECTED", std::to_string(status.files_rejected)},
             {"DIRECTORY_UNUSABLE", std::to_string(status.directory_unusable)},
             {"AGES_UNKNOWN", std::to_string(status.ages_unknown)},
             {"AMBIGUOUS_RESTORES",
              std::to_string(status.ambiguous_restores)}});
    } catch (const std::bad_alloc&) {
        // The record is diagnosis only: without memory it is left out.
        return;
    }
}

void Driver::Impl::waiting_for(std::string_view text, LogLevel level,
                               std::string_view message_id) noexcept {
    if (status_text(text)) {
        log(level, text, {{"MESSAGE_ID", message_id}});
    }
}

bool Driver::Impl::status_text(std::string_view text) noexcept {
    if (text == waiting_for_) {
        return false;
    }
    try {
        waiting_for_ = std::string(text);
    } catch (const std::bad_alloc&) {
        waiting_for_.clear();
    }
    notify_status();
    return true;
}

void Driver::Impl::notify_status() noexcept {
    if (!notifier_.has_value() || !notifier_->enabled()) {
        return;
    }
    // Best effort: the text is for a person. Without the memory for the
    // prefix, the text alone.
    std::string text;
    try {
        // scada-tagd's first (D-327), then the load's (D-320).
        const auto prefix = [&text](std::string_view what,
                                    const detail::FailingEpisode& episode) {
            if (!episode.active()) {
                return;
            }
            const std::array<char, detail::UTC_TEXT_SIZE> since =
                detail::utc_text(episode.first_wall_ns());
            text.append(what);
            text.append(" since ");
            text.append(since.data(), since.size());
            text.append("; ");
        };
        prefix("scada-tagd down", tagd_down_);
        prefix("load failing", failing_);
        if (!text.empty()) {
            text.append(waiting_for_);
        }
    } catch (const std::bad_alloc&) {
        text.clear();  // the text alone
    }
    (void)notifier_->set_status_text(text.empty() ? waiting_for_ : text);
}

void Driver::Impl::load_failed(std::string_view reason,
                               std::string_view config_id) noexcept {
    if (failing_.failed(reason, config_id, scada::monotonic_ns(),
                        scada::realtime_ns())) {
        notify_status();
    }
}

void Driver::Impl::load_settled(std::string_view outcome) noexcept {
    failing_until_moved_ = false;
    if (!failing_.active()) {
        return;
    }
    const std::uint64_t count = failing_.count();
    const std::int64_t first_us = failing_.first_wall_ns() / NS_PER_US;
    const bool warned = failing_.end();
    notify_status();
    if (!warned) {
        return;
    }
    try {
        log(LogLevel::NOTICE, "the load no longer fails",
            {{"MESSAGE_ID", "driver-load-failing-ended"},
             {"OUTCOME", outcome},
             {"COUNT", std::to_string(count)},
             {"FIRST_TIME_US", std::to_string(first_us)}});
    } catch (const std::bad_alloc&) {
        log(LogLevel::NOTICE, "the load no longer fails",
            {{"MESSAGE_ID", "driver-load-failing-ended"},
             {"OUTCOME", outcome}});
    }
}

void Driver::Impl::warn_if_failing(std::int64_t now) noexcept {
    if (!failing_.warning_due(now)) {
        return;
    }
    try {
        log(LogLevel::WARNING, "the load keeps failing",
            {{"MESSAGE_ID", "driver-load-failing"},
             {"CONFIG_ID", failing_.config_id()},
             {"REASON", failing_.reason()},
             {"COUNT", std::to_string(failing_.count())},
             {"FIRST_TIME_US",
              std::to_string(failing_.first_wall_ns() / NS_PER_US)}});
    } catch (const std::bad_alloc&) {
        log(LogLevel::WARNING, "the load keeps failing",
            {{"MESSAGE_ID", "driver-load-failing"},
             {"CONFIG_ID", failing_.config_id()},
             {"REASON", failing_.reason()}});
    }
}

// The scan thread of local I/O wakes with scada_tag_notify_wake alone
// (D-331): the look for missing regions and the clock check it leaves out
// run here, on the main thread, through scada_tag_status, and the tag
// library needs them at least once a second (TD 8.4). watch_tagd runs at
// every beat and looks once per TAGD_LOOK_PERIOD_NS; scada-io beats at the
// default period, which no option of it changes.
static_assert(detail::TAGD_LOOK_PERIOD_NS <= NS_PER_S,
              "the main thread's scada_tag_status must come once a second");
static_assert(DEFAULT_HEARTBEAT_PERIOD_NS <= NS_PER_S,
              "scada-io's beats must come at least once a second");

void Driver::Impl::watch_tagd(std::int64_t now) noexcept {
    if (ctx_ == nullptr || now < next_tagd_look_) {
        return;
    }
    next_tagd_look_ = add(now, detail::TAGD_LOOK_PERIOD_NS);
    tagd_looked_ = true;
    scada_status status{};
    // RETIRING and OK both say scada-tagd is up; beat() sees a retirement.
    const bool down = scada_tag_status(ctx_, &status) == SCADA_E_TAGD_DOWN;
    if (down) {
        if (tagd_down_.failed("", "", now, scada::realtime_ns())) {
            notify_status();
        }
        if (tagd_down_.warning_due(now)) {
            try {
                log(LogLevel::WARNING, "scada-tagd is down",
                    {{"MESSAGE_ID", "driver-tagd-down"},
                     {"FIRST_TIME_US",
                      std::to_string(tagd_down_.first_wall_ns() / NS_PER_US)},
                     {"DOWN_S", std::to_string((now - tagd_down_.first_ns()) /
                                               NS_PER_S)}});
            } catch (const std::bad_alloc&) {
                log(LogLevel::WARNING, "scada-tagd is down",
                    {{"MESSAGE_ID", "driver-tagd-down"}});
            }
        }
        return;
    }
    if (!tagd_down_.active()) {
        return;
    }
    const std::int64_t first_us = tagd_down_.first_wall_ns() / NS_PER_US;
    const std::int64_t down_s = (now - tagd_down_.first_ns()) / NS_PER_S;
    const bool warned = tagd_down_.end();
    notify_status();
    if (!warned) {
        return;
    }
    try {
        log(LogLevel::NOTICE, "scada-tagd is back",
            {{"MESSAGE_ID", "driver-tagd-back"},
             {"FIRST_TIME_US", std::to_string(first_us)},
             {"DOWN_S", std::to_string(down_s)}});
    } catch (const std::bad_alloc&) {
        log(LogLevel::NOTICE, "scada-tagd is back",
            {{"MESSAGE_ID", "driver-tagd-back"}});
    }
}

void Driver::Impl::show_running_when_settled() noexcept {
    if (reload_ == nullptr && !reload_retry_.has_value()) {
        (void)status_text(RUNNING_STATUS);
    }
}

std::optional<confstore::VersionNumber> Driver::Impl::active_number()
    const noexcept {
    try {
        const Result<confstore::Store> store =
            confstore::Store::open(settings_.store_dir);
        if (!store.ok()) {
            return std::nullopt;
        }
        const Result<confstore::VersionNumber> number =
            store.value().active_number();
        if (!number.ok()) {
            return std::nullopt;
        }
        return number.value();
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    }
}

void Driver::Impl::idle_on_store(StatusCode code) {
    // Not "no active version": the store itself cannot be opened, for an
    // I/O error or exhaustion, which may pass, or because it is missing.
    // Idle, not refused (#437, D-292, D-320). A WARNING naming the store and
    // the errno: no channel runs while it lasts (the SCADA review of PR
    // 444). The text carries the status's code; its message is the store's
    // own "the version store cannot be opened".
    const std::string text =
        "idle: the store cannot be opened: " + std::string(to_string(code));
    const std::string reason = store_open_reason(settings_.store_dir);
    if (status_text(text)) {
        log(LogLevel::WARNING, text,
            {{"MESSAGE_ID", "driver-idle-no-version"},
             {"STORE", settings_.store_dir},
             {"REASON", reason}});
    }
    // A failure that may pass is a failing episode, with its repeated
    // WARNING; a missing store is not (D-320, Q1).
    if (detail::store_open_verdict(code) ==
        detail::StoreOpenVerdict::IDLE_PASSING) {
        load_failed(reason, "");
    } else {
        load_settled("cleared");
    }
}

detail::AttachVerdict Driver::Impl::connect(Status& failure) noexcept {
    // B1: the active version holds this process's file, or it has no
    // channel and is in no generation's process table (CS 13.7): idle, and
    // tried again at the poll, before any attach.
    damaged_.reset();
    unusable_.reset();
    try {
        const Result<confstore::Store> store =
            confstore::Store::open(settings_.store_dir);
        const Result<bool> has =
            store.ok() ? active_has_file(store.value(), settings_.process)
                       : Result<bool>(store.status());
        if (!has.ok() && has.status().code() == StatusCode::DATA_CORRUPT) {
            // A damaged version is never taken for "no file" (S2): attached,
            // a process of the table says `config_state` 2 with it, so that
            // scada-conf reports it refused (item 4 of the review of PR
            // 254).
            damaged_ = std::string(has.status().message());
        } else if (!store.ok() &&
                   detail::store_open_verdict(store.status().code()) ==
                       detail::StoreOpenVerdict::REFUSE_UNUSABLE) {
            // Present but unusable (a link loop, too long a path, not a
            // directory, no permission): a deployment fault a retry does not
            // mend. Attached and refused, CASE `store_unusable`: state 2
            // with `config_id` 0, which scada-conf names in its `incomplete`
            // (D-320, #442; before, idle as below).
            unusable_ = store_open_reason(settings_.store_dir);
        } else if (!store.ok()) {
            idle_on_store(store.status().code());
            return detail::AttachVerdict::IDLE;
        } else if (!has.ok()) {
            waiting_for("idle: no active version", LogLevel::NOTICE,
                        "driver-idle-no-version");
            load_settled("cleared");
            return detail::AttachVerdict::IDLE;
        } else if (!has.value()) {
            waiting_for("idle: the active version has no file of this process",
                        LogLevel::NOTICE, "driver-idle-no-file");
            load_settled("cleared");
            compare_with_none();
            return detail::AttachVerdict::IDLE;
        }
    } catch (const std::bad_alloc&) {
        return detail::AttachVerdict::IDLE;
    }
    const scada_attach_opts options{
        .base_dir =
            settings_.base_dir.empty() ? nullptr : settings_.base_dir.c_str(),
        .retain_dir = settings_.retain_dir.empty()
                          ? nullptr
                          : settings_.retain_dir.c_str(),
        .tagd_uid = settings_.tagd_uid};
    errno = 0;
    const int code =
        scada_tag_attach_opts(settings_.process.c_str(), &options, &ctx_);
    const int error_number = errno;
    const detail::AttachVerdict verdict =
        detail::attach_verdict(code, error_number);
    if (verdict != detail::AttachVerdict::ATTACHED) {
        ctx_ = nullptr;
    }
    switch (verdict) {
        case detail::AttachVerdict::ATTACHED:
            attached_ns_ = clock_->monotonic_ns();
            pin_small_block();
            apply_clock_check_interval();
            log_retained();
            break;
        case detail::AttachVerdict::WAIT:
            waiting_for("waiting for the tag database", LogLevel::NOTICE,
                        "driver-waiting-tagd");
            return verdict;
        case detail::AttachVerdict::IDLE:
            if (damaged_.has_value()) {
                if (waiting_for_ != "the active version is damaged") {
                    log_damaged();
                }
                waiting_for("the active version is damaged", LogLevel::ERROR,
                            "driver-idle-damaged");
                return verdict;
            }
            // A store unusable too: no configuration can name this process
            // while the generation has it in no table; idle as any.
            waiting_for("idle: not in the generation's process table",
                        LogLevel::NOTICE, "driver-idle-not-in-table");
            load_settled("cleared");
            return verdict;
        case detail::AttachVerdict::FAULT:
            failure =
                fail_start({StatusCode::UNAVAILABLE, "attach failed"},
                           "attach as " + settings_.process +
                               " failed with code " + std::to_string(code) +
                               " (errno " + std::to_string(error_number) + ")");
            return verdict;
    }
    // Attached: the main thread's own tags, then a writer per owner, each
    // writing 9.1 at once (B3).
    failure = take_process_owner();
    if (failure.ok()) {
        failure = make_writers();
    }
    if (failure.ok() && settings_.written_hold) {
        settings_.written_hold();
    }
    if (failure.ok()) {
        failure = await_written();
    }
    return failure.ok() ? detail::AttachVerdict::ATTACHED
                        : detail::AttachVerdict::FAULT;
}

Status Driver::Impl::begin_load() noexcept {
    Result<std::string> hash = generation_hash(ctx_);
    if (!hash.ok()) {
        return fail_start(hash.status(),
                          "the generation's config_hash "
                          "cannot be read");
    }
    active_at_load_ = active_number();
    reload_retry_.reset();  // a load of the store's own: no reload to retry
    waiting_for("loading the configuration", LogLevel::INFO, "driver-loading");
    try {
        detail::LoadRequest request{
            .store_dir = settings_.store_dir,
            .process = settings_.process,
            .config_hash = std::move(hash).value(),
            .zone_dir = settings_.zone_dir.empty()
                            ? std::string(zone_directory())
                            : settings_.zone_dir,
            .protocol = protocol_,
            .hal = hal_,
            .hold = settings_.load_hold,
            .open_hold = settings_.load_open_hold,
            .fault = settings_.load_fault,
            .running_dir =
                last_served_compared_ ? std::string() : settings_.running_dir};
        const Status begun = loader_.begin(std::move(request));
        if (!begun.ok()) {
            return fail_start(begun, "cannot start the load");
        }
    } catch (const std::bad_alloc&) {
        return fail_start({StatusCode::RESOURCE_EXHAUSTED, "out of memory"},
                          "no memory to start the load");
    }
    return {};
}

detail::LoadResult Driver::Impl::damaged_result() const {
    detail::LoadResult result;
    result.loaded.outcome = LoadOutcome::DAMAGED;
    result.loaded.reason = damaged_.value_or(std::string());
    return result;
}

detail::LoadResult Driver::Impl::unusable_result() const {
    // No version was read: CONFIG_ID empty and `config_id` 0 (D-320).
    detail::LoadResult result;
    result.loaded.outcome = LoadOutcome::STORE_UNUSABLE;
    result.loaded.reason = "the version store " + settings_.store_dir +
                           " cannot be used: " + unusable_.value_or("");
    return result;
}

void Driver::Impl::log_damaged() noexcept {
    try {
        for (const StartRecord& record :
             refused_records(damaged_result().loaded)) {
            log_record(record);
        }
    } catch (const std::bad_alloc&) {
        log(LogLevel::ERROR, "configuration refused",
            {{"MESSAGE_ID", "driver-config-refused"}});
    }
}

Driver::Impl::Currency Driver::Impl::still_current(
    const detail::LoadResult& result) noexcept {
    // B2: the generation is still the current one and running, and what
    // was loaded is of its header's hash; otherwise the result is dropped.
    // With scada-tagd down the status is still filled in: a result that is
    // otherwise current is held until scada-tagd is back (D-327), never
    // applied while it is down and never taken for a generation left.
    scada_status status{};
    const int code = scada_tag_status(ctx_, &status);
    if ((code != SCADA_OK && code != SCADA_E_TAGD_DOWN) ||
        status.generation_state != SCADA_GENERATION_RUNNING) {
        return Currency::NOT_CURRENT;
    }
    const Result<std::string> hash = generation_hash(ctx_);
    const bool same =
        hash.ok() && result.loaded.config_hash == hash.value() &&
        (result.loaded.config == nullptr ||
         (result.loaded.config->config_hash == hash.value() &&
          result.loaded.config->config_id == result.loaded.config_id));
    if (!same) {
        return Currency::NOT_CURRENT;
    }
    return code == SCADA_E_TAGD_DOWN ? Currency::TAGD_DOWN : Currency::CURRENT;
}

void Driver::Impl::log_record(const StartRecord& record) noexcept {
    std::array<LogField, LOG_MAX_FIELDS> fields{};
    std::size_t count = 0;
    for (const auto& [key, value] : record.fields) {
        if (count == fields.size()) {
            break;
        }
        fields.at(count) = LogField{.key = key, .value = value};
        ++count;
    }
    if (main_queue_) {
        (void)main_queue_->push(
            record.level, scada::realtime_ns(), record.message,
            std::span<const LogField>(fields.data(), count));
    } else if (logger_ != nullptr) {
        logger_->log(record.level, record.message,
                     std::span<const LogField>(fields.data(), count));
    }
}

void Driver::Impl::refuse(const detail::LoadResult& result) noexcept {
    // `config_state` 2 goes with the `config_id` the record names (Q3): the
    // version's or the file's, or none for no matching version.
    const std::uint64_t config_id =
        config_id_tag(result.loaded.config_id).value_or(0);
    if (result.loaded.outcome == LoadOutcome::UNREADABLE) {
        // A failure that passes is not a refusal (D-292, revising D-213):
        // state 0 with its `config_id`, one record naming the reason, and
        // retried with the back-off, not waiting for a change.
        if (process_tags_.has_value() &&
            process_tags_->configuration(config_id,
                                         detail::ConfigState::LOADING)) {
            (void)scada_tag_notify(ctx_);
        }
        constexpr std::string_view RETRYING =
            "the configuration cannot be read now: retrying";
        (void)status_text(RETRYING);
        log(LogLevel::NOTICE, RETRYING,
            {{"MESSAGE_ID", "driver-load-retrying"},
             {"CONFIG_ID", result.loaded.config_id},
             {"VERSION", std::to_string(result.loaded.version)},
             {"REASON", result.loaded.reason}});
        return;
    }
    if (process_tags_.has_value() &&
        process_tags_->configuration(config_id, detail::ConfigState::REFUSED)) {
        // A refused notify only delays the readers to their next wake.
        (void)scada_tag_notify(ctx_);
    }
    try {
        for (const StartRecord& record : refused_records(result.loaded)) {
            log_record(record);
        }
    } catch (const std::bad_alloc&) {
        log(LogLevel::ERROR, "configuration refused",
            {{"MESSAGE_ID", "driver-config-refused"}});
    }
    // A refused new generation drives no output: each one left gets its
    // record of `on_shutdown` (8.13.1). An empty configuration allocates
    // nothing.
    log_removed(CompiledConfig{});
    waiting_for("refused: waiting for a change of the configuration",
                LogLevel::NOTICE, "driver-waiting-change");
    load_settled("refused");
}

detail::LoadResult Driver::Impl::loaded_result(
    std::unique_ptr<CompiledConfig> config, LoadContext context,
    std::uint64_t file_bytes) {
    detail::LoadResult result;
    result.loaded.outcome = LoadOutcome::LOADED;
    result.loaded.version = context.version;
    result.loaded.config_id = config->config_id;
    result.loaded.config_hash = config->config_hash;
    result.loaded.file_bytes = file_bytes;
    result.loaded.config = std::move(config);
    result.context = std::move(context);
    return result;
}

Status Driver::Impl::start_loaded(detail::LoadResult result) noexcept {
    // Every configuration from the store comes with its file's size (the
    // memory bound counts it); one without is a defect, never started.
    if (from_store_ && result.loaded.file_bytes == 0) {
        return {StatusCode::INTERNAL,
                "a configuration without its file's size (a defect)"};
    }
    // The compile refused any output its protocol cannot write (CF-641).
    // Whatever starts is the running configuration now: the start, either
    // fallback's attach and the recovery (the held file's size) alike.
    running_bytes_ = result.loaded.file_bytes;
    owned_ = std::move(result.loaded.config);
    config_ = owned_.get();
    if (kept_lines_ && owned_) {
        kept_lines_->hand_over(*owned_);
    }
    try {
        running_context_ = result.context;
    } catch (const std::bad_alloc&) {
        running_context_ = LoadContext{};
    }
    if (settings_.start_fault) {
        if (const Status fault = settings_.start_fault(); !fault.ok()) {
            return fault;
        }
    }
    Status status = assign_channels();
    if (!status.ok()) {
        return status;
    }
    if (kept_lines_ && scan_) {
        // Before the first open (poll_local): a channel whose device went
        // away while its lines were held is opened as a REOPEN, so that the
        // scan takes it over as one (D-351).
        for (const std::size_t index : kept_lines_->reopens()) {
            scan_->reopen_next(index);
        }
    }
    running_id_ = config_->config_id;
    running_hash_ = config_->config_hash;
    // `config_id` and `config_state` 1 once every channel has its writer,
    // before any worker begins and before the command thread: no request
    // reaches a device before they are written (the review of 8a-3, "also
    // required"; item 1 of the review of PR 254).
    running_state_ = detail::ConfigState::APPLIED;
    applied_ns_ = scada::monotonic_ns();
    if (process_tags_.has_value() &&
        process_tags_->configuration(config_id_tag(running_id_).value_or(0),
                                     running_state_)) {
        (void)scada_tag_notify(ctx_);
    }
    if (settings_.start_hold) {
        settings_.start_hold();
    }
    status = begin_workers();
    if (status.ok()) {
        status = await_running();
    }
    if (status.ok()) {
        status = start_commands();
    }
    if (!status.ok()) {
        return status;
    }
    try {
        for (const StartRecord& record : start_log(*config_, result.context)) {
            log_record(record);
        }
    } catch (const std::bad_alloc&) {
        log(LogLevel::NOTICE, "configuration loaded",
            {{"MESSAGE_ID", "driver-config-loaded"}});
    }
    log_last_served(result.last_served);
    // The reload digests' key, drawn at the first compile: once, if the
    // kernel had no random bytes for it (D-214).
    if (!weak_key_logged_ && detail::reload_digest_key_weak()) {
        weak_key_logged_ = true;
        log(LogLevel::WARNING,
            "the reload digests' key was made without random bytes",
            {{"MESSAGE_ID", "driver-digest-key-weak"}});
    }
    changed();
    fallback_applied();
    reload_settled();
    waiting_for(RUNNING_STATUS, LogLevel::INFO, "driver-ready");
    served_once_ = true;
    if (settings_.served) {
        settings_.served();
    }
    return {};
}

void Driver::Impl::compare_with_none() noexcept {
    if (last_served_compared_ || hal_ == nullptr ||
        settings_.running_dir.empty() || loader_.busy()) {
        return;
    }
    try {
        detail::LoadRequest request;
        request.store_dir = settings_.store_dir;
        request.process = settings_.process;
        request.zone_dir = settings_.zone_dir.empty()
                               ? std::string(zone_directory())
                               : settings_.zone_dir;
        request.hal = hal_;
        request.running_dir = settings_.running_dir;
        request.compare_only = true;
        comparing_ = loader_.begin(std::move(request)).ok();
    } catch (const std::bad_alloc&) {
        comparing_ = false;  // asked again at the next poll
    }
}

void Driver::Impl::log_last_served(const detail::LastServed& last) noexcept {
    if (last_served_compared_) {
        return;
    }
    last_served_compared_ = true;
    if (!main_queue_ && logger_ != nullptr && !last.uncontrolled.empty()) {
        // An idle process has not made its queues yet; `make_log_queues`
        // takes this one over.
        Result<std::shared_ptr<LogQueue>> made =
            logger_->make_queue(MAIN_LOG_QUEUE, "main");
        if (made.ok()) {
            main_queue_ = std::move(made).value();
        } else {
            log(LogLevel::WARNING,
                "outputs are no longer served and hold their level: nothing "
                "controls them",
                {{"MESSAGE_ID", "io-output-uncontrolled"},
                 {"OUTPUT", last.uncontrolled.front()},
                 {"LEVEL", "unknown"},
                 {"COUNT", std::to_string(last.uncontrolled.size())}});
        }
    }
    // The level is not known: the process that wrote it is gone.
    for (const std::string& output : last.uncontrolled) {
        detail::log_uncontrolled(main_queue_.get(), *clock_, output,
                                 std::nullopt);
    }
    if (!last.not_compared.empty()) {
        log(LogLevel::INFO,
            "the configuration last served cannot be loaded: outputs it had "
            "and this one has not are not known",
            {{"MESSAGE_ID", "io-served-not-compared"},
             {"REASON", last.not_compared}});
    }
}

void Driver::Impl::log_removed(const CompiledConfig& now) noexcept {
    if (!change_.has_value() || change_->removed_logged) {
        return;
    }
    change_->removed_logged = true;
    try {
        for (const StartRecord& record :
             removed_output_records(change_->outputs, now)) {
            log_record(record);
        }
    } catch (const std::bad_alloc&) {
        log(LogLevel::WARNING, "outputs removed",
            {{"MESSAGE_ID", "driver-output-removed"}});
    }
}

void Driver::Impl::changed() noexcept {
    // From the first RETIRING to the write of `config_state` 1 of the new
    // generation, the figure the perf test gates (the lead's ruling on
    // slice 9).
    if (!change_.has_value() || config_ == nullptr) {
        return;
    }
    // A change that ends past its limit is late, also when no loop saw the
    // limit pass first (the committee on PR 265).
    check_late(applied_ns_);
    const std::int64_t took = applied_ns_ - change_->retiring_ns;
    log_removed(*config_);
    log(LogLevel::NOTICE, "generation changed",
        {{"MESSAGE_ID", "driver-generation-changed"},
         {"DURATION_MS", std::to_string(took / NS_PER_MS)},
         {"CONFIG_ID", running_id_},
         // Flat across changes: every queue is made once (D-213).
         {"LOG_QUEUES",
          std::to_string(logger_ != nullptr ? logger_->queues_made() : 0)}});
    change_.reset();
}

namespace {
// How often the main thread looks at a reload in progress: the hand-over
// waits for threads that answer within a boundary (reference 15.2: 2 s).
constexpr std::int64_t RELOAD_STEP_NS = 5'000'000;
// The command thread's bound to hold or take over a reload: it wakes at
// least once a second (command_thread.cpp), so three wakes.
constexpr std::int64_t COMMAND_RELOAD_LIMIT_NS = 3'000'000'000;
}  // namespace

void Driver::Impl::begin_reload(confstore::VersionNumber active,
                                const std::string& config_id,
                                Trigger trigger) noexcept {
    if (trigger != Trigger::RETRY) {
        // A reload, not a retry: its back-off and records start again.
        reload_backoff_ = 0;
        reload_passing_.clear();
    }
    try {
        reload_ = std::make_unique<LiveReload>();
        reload_->active = active;
        reload_->config_id = config_id;
        reload_->started_ns = scada::monotonic_ns();
        reload_->epoch = config_epoch_ + 1;
        active_at_load_ = active;
        // R1: the new `config_id`, state 0, while it is loaded aside.
        running_state_ = detail::ConfigState::LOADING;
        if (process_tags_.has_value() &&
            process_tags_->configuration(config_id_tag(config_id).value_or(0),
                                         running_state_)) {
            (void)scada_tag_notify(ctx_);
        }
        if (trigger != Trigger::RETRY) {
            // A retry is not logged again: `driver-load-retrying` said it
            // once (D-292).
            log(LogLevel::NOTICE, "reloading the configuration",
                {{"MESSAGE_ID", "driver-reload-loading"},
                 {"CONFIG_ID", config_id},
                 {"RUNNING_CONFIG_ID", running_id_},
                 {"TRIGGER", trigger_name(trigger)}});
        }
        detail::LoadRequest request{
            .store_dir = settings_.store_dir,
            .process = settings_.process,
            .config_hash = running_hash_,
            .zone_dir = settings_.zone_dir.empty()
                            ? std::string(zone_directory())
                            : settings_.zone_dir,
            .protocol = protocol_,
            .hal = hal_,
            .hold = settings_.load_hold,
            .open_hold = settings_.load_open_hold,
            .fault = settings_.load_fault};
        if (!loader_.begin(std::move(request)).ok()) {
            pass_reload(active, config_id, "the load could not be started");
        }
    } catch (const std::bad_alloc&) {
        pass_reload(active, config_id, "out of memory");
    }
}

void Driver::Impl::pass_reload(confstore::VersionNumber active,
                               const std::string& config_id,
                               std::string_view reason) noexcept {
    // Not a refusal (D-292; DI 12): the running configuration stays, and
    // `config_state` stays 0 with the new `config_id` (R1), so that the
    // observer counts no outcome; written again, since a reload through
    // the detach has not written it yet.
    running_state_ = detail::ConfigState::LOADING;
    if (process_tags_.has_value() &&
        process_tags_->configuration(config_id_tag(config_id).value_or(0),
                                     running_state_)) {
        (void)scada_tag_notify(ctx_);
    }
    // For `systemctl status`, as the start's retry says (the systems review
    // of PR 429); "running" again once no reload or retry is left
    // (poll_running).
    (void)status_text(RELOAD_RETRYING_STATUS);
    load_failed(reason, config_id);
    if (reason != reload_passing_) {
        log(LogLevel::NOTICE,
            "reload not applied now; retrying, the running configuration "
            "stays",
            {{"MESSAGE_ID", "driver-load-retrying"},
             {"CONFIG_ID", config_id},
             {"RUNNING_CONFIG_ID", running_id_},
             {"REASON", reason}});
        try {
            reload_passing_ = std::string(reason);
        } catch (const std::bad_alloc&) {
            reload_passing_.clear();
        }
    }
    reload_backoff_ = detail::next_backoff_ns(reload_backoff_);
    reload_retry_ =
        ReloadRetry{.active = active,
                    .due_ns = add(scada::monotonic_ns(), reload_backoff_)};
    // Not loaded again at the next look: only once the back-off ran out,
    // or for another `active`.
    active_at_load_ = active;
    reload_.reset();  // last: `config_id` may be the reload's own
}

void Driver::Impl::pass_or_refuse_reload(const Status& status) noexcept {
    if (detail::reload_failure_passes(status)) {
        pass_reload(reload_->active, reload_->config_id, status.message());
    } else {
        refuse_reload(status.message());
    }
}

void Driver::Impl::refuse_reload(std::string_view reason) noexcept {
    // The running configuration stays; the new one is refused (12): state
    // 2 with its `config_id`, logged at ERROR naming the running one.
    const std::string config_id =
        reload_ != nullptr ? reload_->config_id : std::string();
    running_state_ = detail::ConfigState::REFUSED;
    if (process_tags_.has_value() &&
        process_tags_->configuration(config_id_tag(config_id).value_or(0),
                                     running_state_)) {
        (void)scada_tag_notify(ctx_);
    }
    log(LogLevel::ERROR, "reload refused; the running configuration stays",
        {{"MESSAGE_ID", "driver-reload-refused"},
         {"CONFIG_ID", config_id},
         {"RUNNING_CONFIG_ID", running_id_},
         {"REASON", reason}});
    load_settled("refused");
    reload_.reset();  // last: `config_id` may be the reload's own
}

Status Driver::Impl::admit_loaded(
    const CompiledConfig* running,
    const detail::LoadResult& result) const noexcept {
    if (hal_ == nullptr || result.loaded.outcome != LoadOutcome::LOADED ||
        result.loaded.config == nullptr) {
        return {};
    }
    return hal_->admit(running, *result.loaded.config);
}

namespace {

// `loaded` refused for `why`, its configuration dropped; without memory for
// the reason, the refusal's own.
void refused_by(Loaded& loaded, const Status& why) noexcept {
    loaded.outcome = LoadOutcome::REFUSED;
    loaded.config.reset();
    try {
        loaded.reason = std::string(why.message());
    } catch (const std::bad_alloc&) {
        loaded.reason.clear();
    }
}

}  // namespace

void Driver::Impl::reload_loaded(detail::LoadResult result) noexcept {
    if (active_number() != reload_->active) {
        // A newer active came during the load (B2): this one is dropped,
        // and the next poll starts the newer one's.
        log(LogLevel::NOTICE, "load dropped: the active version moved",
            {{"MESSAGE_ID", "driver-load-dropped"},
             {"CONFIG_ID", reload_->config_id}});
        active_at_load_.reset();
        reload_.reset();
        return;
    }
    const std::string_view reason =
        result.loaded.reason.empty() ? std::string_view("the load failed")
                                     : std::string_view(result.loaded.reason);
    if (result.loaded.outcome == LoadOutcome::UNREADABLE) {
        // A failure that passes (D-213, D-292): tried again.
        pass_reload(reload_->active, reload_->config_id, reason);
        return;
    }
    if (result.loaded.outcome != LoadOutcome::LOADED ||
        result.loaded.config == nullptr) {
        refuse_reload(reason);
        return;
    }
    // The HAL's admission, before the plan and the build (DI 0.75): the
    // running configuration stays.
    if (const Status admitted = admit_loaded(config_, result); !admitted.ok()) {
        refuse_reload(admitted.message());
        return;
    }
    reload_->loaded_ns = scada::monotonic_ns();
    reload_->config = std::move(result.loaded.config);
    reload_->file_bytes = result.loaded.file_bytes;
    reload_->config_id = result.loaded.config_id;
    reload_->context = std::move(result.context);
    // An identical file, or one whose period alone changed, is a re-time:
    // no channel ends, nothing is written, orders in flight carry over (DI
    // 12's row of the scan period; 13.1; D-324). Every other change of
    // local I/O is handed over by a rebuild in place (D-404).
    if (identical_local_reload()) {
        const std::int64_t now = scada::monotonic_ns();
        // The record first, then the new version (13.4): after a crash
        // between the two the stop step still finds what applies. A write
        // that fails can pass, so the reload is tried again; the heartbeat
        // meanwhile records the running version again.
        if (!settings_.running_dir.empty() &&
            !record_running(reload_->config_id, now)) {
            pass_reload(reload_->active, reload_->config_id,
                        "the new version cannot be recorded for the stop step");
            return;
        }
        adopt_identical(now);
        return;
    }
    Result<ReloadPlan> plan = reload_plan(*config_, *reload_->config);
    if (!plan.ok()) {
        pass_or_refuse_reload(plan.status());
        return;
    }
    reload_->plan = std::move(plan).value();
    if (const std::optional<std::string>& refusal = reload_->plan.refusal;
        refusal.has_value()) {
        const std::string why = refusal.value();
        refuse_reload(why);
        return;
    }
    if (const std::optional<std::string_view> why =
            fallback_reason(reload_->plan)) {
        begin_fallback(*why);
        return;
    }
    const Status built = build_reload();
    if (!built.ok()) {
        pass_or_refuse_reload(built);
        return;
    }
    if (scan_) {
        const Status local = prepare_local_reload();
        if (!local.ok()) {
            pass_or_refuse_reload(local);
            return;
        }
    }
    const std::int64_t now = scada::monotonic_ns();
    reload_->built_ns = now;
    if (command_ && reload_->command) {
        const bool faulted =
            settings_.command_reload_fault && settings_.command_reload_fault();
        if (faulted || !command_->offer_reload(reload_->command)) {
            // An earlier reload not yet taken back, or a stop or a
            // generation change in progress (D-217): a failure that passes
            // (D-292), tried again after the back-off.
            pass_reload(reload_->active, reload_->config_id,
                        "the command thread refused the reload");
            return;
        }
        reload_->step = LiveReload::Step::HOLDING;
        reload_->deadline_ns = add(now, COMMAND_RELOAD_LIMIT_NS);
        return;
    }
    if (scan_) {
        begin_local_reload(now);
        return;
    }
    offer_workers(now);
}

namespace {

// The bounds of a local reload's sub-steps (C++'s condition 1): the ends
// of the outputs that go have LocalStop's own bound (its `step_end` answers
// once it passed); the pause, the joins and the rebuild each have a second
// more than the scan's stall limit.
constexpr std::int64_t LOCAL_END_BOUND_NS = 500'000'000;
constexpr std::int64_t LOCAL_STEP_SLACK_NS = 1'000'000'000;

// What each channel of `config` takes back of its own engine at a rollback
// (C++'s condition 6): all of its own, but those `reopened` say, which start
// as at a start. May throw std::bad_alloc.
template <class Reopened>
std::vector<detail::EngineCarry> own_carry(const CompiledConfig& config,
                                           const Reopened& reopened) {
    std::vector<detail::EngineCarry> carry(config.channels.size());
    for (std::uint32_t channel = 0; channel < config.channels.size();
         ++channel) {
        if (reopened(channel)) {
            continue;
        }
        const CompiledChannel& each = config.channels[channel];
        detail::EngineCarry& own = carry[channel];
        own.old_channel = channel;
        for (std::uint32_t device = 0; device < each.devices.size(); ++device) {
            own.old_devices.push_back(device);
            for (std::size_t point = 0;
                 point < each.devices[device].points.size(); ++point) {
                own.old_points.push_back(
                    static_cast<std::uint32_t>(own.old_points.size()));
            }
        }
    }
    return carry;
}

}  // namespace

Status Driver::Impl::prepare_local_reload() noexcept {
    LiveReload& reload = *reload_;
    if (hal_ == nullptr || owned_ == nullptr || config_ != owned_.get()) {
        return {StatusCode::FAILED_PRECONDITION,
                "local channels reload only from the store"};
    }
    try {
        // Step 0 (D-404): classified now, before any output ends.
        reload.local_end =
            detail::ChannelEnd{.every = false, .gone = {}, .handovers = {}};
        reload.local_end.gone = detail::gone_lines(
            *config_, *reload.config, *hal_, reload.local_end.handovers);
        reload.carry =
            detail::engine_carry(reload.plan, *config_, *reload.config);
        std::vector<OutputAt> staying = detail::served_outputs(*config_);
        std::erase_if(staying, [&reload](const OutputAt& place) {
            return std::ranges::find(reload.local_end.gone, place) !=
                   reload.local_end.gone.end();
        });
        reload.kept =
            std::make_unique<detail::KeptLines>(*hal_, *clock_, main_queue_);
        reload.kept->plan(*config_, staying);
    } catch (const std::bad_alloc&) {
        reload.kept.reset();
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
    return {};
}

void Driver::Impl::begin_local_reload(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    // Every order in flight is answered by the old engine's end, before the
    // scan pauses (C++'s condition 2).
    if (!scan_->begin_end(now, LOCAL_END_BOUND_NS, reload.local_end,
                          end_failures_)) {
        // No engine yet, or an end begun: the reload passes, tried again.
        withdraw_command_reload();
        pass_reload(reload.active, reload.config_id,
                    "the scan cannot end the outputs that go now");
        return;
    }
    // The ends took what they need of it: the lines each channel hands over
    // are the plan's now.
    reload.kept->correspond(std::move(reload.local_end.handovers));
    reload.step = LiveReload::Step::LOCAL_ENDING;
    reload.deadline_ns = add(now, LOCAL_END_BOUND_NS + LOCAL_STEP_SLACK_NS);
    log(LogLevel::INFO, "the local outputs that go end before the rebuild",
        {{"MESSAGE_ID", "io-reload-ending"},
         {"CONFIG_ID", reload.config_id},
         {"OUTPUTS_ENDING", std::to_string(reload.local_end.gone.size())}});
}

ChannelThread* Driver::Impl::settle_local_reload(std::int64_t until) noexcept {
    if (reload_ == nullptr || !scan_) {
        return nullptr;
    }
    if (reload_->step == LiveReload::Step::LOCAL_ENDING) {
        // The old engine still cycles: its end of the outputs that go gives
        // way to the stop's, which ends every output.
        scan_->abandon_end();
        reload_.reset();
        return nullptr;
    }
    settling_ = true;
    while (local_reloading()) {
        const std::int64_t now = scada::monotonic_ns();
        (void)scan_->poll(now, false);
        if (const std::optional<RunEnd> ended = reload_local(now);
            ended.has_value() || now >= until) {
            return workers_.empty() ? nullptr : workers_.front();
        }
        if (reload_ == nullptr) {
            return nullptr;  // rolled back: the old configuration runs
        }
        if (ctx_ != nullptr) {
            (void)beat();
        }
        pause_for(std::min(until - now, LOCAL_END_STEP_NS));
    }
    if (reload_ != nullptr && reload_->step == LiveReload::Step::HANDING) {
        finish_reload(scada::monotonic_ns());
    }
    return nullptr;
}

bool Driver::Impl::local_reloading() const noexcept {
    if (reload_ == nullptr) {
        return false;
    }
    const LiveReload::Step step = reload_->step;
    return step == LiveReload::Step::LOCAL_JOINING ||
           step == LiveReload::Step::LOCAL_REBUILDING;
}

bool Driver::Impl::held_at(DriverSettings::LocalHold place) const noexcept {
    return !settling_ && settings_.local_reload_hold &&
           settings_.local_reload_hold(place);
}

void Driver::Impl::log_local_step(bool& logged, std::string_view message,
                                  std::string_view message_id) noexcept {
    if (std::exchange(logged, true)) {
        return;
    }
    log(LogLevel::INFO, message,
        {{"MESSAGE_ID", message_id}, {"CONFIG_ID", reload_->config_id}});
}

std::optional<RunEnd> Driver::Impl::reload_local(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    ChannelThread* const scan = workers_.empty() ? nullptr : workers_.front();
    std::optional<RunEnd> ended;
    bool moved = false;
    switch (reload.step) {
        case LiveReload::Step::LOCAL_ENDING:
            moved = local_ending(now, scan);
            break;
        case LiveReload::Step::LOCAL_JOINING:
            if (scan_->paused()) {
                log_local_step(reload.paused_logged,
                               "the scan paused for the reload",
                               "io-reload-paused");
                if (held_at(DriverSettings::LocalHold::PAUSED)) {
                    return std::nullopt;  // tests only
                }
                return local_paused(now);
            }
            break;
        case LiveReload::Step::LOCAL_REBUILDING:
            if (local_rebuilding(now, scan, ended)) {
                return ended;
            }
            break;
        default:
            return std::nullopt;
    }
    if (!moved && now > reload.deadline_ns) {
        return reload_stalled(scan, "the scan thread");
    }
    return std::nullopt;
}

bool Driver::Impl::local_ending(std::int64_t now,
                                const ChannelThread* scan) noexcept {
    LiveReload& reload = *reload_;
    if (held_at(DriverSettings::LocalHold::ENDING)) {
        // Tests only: held, with no bound meanwhile.
        reload.deadline_ns = add(now, LOCAL_END_BOUND_NS + LOCAL_STEP_SLACK_NS);
        return true;
    }
    if (scan_->step_end(now) && scan_->pause()) {
        reload.step = LiveReload::Step::LOCAL_JOINING;
        reload.deadline_ns =
            add(now, (scan == nullptr ? 0 : scan->stall_limit_ns()) +
                         LOCAL_STEP_SLACK_NS);
        return true;
    }
    return false;
}

bool Driver::Impl::local_rebuilding(std::int64_t now, ChannelThread* scan,
                                    std::optional<RunEnd>& ended) noexcept {
    LiveReload& reload = *reload_;
    if (!scan_->rebuilding()) {
        log_local_step(reload.rebuilt_logged,
                       "the scan runs rebuilt for the reload",
                       "io-reload-rebuilt");
        if (!held_at(DriverSettings::LocalHold::REBUILT)) {
            ended = local_rebuilt(now);
        }
        return true;
    }
    if (scan != nullptr && scan->returned()) {
        // The rebuild failed on the scan thread (C++ (f)): the old sinks
        // published the stop, and no cycle carries the ends. The run ends
        // at once as the stall rule ends it; the stop step drives every
        // output of the record (D-404).
        log(LogLevel::ERROR, "the scan cannot be rebuilt for the reload",
            {{"MESSAGE_ID", "io-reload-rebuild-failed"},
             {"REASON", scan->failure().message()}});
        ended = reload_stalled(scan, "the scan's rebuild");
        return true;
    }
    return false;
}

std::optional<RunEnd> Driver::Impl::local_paused(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    // The record first (13.4; D-354): from here on the stop step finds the
    // new version, whose outputs the lines kept belong to. The ends above
    // ran under the old record.
    if ((!settings_.running_dir.empty() &&
         !record_running(reload.config_id, now)) ||
        (settings_.local_record_fault && settings_.local_record_fault())) {
        return roll_back_local(now);
    }
    return rebuild_local(now, *reload.config, reload.links, reload.epoch,
                         std::move(reload.carry));
}

std::optional<RunEnd> Driver::Impl::roll_back_local(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    withdraw_command_reload();
    reload.rolling_back = true;
    std::vector<detail::EngineCarry> carry;
    std::vector<detail::OrderLink*> links;
    try {
        reload.reopens.clear();
        for (const OutputAt& place : reload.local_end.gone) {
            if (std::ranges::find(reload.reopens, place.channel) ==
                reload.reopens.end()) {
                reload.reopens.push_back(place.channel);
            }
        }
        const auto reopened = [&reload](std::size_t channel) {
            return std::ranges::find(reload.reopens, channel) !=
                   reload.reopens.end();
        };
        // The running configuration's own lines: every one SAME.
        std::vector<detail::LineHandOver> handovers;
        (void)detail::gone_lines(*config_, *config_, *hal_, handovers);
        std::erase_if(handovers, [&](const detail::LineHandOver& each) {
            return reopened(each.old_channel);
        });
        std::vector<OutputAt> staying = detail::served_outputs(*config_);
        std::erase_if(staying, [&](const OutputAt& place) {
            return reopened(place.channel);
        });
        auto kept =
            std::make_unique<detail::KeptLines>(*hal_, *clock_, main_queue_);
        kept->plan(*config_, staying);
        kept->correspond(std::move(handovers));
        reload.kept = std::move(kept);
        carry = own_carry(*config_, reopened);
        links.reserve(links_.size());
        for (const std::unique_ptr<detail::OrderLink>& link : links_) {
            links.push_back(link.get());
        }
    } catch (const std::bad_alloc&) {
        return reload_stalled(workers_.front(), "the rollback of the reload");
    }
    return rebuild_local(now, *owned_, links, config_epoch_, std::move(carry));
}

std::optional<RunEnd> Driver::Impl::rebuild_local(
    std::int64_t now, CompiledConfig& target,
    std::span<detail::OrderLink* const> links, std::uint64_t epoch,
    std::vector<detail::EngineCarry> carry) noexcept {
    LiveReload& reload = *reload_;
    // The helpers joined, the lines that stay taken over with their levels
    // and seeds; then the end's journal, and every other channel closed.
    scan_->keep(*reload.kept);
    (void)scan_->finish_reload_end();
    reload.kept->hand_over(target);
    std::vector<detail::ScanBegin> begins;
    Status made{};
    try {
        auto* const thread =
            dynamic_cast<detail::ScanThread*>(workers_.front());
        if (thread == nullptr) {
            panic("local I/O's worker is not its scan thread");
        }
        made = scan_begins(target, thread->owner(), links, epoch, begins);
    } catch (const std::bad_alloc&) {
        made = {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
    if (made.ok()) {
        made = scan_->prepare_rebuild(target.channels);
    }
    if (made.ok()) {
        // Before the rebuilt scan's first cycle (D-404's step 5): each
        // channel held is handed over into the new opener's slot, or takes
        // the fallback and opens as a reopen, the seeds before the states
        // (hazard 5); a channel served with no state for a cycle would show
        // its points as not open.
        hand_kept_over(target,
                       reload.rolling_back
                           ? std::span<const std::size_t>(reload.reopens)
                           : std::span<const std::size_t>{});
        if (settings_.local_rebuild_fault && settings_.local_rebuild_fault()) {
            begins.clear();  // tests only: a build the scan thread fails
        }
        made = scan_->start_rebuild(
            target.channels, std::move(begins), std::move(carry),
            target.io_priority.value_or(0), nullptr, scan_grace_ns(target));
    }
    if (!made.ok()) {
        // The scan is paused with its lines given up: no way back but the
        // stall rule's (D-404, C++'s condition 6 covers the record only).
        log(LogLevel::ERROR, "the scan cannot be rebuilt for the reload",
            {{"MESSAGE_ID", "io-reload-rebuild-failed"},
             {"REASON", made.message()}});
        return reload_stalled(workers_.front(), "the scan's rebuild");
    }
    reload.step = LiveReload::Step::LOCAL_REBUILDING;
    reload.deadline_ns =
        add(now, workers_.front()->stall_limit_ns() + LOCAL_STEP_SLACK_NS);
    return std::nullopt;
}

void Driver::Impl::hand_kept_over(
    const CompiledConfig& target,
    std::span<const std::size_t> reopened) noexcept {
    LiveReload& reload = *reload_;
    detail::KeptLines& kept = *reload.kept;
    kept.reconfigure(target, handover_failures_);
    for (const std::size_t index : kept.reopens()) {
        scan_->reopen_next(index);
    }
    for (const std::size_t index : reopened) {
        scan_->reopen_next(index);
    }
    for (const detail::KeptLines::SeedAt& seeded : kept.take_seeds()) {
        scan_->seed(seeded.place, seeded.seed);
    }
    for (detail::KeptLines::Handed& handed : kept.take_handed()) {
        std::unique_ptr<HalChannelState> left =
            scan_->adopt_handed(handed.index, std::move(handed.state));
        if (left != nullptr && handed.index < target.channels.size()) {
            hal_->close_channel(target.channels[handed.index], *left);
        }
    }
    kept.close();
    reload.kept.reset();
}

std::optional<RunEnd> Driver::Impl::local_rebuilt(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    // The rebuilt scan runs, with the lines kept (`hand_kept_over`); its
    // opener opens the rest once `poll_local` lets it.
    if (reload.rolling_back) {
        (void)scan_->release_retired();
        log(LogLevel::ERROR,
            "the reload's record could not be written after its outputs "
            "ended: the running configuration is rebuilt, those outputs "
            "reopened",
            {{"MESSAGE_ID", "io-reload-rolled-back"},
             {"CONFIG_ID", reload.config_id},
             {"RUNNING_CONFIG_ID", running_id_},
             {"CHANNELS_REOPENED", std::to_string(reload.reopens.size())}});
        pass_reload(reload.active, reload.config_id,
                    "the new version cannot be recorded for the stop step");
        return std::nullopt;
    }
    const std::int64_t old_period_ns = scan_period_of(*config_);
    const std::int64_t new_period_ns = scan_period_of(*reload.config);
    if (new_period_ns != old_period_ns) {
        retime_scan(old_period_ns, new_period_ns);
    }
    // Counted as handed over (C++'s condition 4): the command thread is
    // released next, with no worker to wait for.
    reload.step = LiveReload::Step::HANDING;
    reload.deadline_ns = now;
    if (settling_) {
        // A stop: the command thread is stopped, its side withdrawn; the
        // stop adopts the reload itself (`settle_local_reload`).
        return std::nullopt;
    }
    return reload_handing(now);
}

Status Driver::Impl::build_reload() noexcept {
    LiveReload& reload = *reload_;
    const CompiledConfig& now = *reload.config;
    try {
        // Local channels: no worker per channel, and no hand-over (C++'s
        // condition 4); `reload_handing` then waits for none.
        reload.workers.assign(scan_ ? 0 : now.channels.size(), nullptr);
        reload.handovers.resize(scan_ ? 0 : now.channels.size());
        reload.links.assign(now.channels.size(), nullptr);
        for (const ChannelPlan& channel : reload.plan.channels) {
            // One worker per channel, but local I/O's one scan thread for
            // all of them (C++'s condition 4).
            const std::size_t old_channels =
                scan_ ? config_->channels.size() : workers_.size();
            if (channel.old_index >= old_channels ||
                channel.new_index >= now.channels.size()) {
                return {StatusCode::INVALID_ARGUMENT,
                        "the plan does not pair with the workers"};
            }
            const CompiledChannel& before =
                config_->channels[channel.old_index];
            const CompiledChannel& after = now.channels[channel.new_index];
            if (before.enabled != after.enabled) {
                // A channel enabled or disabled changes the worker's loop
                // (an engine or none): it goes through the detach and
                // reattach before this (`fallback_reason`; D-222).
                return {StatusCode::FAILED_PRECONDITION,
                        "a channel enabled or disabled is not reloaded live"};
            }
            if (!scan_) {
                reload.workers[channel.new_index] = workers_[channel.old_index];
            }
            if (channel.old_index < links_.size()) {
                reload.links[channel.new_index] =
                    links_[channel.old_index].get();
            }
        }
        for (std::size_t channel = 0; channel < now.channels.size() && !scan_;
             ++channel) {
            const Status built = build_handover(channel);
            if (!built.ok()) {
                return built;
            }
        }
        return build_command_reload();
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

Status Driver::Impl::build_handover(std::size_t channel) {
    LiveReload& reload = *reload_;
    const CompiledChannel& after = reload.config->channels[channel];
    const ChannelPlan* plan = nullptr;
    for (const ChannelPlan& each : reload.plan.channels) {
        if (each.new_index == channel) {
            plan = &each;
        }
    }
    ChannelThread* worker = reload.workers[channel];
    if (plan == nullptr || worker == nullptr) {
        return {StatusCode::INVALID_ARGUMENT, "no worker for a channel"};
    }
    auto handover = std::make_unique<detail::EngineHandover>();
    handover->epoch = reload.epoch;
    handover->channel = &after;
    Result<ChannelCarry> carry = channel_carry(
        reload.plan,
        static_cast<std::size_t>(&*plan - reload.plan.channels.data()),
        config_->channels[plan->old_index], after);
    if (!carry.ok()) {
        return carry.status();
    }
    handover->carry = std::move(carry).value();
    handover->caps = caps_of(after, *protocol_);
    handover->stall_limit_ns = stall_limit_ns(after, *protocol_);
    Status resolved = resolve(after, worker->owner(), handover->handles);
    if (!resolved.ok()) {
        return resolved;
    }
    handover->room = detail::pending_room(after, handover->caps,
                                          handover->handles.handles.size());
    SystemTagHandles system;
    resolved = resolve_system(after, worker->owner(), system);
    if (!resolved.ok()) {
        return resolved;
    }
    handover->system.emplace(ctx_, std::move(system));
    ProtocolThread& thread = protocol_of(*worker);
    handover->events.emplace(after, thread.log_queue(),
                             detail::LOG_LIMIT_PERIOD_NS,
                             detail::PROCESS_RECORDS_PER_PERIOD, &space_names_);
    if (after.enabled) {
        Transport* transport = thread.transport();
        if (plan->reconnect) {
            handover->transport = transport_of(after);
            if (handover->transport == nullptr) {
                return {StatusCode::INVALID_ARGUMENT,
                        "no transport for a reconnect"};
            }
            transport = handover->transport.get();
        }
        TagSink* sink = thread.sink();
        if (transport == nullptr || sink == nullptr) {
            return {StatusCode::FAILED_PRECONDITION,
                    "no running transport or tag writer"};
        }
        handover->engine = std::make_unique<ChannelEngine>(
            after, *protocol_, *transport, *clock_, *sink,
            std::span<const DeviceCaps>(handover->caps), false);
        if (!handover->engine->status().ok()) {
            return handover->engine->status();
        }
    }
    reload.handovers[channel] = std::move(handover);
    return {};
}

Status Driver::Impl::build_command_reload() noexcept {
    if (!command_) {
        return {};
    }
    LiveReload& reload = *reload_;
    const CompiledConfig& now = *reload.config;
    Result<CommandCarry> carry = command_carry(reload.plan, *config_, now);
    if (!carry.ok()) {
        return carry.status();
    }
    try {
        reload.command = command_->prepare_reload(
            now, reload.links, std::move(carry).value(), reload.epoch);
        for (std::uint32_t channel = 0; channel < now.channels.size();
             ++channel) {
            const CompiledChannel& compiled = now.channels[channel];
            for (std::uint32_t device = 0; device < compiled.devices.size();
                 ++device) {
                const CompiledDevice& owner = compiled.devices[device];
                for (std::uint32_t point = 0; point < owner.points.size();
                     ++point) {
                    // Local I/O's targets are scanned, as at the start:
                    // an input is read by the next cycle (13.2).
                    add_reload_target(
                        owner, detail::TargetRef{.channel = channel,
                                                 .device = device,
                                                 .point = point,
                                                 .scanned = scan_ != nullptr});
                }
            }
        }
        reload.capped = detail::capped_pending_writes(
            now, std::span<detail::OrderLink* const>(reload.links));
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
    return {};
}

void Driver::Impl::add_reload_target(const CompiledDevice& owner,
                                     detail::TargetRef target) {
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    if (scada_tag_resolve(
            ctx_, point_tag_name(owner, owner.points[target.point]).c_str(),
            &handle) != SCADA_OK) {
        return;
    }
    for (std::uint32_t output = 0; output < owner.outputs.size(); ++output) {
        if (owner.outputs[output].point == target.point) {
            target.output = output;
        }
    }
    reload_->command->add_target(handle, target);
    if (target.output == detail::NO_OUTPUT) {
        return;
    }
    const CompiledOutput& out = owner.outputs[target.output];
    // A new panel input is resolved here, before the swap; it reads as not
    // found, and fails closed, until it is there (R-23).
    reload_->command->add_output(
        out, detail::OutputHandles{.mode = read_handle(out.name + ".mode"),
                                   .panel = out.local_blocks_auto
                                                ? read_handle(out.panel_input)
                                                : SCADA_INVALID_HANDLE,
                                   .target = handle});
}

void Driver::Impl::offer_workers(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    std::int64_t limit = 0;
    for (std::size_t channel = 0; channel < reload.handovers.size();
         ++channel) {
        ChannelThread* worker = reload.workers[channel];
        // Either configuration's limit may hold while it hands over: the
        // larger of the two (the committee on PR 271).
        limit = std::max({limit, worker->stall_limit_ns(),
                          reload.handovers[channel]->stall_limit_ns});
        // The offer cannot be refused: a reload is offered only once the
        // one before was taken back (`finish_reload`).
        (void)protocol_of(*worker).offer(reload.handovers[channel]);
    }
    reload.step = LiveReload::Step::HANDING;
    reload.deadline_ns = add(now, limit);
    log(LogLevel::INFO, "reload offered to the workers",
        {{"MESSAGE_ID", "driver-reload-handing"},
         {"CONFIG_ID", reload.config_id},
         {"EPOCH", std::to_string(reload.epoch)},
         {"HELD_EPOCH",
          std::to_string(command_ ? command_->holding_epoch() : 0)}});
}

std::optional<RunEnd> Driver::Impl::reload_step(std::int64_t now) noexcept {
    const LiveReload& reload = *reload_;
    switch (reload.step) {
        case LiveReload::Step::LOADING: {
            std::optional<detail::LoadResult> result = loader_.take();
            if (result.has_value()) {
                reload_loaded(std::move(*result));
            }
            return std::nullopt;
        }
        case LiveReload::Step::HOLDING:
            if (command_->holding_epoch() == reload.epoch) {
                if (scan_) {
                    begin_local_reload(now);
                } else {
                    offer_workers(now);
                }
            } else if (now > reload.deadline_ns) {
                return reload_stalled(nullptr, "the command thread");
            }
            return std::nullopt;
        case LiveReload::Step::LOCAL_ENDING:
        case LiveReload::Step::LOCAL_JOINING:
        case LiveReload::Step::LOCAL_REBUILDING:
            return reload_local(now);
        case LiveReload::Step::HANDING:
            return reload_handing(now);
        case LiveReload::Step::RELEASING:
            if (command_->acknowledged_epoch() == reload.epoch) {
                finish_reload(now);
            } else if (now > reload.deadline_ns) {
                return reload_stalled(nullptr, "the command thread");
            }
            return std::nullopt;
    }
    return std::nullopt;
}

std::optional<RunEnd> Driver::Impl::reload_handing(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    ChannelThread* late = nullptr;
    for (ChannelThread* worker : reload.workers) {
        if (protocol_of(*worker).acknowledged_epoch() != reload.epoch) {
            late = worker;
        }
    }
    if (late != nullptr) {
        if (now > reload.deadline_ns) {
            return reload_stalled(late, "a worker");
        }
        return std::nullopt;
    }
    if (!reload.handed) {
        reload.handed = true;
        log(LogLevel::INFO, "every worker took the reload over",
            {{"MESSAGE_ID", "driver-reload-handed"},
             {"EPOCH", std::to_string(reload.epoch)}});
    }
    if (settings_.release_gate && !settings_.release_gate()) {
        // For tests only: the release waits, and so does its bound, which
        // starts at the release.
        return std::nullopt;
    }
    if (command_) {
        command_->release_reload();
        reload.step = LiveReload::Step::RELEASING;
        reload.deadline_ns = add(now, COMMAND_RELOAD_LIMIT_NS);
    } else {
        finish_reload(now);
    }
    return std::nullopt;
}

void Driver::Impl::log_applied(std::int64_t now) noexcept {
    const LiveReload& reload = *reload_;
    std::size_t live = 0;
    std::size_t reset = 0;
    std::size_t reconnect = 0;
    for (const ChannelPlan& channel : reload.plan.channels) {
        reconnect += channel.reconnect ? 1 : 0;
        for (const DevicePlan& device : channel.devices) {
            reset +=
                device.reset || device.enable != EnableChange::NONE ? 1 : 0;
            live += device.live ? 1 : 0;
        }
    }
    std::size_t ended = 0;
    for (const OutputPlan& output : reload.plan.outputs) {
        ended += output.ends ? 1 : 0;
    }
    log(LogLevel::NOTICE, "configuration reloaded",
        {{"MESSAGE_ID", "driver-reload-applied"},
         {"CONFIG_ID", running_id_},
         {"DURATION_MS", std::to_string((now - reload.started_ns) / NS_PER_MS)},
         {"LOAD_MS",
          std::to_string((reload.loaded_ns - reload.started_ns) / NS_PER_MS)},
         {"BUILD_MS",
          std::to_string((reload.built_ns - reload.loaded_ns) / NS_PER_MS)},
         {"DEVICES_LIVE", std::to_string(live)},
         {"DEVICES_RESET", std::to_string(reset)},
         {"CHANNELS_RECONNECTED", std::to_string(reconnect)},
         {"OUTPUTS_ENDED", std::to_string(ended)}});
    for (const detail::CappedPendingWrites& capped : reload.capped) {
        log(LogLevel::NOTICE,
            "max_pending_writes raised to " + std::to_string(capped.wanted) +
                "; capacity " + std::to_string(capped.capacity) +
                " until restart",
            {{"MESSAGE_ID", "driver-pending-writes-capped"},
             {"CHANNEL", config_->channels[capped.channel].name}});
    }
    if (settings_.served) {
        settings_.served();
    }
}

bool Driver::Impl::identical_local_reload() const noexcept {
    if (!scan_ || config_ == nullptr || reload_ == nullptr ||
        reload_->config == nullptr) {
        return false;
    }
    const std::optional<Sha256Digest>& running = config_->expanded_identity;
    const std::optional<Sha256Digest>& loaded =
        reload_->config->expanded_identity;
    return running.has_value() && loaded.has_value() && *running == *loaded;
}

void Driver::Impl::adopt_identical(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    const std::int64_t old_period_ns = scan_period_of(*config_);
    const std::int64_t new_period_ns = scan_period_of(*reload.config);
    // As `config_id` below: a later start from the kept configuration (D-213)
    // scans at the new version's period. Only the main thread reads it.
    if (owned_) {
        owned_->scan_period_ns = reload.config->scan_period_ns;
    }
    reload.config.reset();  // never `config_`: the engine points into it
    if (new_period_ns != old_period_ns) {
        retime_scan(old_period_ns, new_period_ns);
    }
    reload.built_ns = reload.loaded_ns;
    // The running configuration is the new version's now: its own
    // `config_id` says so, or a later generation change could not reuse it
    // (`reusable` compares it with the store's; D-213, the C++ review of
    // PR 500). Written on the main thread, and safe while the scan runs:
    // only the main thread reads a running configuration's `config_id`
    // (the loader thread sets it on a configuration it is still building,
    // and the channel threads never read it). The `config_hash` and the
    // identity are already the same, by the comparison that led here.
    if (owned_) {
        owned_->config_id = reload.config_id;
    }
    adopt_applied(now);
}

std::int64_t Driver::Impl::scan_period_of(
    const CompiledConfig& config) const noexcept {
    return settings_.scan_period_ns.value_or(
        config.scan_period_ns.value_or(DEFAULT_SCAN_PERIOD_NS));
}

void Driver::Impl::retime_scan(std::int64_t old_period_ns,
                               std::int64_t new_period_ns) noexcept {
    for (ChannelThread* const worker : workers_) {
        if (!detail::ScanRunner::retime(*worker, new_period_ns).ok()) {
            // Every worker of a Driver with a Hal is a scan thread, and the
            // loader checked the period.
            panic("a re-time of a thread that is no scan thread");
        }
    }
    log(LogLevel::NOTICE, "the scan period changed",
        {{"MESSAGE_ID", "io-scan-retimed"},
         {"OLD_PERIOD_NS", std::to_string(old_period_ns)},
         {"NEW_PERIOD_NS", std::to_string(new_period_ns)}});
}

void Driver::Impl::adopt_applied(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    running_id_ = reload.config_id;
    running_context_ = std::move(reload.context);
    running_bytes_ = reload.file_bytes;
    running_state_ = detail::ConfigState::APPLIED;
    if (process_tags_.has_value() &&
        process_tags_->configuration(config_id_tag(running_id_).value_or(0),
                                     running_state_)) {
        (void)scada_tag_notify(ctx_);
    }
    log_applied(now);
    reload_.reset();
    load_settled("applied");
    // At once, not at the next poll up to 5 s later (the C++ review of
    // PR 429; D-320).
    show_running_when_settled();
    // An active that moved during the hand-over was not recorded: it is
    // looked at now, as by the next poll (the committee on PR 271). The
    // state just written is this `config_id`'s own; the poll writes the
    // next one.
    if (active_number() != active_at_load_) {
        poll_running(Trigger::AFTER_RELOAD);
    }
}

void Driver::Impl::finish_reload(std::int64_t now) noexcept {
    LiveReload& reload = *reload_;
    // Every thread acknowledged: what they handed back is freed first (it
    // borrows the old configuration), then the old configuration.
    for (ChannelThread* worker : reload.workers) {
        // A reconnect's old transport comes back closed: its worker closed
        // it before its new engine's first step (D-218).
        const std::unique_ptr<detail::EngineHandover> retired =
            protocol_of(*worker).take_retired();
    }
    std::unique_ptr<detail::CommandReload> retired_command;
    if (command_) {
        retired_command = command_->take_retired();
    }
    // The threads and links in the new configuration's channel order.
    std::vector<std::unique_ptr<detail::OrderLink>> links(links_.size());
    for (const ChannelPlan& channel : reload.plan.channels) {
        if (channel.old_index < links_.size() &&
            channel.new_index < links.size()) {
            links[channel.new_index] = std::move(links_[channel.old_index]);
        }
    }
    links_.swap(links);
    if (scan_) {
        // One scan thread, rebuilt in place: what its rebuild retired (the
        // old engine, opener and set, which borrow the old configuration)
        // is freed before that configuration.
        (void)scan_->release_retired();
    } else {
        workers_.swap(reload.workers);
    }
    // The watch keeps its records by position, and the workers are in the
    // new channel order now: it starts again (the committee on PR 271).
    watch_.start(workers_.size(), now);
    retired_command.reset();
    owned_.swap(reload.config);
    config_ = owned_.get();
    reload.config.reset();  // the old configuration
    ++config_epoch_;
    adopt_applied(now);
}

RunEnd Driver::Impl::reload_stalled(ChannelThread* worker,
                                    std::string_view what) noexcept {
    // The lead's C: no partial rollback. Logged naming the thread, the
    // epoch and both configurations, then a stall as any other: the
    // service manager restarts the process, which loads the active (new)
    // configuration.
    log(LogLevel::ERROR, "reload not acknowledged; restarting",
        {{"MESSAGE_ID", "driver-reload-stalled"},
         {"THREAD", worker != nullptr ? "channel " + worker->channel().name
                                      : std::string(what)},
         {"EPOCH", std::to_string(reload_->epoch)},
         {"CONFIG_ID", reload_->config_id},
         {"RUNNING_CONFIG_ID", running_id_}});
    if (worker == nullptr) {
        // The command thread itself did not answer: it is neither stopped
        // nor joined, and the process ends without destroying anything.
        return after_stall(nullptr);
    }
    // A worker: the command thread is stopped first, then its side of the
    // reload, never adopted, is withdrawn (the committee on PR 271).
    if (command_) {
        command_->stop();
    }
    withdraw_command_reload();
    return after_stall(worker);
}

void Driver::Impl::withdraw_command_reload() noexcept {
    // An offer not yet released is withdrawn: the command thread keeps its
    // running core and is not held through a stop or a generation change,
    // where it adopts nothing and so would never acknowledge (D-217, D-218).
    // Released, it is the thread's: a withdraw returns nothing.
    if (command_) {
        const std::unique_ptr<detail::CommandReload> withdrawn =
            command_->withdraw_reload();
    }
}

void Driver::Impl::drop_reload() noexcept {
    reload_retry_.reset();  // the next generation loads its own
    if (reload_ == nullptr) {
        return;
    }
    if (reload_->step == LiveReload::Step::LOADING) {
        // The load in flight is the generation change's to discard.
        stale_load_ = loader_.busy();
        reload_.reset();
    }
    // A hand-over in progress: its new configuration may be some threads'
    // already; `release` frees it once they are gone.
}

std::optional<std::string_view> Driver::Impl::fallback_reason(
    const ReloadPlan& plan) noexcept {
    // Local channels reload live too (D-404, superseding D-324): only these
    // go through the detach, as for a protocol worker.
    for (const ChannelPlan& channel : plan.channels) {
        if (channel.enable != EnableChange::NONE) {
            return "a channel enabled or disabled";
        }
        // Its outputs end as at a stop of the writer (8.13.1, 12; D-355).
        const CompiledChannel& old = config_->channels[channel.old_index];
        if (std::ranges::any_of(
                channel.devices, [&old](const DevicePlan& device) {
                    return device.enable == EnableChange::DISABLED &&
                           !old.devices[device.old_index].outputs.empty();
                })) {
            return "a device with outputs disabled";
        }
    }
    return std::nullopt;
}

void Driver::Impl::begin_fallback(std::string_view reason) noexcept {
    if (const detail::HoldVerdict hold = hold_running(); !hold.held) {
        if (hold.passes) {
            pass_reload(reload_->active, reload_->config_id, hold.reason);
        } else {
            refuse_reload(hold.reason);
        }
        return;
    }
    LiveReload& reload = *reload_;
    try {
        detail::LoadResult result =
            loaded_result(std::move(reload.config), std::move(reload.context),
                          reload.file_bytes);
        fallback_id_ = result.loaded.config_id;
        fallback_ = std::move(result);
    } catch (const std::bad_alloc&) {
        held_running_.reset();  // nothing goes through the detach
        pass_reload(reload.active, reload.config_id, "out of memory");
        return;
    }
    fallback_started_ns_ = reload.started_ns;
    fallback_due_ = true;
    log(LogLevel::NOTICE,
        "reload through a detach and reattach; selections end and queued "
        "requests are aborted",
        {{"MESSAGE_ID", "driver-reload-fallback"},
         {"CONFIG_ID", fallback_id_},
         {"RUNNING_CONFIG_ID", running_id_},
         {"REASON", reason}});
    reload_.reset();
}

std::optional<detail::LoadResult> Driver::Impl::take_fallback() noexcept {
    // The memory bound: the usual load, of the generation's version. A
    // generation changed meanwhile ends the reload as a generation change:
    // the held file released, no recovery, no FALLBACK=1 apply (the
    // committee on PR 277).
    if (std::exchange(fallback_memory_, false)) {
        try {
            const Result<std::string> hash = generation_hash(ctx_);
            if (!hash.ok() || hash.value() != running_hash_) {
                drop_fallback("the generation changed");
            }
        } catch (const std::bad_alloc&) {
            drop_fallback("no memory");
        }
        return std::nullopt;
    }
    if (!fallback_.has_value()) {
        return std::nullopt;
    }
    try {
        const Result<std::string> hash = generation_hash(ctx_);
        // Kept whenever the generation is still its own, even if `active`
        // moved meanwhile: the newer version is a reload of its own once
        // this one runs (the committee on PR 274).
        if (!hash.ok() || hash.value() != fallback_->loaded.config_hash) {
            drop_fallback("the generation changed");
            return std::nullopt;
        }
    } catch (const std::bad_alloc&) {
        drop_fallback("no memory");
        return std::nullopt;
    }
    active_at_load_ = fallback_->context.version;
    std::optional<detail::LoadResult> taken = std::move(fallback_);
    fallback_.reset();
    return taken;
}

void Driver::Impl::drop_fallback(std::string_view reason) noexcept {
    if (!fallback_.has_value() && fallback_started_ns_ == 0) {
        return;
    }
    fallback_.reset();
    fallback_started_ns_ = 0;
    fallback_due_ = false;
    fallback_memory_ = false;
    // Of the generation left: nothing to go back to.
    held_running_.reset();
    recovering_ = false;
    recover_after_attach_ = false;
    retry_after_attach_ = false;
    log(LogLevel::NOTICE, "load dropped: the reload is loaded again",
        {{"MESSAGE_ID", "driver-load-dropped"},
         {"CONFIG_ID", fallback_id_},
         {"REASON", reason}});
}

void Driver::Impl::fallback_applied() noexcept {
    if (fallback_started_ns_ == 0) {
        return;
    }
    log(LogLevel::NOTICE, "configuration reloaded",
        {{"MESSAGE_ID", "driver-reload-applied"},
         {"CONFIG_ID", running_id_},
         {"DURATION_MS",
          std::to_string((applied_ns_ - fallback_started_ns_) / NS_PER_MS)},
         {"FALLBACK", "1"}});
    fallback_started_ns_ = 0;
    // A version activated during the detach is looked at next, as after a
    // live reload that deferred it (D-218).
    look_after_fallback_ = active_number() != active_at_load_;
}

void Driver::Impl::begin_reload_of(const confstore::Store& store,
                                   const confstore::Version& version,
                                   Trigger trigger) {
    std::uint64_t bytes = running_bytes_;
    // The new file's size, from the file the load will read; one that
    // cannot be opened now is the load's to report.
    if (Result<HeldFile> held =
            hold_version_file(store, version.number, settings_.process);
        held.ok()) {
        bytes += held.value().bytes;
        if (bytes >= settings_.reload_fallback_bytes) {
            begin_memory_fallback(version.number, version.meta.config_id,
                                  trigger, bytes);
            return;
        }
    }
    begin_reload(version.number, version.meta.config_id, trigger);
}

void Driver::Impl::begin_memory_fallback(confstore::VersionNumber active,
                                         const std::string& config_id,
                                         Trigger trigger,
                                         std::uint64_t bytes) noexcept {
    active_at_load_ = active;
    if (trigger != Trigger::RETRY) {
        reload_backoff_ = 0;
        reload_passing_.clear();
        log(LogLevel::NOTICE, "reloading the configuration",
            {{"MESSAGE_ID", "driver-reload-loading"},
             {"CONFIG_ID", config_id},
             {"RUNNING_CONFIG_ID", running_id_},
             {"TRIGGER", trigger_name(trigger)}});
    }
    if (const detail::HoldVerdict hold = hold_running(); !hold.held) {
        if (hold.passes) {
            // Before anything stops: tried again after the back-off.
            pass_reload(active, config_id, hold.reason);
            return;
        }
        // Refused before anything stops: the running configuration stays.
        running_state_ = detail::ConfigState::REFUSED;
        if (process_tags_.has_value() &&
            process_tags_->configuration(config_id_tag(config_id).value_or(0),
                                         running_state_)) {
            (void)scada_tag_notify(ctx_);
        }
        log(LogLevel::ERROR, "reload refused; the running configuration stays",
            {{"MESSAGE_ID", "driver-reload-refused"},
             {"CONFIG_ID", config_id},
             {"RUNNING_CONFIG_ID", running_id_},
             {"REASON", hold.reason}});
        load_settled("refused");
        return;
    }
    try {
        fallback_id_ = config_id;
    } catch (const std::bad_alloc&) {
        fallback_id_.clear();
    }
    fallback_memory_ = true;
    fallback_started_ns_ = scada::monotonic_ns();
    fallback_due_ = true;
    log(LogLevel::NOTICE,
        "reload through a detach and reattach; selections end and queued "
        "requests are aborted",
        {{"MESSAGE_ID", "driver-reload-fallback"},
         {"CONFIG_ID", config_id},
         {"RUNNING_CONFIG_ID", running_id_},
         {"REASON", "the two configurations together reach the memory bound"},
         {"BYTES", std::to_string(bytes)},
         {"BOUND_BYTES", std::to_string(settings_.reload_fallback_bytes)}});
}

detail::HoldVerdict Driver::Impl::hold_running() noexcept {
    using Fault = DriverSettings::HoldFault;
    const Fault fault =
        settings_.hold_fault ? settings_.hold_fault() : Fault::NONE;
    const Status out_of_memory{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    if (fault == Fault::MEMORY) {
        return detail::hold_verdict(Status{}, out_of_memory, false);
    }
    if (fault == Fault::IO) {
        return detail::hold_verdict(
            Status{}, Status{StatusCode::IO_ERROR, "I/O error (test)"}, false);
    }
    try {
        const auto open_store = [this, fault]() -> Result<confstore::Store> {
            if (fault == Fault::STORE) {
                return Status{StatusCode::IO_ERROR, "store I/O error (test)"};
            }
            if (fault == Fault::STORE_MISSING) {
                return confstore::Store::open(settings_.store_dir +
                                              "/no-such-store (test)");
            }
            return confstore::Store::open(settings_.store_dir);
        };
        const Result<confstore::Store> store = open_store();
        if (!store.ok()) {
            return detail::hold_verdict(store.status(), Status{}, false);
        }
        Result<HeldFile> held = hold_version_file(
            store.value(), running_context_.version, settings_.process);
        if (!held.ok()) {
            return detail::hold_verdict(Status{}, held.status(), false);
        }
        const detail::HoldVerdict verdict = detail::hold_verdict(
            Status{}, Status{},
            fault != Fault::OTHER_ID && held.value().config_id == running_id_);
        if (!verdict.held) {
            return verdict;
        }
        held_running_ =
            std::make_shared<const HeldFile>(std::move(held).value());
        recovering_ = false;
        return verdict;
    } catch (const std::bad_alloc&) {
        return detail::hold_verdict(Status{}, out_of_memory, false);
    }
}

void Driver::Impl::start_recovery(std::string_view why, bool passes) noexcept {
    const std::string refused_id = fallback_id_;
    recovering_ = true;
    fallback_started_ns_ = 0;
    if (passes) {
        // The owner's ruling 11B on #301 (D-292): a failure that passes
        // behind the memory bound's detach is not a refusal, and is not
        // retried, which would detach again at every back-off. State 0
        // with the new `config_id`, one NOTICE, the running configuration
        // again; tried again when `active` moves or at the next start.
        if (process_tags_.has_value() &&
            process_tags_->configuration(config_id_tag(refused_id).value_or(0),
                                         detail::ConfigState::LOADING)) {
            (void)scada_tag_notify(ctx_);
        }
        log(LogLevel::NOTICE,
            "reload not applied after the detach; tried again when the "
            "active version moves",
            {{"MESSAGE_ID", "driver-reload-not-applied"},
             {"CONFIG_ID", refused_id},
             {"RUNNING_CONFIG_ID", held_running_->config_id},
             {"REASON", why},
             {"FALLBACK", "1"}});
        // The episode lasts until `active` moves: the recovery applies the
        // running configuration, not this one (D-320, Q3).
        load_failed(why, refused_id);
        failing_until_moved_ = true;
    } else {
        if (process_tags_.has_value() &&
            process_tags_->configuration(config_id_tag(refused_id).value_or(0),
                                         detail::ConfigState::REFUSED)) {
            (void)scada_tag_notify(ctx_);
        }
        log(LogLevel::ERROR, "reload refused after the detach",
            {{"MESSAGE_ID", "driver-reload-refused"},
             {"CONFIG_ID", refused_id},
             {"RUNNING_CONFIG_ID", held_running_->config_id},
             {"REASON", why},
             {"FALLBACK", "1"}});
        load_settled("refused");
    }
    log(LogLevel::NOTICE, "loading the running configuration again",
        {{"MESSAGE_ID", "driver-reload-recovering"},
         {"CONFIG_ID", held_running_->config_id}});
    // The refused version is not loaded again until `active` moves:
    // `active_at_load_` keeps its number, set when its load began (or at
    // the enable fallback's). A version activated since is loaded next, so
    // `active` is not read again here (the committee on PR 277).
    if (const Status begun = begin_held_load(); !begun.ok()) {
        log(LogLevel::ERROR, "the running configuration cannot be loaded",
            {{"MESSAGE_ID", "driver-reload-recovery-failed"},
             {"CONFIG_ID", held_running_->config_id},
             {"REASON", begun.message()}});
        recovering_ = false;
        held_running_.reset();
        backoff_ = detail::next_backoff_ns(backoff_);
        next_try_ = add(scada::monotonic_ns(), backoff_);
        wait_in(StorePhase::RETRYING);
    }
}

Status Driver::Impl::begin_held_load() noexcept {
    try {
        detail::LoadRequest request{
            .store_dir = settings_.store_dir,
            .process = settings_.process,
            .config_hash = held_running_->config_hash,
            .zone_dir = settings_.zone_dir.empty()
                            ? std::string(zone_directory())
                            : settings_.zone_dir,
            .protocol = protocol_,
            .hal = hal_,
            .hold = settings_.load_hold,
            .open_hold = settings_.load_open_hold,
            .fault = settings_.load_fault,
            .held = held_running_};
        store_phase_ = StorePhase::LOADING;
        return loader_.begin(std::move(request));
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

void Driver::Impl::reload_settled() noexcept {
    // Released before any record of the outcome, which a reader may act on.
    held_running_.reset();
    if (recovering_) {
        log(LogLevel::NOTICE, "the running configuration runs again",
            {{"MESSAGE_ID", "driver-reload-recovered"},
             {"CONFIG_ID", running_id_}});
        recovering_ = false;
    }
}

std::string_view Driver::Impl::trigger_name(Trigger trigger) noexcept {
    switch (trigger) {
        case Trigger::WATCH:
            return "watch";
        case Trigger::POLL:
            return "poll";
        case Trigger::AFTER_RELOAD:
            return "after-reload";
        case Trigger::RETRY:
            return "retry";
    }
    return "poll";
}

std::optional<Driver::Impl::LoopEnd> Driver::Impl::between_beats(
    std::int64_t now) noexcept {
    if (reload_ != nullptr) {
        if (const std::optional<RunEnd> end = reload_step(now);
            end.has_value()) {
            return LoopEnd{.end = end};
        }
    } else if (reload_retry_.has_value() && now >= reload_retry_->due_ns) {
        poll_running(Trigger::RETRY);
    }
    if (fallback_or_look()) {
        return LoopEnd{};
    }
    return std::nullopt;
}

bool Driver::Impl::fallback_or_look() noexcept {
    if (std::exchange(fallback_due_, false)) {
        return true;
    }
    if (std::exchange(look_after_fallback_, false)) {
        poll_running(Trigger::AFTER_RELOAD);
    }
    if (std::exchange(watch_look_, false) && from_store_) {
        // Logged as the store loop logs it: a look that finds `active`
        // unchanged leaves no other record (the committee on PR 277).
        log(LogLevel::INFO, "the active version is looked at now",
            {{"MESSAGE_ID", "driver-store-look"}, {"TRIGGER", "watch"}});
        poll_running(Trigger::WATCH);
    }
    return false;
}

void Driver::Impl::open_watch() noexcept {
    if (active_watch_.fd() >= 0) {
        return;
    }
    try {
        Result<detail::ActiveWatch> watch =
            detail::ActiveWatch::open(settings_.store_dir);
        if (watch.ok()) {
            active_watch_ = std::move(watch).value();
            if (std::exchange(watch_warned_, false)) {
                log(LogLevel::NOTICE, "the store is watched again",
                    {{"MESSAGE_ID", "driver-watch-restored"}});
            }
            return;
        }
        // Once per loss: tried again at each 5 s look.
        if (!std::exchange(watch_warned_, true)) {
            log(LogLevel::WARNING,
                "the store cannot be watched; its active version is read "
                "every 5 s",
                {{"MESSAGE_ID", "driver-watch-unavailable"},
                 {"REASON", watch.status().message()}});
        }
    } catch (const std::bad_alloc&) {
        return;  // the poll alone serves
    }
}

void Driver::Impl::watch_lost() noexcept {
    if (active_watch_.fd() >= 0 || std::exchange(watch_warned_, true)) {
        return;
    }
    log(LogLevel::WARNING,
        "the store's directory could not be watched again; its active "
        "version is read every 5 s until it can",
        {{"MESSAGE_ID", "driver-watch-unavailable"},
         {"REASON", "the watch could not be set up again"}});
}

bool Driver::Impl::take_reload_retry(confstore::VersionNumber active,
                                     Trigger& trigger) noexcept {
    if (reload_ != nullptr || !reload_retry_.has_value()) {
        return true;
    }
    // A reload whose load failed for a reason that passes (D-292).
    if (active == reload_retry_->active) {
        if (scada::monotonic_ns() < reload_retry_->due_ns ||
            (settings_.retry_gate && !settings_.retry_gate())) {
            return false;
        }
        active_at_load_.reset();  // due: loaded again
        trigger = Trigger::RETRY;
    } else {
        // Another version is active: it is loaded now, as a reload of its
        // own, and the one tried is not tried again (B2).
        log(LogLevel::NOTICE, "retry dropped: the active version moved",
            {{"MESSAGE_ID", "driver-load-dropped"},
             {"VERSION", std::to_string(reload_retry_->active)}});
    }
    reload_retry_.reset();
    return true;
}

void Driver::Impl::poll_running(Trigger trigger) noexcept {
    show_running_when_settled();  // a retried reload has ended
    // DI 10, Q2: an `active` of another hash is the next generation's:
    // `config_state` 3, the old `config_id` kept; one of the `config_id`
    // running (the link switched back) is 1 again. One of the same hash
    // under another `config_id` is a reload (D-218, D-222).
    const std::optional<confstore::VersionNumber> active = active_number();
    if (!active.has_value()) {
        return;
    }
    if (!take_reload_retry(*active, trigger)) {
        return;  // a retry not due yet
    }
    if (active == active_at_load_) {
        return;
    }
    if (reload_ != nullptr) {
        // A newer active during a reload is not recorded: a load in flight
        // drops itself when it sees it (B2), and a hand-over re-checks the
        // active once applied (the committee on PR 271).
        if (reload_->step != LiveReload::Step::LOADING && !reload_->deferred) {
            reload_->deferred = true;
            log(LogLevel::NOTICE,
                "the active version moved during the reload; looked at "
                "once it is applied",
                {{"MESSAGE_ID", "driver-reload-deferred"},
                 {"CONFIG_ID", reload_->config_id},
                 {"VERSION", std::to_string(*active)}});
        }
        return;
    }
    detail::ConfigState state = running_state_;
    try {
        const Result<confstore::Store> store =
            confstore::Store::open(settings_.store_dir);
        if (!store.ok()) {
            return;
        }
        const Result<confstore::Version> version =
            store.value().open_version(*active);
        if (!version.ok()) {
            return;
        }
        if (version.value().meta.config_id == running_id_) {
            state = detail::ConfigState::APPLIED;
        } else if (version.value().meta.config_hash != running_hash_) {
            state = detail::ConfigState::OLD;
        } else if (!workers_.empty()) {
            // The same tag set under another `config_id`: a reload (DI 12;
            // D-218, D-223).
            begin_reload_of(store.value(), version.value(), trigger);
            return;
        }
    } catch (const std::bad_alloc&) {
        return;
    }
    active_at_load_ = active;
    if (state == running_state_) {
        return;
    }
    running_state_ = state;
    if (process_tags_.has_value() &&
        process_tags_->configuration(config_id_tag(running_id_).value_or(0),
                                     state)) {
        (void)scada_tag_notify(ctx_);
    }
    log(LogLevel::NOTICE,
        state == detail::ConfigState::OLD
            ? "running the old configuration, waiting for the generation "
              "change"
            : "running the active configuration",
        {{"MESSAGE_ID", "driver-config-state"},
         {"CONFIG_STATE", std::to_string(static_cast<int>(state))},
         {"VERSION", std::to_string(*active)}});
}

bool Driver::Impl::release() noexcept {
    stop_all();
    const std::int64_t until = add(scada::monotonic_ns(), STOP_BUDGET_NS);
    while (!all_joined()) {
        if (scada::monotonic_ns() >= until) {
            return false;
        }
        pause_for(settings_.heartbeat_period_ns);
    }
    collect_kept();
    keep_lines();
    if (!close_local()) {
        // A helper given up on at a channel end (D-359): no next generation
        // starts; the run ends as a stall.
        return false;
    }
    workers_.clear();
    writers_.clear();
    // A start the generation's retirement cut short (item 2 of the review
    // of PR 254): the command thread was made, never started, and borrows
    // the links; the configuration goes with them.
    if (command_) {
        answers_base_ += command_->answers_dropped();
        stale_base_ += command_->stale_outcomes();
    }
    command_.reset();
    links_.clear();
    // A reload cut short by the generation change: its new configuration
    // is no thread's any more.
    reload_.reset();
    watched_.clear();
    logged_refused_.clear();
    config_ = nullptr;
    if (kept_lines_ && owned_) {
        // The configuration the lines are held with, theirs from now on.
        kept_lines_->own(std::move(owned_));
        if (change_.has_value() && change_->late) {
            kept_lines_->limit_passed_before();
        }
    } else if (change_.has_value() && owned_) {
        // Kept only until the new generation's `config_hash` is read,
        // before any load (`reuse_kept`; D-213).
        kept_ = std::move(owned_);
        kept_context_ = running_context_;
        kept_bytes_ = running_bytes_;
    }
    owned_.reset();
    running_state_ = detail::ConfigState::LOADING;
    process_tags_.reset();
    process_owner_.reset();
    if (ctx_ != nullptr) {
        scada_tag_detach(ctx_);
        ctx_ = nullptr;
    }
    log(LogLevel::NOTICE, "detached; attaching again",
        {{"MESSAGE_ID", "driver-reattach"}});
    return true;
}

void Driver::Impl::wait_in(StorePhase phase) noexcept {
    store_phase_ = phase;
    close_kept();
}

void Driver::Impl::collect_kept() noexcept {
    if (scan_) {
        return;  // a local channel keeps no connection
    }
    for (ChannelThread* worker : workers_) {
        KeptState counts;
        std::unique_ptr<Transport> transport =
            protocol_of(*worker).take_kept(counts);
        if (transport == nullptr) {
            continue;
        }
        try {
            kept_connections_.push_back(
                {.channel = worker->channel().name,
                 .reset = worker->channel().digests.reset,
                 .transport = std::move(transport),
                 .counts = counts});
        } catch (const std::bad_alloc&) {
            // Not kept: the connection went with the entry not added, its
            // descriptor closed as at a stop.
            log(LogLevel::WARNING, "connection not kept: no memory",
                {{"MESSAGE_ID", "driver-connection-not-kept"},
                 {"CHANNEL", worker->channel().name}});
        }
    }
}

void Driver::Impl::close_kept() noexcept {
    for (KeptConnection& kept : kept_connections_) {
        kept.transport->close(false);
    }
    kept_connections_.clear();
}

void Driver::Impl::close_unkept() noexcept {
    // Kept: the same channel name, enabled, with the same reconnect row
    // (the keys whose change reopens a connection, D-214); a change of its
    // devices starts them again on it, as a reload does (D-226).
    const auto kept_by = [this](const KeptConnection& kept) {
        return std::any_of(config_->channels.begin(), config_->channels.end(),
                           [&](const CompiledChannel& channel) {
                               return channel.enabled &&
                                      channel.name == kept.channel &&
                                      channel.digests.reset == kept.reset;
                           });
    };
    const auto unkept = std::stable_partition(kept_connections_.begin(),
                                              kept_connections_.end(), kept_by);
    for (auto it = unkept; it != kept_connections_.end(); ++it) {
        it->transport->close(false);
    }
    kept_connections_.erase(unkept, kept_connections_.end());
}

std::unique_ptr<Transport> Driver::Impl::transport_for(
    const CompiledChannel& channel, std::optional<KeptState>& counts) noexcept {
    std::unique_ptr<Transport> kept = kept_for(channel, counts);
    if (kept != nullptr) {
        return kept;
    }
    counts.reset();
    return transport_of(channel);
}

std::unique_ptr<Transport> Driver::Impl::kept_for(
    const CompiledChannel& channel, std::optional<KeptState>& counts) noexcept {
    const auto found =
        std::find_if(kept_connections_.begin(), kept_connections_.end(),
                     [&](const KeptConnection& kept) {
                         return kept.channel == channel.name;
                     });
    if (found == kept_connections_.end()) {
        return nullptr;
    }
    std::unique_ptr<Transport> transport = std::move(found->transport);
    counts = found->counts;
    kept_connections_.erase(found);
    log(LogLevel::INFO, "connection kept across the generation change",
        {{"MESSAGE_ID", "driver-connection-kept"}, {"CHANNEL", channel.name}});
    return transport;
}

RunEnd Driver::Impl::start_failed(RunEnd end, Status& failure) noexcept {
    close_kept();
    if (detail_.empty()) {
        detail_ = std::string(failure.message());
    }
    log(LogLevel::ERROR, "driver start failed",
        {{"MESSAGE_ID", "driver-start-failed"}, {"REASON", detail_}});
    return finish(end);
}

std::optional<RunEnd> Driver::Impl::reconnect(std::int64_t now,
                                              Status& failure) noexcept {
    if (!release()) {
        const bool helper = scan_ && !scan_->helpers_joined();
        failure = helper ? Status{StatusCode::TIMEOUT,
                                  "a local channel's helper did not return "
                                  "(D-359)"}
                         : Status{StatusCode::TIMEOUT, "a writer did not stop"};
        return start_failed(RunEnd::STALLED, failure);
    }
    // A load still running is of the generation left: dropped when it
    // ends (item 3 of the review of PR 254). One held is dropped now.
    stale_load_ = loader_.busy();
    held_load_.reset();
    store_phase_ = StorePhase::CONNECTING;
    next_try_ = now;
    return std::nullopt;
}

std::optional<RunEnd> Driver::Impl::store_beat(std::int64_t now,
                                               Status& failure) noexcept {
    if (ctx_ == nullptr || now < next_beat_) {
        return std::nullopt;
    }
    next_beat_ = add(now, settings_.heartbeat_period_ns);
    const Beat said = beat();
    if (said == Beat::REFUSED) {
        failure = {StatusCode::UNAVAILABLE, "the heartbeat was refused"};
        detail_ = "the heartbeat was refused";
        return finish(RunEnd::FAILED);
    }
    if (said != Beat::RETIRING) {
        return std::nullopt;
    }
    // Detached at once, a load running too, so that scada-tagd's retirement
    // never waits for the load (item 3 of the review of PR 254).
    return reconnect(now, failure);
}

std::optional<RunEnd> Driver::Impl::connect_step(std::int64_t now,
                                                 Status& failure) noexcept {
    if (comparing_) {
        const std::optional<detail::LoadResult> compared = loader_.take();
        if (!compared.has_value()) {
            return std::nullopt;  // about a load's time
        }
        comparing_ = false;
        log_last_served(compared->last_served);
    }
    if (stale_load_ && loader_.take().has_value()) {
        drop_load("of a generation detached from");
    }
    if (now < next_try_) {
        return std::nullopt;
    }
    switch (connect(failure)) {
        case detail::AttachVerdict::FAULT:
            if (start_retired_) {
                return retired_at_start(now, failure);
            }
            return start_failed(RunEnd::FAILED, failure);
        case detail::AttachVerdict::WAIT:
            // Not held through a wait of unknown length (B1).
            release_kept("the tag database is waited for");
            next_try_ = add(now, change_retry_ns(now));
            wait_in(StorePhase::CONNECTING);
            return std::nullopt;
        case detail::AttachVerdict::IDLE:
            release_kept("idle");
            kept_lines_.reset();  // no configuration follows: ended
            next_try_ = add(now, detail::POLL_PERIOD_NS);
            wait_in(StorePhase::IDLE);
            return std::nullopt;
        case detail::AttachVerdict::ATTACHED:
            break;
    }
    backoff_ = 0;
    next_beat_ = now;
    if (unusable_.has_value()) {
        // Refused at once, the store opened again at each poll (D-320).
        release_kept("the version store cannot be used");
        active_at_load_.reset();
        try {
            refuse(unusable_result());
        } catch (const std::bad_alloc&) {
            detail::LoadResult bare;  // no reason without the memory
            bare.loaded.outcome = LoadOutcome::STORE_UNUSABLE;
            refuse(bare);
        }
        wait_in(StorePhase::REFUSED);
        next_poll_ = add(now, detail::POLL_PERIOD_NS);
        return std::nullopt;
    }
    if (damaged_.has_value()) {
        // Refused at once: no load of a damaged version (item 4).
        release_kept("a damaged version");
        active_at_load_ = active_number();
        refuse(damaged_result());
        wait_in(StorePhase::REFUSED);
        next_poll_ = add(now, detail::POLL_PERIOD_NS);
        return std::nullopt;
    }
    store_phase_ = StorePhase::LOADING;
    if (std::exchange(recover_after_attach_, false)) {
        // A start that failed: a refusal unless its failure passes.
        start_recovery(recovery_why_, std::exchange(recovery_passes_, false));
        return std::nullopt;
    }
    if (std::exchange(retry_after_attach_, false)) {
        // After two failures (run_loaded): refused, retried with the
        // back-off.
        running_state_ = detail::ConfigState::REFUSED;
        if (process_tags_.has_value() &&
            process_tags_->configuration(config_id_tag(running_id_).value_or(0),
                                         running_state_)) {
            (void)scada_tag_notify(ctx_);
        }
        backoff_ = detail::next_backoff_ns(backoff_);
        next_try_ = add(now, backoff_);
        wait_in(StorePhase::RETRYING);
        waiting_for("both configurations failed: retrying", LogLevel::NOTICE,
                    "driver-load-retrying");
        load_settled("refused");
        return std::nullopt;
    }
    if (std::optional<detail::LoadResult> reloaded = take_fallback()) {
        return run_loaded(now, std::move(*reloaded), failure);
    }
    if (std::optional<detail::LoadResult> reused = reuse_kept()) {
        log(LogLevel::INFO, "configuration reused: the same version",
            {{"MESSAGE_ID", "driver-config-reused"},
             {"CONFIG_ID", reused->loaded.config_id}});
        return run_loaded(now, std::move(*reused), failure);
    }
    if (stale_load_) {
        return std::nullopt;  // loaded once the stale load has ended
    }
    failure = begin_load();
    if (!failure.ok()) {
        return start_failed(RunEnd::FAILED, failure);
    }
    return std::nullopt;
}

std::optional<detail::LoadResult> Driver::Impl::reuse_kept() noexcept {
    if (!kept_) {
        return std::nullopt;
    }
    if (stale_load_) {
        // A load of a generation left still runs: the configuration left
        // is freed rather than held beside it (B1).
        release_kept("a load of a generation left runs");
        return std::nullopt;
    }
    try {
        if (!reusable()) {
            release_kept("not the same version and zones");
            return std::nullopt;
        }
        detail::LoadResult result =
            loaded_result(std::move(kept_), kept_context_, kept_bytes_);
        active_at_load_ = active_number();
        return result;
    } catch (const std::bad_alloc&) {
        release_kept("no memory");
        return std::nullopt;
    }
}

bool Driver::Impl::reusable() {
    const Result<std::string> hash = generation_hash(ctx_);
    if (!hash.ok() || hash.value() != kept_->config_hash) {
        return false;
    }
    const Result<confstore::Store> store =
        confstore::Store::open(settings_.store_dir);
    if (!store.ok()) {
        return false;
    }
    confstore::ChoiceReport report;
    const Result<confstore::Version> version =
        store.value().version_for_generation(hash.value(), report);
    // A version is never changed once written (CS 13.2): the same number
    // with the same identity holds the same expanded file.
    if (!version.ok() || version.value().number != kept_context_.version ||
        version.value().meta.config_id != kept_->config_id) {
        return false;
    }
    // The zone files compiled in must be what the directory holds now
    // (the committee on PR 265): a changed zone directory recompiles.
    const DirectoryZones zones(kept_context_.zone_directory);
    for (const std::string& name : kept_context_.zone_names) {
        if (!zones.zone(name).ok()) {
            return false;
        }
    }
    return zones.digest() == kept_context_.zone_digest;
}

void Driver::Impl::release_kept(std::string_view reason) noexcept {
    // Not held through a wait either.
    drop_fallback(reason);
    if (!kept_) {
        return;
    }
    kept_.reset();
    log(LogLevel::INFO, "configuration of the generation left released",
        {{"MESSAGE_ID", "driver-config-released"}, {"REASON", reason}});
}

void Driver::Impl::drop_load(std::string_view reason) noexcept {
    stale_load_ = false;
    log(LogLevel::NOTICE, "load dropped: the generation changed",
        {{"MESSAGE_ID", "driver-load-dropped"}, {"REASON", reason}});
}

std::optional<RunEnd> Driver::Impl::retired_at_start(std::int64_t now,
                                                     Status& failure) noexcept {
    // Q1: the generation retired while the start waited for the 9.1 writes
    // or for the workers. Detached and attached again with the back-off;
    // never an exit, never counted toward the service manager's start limit
    // (item 2 of the review of PR 254).
    start_retired_ = false;
    detail_.clear();
    failure = {};
    log(LogLevel::NOTICE, "the generation retired during the start",
        {{"MESSAGE_ID", "driver-start-retired"}});
    std::optional<RunEnd> end = reconnect(now, failure);
    if (end.has_value()) {
        return end;
    }
    // During a generation change, no back-off before the limit (D-213).
    next_try_ = add(now, change_retry_ns(now));
    return std::nullopt;
}

std::optional<RunEnd> Driver::Impl::loading_step(std::int64_t now,
                                                 Status& failure) noexcept {
    std::optional<detail::LoadResult> result = loader_.take();
    if (!result.has_value()) {
        // A result held while scada-tagd was down is judged again after
        // each look at scada-tagd (D-327).
        if (!held_load_.has_value() || !std::exchange(tagd_looked_, false)) {
            return std::nullopt;
        }
        result = std::move(held_load_);
        held_load_.reset();
        if (active_number() != active_at_load_) {
            // A newer version was committed meanwhile: it replaces the one
            // held, which is never applied over it (D-327).
            log(LogLevel::NOTICE, "load dropped: the active version moved",
                {{"MESSAGE_ID", "driver-load-dropped"},
                 {"CONFIG_ID", result->loaded.config_id},
                 {"REASON", "the active version moved while it was held"}});
            failure = begin_load();
            if (!failure.ok()) {
                return start_failed(RunEnd::FAILED, failure);
            }
            return std::nullopt;
        }
    }
    if (stale_load_) {
        drop_load("of a generation detached from");
        failure = begin_load();
        if (!failure.ok()) {
            return start_failed(RunEnd::FAILED, failure);
        }
        return std::nullopt;
    }
    switch (still_current(*result)) {
        case Currency::CURRENT:
            break;
        case Currency::TAGD_DOWN:
            // Held, not dropped: a new attach cannot bring scada-tagd back
            // (D-327). Its WARNING says why; the status text too.
            held_load_ = std::move(result);
            tagd_looked_ = false;
            (void)status_text("loaded; waiting for scada-tagd to apply it");
            return std::nullopt;
        case Currency::NOT_CURRENT:
            // B2: dropped; loaded again after a new attach.
            drop_load("not of the generation attached to");
            return reconnect(now, failure);
    }
    if (result->loaded.outcome != LoadOutcome::LOADED && recovery_armed()) {
        // The new configuration failed after the detach: back to the
        // running one (D-223).
        start_recovery(result->loaded.reason.empty() ? "the load failed"
                                                     : result->loaded.reason,
                       result->loaded.outcome == LoadOutcome::UNREADABLE);
        return std::nullopt;
    }
    if (result->loaded.outcome != LoadOutcome::LOADED && recovering_) {
        // Two failures, the second on a configuration that ran: slice 9's
        // way, refused and retried from the store with the back-off.
        log(LogLevel::ERROR,
            "the running configuration could not be loaded again either",
            {{"MESSAGE_ID", "driver-reload-recovery-failed"},
             {"CONFIG_ID", result->loaded.config_id},
             {"REASON", result->loaded.reason}});
        recovering_ = false;
        held_running_.reset();
        refuse(*result);
        backoff_ = detail::next_backoff_ns(backoff_);
        next_try_ = add(now, backoff_);
        wait_in(StorePhase::RETRYING);
        return std::nullopt;
    }
    if (result->loaded.outcome == LoadOutcome::UNREADABLE) {
        // A failure that passes (Q6; D-213, revised by D-292): `config_state`
        // 0 with its `config_id`, one `driver-load-retrying` per reason, and
        // tried again after the back-off; never a refusal of the tree.
        const bool repeated = result->loaded.reason == unreadable_;
        load_failed(result->loaded.reason, result->loaded.config_id);
        try {
            unreadable_ = result->loaded.reason;
        } catch (const std::bad_alloc&) {
            unreadable_.clear();
        }
        if (!repeated) {
            refuse(*result);
        }
        backoff_ = detail::next_backoff_ns(backoff_);
        next_try_ = add(now, backoff_);
        wait_in(StorePhase::RETRYING);
        return std::nullopt;
    }
    unreadable_.clear();
    backoff_ = 0;
    return admit_and_run(now, std::move(*result), failure);
}

std::optional<RunEnd> Driver::Impl::admit_and_run(std::int64_t now,
                                                  detail::LoadResult result,
                                                  Status& failure) noexcept {
    // The HAL's admission, before anything of the version is used
    // (DI 0.75): the first version refused ends the run; a later one, after
    // a generation change, is refused and waited past.
    if (const Status admitted =
            admit_loaded(served_once_ ? config_ : nullptr, result);
        !admitted.ok()) {
        if (!served_once_) {
            failure = admitted;
            return start_failed(RunEnd::LIMIT_SHORT, failure);
        }
        refused_by(result.loaded, admitted);
    }
    if (result.loaded.outcome != LoadOutcome::LOADED) {
        refuse(result);
        wait_in(StorePhase::REFUSED);
        next_poll_ = add(now, detail::POLL_PERIOD_NS);
        return std::nullopt;
    }
    return run_loaded(now, std::move(result), failure);
}

std::optional<RunEnd> Driver::Impl::run_loaded(std::int64_t now,
                                               detail::LoadResult result,
                                               Status& failure) noexcept {
    failure = start_loaded(std::move(result));
    if (!failure.ok() && start_retired_) {
        return retired_at_start(now, failure);
    }
    if (!failure.ok() && recovering_) {
        // Two failures, the second the start of the configuration that ran:
        // as two load failures, refused and retried from the store with the
        // back-off, never an exit that would load the refused version again
        // at each restart (the committee on PR 277).
        log(LogLevel::ERROR,
            "the running configuration could not be started again either",
            {{"MESSAGE_ID", "driver-reload-recovery-failed"},
             {"CONFIG_ID", running_id_},
             // The status's literal: no allocation on this path, which
             // may be out of memory (the systems review of PR 429).
             {"REASON", failure.message()}});
        recovering_ = false;
        held_running_.reset();
        retry_after_attach_ = true;
        failure = {};
        return reconnect(now, failure);
    }
    if (!failure.ok() && recovery_armed()) {
        // The new configuration's start failed after the detach: detached
        // again, and the running one loaded at the attach (D-223). Out of
        // memory passes, as at a load (the review of PR 429, 11B).
        recovery_passes_ = detail::reload_failure_passes(failure);
        // Never empty, out of memory most of all: the case 11B logs it for
        // (the C++ review of PR 429).
        recovery_why_ =
            detail::start_failed_reason(recovery_reason_, failure.message());
        recover_after_attach_ = true;
        failure = {};
        return reconnect(now, failure);
    }
    if (!failure.ok()) {
        return start_failed(RunEnd::FAILED, failure);
    }
    if (failing_until_moved_) {
        failing_until_moved_ = false;  // 11B: the running one, not the new
    } else {
        load_settled("applied");
    }
    log(LogLevel::INFO, "driver running",
        {{"MESSAGE_ID", "driver-running"},
         {"CHANNELS", std::to_string(workers_.size())},
         {"STOP_BUDGET_MS", std::to_string(stop_budget_ns_ / NS_PER_MS)}});
    std::optional<RunEnd> end = run_loop(failure);
    if (end.has_value()) {
        return end;
    }
    return change_generation(failure);
}

std::optional<RunEnd> Driver::Impl::retry_step(std::int64_t now,
                                               Status& failure) noexcept {
    if (now < next_try_) {
        return std::nullopt;
    }
    failure = begin_load();
    if (!failure.ok()) {
        return start_failed(RunEnd::FAILED, failure);
    }
    store_phase_ = StorePhase::LOADING;
    return std::nullopt;
}

std::optional<RunEnd> Driver::Impl::refused_step(std::int64_t now,
                                                 Status& failure) noexcept {
    if (now < next_poll_) {
        return std::nullopt;
    }
    next_poll_ = add(now, detail::POLL_PERIOD_NS);
    open_watch();  // a lost watch, set up again when it can be
    if (unusable_.has_value()) {
        // D-320 (#442): the store is opened again, logged nothing while it
        // stays unusable. Once it opens, or fails otherwise, the start
        // begins again from the attach, which judges it afresh.
        try {
            const Result<confstore::Store> store =
                confstore::Store::open(settings_.store_dir);
            if (!store.ok() &&
                detail::store_open_verdict(store.status().code()) ==
                    detail::StoreOpenVerdict::REFUSE_UNUSABLE) {
                return std::nullopt;
            }
        } catch (const std::bad_alloc&) {
            return std::nullopt;  // the next poll
        }
        unusable_.reset();
        return reconnect(now, failure);
    }
    // A new `current` comes as RETIRING through the heartbeat; a new
    // `active` is loaded again (Q2).
    if (active_number() == active_at_load_) {
        return std::nullopt;
    }
    failure = begin_load();
    if (!failure.ok()) {
        return start_failed(RunEnd::FAILED, failure);
    }
    store_phase_ = StorePhase::LOADING;
    return std::nullopt;
}

RunEnd Driver::Impl::run_store(Status& failure) noexcept {
    failure = take_signals();
    if (failure.ok()) {
        failure = take_notify();
    }
    if (failure.ok()) {
        failure = report_waiting();
    }
    if (!failure.ok()) {
        return start_failed(RunEnd::FAILED, failure);
    }
    open_watch();
    next_try_ = scada::monotonic_ns();
    next_beat_ = next_try_;
    next_poll_ = next_try_;
    for (;;) {
        std::int64_t wake =
            add(scada::monotonic_ns(), settings_.heartbeat_period_ns);
        if (store_phase_ == StorePhase::CONNECTING ||
            store_phase_ == StorePhase::IDLE ||
            store_phase_ == StorePhase::RETRYING) {
            wake = std::min(wake, next_try_);
        }
        wake = std::min(wake, failing_.due_ns());  // D-320
        if (signalled(wake)) {
            log(LogLevel::INFO, "driver stopping",
                {{"MESSAGE_ID", "driver-stopping"}});
            if (notifier_.has_value()) {
                (void)notifier_->stopping();
            }
            return finish(RunEnd::STOPPED);
        }
        feed_watchdog();
        const std::int64_t now = scada::monotonic_ns();
        warn_if_failing(now);
        if (std::exchange(watch_look_, false)) {
            // Refused or idle: the next look at `active` is now (D-222).
            next_poll_ = now;
            if (store_phase_ == StorePhase::IDLE) {
                next_try_ = now;
            }
            log(LogLevel::INFO, "the active version is looked at now",
                {{"MESSAGE_ID", "driver-store-look"}, {"TRIGGER", "watch"}});
        }
        check_late(now);
        std::optional<RunEnd> end = store_beat(now, failure);
        if (!end.has_value()) {
            switch (store_phase_) {
                case StorePhase::CONNECTING:
                case StorePhase::IDLE:
                    end = connect_step(now, failure);
                    break;
                case StorePhase::LOADING:
                    end = loading_step(now, failure);
                    break;
                case StorePhase::REFUSED:
                    end = refused_step(now, failure);
                    break;
                case StorePhase::RETRYING:
                    end = retry_step(now, failure);
                    break;
            }
        }
        if (end.has_value()) {
            return *end;
        }
    }
}

RunEnd Driver::Impl::run(Status& failure) noexcept {
    if (ran_) {
        failure = {StatusCode::FAILED_PRECONDITION, "the driver ran already"};
        detail_ = "run was called a second time";
        return RunEnd::FAILED;
    }
    ran_ = true;
    // The main thread first, which `run` is called on (#545, D-360): its
    // `main()` put it under the normal scheduler before any thread existed,
    // so a policy kept here was refused. It takes the process's one record
    // (D-349), and no later thread writes another.
    if (kept_scheduler_policy().has_value()) {
        note_policy(ThreadPolicy::INHERITED, "main");
    }
    if (from_store_ && settings_status_.ok()) {
        return run_store(failure);
    }
    failure = settings_status_.ok() ? start() : settings_status_;
    if (!failure.ok()) {
        if (detail_.empty()) {
            detail_ = std::string(failure.message());
        }
        log(LogLevel::ERROR, "driver start failed",
            {{"MESSAGE_ID", "driver-start-failed"}, {"REASON", detail_}});
        return finish(RunEnd::FAILED);
    }
    log(LogLevel::INFO, "driver running",
        {{"MESSAGE_ID", "driver-running"},
         {"CHANNELS", std::to_string(workers_.size())},
         {"STOP_BUDGET_MS", std::to_string(stop_budget_ns_ / NS_PER_MS)}});
    // Only the store mode changes generation.
    return run_loop(failure).value_or(RunEnd::FAILED);
}

std::int64_t Driver::Impl::next_wake(std::int64_t next_beat) const noexcept {
    // The failing episode's WARNING (D-320) is never later than due.
    next_beat = std::min(next_beat, failing_.due_ns());
    // A reload in progress is looked at often: its hand-over waits for
    // threads that answer within a boundary.
    if (reload_ != nullptr && reload_->step != LiveReload::Step::LOADING) {
        return std::min(next_beat, add(scada::monotonic_ns(), RELOAD_STEP_NS));
    }
    // A reload retried at the end of its back-off (D-292).
    return reload_ == nullptr && reload_retry_.has_value()
               ? std::min(next_beat, reload_retry_->due_ns)
               : next_beat;
}

std::optional<RunEnd> Driver::Impl::run_loop(Status& failure) noexcept {
    std::int64_t next_beat = scada::monotonic_ns();
    std::int64_t next_poll = add(next_beat, detail::POLL_PERIOD_NS);
    for (;;) {
        if (signalled(next_wake(next_beat))) {
            // The stop of 10: the workers stop at their next boundary and
            // disconnect; the heartbeat goes on until they have.
            log(LogLevel::INFO, "driver stopping",
                {{"MESSAGE_ID", "driver-stopping"}});
            // Best effort, as scada-tagd: the process stops either way, and
            // the service manager sees the exit.
            if (notifier_.has_value()) {
                (void)notifier_->stopping();
            }
            return finish(RunEnd::STOPPED);
        }
        const std::int64_t now = scada::monotonic_ns();
        warn_if_failing(now);
        if (std::optional<LoopEnd> ended = between_beats(now)) {
            return ended->end;
        }
        if (now < next_beat) {
            continue;
        }
        next_beat = add(now, settings_.heartbeat_period_ns);
        if (ChannelThread* worker = stalled(now); worker != nullptr) {
            return after_stall(worker);
        }
        poll_local(now);
        if (from_store_ && now >= next_poll &&
            (!settings_.running_poll_gate || settings_.running_poll_gate())) {
            next_poll = add(now, detail::POLL_PERIOD_NS);
            open_watch();  // a lost watch, set up again when it can be
            poll_running(Trigger::POLL);
        }
        // The counts first, so that a rise of `refused_now` they sample is
        // logged in the same period (the C++ review of PR 355).
        publish_counts();
        log_refused(now);
        const Beat said = beat();
        if (said == Beat::RETIRING && from_store_) {
            drop_reload();
            return std::nullopt;  // the generation change (DI 9.2)
        }
        if (said == Beat::RETIRING) {
            // A configuration given by flag has no next generation to load:
            // the run ends with exit 1, as before (the lead's ruling on
            // slice 9, Q3; D-213).
            failure = {StatusCode::UNAVAILABLE, "the generation is retiring"};
            detail_ =
                "the generation is retiring; a driver started with "
                "--config does not change generation";
            log(LogLevel::ERROR, "generation retiring",
                {{"MESSAGE_ID", "driver-retiring"}});
            return finish(RunEnd::FAILED);
        }
        if (said == Beat::REFUSED) {
            failure = {StatusCode::UNAVAILABLE, "the heartbeat was refused"};
            detail_ = "the heartbeat was refused";
            return finish(RunEnd::FAILED);
        }
    }
}

Driver::Driver(const CompiledConfig& config, const FrameProtocol& protocol,
               TransportFactory transports, Clock& clock,
               DriverSettings settings, Logger* logger)
    : impl_(std::make_unique<Impl>(&config, protocol, std::move(transports),
                                   clock, std::move(settings), logger)) {}

Driver::Driver(const FrameProtocol& protocol, TransportFactory transports,
               Clock& clock, DriverSettings settings, Logger* logger)
    : impl_(std::make_unique<Impl>(nullptr, protocol, std::move(transports),
                                   clock, std::move(settings), logger)) {}

Driver::Driver(const Hal& hal, Clock& clock, DriverSettings settings,
               Logger* logger)
    : impl_(std::make_unique<Impl>(hal, clock, std::move(settings), logger)) {}

Driver::~Driver() = default;

RunEnd Driver::run() noexcept {
    return impl_->run(failure_);
}

bool Driver::joined() const noexcept {
    return impl_->joined();
}

const std::string& Driver::failure_detail() const noexcept {
    return impl_->detail();
}

}  // namespace scada::driver
