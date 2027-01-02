// The runner of local I/O (scan_runner.h; #107 slice 107-c1b1, D-305).

#include "scan_runner.h"

#include "scada/driver/realtime_thread.h"

#include "channel_end.h"
#include "channel_opener.h"
#include "channel_thread.h"
#include "fail_safe.h"
#include "fail_safe_log.h"
#include "helper_mailbox.h"
#include "helper_thread.h"
#include "kept_lines.h"
#include "local_stop.h"
#include "log_limit.h"
#include "pending_texts.h"
#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/panic.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scan_engine.h"
#include "scan_worker.h"
#include "system_tags.h"
#include "tag_host.h"
#include "tag_writer.h"

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NS_PER_US = 1'000;

// The thread's stack (13.1): 256 KiB, the build setting the protocol
// workers and the scan worker share; the sanitizer builds give it more.
constexpr std::size_t SCAN_THREAD_STACK_BYTES = SCADA_DRIVER_WORKER_STACK_BYTES;

// The scan thread's name, as `ps -L` and /proc/<pid>/task/<tid>/comm show
// it; the system-call trace of conformance test 29 finds the thread by it
// (D-312). The kernel keeps 15 characters and the terminating zero.
constexpr std::string_view SCAN_THREAD_NAME = "io.scan";
constexpr std::size_t THREAD_NAME_LIMIT = 15;
static_assert(SCAN_THREAD_NAME.size() <= THREAD_NAME_LIMIT);

// Names the calling thread; 0 or the error. A name not set is noted in the
// log and stops nothing: only the thread's name in tools is missing.
[[nodiscard]] int name_scan_thread() noexcept {
    // SCAN_THREAD_NAME is a literal, so its data ends with the zero.
    return ::pthread_setname_np(::pthread_self(), SCAN_THREAD_NAME.data());
}

void raise(const Fd& descriptor) noexcept {
    if (!descriptor.valid()) {
        return;
    }
    const std::uint64_t one = 1;
    if (::write(descriptor.get(), &one, sizeof(one)) < 0) {
        return;  // EAGAIN: already readable; the flags are read anyway
    }
}

// Reads an eventfd back to not readable: a wait on it then sleeps until the
// next `raise` (the flags it stands for are read anyway).
void drain(const Fd& descriptor) noexcept {
    if (!descriptor.valid()) {
        return;
    }
    std::uint64_t count = 0;
    // Nothing to do on a failure (EAGAIN: already not readable); kept, as
    // GCC's fortified read warns on a result cast to void.
    const ssize_t got = ::read(descriptor.get(), &count, sizeof(count));
    static_cast<void>(got);
}

// The system tags of what the configuration disables (3.5; #517): never
// connected, `state` 0 and every count 0, as a disabled protocol channel's.
// Once, before the first cycle: nothing of it changes while the scan runs.
void publish_disabled(TagWriter& sink,
                      const CompiledChannel& channel) noexcept {
    if (!channel.enabled) {
        sink.publish_idle(channel);
    } else {
        for (std::size_t device = 0; device < channel.devices.size();
             ++device) {
            if (!channel.devices[device].enabled) {
                sink.publish_idle_device(channel, device);
            }
        }
    }
    sink.notify();
}

}  // namespace

std::int64_t scan_stall_limit_ns(std::int64_t period_ns) noexcept {
    constexpr std::int64_t MAX = std::numeric_limits<std::int64_t>::max();
    if (period_ns <= 0) {
        return NS_PER_S;
    }
    if (period_ns > (MAX - NS_PER_S) / 3) {
        return MAX;
    }
    return (3 * period_ns) + NS_PER_S;
}

ScanThread::ScanThread(scada_ctx* ctx, std::optional<std::uint16_t> owner,
                       Clock& clock, TagWriteFn write, const Hal& hal,
                       std::int64_t period_ns, TagWakeFn wake) noexcept
    : ctx_(ctx),
      owner_(owner),
      clock_(&clock),
      write_(write),
      wake_(wake),
      hal_(&hal),
      period_(period_ns) {}

ScanThread::~ScanThread() {
    request_stop();
    // Never a join without a bound: a thread that has not returned is left
    // to the Driver, which then ends the process (driver.h).
    if (!join_if_returned()) {
        // The thread may still use what it owns: leave it all.
        [[maybe_unused]] const ScanWorker* worker = worker_holder_.release();
        [[maybe_unused]] const ScanEngine* engine = engine_.release();
        for (std::unique_ptr<TagWriter>& sink : sinks_) {
            [[maybe_unused]] const TagWriter* left = sink.release();
        }
        for (std::unique_ptr<ScanOrderHost>& host : hosts_) {
            [[maybe_unused]] const ScanOrderHost* left = host.release();
        }
        [[maybe_unused]] const ScanWorker* old_worker =
            retired_.worker.release();
        [[maybe_unused]] const ScanEngine* old_engine =
            retired_.engine.release();
        for (std::unique_ptr<TagWriter>& sink : retired_.sinks) {
            [[maybe_unused]] const TagWriter* left = sink.release();
        }
        for (std::unique_ptr<ScanOrderHost>& host : retired_.hosts) {
            [[maybe_unused]] const ScanOrderHost* left = host.release();
        }
    }
}

Status ScanThread::start() noexcept {
    stop_fd_ = Fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    begin_fd_ = Fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!stop_fd_.valid() || !begin_fd_.valid()) {
        return {StatusCode::UNAVAILABLE, "no eventfd for the scan thread"};
    }
    // Created under the normal scheduler whatever the creator's; the
    // thread asks for SCHED_FIFO itself at its start (ScanWorker::run), so
    // its policy is that, or the normal one if it is refused or not asked:
    // never the creator's, unless SCHED_IDLE may not be left (INHERITED)
    // (13.1's fallback mode; D-252, D-349).
    const Result<ThreadPolicy> started = start_normal_thread(
        thread_, SCAN_THREAD_STACK_BYTES,
        [](void* self) -> void* {
            static_cast<ScanThread*>(self)->run();
            return nullptr;
        },
        this);
    if (!started.ok()) {
        return {StatusCode::UNAVAILABLE, "cannot start the scan thread"};
    }
    policy_ = started.value();
    started_ = true;
    return {};
}

bool ScanThread::assigned() const noexcept {
    return assigned_.load(std::memory_order_acquire);
}

const CompiledChannel& ScanThread::channel() const noexcept {
    // Only called once assigned (channel_thread.h), with one channel at
    // least: `Driver::Impl` assigns no thread an empty list.
    return channels_.front();
}

void ScanThread::request_stop() noexcept {
    stop_.store(true, std::memory_order_seq_cst);
    raise(stop_fd_);
    // A worker published before the flag was read stops at its next cycle;
    // one published after reads the flag before its first (run()).
    ScanWorker* const worker = worker_.load(std::memory_order_seq_cst);
    if (worker != nullptr) {
        worker->request_stop();
    }
}

bool ScanThread::join_if_returned() noexcept {
    if (!started_) {
        return true;
    }
    if (!returned()) {
        return false;
    }
    // The thread has stored its last phase and returns at once.
    (void)::pthread_join(thread_, nullptr);
    started_ = false;
    return true;
}

std::uint64_t ScanThread::progress() const noexcept {
    const std::uint64_t waits = waits_.load(std::memory_order_relaxed);
    const ScanWorker* const worker = worker_.load(std::memory_order_acquire);
    return worker == nullptr ? waits : waits + worker->progress();
}

bool ScanThread::returned() const noexcept {
    const Phase now = phase();
    return now == Phase::FAILED || now == Phase::DONE;
}

std::int64_t ScanThread::stall_limit_ns() const noexcept {
    return scan_stall_limit_ns(period_.limit_period_ns());
}

bool ScanThread::realtime_decided(const void* self, bool& applied) noexcept {
    const auto* const thread = static_cast<const ScanThread*>(self);
    const ScanWorker* const worker =
        thread->worker_.load(std::memory_order_acquire);
    if (worker == nullptr || !worker->running()) {
        return false;
    }
    applied = worker->realtime().applied;
    return true;
}

bool ScanThread::set_period(std::int64_t period_ns) noexcept {
    return period_.request(period_ns);
}

std::uint64_t ScanThread::refused_writes() const noexcept {
    return refused_.load(std::memory_order_relaxed);
}

void ScanThread::assign(std::span<const CompiledChannel> channels,
                        ChannelOpener& opener, int priority,
                        std::shared_ptr<LogQueue> log) noexcept {
    channels_ = channels;
    opener_ = &opener;
    priority_ = priority;
    log_ = std::move(log);
    assigned_.store(true, std::memory_order_release);
}

void ScanThread::begin(std::vector<ScanBegin> channels,
                       std::int64_t control_attach_grace_ns) noexcept {
    begins_ = std::move(channels);
    grace_ns_ = control_attach_grace_ns;
    begun_.store(true, std::memory_order_release);
    raise(begin_fd_);
}

std::string_view ScanThread::device_name(std::size_t index,
                                         std::size_t device) const noexcept {
    return index < channels_.size() && device < channels_[index].devices.size()
               ? std::string_view(channels_[index].devices[device].name)
               : std::string_view();
}

Demotions ScanThread::demotions(std::size_t index,
                                std::size_t device) const noexcept {
    const ScanEngine* const engine =
        engine_ready_.load(std::memory_order_acquire);
    return engine == nullptr ? Demotions{} : engine->demotions(index, device);
}

std::optional<SampleKindFault> ScanThread::sample_kind(
    std::size_t index, std::size_t device) const noexcept {
    const ScanEngine* const engine =
        engine_ready_.load(std::memory_order_acquire);
    return engine == nullptr ? std::nullopt
                             : engine->sample_kind(index, device);
}

std::size_t ScanThread::output_count(std::size_t index) const noexcept {
    if (index >= channels_.size()) {
        return 0;
    }
    std::size_t count = 0;
    for (const CompiledDevice& device : channels_[index].devices) {
        count += device.outputs.size();
    }
    return count;
}

std::string_view ScanThread::output_name(std::size_t index,
                                         std::size_t output) const noexcept {
    if (index >= channels_.size()) {
        return {};
    }
    std::size_t first = 0;
    for (const CompiledDevice& device : channels_[index].devices) {
        if (output < first + device.outputs.size()) {
            return device.outputs[output - first].name;
        }
        first += device.outputs.size();
    }
    return {};
}

std::uint64_t ScanThread::uncertain_reopens(std::size_t index,
                                            std::size_t output) const noexcept {
    const ScanEngine* const engine =
        engine_ready_.load(std::memory_order_acquire);
    return engine == nullptr ? 0 : engine->uncertain_reopens(index, output);
}

std::string_view ScanThread::channel_name(std::size_t index) const noexcept {
    return index < channels_.size() ? std::string_view(channels_[index].name)
                                    : std::string_view();
}

ScanCounts ScanThread::counts(std::size_t index) const noexcept {
    const ScanEngine* const engine =
        engine_ready_.load(std::memory_order_acquire);
    return engine == nullptr ? ScanCounts{} : engine->counts(index);
}

void ScanThread::fail(Status status) noexcept {
    failure_ = status;
    phase_.store(Phase::FAILED, std::memory_order_release);
}

bool ScanThread::await_begin() noexcept {
    for (;;) {
        if (stopping()) {
            return false;
        }
        if (begun_.load(std::memory_order_acquire)) {
            return true;
        }
        // No bound, as a protocol worker's: the thread is watched once the
        // configuration is assigned, and each wake moves its counter.
        std::array<pollfd, 2> entries{
            pollfd{.fd = stop_fd_.get(), .events = POLLIN, .revents = 0},
            pollfd{.fd = begin_fd_.get(), .events = POLLIN, .revents = 0}};
        // An interrupted or failed wait is a wake like any other.
        (void)::ppoll(entries.data(), entries.size(), nullptr, nullptr);
        waits_.fetch_add(1, std::memory_order_relaxed);
    }
}

Status ScanThread::build() noexcept {
    Built built;
    const Status made =
        build_aside(built, channels_, *opener_, begins_, grace_ns_);
    if (!made.ok()) {
        return made;
    }
    publish_built(built);
    return {};
}

Status ScanThread::build_aside(Built& out,
                               std::span<const CompiledChannel> channels,
                               ChannelOpener& opener,
                               std::vector<ScanBegin>& begins,
                               std::int64_t grace_ns, const ScanEngine* old,
                               std::span<const EngineCarry> carry) noexcept {
    // On this thread: the sinks write the tags of its owner (scada_tag.h:
    // one thread writes an owner's tags). Nothing is written here: the
    // engine is made with `publish` false, and `publish_built` writes the
    // first states, past a rebuild's point of no return (C++ (e)).
    try {
        if (begins.size() != channels.size()) {
            return {StatusCode::INTERNAL, "handles for another channel count"};
        }
        out.channels = channels;
        out.sinks.reserve(channels.size());
        out.hosts.reserve(channels.size());
        out.served.reserve(channels.size());
        for (std::size_t index = 0; index < channels.size(); ++index) {
            const CompiledChannel& channel = channels[index];
            ScanBegin& each = begins[index];
            Result<PendingRoom> room =
                try_pending_room(channel, {}, each.points.handles.size());
            if (!room.ok()) {
                return room.status();
            }
            out.sinks.push_back(std::make_unique<TagWriter>(
                ctx_, std::move(each.points), std::move(room).value(),
                std::move(each.system)));
            // The engine writes each device's state as it changes (D-344).
            out.sinks.back()->write_states_at_once();
            out.hosts.push_back(
                std::make_unique<TagHost>(ctx_, channel, *out.sinks.back(),
                                          std::move(each.watch), refusals_));
            out.served.push_back(
                ScanChannel{.compiled = &channel,
                            .state = nullptr,
                            .slot = &opener.slot(index),
                            .mailbox = &opener.mailbox(index),
                            .tags = out.sinks.back().get(),
                            .link = each.link,
                            .host = out.hosts.back().get(),
                            .generation = each.generation,
                            .config_epoch = each.config_epoch});
        }
        begins.clear();
        Result<std::unique_ptr<ScanEngine>> made =
            ScanEngine::create(*hal_, out.served, *clock_,
                               FailSafeSettings{.grace_ns = grace_ns}, false);
        if (!made.ok()) {
            return made.status();
        }
        out.engine = std::move(made).value();
        if (old != nullptr && !carry.empty()) {
            // Before anything is published: a carried device is not
            // published again (publish_first).
            out.engine->carry_from(*old, carry);
        }
        out.worker =
            std::make_unique<ScanWorker>(*out.engine, period_, priority_);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "no memory for the scan"};
    }
    out.worker->set_log(log_);
    out.worker->assume_realtime_for_tests(assume_realtime_);
    out.worker->set_cycle_hook(&ScanThread::after_cycle, this);
    return {};
}

void ScanThread::publish_built(Built& built) noexcept {
    sink_channels_ = built.channels;
    sinks_ = std::move(built.sinks);
    hosts_ = std::move(built.hosts);
    served_ = std::move(built.served);
    engine_ = std::move(built.engine);
    worker_holder_ = std::move(built.worker);
    for (std::size_t index = 0; index < sinks_.size(); ++index) {
        publish_disabled(*sinks_[index], sink_channels_[index]);
    }
    engine_->publish_first();
    // Every system tag with its value before the first cycle (9.1;
    // #518), outside the cycle.
    publish_system(true, false);
    for (const std::unique_ptr<TagWriter>& sink : sinks_) {
        sink->notify();
    }
    engine_ready_.store(engine_.get(), std::memory_order_release);
}

SCADA_RT void ScanThread::publish_system(bool all, bool counters_now) noexcept {
    const std::int64_t now = clock_->monotonic_ns();
    for (std::size_t index = 0; index < sinks_.size(); ++index) {
        LocalChannel* const local = engine_->local(index);
        if (local != nullptr) {
            sinks_[index]->publish_local(*local, sink_channels_[index], now,
                                         all, counters_now);
        }
    }
}

void ScanThread::publish_stopped() noexcept {
    // The counters' last values, then the states after the stop: the tags
    // left after it do not say "connected" (D-146; #518).
    publish_system(false, true);
    bool wrote = false;
    for (std::size_t index = 0; index < sinks_.size(); ++index) {
        if (sink_channels_[index].enabled) {
            sinks_[index]->stopped_system(sink_channels_[index]);
        }
        sinks_[index]->write_pending();
        wrote = sinks_[index]->take_written() || wrote;
    }
    // One wake if anything was written, the cycle's wake-only form (D-331):
    // the full notify's peer refresh and clock check belong to the main
    // thread, and may allocate. Not a cycle's wake, so not counted in
    // wakes() or refused_wakes(): a refused one leaves the consumers to
    // wake within 100 ms (TD 8.4).
    if (wrote && wake_ != nullptr) {
        (void)wake_(ctx_);
    }
}

SCADA_RT void ScanThread::after_cycle(void* self) noexcept {
    auto* const thread = static_cast<ScanThread*>(self);
    // The system tags, before the cycle's wake (#509), so that it covers
    // them: states as they change, counters every 10 s (11.1; #518, D-389).
    thread->publish_system(false, false);
    // Every cycle, whether it wrote or not (DI 2.5, D-331): the consumers of
    // the rings written wake now, not at their wait's 100 ms cap, and a
    // waiter on the cycle counter sees each cycle. Futex wakes only.
    if (thread->wake_ != nullptr) {
        if (thread->wake_(thread->ctx_) != SCADA_OK) {
            thread->refused_wakes_.fetch_add(1, std::memory_order_relaxed);
        }
        thread->wakes_.fetch_add(1, std::memory_order_relaxed);
    }
    std::uint64_t refused = 0;
    for (const std::unique_ptr<TagWriter>& sink : thread->sinks_) {
        refused += sink->refused();
    }
    thread->refused_.store(refused, std::memory_order_relaxed);
}

void ScanThread::log_unnamed(int error) noexcept {
    if (log_ == nullptr) {
        return;
    }
    timespec wall{};
    (void)::clock_gettime(CLOCK_REALTIME, &wall);
    const std::int64_t wall_ns =
        (static_cast<std::int64_t>(wall.tv_sec) * NS_PER_S) + wall.tv_nsec;
    (void)log_->push(LogLevel::WARNING, wall_ns,
                     "scan thread not named: tools cannot find it by name",
                     {{"MESSAGE_ID", "io-scan-unnamed"},
                      {"ERRNO", error == ERANGE ? "ERANGE" : "other"}});
}

void ScanThread::run() noexcept {
    const int named = name_scan_thread();
    // 9.1 first, by owner slot, outside SCADA_RT and before anything else,
    // as a protocol worker does: the first cycle comes only after it
    // (D-305). Bounded as the worker's: one write per tag of the owner.
    if (owner_.has_value()) {
        const Status written =
            write_owner_not_initialised(ctx_, *owner_, write_);
        if (!written.ok()) {
            fail(written);
            return;
        }
    }
    phase_.store(Phase::WRITTEN, std::memory_order_release);
    if (!await_begin()) {
        phase_.store(Phase::DONE, std::memory_order_release);
        return;
    }
    const Status built = build();
    if (!built.ok()) {
        fail(built);
        return;
    }
    if (named != 0) {
        log_unnamed(named);
    }
    if (built_hold_ != nullptr) {
        built_hold_(built_hold_context_);
    }
    serve();
}

void ScanThread::serve() noexcept {
    for (;;) {
        // Published before the flag is read again: a stop requested from
        // here on reaches this worker (request_stop()); one racing the end
        // of a rebuild reaches the old worker, harmless in `retired_`, or
        // this one (C++ (b)).
        worker_.store(worker_holder_.get(), std::memory_order_seq_cst);
        phase_.store(Phase::RUNNING, std::memory_order_release);
        if (!stop_.load(std::memory_order_seq_cst)) {
            worker_holder_->run();
        }
        // Outside the cycle: the loop has ended, for a stop or a pause. A
        // stop wins over a pause asked at the same time.
        if (stop_.load(std::memory_order_seq_cst) ||
            rebuild_.load(std::memory_order_acquire) != Rebuild::PAUSING) {
            answer_left();
            publish_stopped();
            phase_.store(Phase::DONE, std::memory_order_release);
            return;
        }
        // The rebuild allocates under the normal scheduler, so that a large
        // configuration starves neither the main nor the command thread;
        // the new worker asks for SCHED_FIFO again, as at the start (C++
        // (g)). Refused: the rebuild goes on, only less politely.
        (void)leave_realtime();
        rebuild_.store(Rebuild::PAUSED, std::memory_order_release);
        if (!await_rebuild()) {
            // A stop while paused ends as a stop while running: the old
            // sinks, which still serve, publish the states after it.
            answer_left();
            publish_stopped();
            phase_.store(Phase::DONE, std::memory_order_release);
            return;
        }
        if (!rebuild_now()) {
            return;  // ended as a stop or a failed build
        }
    }
}

bool ScanThread::await_rebuild() noexcept {
    for (;;) {
        if (stopping()) {
            return false;
        }
        if (rebuild_given_.load(std::memory_order_acquire)) {
            return true;
        }
        std::array<pollfd, 2> entries{
            pollfd{.fd = stop_fd_.get(), .events = POLLIN, .revents = 0},
            pollfd{.fd = begin_fd_.get(), .events = POLLIN, .revents = 0}};
        // An interrupted or failed wait is a wake like any other.
        (void)::ppoll(entries.data(), entries.size(), nullptr, nullptr);
        drain(begin_fd_);
        waits_.fetch_add(1, std::memory_order_relaxed);
    }
}

void ScanThread::answer_left() noexcept {
    if (engine_ != nullptr) {
        engine_->answer_left(clock_->monotonic_ns());
    }
}

bool ScanThread::rebuild_now() noexcept {
    // The helpers are joined before the rebuild is given: each order the
    // old engine still holds is answered once, by a result in or as at a
    // stall, on this thread, which owns its tags (D-420, A4). Whatever
    // follows, the old engine makes no cycle again.
    answer_left();
    Built built;
    const Status made =
        build_aside(built, given_channels_, *given_opener_, given_begins_,
                    given_grace_ns_, engine_.get(), given_carry_);
    if (!made.ok()) {
        // As a start's failed build (C++ (f)): the old sinks, which still
        // serve, publish the states after it, and the thread ends with the
        // failure; the driver takes its run-end path.
        publish_stopped();
        fail(made);
        return false;
    }
    if (aside_hold_ != nullptr) {
        aside_hold_(aside_hold_context_);
    }
    if (stop_.load(std::memory_order_seq_cst)) {
        // Before the point of no return (C++ (e)): nothing new was written;
        // the new set is dropped and the old sinks publish the stop.
        publish_stopped();
        phase_.store(Phase::DONE, std::memory_order_release);
        return false;
    }
    // The point of no return: the old set is retired whole, alive until the
    // main thread releases it (`release_retired`), and the new one serves.
    // A stop from here on ends the new engine, with the new sinks.
    retired_ = Built{.channels = sink_channels_,
                     .sinks = std::move(sinks_),
                     .hosts = std::move(hosts_),
                     .served = std::move(served_),
                     .engine = std::move(engine_),
                     .worker = std::move(worker_holder_)};
    retired_held_.store(true, std::memory_order_release);
    priority_ = given_priority_;
    if (given_log_ != nullptr) {  // none given: the queue it logs into
        log_ = std::move(given_log_);
    }
    publish_built(built);
    if (rebuilt_hold_ != nullptr) {
        rebuilt_hold_(rebuilt_hold_context_);
    }
    rebuild_given_.store(false, std::memory_order_release);
    rebuild_.store(Rebuild::NONE, std::memory_order_release);
    rebuilds_.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

bool ScanThread::pause_for_rebuild() noexcept {
    // Once per running period, with nothing retired (C++ (a)).
    if (phase() != Phase::RUNNING ||
        retired_held_.load(std::memory_order_acquire)) {
        return false;
    }
    Rebuild expected = Rebuild::NONE;
    if (!rebuild_.compare_exchange_strong(expected, Rebuild::PAUSING,
                                          std::memory_order_acq_rel)) {
        return false;
    }
    ScanWorker* const worker = worker_.load(std::memory_order_seq_cst);
    if (worker != nullptr) {
        worker->request_stop();
    }
    return true;
}

bool ScanThread::paused() const noexcept {
    return rebuild_.load(std::memory_order_acquire) == Rebuild::PAUSED;
}

bool ScanThread::rebuild(std::span<const CompiledChannel> channels,
                         ChannelOpener& opener, int priority,
                         std::shared_ptr<LogQueue> log,
                         std::vector<ScanBegin> begins,
                         std::vector<EngineCarry> carry,
                         std::int64_t control_attach_grace_ns) noexcept {
    if (!paused() || rebuild_given_.load(std::memory_order_acquire) ||
        channels.empty()) {
        return false;
    }
    // Stored, then handed over with release, as `begin` is (C++ (d)); the
    // main thread alone writes `channels_` while paused.
    given_channels_ = channels;
    given_opener_ = &opener;
    given_priority_ = priority;
    given_log_ = std::move(log);
    given_begins_ = std::move(begins);
    given_carry_ = std::move(carry);
    given_grace_ns_ = control_attach_grace_ns;
    channels_ = channels;
    opener_ = &opener;
    rebuild_given_.store(true, std::memory_order_release);
    raise(begin_fd_);
    return true;
}

bool ScanThread::release_retired() noexcept {
    if (!retired_held_.load(std::memory_order_acquire)) {
        return false;
    }
    // The scan thread no longer touches it once it was retired.
    retired_ = Built{};
    retired_held_.store(false, std::memory_order_release);
    return true;
}

std::unique_ptr<ChannelThread> ScanRunner::make_writer(
    scada_ctx* ctx, std::optional<std::uint16_t> owner, Clock& clock,
    TagWriteFn write) const {
    auto made = std::make_unique<ScanThread>(ctx, owner, clock, write, *hal_,
                                             period_ns_, wake_);
    made->assume_realtime_for_tests(assume_realtime_);
    return made;
}

Status ScanRunner::assign(ChannelThread& thread,
                          std::span<const CompiledChannel> channels,
                          const Clock& clock, int priority,
                          std::shared_ptr<LogQueue> main_log,
                          std::shared_ptr<LogQueue> scan_log) noexcept {
    auto* const scan = dynamic_cast<ScanThread*>(&thread);
    if (scan == nullptr || channels.empty()) {
        return {StatusCode::INVALID_ARGUMENT, "not a scan thread's channels"};
    }
    // The helpers of an earlier assign were joined by its close_all or
    // release, before its opener went.
    (void)join_helpers();
    try {
        take(make_records(channels, clock));
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "no memory for the opener"};
    }
    scan_ = scan;
    clock_ = &clock;
    log_ = main_log;
    channels_ = channels;
    opener_->set_helper_host(this);
    opener_->set_log(std::move(main_log));
    mark_moved(channels, *opener_);
    scan->assign(channels, *opener_, priority, std::move(scan_log));
    return {};
}

ScanRunner::Records ScanRunner::make_records(
    std::span<const CompiledChannel> channels, const Clock& clock) const {
    Records out;
    out.channels = channels;
    out.opener = std::make_unique<ChannelOpener>(*hal_, channels, clock);
    for (std::size_t index = 0; index < channels.size(); ++index) {
        for (std::size_t device = 0; device < channels[index].devices.size();
             ++device) {
            out.keys.emplace_back(index, device);
        }
    }
    out.demotions.emplace(out.keys.size());
    out.kinds_logged.assign(out.keys.size(), false);
    out.stalls.emplace(channels.size());
    out.slow.emplace(channels.size());
    out.slow_logged_cycles.assign(channels.size(), 0);
    out.refusal_logged.assign(channels.size(), false);
    for (std::size_t index = 0; index < channels.size(); ++index) {
        std::size_t outputs = 0;
        for (const CompiledDevice& device : channels[index].devices) {
            outputs += device.outputs.size();
        }
        for (std::size_t output = 0; output < outputs; ++output) {
            out.output_keys.emplace_back(index, output);
        }
    }
    out.uncertain_seen.assign(out.output_keys.size(), 0);
    out.uncertain_limit.emplace(1, out.output_keys.size());
    // A look gives at most a record and a summary of each kind per device,
    // a record and a summary per output.
    out.slow_records.reserve(2 * channels.size());
    out.records.reserve(4 * out.keys.size());
    out.stall_records.reserve(2 * channels.size());
    out.uncertain_records.reserve(2 * out.output_keys.size());
    out.helpers.resize(channels.size());
    return out;
}

void ScanRunner::mark_moved(std::span<const CompiledChannel> channels,
                            ChannelOpener& opener) const noexcept {
    // A channel moved in an earlier generation stays on a helper (D-410),
    // found by its name: the reload may have changed its index.
    for (std::size_t index = 0; index < channels.size(); ++index) {
        if (std::ranges::find(moved_, channels[index].name) != moved_.end()) {
            opener.mark_moved(index);
        }
    }
}

void ScanRunner::take(Records records) noexcept {
    opener_ = std::move(records.opener);
    keys_ = std::move(records.keys);
    demotions_ = std::move(records.demotions);
    kinds_logged_ = std::move(records.kinds_logged);
    stalls_ = std::move(records.stalls);
    slow_ = std::move(records.slow);
    slow_logged_cycles_ = std::move(records.slow_logged_cycles);
    refusal_logged_ = std::move(records.refusal_logged);
    output_keys_ = std::move(records.output_keys);
    uncertain_seen_ = std::move(records.uncertain_seen);
    uncertain_limit_ = std::move(records.uncertain_limit);
    channels_ = records.channels;
    slow_records_ = std::move(records.slow_records);
    records_ = std::move(records.records);
    stall_records_ = std::move(records.stall_records);
    uncertain_records_ = std::move(records.uncertain_records);
    helpers_ = std::move(records.helpers);
}

bool ScanRunner::pause() noexcept {
    if (scan_ == nullptr || next_ != nullptr || retired_opener_ != nullptr ||
        !scan_->pause_for_rebuild()) {
        return false;
    }
    paused_engine_ = scan_->engine();
    rebuilds_seen_ = scan_->rebuilds();
    return true;
}

Status ScanRunner::rebuild(std::span<const CompiledChannel> channels,
                           std::vector<ScanBegin> begins,
                           std::vector<EngineCarry> carry, int priority,
                           std::shared_ptr<LogQueue> scan_log,
                           std::int64_t control_attach_grace_ns) noexcept {
    if (const Status prepared = prepare_rebuild(channels); !prepared.ok()) {
        return prepared;
    }
    return start_rebuild(channels, std::move(begins), std::move(carry),
                         priority, std::move(scan_log),
                         control_attach_grace_ns);
}

Status ScanRunner::prepare_rebuild(
    std::span<const CompiledChannel> channels) noexcept {
    if (scan_ == nullptr || !scan_->paused() || next_ != nullptr ||
        channels.empty()) {
        return {StatusCode::FAILED_PRECONDITION, "the scan is not paused"};
    }
    if (std::ranges::any_of(
            helpers_, [](const auto& helper) { return helper != nullptr; })) {
        return {StatusCode::FAILED_PRECONDITION, "a helper still runs"};
    }
    try {
        next_ = std::make_unique<Records>(make_records(channels, *clock_));
    } catch (const std::bad_alloc&) {
        next_.reset();
        return {StatusCode::RESOURCE_EXHAUSTED, "no memory for the rebuild"};
    }
    next_->opener->set_helper_host(this);
    next_->opener->set_log(log_);
    // The channels moved to a helper stay on one (D-410): marked in the
    // new opener before any state is handed over into it.
    mark_moved(channels, *next_->opener);
    return {};
}

Status ScanRunner::start_rebuild(
    std::span<const CompiledChannel> channels, std::vector<ScanBegin> begins,
    std::vector<EngineCarry> carry, int priority,
    std::shared_ptr<LogQueue> scan_log,
    std::int64_t control_attach_grace_ns) noexcept {
    if (scan_ == nullptr || !scan_->paused() || next_ == nullptr) {
        return {StatusCode::FAILED_PRECONDITION, "no rebuild prepared"};
    }
    if (!scan_->rebuild(channels, *next_->opener, priority, std::move(scan_log),
                        std::move(begins), std::move(carry),
                        control_attach_grace_ns)) {
        next_.reset();
        return {StatusCode::FAILED_PRECONDITION,
                "the scan refused the rebuild"};
    }
    return {};
}

bool ScanRunner::rebuilt() noexcept {
    if (scan_->rebuilds() == rebuilds_seen_) {
        return false;
    }
    // The old engine is retired, alive until release_retired: what its
    // journal still holds is posted before the new one's (8.13.5).
    if (journal_ != nullptr && paused_engine_ != nullptr) {
        (void)journal_->drain_last(*paused_engine_);
    }
    journal_.reset();
    paused_engine_ = nullptr;
    retired_opener_ = std::move(opener_);
    take(std::move(*next_));
    next_.reset();
    rebuilds_seen_ = scan_->rebuilds();
    return true;
}

bool ScanRunner::release_retired() noexcept {
    if (scan_ == nullptr || retired_opener_ == nullptr ||
        !scan_->release_retired()) {
        return false;
    }
    retired_opener_.reset();
    return true;
}

Status ScanRunner::retime(ChannelThread& thread,
                          std::int64_t period_ns) noexcept {
    auto* const scan = dynamic_cast<ScanThread*>(&thread);
    if (scan == nullptr || !scan->set_period(period_ns)) {
        return {StatusCode::INVALID_ARGUMENT, "not a scan thread's period"};
    }
    return {};
}

std::int64_t ScanRunner::poll(std::int64_t now, bool open,
                              bool moves) noexcept {
    if (opener_ == nullptr) {
        return NEVER_NS;
    }
    // Paused for a rebuild, or rebuilding: the records are by the old
    // channels, the scan's by the new ones soon; nothing is opened or
    // logged until the swap (C++ (c)).
    if (paused_engine_ != nullptr && !rebuilt()) {
        return NEVER_NS;
    }
    // Before the opener: a move is not an open, and goes at every poll, a
    // stop's included (13.1; D-410).
    if (moves) {
        finish_moves();
    }
    const std::int64_t next = opener_->poll(now, open);
    if (log_ != nullptr) {
        // Each helper's start records, once it runs (D-359).
        for (const std::unique_ptr<HelperThread>& helper : helpers_) {
            if (helper != nullptr) {
                helper->log_start(*log_);
            }
        }
    }
    log_demotions(now);
    log_stalls(now);
    log_slow_calls(now);
    log_sample_kinds();
    log_uncertain(now);
    drain_journal();
    return next;
}

void ScanRunner::feed_refusal(int code,
                              const scada_map_status& status) noexcept {
    if (opener_ != nullptr && scan_ != nullptr) {
        detail::feed_refusal(scan_->refusals(), code, status,
                             clock_->monotonic_ns());
    }
}

void ScanRunner::drain_journal(bool last) noexcept {
    ScanEngine* const engine = scan_ == nullptr ? nullptr : scan_->engine();
    if (engine == nullptr || engine->fail_safe_rows() == 0) {
        return;
    }
    if (journal_ == nullptr) {
        Result<std::unique_ptr<FailSafeLog>> made =
            FailSafeLog::create(*engine, *clock_);
        if (!made.ok()) {
            return;  // tried again at the next look; the ring keeps them
        }
        journal_ = std::move(made).value();
        journal_->set_log(log_);
    }
    (void)(last ? journal_->drain_last(*engine) : journal_->drain(*engine));
}

DemotionLog::DemotionLog(std::size_t devices)
    : seen_(devices), limit_(2, devices) {}

void DemotionLog::look(std::size_t key, Demotions now, std::int64_t now_ns,
                       std::vector<Record>& out) {
    if (key < seen_.size()) {
        Demotions& seen = seen_[key];
        // A device is RUNNING again once for each demotion but the one it
        // is in now.
        const auto returns = [](const Demotions& demotions) {
            return demotions.count - (demotions.demoted ? 1U : 0U);
        };
        const std::uint64_t demoted = now.count - seen.count;
        const std::uint64_t recovered = returns(now) - returns(seen);
        seen = now;
        if (demoted > 0 && limit_.admit(DEMOTED, key, now_ns, demoted)) {
            out.push_back(
                Record{.demoted = true, .key = key, .episodes = demoted});
        }
        if (recovered > 0 && limit_.admit(RECOVERED, key, now_ns, recovered)) {
            out.push_back(
                Record{.demoted = false, .key = key, .episodes = recovered});
        }
    }
    due(now_ns, out);
}

void DemotionLog::due(std::int64_t now_ns, std::vector<Record>& out) {
    LogSummary summary{};
    while (limit_.next_due(now_ns, summary)) {
        out.push_back(Record{.demoted = summary.kind == DEMOTED,
                             .key = summary.key,
                             .episodes = summary.count});
    }
}

void DemotionLog::give_back(const Record& record) noexcept {
    limit_.give_back(record.demoted ? DEMOTED : RECOVERED, record.key,
                     record.episodes);
}

void ScanRunner::log_demotions(std::int64_t now) noexcept {
    if (scan_ == nullptr || !demotions_.has_value()) {
        return;
    }
    // Room for every record a look can give, two of each kind per device,
    // was reserved at the assign, so the appends below do not allocate.
    records_.clear();
    try {
        for (std::size_t key = 0; key < keys_.size(); ++key) {
            const auto [index, device] = keys_[key];
            demotions_->look(key, scan_->demotions(index, device), now,
                             records_);
        }
    } catch (const std::bad_alloc&) {
        return;  // not reached: the room was reserved (above)
    }
    for (const DemotionLog::Record& record : records_) {
        if (!log_record(record)) {
            demotions_->give_back(record);
        }
    }
}

void ScanRunner::log_sample_kinds() noexcept {
    if (scan_ == nullptr || log_ == nullptr || clock_ == nullptr) {
        return;
    }
    for (std::size_t key = 0; key < keys_.size(); ++key) {
        if (kinds_logged_[key]) {
            continue;
        }
        const auto [index, device] = keys_[key];
        const std::optional<SampleKindFault> fault =
            scan_->sample_kind(index, device);
        if (!fault.has_value() || index >= channels_.size() ||
            device >= channels_[index].devices.size()) {
            continue;
        }
        const auto& points = channels_[index].devices[device].points;
        if (fault->point >= points.size()) {
            continue;
        }
        const CompiledPoint& point = points[fault->point];
        // A full queue refuses it: tried again at the next poll.
        kinds_logged_[key] = log_->push(
            LogLevel::WARNING, clock_->realtime_ns(),
            "a sample of another kind than the point's raw type was refused",
            {{"MESSAGE_ID", "io-sample-kind"},
             {"CHANNEL", scan_->channel_name(index)},
             {"DEVICE", scan_->device_name(index, device)},
             {"POINT", point.name},
             {"KIND", raw_kind_name(fault->kind)},
             {"RAW_TYPE", raw_kind_name(point.rules.raw_kind)}});
    }
}

bool ScanRunner::log_record(const DemotionLog::Record& record) noexcept {
    if (log_ == nullptr || clock_ == nullptr || record.key >= keys_.size()) {
        return true;  // nowhere to log it: dropped, as any record is
    }
    const auto [index, device] = keys_[record.key];
    try {
        const std::string count = std::to_string(record.episodes);
        const std::string_view channel = scan_->channel_name(index);
        const std::string_view name = scan_->device_name(index, device);
        if (record.demoted) {
            return log_->push(LogLevel::WARNING, clock_->realtime_ns(),
                              "a local device was DEMOTED: its channel's "
                              "HAL call failed",
                              {{"MESSAGE_ID", "io-device-demoted"},
                               {"CHANNEL", channel},
                               {"DEVICE", name},
                               {"EPISODES", count}});
        }
        return log_->push(LogLevel::NOTICE, clock_->realtime_ns(),
                          "a local device is RUNNING again",
                          {{"MESSAGE_ID", "io-device-recovered"},
                           {"CHANNEL", channel},
                           {"DEVICE", name},
                           {"EPISODES", count}});
    } catch (const std::bad_alloc&) {
        return false;
    }
}

StallLog::StallLog(std::size_t channels)
    : seen_(channels), limit_(1, channels) {}

void StallLog::look(std::size_t channel, std::uint64_t stalls,
                    std::int64_t now_ns, std::vector<Record>& out) {
    if (channel < seen_.size()) {
        const std::uint64_t added = stalls - seen_[channel];
        seen_[channel] = stalls;
        if (added > 0 && limit_.admit(0, channel, now_ns, added)) {
            out.push_back(Record{.channel = channel, .episodes = added});
        }
    }
    LogSummary summary{};
    while (limit_.next_due(now_ns, summary)) {
        out.push_back(
            Record{.channel = summary.key, .episodes = summary.count});
    }
}

void StallLog::give_back(const Record& record) noexcept {
    limit_.give_back(0, record.channel, record.episodes);
}

void ScanRunner::log_stalls(std::int64_t now) noexcept {
    if (scan_ == nullptr || !stalls_.has_value()) {
        return;
    }
    // Room for a record and a summary per channel was reserved at the
    // assign, so the appends below do not allocate.
    stall_records_.clear();
    try {
        for (std::size_t index = 0; index < channels_.size(); ++index) {
            stalls_->look(index, scan_->counts(index).helper_stalls, now,
                          stall_records_);
        }
    } catch (const std::bad_alloc&) {
        return;  // not reached: the room was reserved (above)
    }
    for (const StallLog::Record& record : stall_records_) {
        if (!log_stall(record)) {
            stalls_->give_back(record);
        }
    }
}

void ScanRunner::log_slow_calls(std::int64_t now) noexcept {
    if (scan_ == nullptr || !slow_.has_value()) {
        return;
    }
    // Within the room reserved at the assign: no allocation.
    slow_records_.clear();
    try {
        // The scan thread's slow calls only (a helper's are not the scan
        // thread's), and of them those not armed: an armed channel's are
        // the window's, and its move `io-channel-moved`'s (D-410). The scan
        // decides at each call (#685), so a move between two reads here
        // cannot count an armed channel's calls as unarmed.
        for (std::size_t index = 0; index < slow_logged_cycles_.size();
             ++index) {
            slow_->look(index, scan_->counts(index).scan_slow_unarmed, now,
                        slow_records_);
        }
    } catch (const std::bad_alloc&) {
        return;  // not reached: the room was reserved (above)
    }
    for (const StallLog::Record& record : slow_records_) {
        if (!log_slow_call(record)) {
            slow_->give_back(record);
        }
    }
    for (std::size_t index = 0; index < refusal_logged_.size(); ++index) {
        if (!refusal_logged_[index] && scan_->counts(index).move_refused) {
            refusal_logged_[index] = true;
            log_move_refused(index);
        }
    }
}

void ScanRunner::log_move_refused(std::size_t index) noexcept {
    if (log_ == nullptr || clock_ == nullptr) {
        return;
    }
    (void)log_->push(LogLevel::NOTICE, clock_->realtime_ns(),
                     "local channel not moved to a helper: its HAL calls were "
                     "slow, but it serves an output",
                     {{"MESSAGE_ID", "io-slow-call-move-refused"},
                      {"CHANNEL", scan_->channel_name(index)},
                      {"REASON", "outputs"}});
}

bool ScanRunner::log_slow_call(const StallLog::Record& record) noexcept {
    if (log_ == nullptr || clock_ == nullptr ||
        record.channel >= slow_logged_cycles_.size()) {
        return true;  // nowhere to log it: dropped, as any record is
    }
    const std::uint64_t cycles = scan_->counts(record.channel).cycles;
    ScanEngine* const engine = scan_->engine();
    // The slowest since the channel's last record, kept again if this one
    // is not logged.
    const std::int64_t slowest =
        engine != nullptr ? engine->take_slow_max_ns(record.channel) : 0;
    bool pushed = false;
    try {
        const std::string count = std::to_string(record.episodes);
        const std::string window =
            std::to_string(cycles - slow_logged_cycles_[record.channel]);
        const std::string max_us = std::to_string(slowest / NS_PER_US);
        pushed = log_->push(
            LogLevel::WARNING, clock_->realtime_ns(),
            "a local channel's HAL calls on the scan thread took longer than "
            "1 ms: counted, not moved to a helper",
            {{"MESSAGE_ID", "io-slow-calls"},
             {"CHANNEL", scan_->channel_name(record.channel)},
             {"SLOW_CALLS", count},
             {"CYCLES", window},
             {"MAX_US", max_us}});
    } catch (const std::bad_alloc&) {
        pushed = false;
    }
    if (pushed) {
        slow_logged_cycles_[record.channel] = cycles;
    } else if (engine != nullptr) {
        engine->keep_slow_max_ns(record.channel, slowest);
    }
    return pushed;
}

bool ScanRunner::log_stall(const StallLog::Record& record) noexcept {
    if (log_ == nullptr || clock_ == nullptr || opener_ == nullptr ||
        record.channel >= channels_.size()) {
        return true;  // nowhere to log it: dropped, as any record is
    }
    try {
        const std::string count = std::to_string(record.episodes);
        const std::string bound =
            std::to_string(opener_->slot(record.channel).call_bound_ns());
        return log_->push(LogLevel::WARNING, clock_->realtime_ns(),
                          "a local channel's helper did not return from a "
                          "call within its call bound plus 1 s: a failed "
                          "call",
                          {{"MESSAGE_ID", "io-helper-stalled"},
                           {"CHANNEL", scan_->channel_name(record.channel)},
                           {"CALL_BOUND_NS", bound},
                           {"EPISODES", count}});
    } catch (const std::bad_alloc&) {
        return false;
    }
}

void ScanRunner::log_uncertain(std::int64_t now) noexcept {
    if (scan_ == nullptr || !uncertain_limit_.has_value()) {
        return;
    }
    // Within the room reserved at the assign: no allocation.
    uncertain_records_.clear();
    for (std::size_t key = 0; key < output_keys_.size(); ++key) {
        const auto [index, output] = output_keys_[key];
        const std::uint64_t reopens = scan_->uncertain_reopens(index, output);
        const std::uint64_t added = reopens - uncertain_seen_[key];
        uncertain_seen_[key] = reopens;
        if (added > 0 && uncertain_limit_->admit(0, key, now, added)) {
            uncertain_records_.push_back(
                Uncertain{.key = key, .episodes = added});
        }
    }
    LogSummary summary{};
    while (uncertain_limit_->next_due(now, summary)) {
        uncertain_records_.push_back(
            Uncertain{.key = summary.key, .episodes = summary.count});
    }
    for (const Uncertain& record : uncertain_records_) {
        if (!log_uncertain_record(record)) {
            uncertain_limit_->give_back(0, record.key, record.episodes);
        }
    }
}

namespace {

// LEVEL of `io-output-level-uncertain` (11.3; D-411): the line's level as a
// write sets it, not the tag's value.
std::string_view level_word(LineLevel level) noexcept {
    switch (level) {
        case LineLevel::LOW:
            return "low";
        case LineLevel::HIGH:
            return "high";
        case LineLevel::NOT_KNOWN:
            break;
    }
    return "unknown";
}

}  // namespace

bool ScanRunner::log_uncertain_record(const Uncertain& record) noexcept {
    if (log_ == nullptr || clock_ == nullptr ||
        record.key >= output_keys_.size()) {
        return true;  // nowhere to log it: dropped, as any record is
    }
    const auto [index, output] = output_keys_[record.key];
    try {
        const std::string count = std::to_string(record.episodes);
        return log_->push(
            LogLevel::WARNING, clock_->realtime_ns(),
            "a local output's channel was opened again with the output as "
            "it was: its level is not one this process set, until its next "
            "write",
            {{"MESSAGE_ID", "io-output-level-uncertain"},
             {"CHANNEL", scan_->channel_name(index)},
             {"OUTPUT", scan_->output_name(index, output)},
             {"LEVEL", level_word(opener_ != nullptr
                                      ? opener_->found_level(index, output)
                                      : LineLevel::NOT_KNOWN)},
             {"EPISODES", count}});
    } catch (const std::bad_alloc&) {
        return false;
    }
}

void ScanRunner::stop_opening() noexcept {
    if (opener_ != nullptr) {
        opener_->stop();
    }
}

LocalStop* ScanRunner::make_ending() noexcept {
    ScanEngine* const engine = scan_ == nullptr ? nullptr : scan_->engine();
    if (engine == nullptr || opener_ == nullptr || ending_.has_value()) {
        return nullptr;
    }
    LocalStop& made = ending_.emplace(*engine, *opener_, *clock_);
    made.set_log(log_);
    return &made;
}

bool ScanRunner::begin_stop(std::int64_t now, std::int64_t budget_ns) noexcept {
    LocalStop* const ending = make_ending();
    if (ending == nullptr) {
        return false;
    }
    ending->begin(now, budget_ns);
    return true;
}

bool ScanRunner::begin_end(std::int64_t now, std::int64_t budget_ns,
                           const ChannelEnd& end,
                           EndFailureLimit& failures) noexcept {
    LocalStop* const ending = make_ending();
    if (ending == nullptr) {
        return false;
    }
    ending->begin_end(now, budget_ns, end, failures);
    return true;
}

bool ScanRunner::step_end(std::int64_t now) noexcept {
    return !ending_.has_value() || ending_->step(now);
}

void ScanRunner::abandon_end() noexcept {
    if (ending_.has_value()) {
        drain_journal(true);
        // The engine gives up the end too: its request, or what the scan
        // already took of it, no longer narrows the stop (#702, D-419).
        if (scan_ != nullptr && scan_->engine() != nullptr) {
            (void)scan_->engine()->cancel_channel_end();
        }
        ending_.reset();
    }
}

std::size_t ScanRunner::finish_reload_end() noexcept {
    if (!ending_.has_value()) {
        return 0;
    }
    drain_journal(true);
    const std::size_t unadopted =
        ending_
            ->finish([this](const FailSafeRecord& record) {
                if (journal_ != nullptr && scan_ != nullptr &&
                    scan_->engine() != nullptr) {
                    journal_->wait_for_room();
                    journal_->record(*scan_->engine(), record);
                }
            })
            .unadopted;
    ending_.reset();
    return unadopted;
}

void ScanRunner::generation_limit() noexcept {
    if (scan_ != nullptr && scan_->engine() != nullptr) {
        // Nothing waits for it: each row goes safe at the next cycle.
        (void)scan_->engine()->request_generation_limit();
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const): it changes the opener, which it reaches by a pointer
void ScanRunner::seed(const OutputAt& place, const OutputSeed& seed) noexcept {
    // In the channel's slot, not the engine: the scan thread may not have
    // built its engine yet (D-404's hazard 5).
    if (ChannelOpener* const opener = target_opener()) {
        opener->seed(place, seed);
    }
}

void ScanRunner::keep(KeptLines& kept) noexcept {
    // No helper has a state any more that is held from here on (D-359).
    if (!join_helpers()) {
        // One given up on: the process ends as a stall before the next
        // generation, so no line is held for it. The stop step writes every
        // `on_shutdown`.
        kept.drop_not_held();
        return;
    }
    const ScanEngine* const engine =
        scan_ == nullptr ? nullptr : scan_->engine();
    if (engine != nullptr && opener_ != nullptr) {
        for (std::size_t index = 0; index < opener_->size(); ++index) {
            if (!kept.plans(index)) {
                continue;
            }
            if (opener_->slot(index).status() == OpenStatus::GONE) {
                // Given back and not taken back yet: the opener closes it,
                // and the next configuration reopens it (D-351, D-406).
                kept.hold(index, nullptr, true);
                continue;
            }
            // MOVING at a reload's pause (D-410; C++'s revised ruling on PR
            // 683): the slow-call verdict stands, as at a generation's end.
            // No helper holds the state (the poll that would give it one
            // did not run): it is taken here as any open one's, the channel
            // remembered as moved, and the new opener's hand-over places it
            // on a helper.
            if (opener_->slot(index).status() == OpenStatus::MOVING) {
                note_moved(index, "none");
            }
            // A GONE answered after the scan's last cycle (D-406): before
            // the state is held as live, its helper's result is taken.
            const bool gone = untaken_gone(index);
            std::unique_ptr<HalChannelState> state = opener_->take_state(index);
            if (state != nullptr) {  // open: there is a line to hold
                kept.hold(index, std::move(state), gone);
            }
        }
        kept.written([engine](const OutputAt& place) {
            return engine->last_written(place);
        });
        kept.seeds([engine](const OutputAt& place) {
            return engine->output_seed(place);
        });
    }
    kept.drop_not_held();
}

std::size_t ScanRunner::close_all() noexcept {
    if (opener_ == nullptr) {
        return 0;
    }
    // Every generation ends here. A channel the scan set MOVING that no
    // poll took (D-410): its state is this thread's, held or closed as an
    // open one's, and the next generation places it on a helper.
    for (std::size_t index = 0; index < opener_->size(); ++index) {
        if (opener_->slot(index).status() == OpenStatus::MOVING) {
            note_moved(index, "none");
        }
    }
    // The helpers after the scan, before any channel is closed (D-305 step
    // 4): no helper holds a state its channel's close frees.
    const bool joined = join_helpers();
    if (ending_.has_value()) {
        // Every row's end, then the journal, then the lines (13.5). The rows
        // still PENDING are journalled NOT_APPLIED there, a stuck helper's
        // included.
        drain_journal(true);
        return ending_
            ->finish([this](const FailSafeRecord& record) {
                if (journal_ != nullptr && scan_ != nullptr &&
                    scan_->engine() != nullptr) {
                    journal_->wait_for_room();
                    journal_->record(*scan_->engine(), record);
                }
            })
            .unadopted;
    }
    if (!joined) {
        // A helper given up on (DI 13.1; D-359): the rows still PENDING are
        // journalled NOT_APPLIED, left to the stop step. The scan thread has
        // ended, so this thread is the journal's one producer.
        if (ScanEngine* const engine =
                scan_ == nullptr ? nullptr : scan_->engine()) {
            (void)engine->journal_not_applied(clock_->monotonic_ns());
        }
    }
    // The journal before the lines are released (the owner's ruling on
    // #528). It is best-effort and holds nothing back (8.13.5).
    drain_journal(true);
    return opener_->close_all();
}

bool ScanRunner::untaken_gone(std::size_t index) noexcept {
    const ChannelSlot& slot = opener_->slot(index);
    if (slot.status() != OpenStatus::OPEN || !slot.on_helper()) {
        return false;
    }
    // The scan is paused and the helper joined: the mailbox is this
    // thread's until the rebuild is given.
    HelperMailbox& mailbox = opener_->mailbox(index);
    const HelperResult* const result = mailbox.peek();
    if (result == nullptr) {
        return false;
    }
    const auto gone = [](const HelperCall& call) {
        return call.made && call.status == HalStatus::GONE;
    };
    if (!(gone(result->safe) || gone(result->write) || gone(result->read))) {
        // Left in: the rebuilt thread applies it for what it says, and so
        // answers the orders it carried (ScanEngine::answer_left, D-420).
        return false;
    }
    // Taken: the line is held gone here, so the old engine must not end it
    // again; what the exchange carried is answered as at a stall.
    (void)mailbox.take();
    return true;
}

HelperStart start_helper_thread(std::unique_ptr<HelperThread>& helper,
                                const HelperThread::Setup& setup) noexcept {
    try {
        helper = std::make_unique<HelperThread>(setup);
    } catch (const std::bad_alloc&) {
        return HelperStart::NO_MEMORY;
    }
    if (!helper->start().ok()) {
        helper.reset();
        return HelperStart::NO_THREAD;
    }
    return HelperStart::STARTED;
}

bool ScanRunner::give_to_helper(std::size_t index,
                                HalChannelState& state) noexcept {
    return to_helper(index, state) == HelperStart::STARTED;
}

HelperStart ScanRunner::to_helper(std::size_t index,
                                  HalChannelState& state) noexcept {
    // While a rebuild is prepared (#687), only its new opener places a
    // channel (the old one is paused): the helper is the new records', built
    // on their channel and mailbox, and moves with them at `take()`.
    Records* const next = next_.get();
    std::vector<std::unique_ptr<HelperThread>>& helpers =
        next != nullptr ? next->helpers : helpers_;
    const std::span<const CompiledChannel> channels =
        next != nullptr ? next->channels : channels_;
    ChannelOpener* const opener =
        next != nullptr ? next->opener.get() : opener_.get();
    if (index >= helpers.size() || index >= channels.size() ||
        scan_ == nullptr || clock_ == nullptr || opener == nullptr) {
        // An opener is given this host only after its records hold the
        // channels, a helper slot per channel and the opener, with the scan
        // and the clock set, and release clears them with the opener: a
        // broken invariant (#685, coding standard 7), not a thread that
        // could not be created.
        panic("a helper was asked for without the runner's setup");
    }
    std::unique_ptr<HelperThread>& helper = helpers[index];
    if (helper == nullptr) {
        const HelperStart started = start_helper_(
            helper,
            HelperThread::Setup{.hal = hal_,
                                .channel = &channels[index],
                                .mailbox = &opener->mailbox(index),
                                .clock = clock_,
                                .period = &scan_->period(),
                                .index = static_cast<std::uint32_t>(index),
                                .scan_priority = scan_->priority(),
                                .scan_realtime = false,
                                .scan_decided = &ScanThread::realtime_decided,
                                .scan_context = scan_});
        if (started != HelperStart::STARTED) {
            helper.reset();
            return started;
        }
        log_helper_started(channels[index].name, index);
    }
    helper->hand_over(&state);
    return HelperStart::STARTED;
}

bool ScanRunner::join_helpers() noexcept {
    for (const std::unique_ptr<HelperThread>& helper : helpers_) {
        if (helper != nullptr) {
            helper->request_stop();
        }
    }
    // One start for every helper, so that the waits do not add up.
    const std::int64_t start = scada::monotonic_ns();
    for (std::size_t index = 0; index < helpers_.size(); ++index) {
        std::unique_ptr<HelperThread>& helper = helpers_[index];
        if (helper == nullptr) {
            continue;
        }
        if (opener_ != nullptr && !wait_for(index, *helper, start)) {
            give_up(index, helper, start);
            continue;
        }
        helper->join();
        helper.reset();
    }
    return !stuck_;
}

bool ScanRunner::wait_for(std::size_t index, HelperThread& helper,
                          std::int64_t start_ns) noexcept {
    const HelperMailbox& mailbox = opener_->mailbox(index);
    const std::int64_t bound = opener_->slot(index).call_bound_ns();
    const std::int64_t cap = start_ns + (2 * bound) + HELPER_STALL_MARGIN_NS;
    // A call past its own bound plus 1 s is stuck.
    const auto call_deadline = [&mailbox, bound] {
        return mailbox.call_in_progress() == HelperCallKind::NONE
                   ? NEVER_NS
                   : mailbox.call_started() + bound + HELPER_STALL_MARGIN_NS;
    };
    for (;;) {
        if (helper.wait_ended(std::min(cap, call_deadline()))) {
            return true;
        }
        const std::int64_t now = scada::monotonic_ns();
        if (now >= cap || now >= call_deadline()) {
            return false;
        }
        // A new call began since: its own bound from its start.
    }
}

void ScanRunner::give_up(std::size_t index,
                         std::unique_ptr<HelperThread>& helper,
                         std::int64_t start_ns) noexcept {
    // Abandoned before anything is logged (the systems review of the f1b
    // plan): the thread touches nothing more after its call.
    helper->abandon();
    stuck_ = true;
    opener_->slot(index).abandon();
    const HelperCallKind call = opener_->mailbox(index).call_in_progress();
    [[maybe_unused]] const HelperThread* left = helper.release();
    if (log_ == nullptr || clock_ == nullptr) {
        return;
    }
    std::string_view name = "none";
    if (call == HelperCallKind::SET_SAFE_STATE) {
        name = "set_safe_state";
    } else if (call == HelperCallKind::WRITE_OUTPUTS) {
        name = "write_outputs";
    } else if (call == HelperCallKind::READ_INPUTS) {
        name = "read_inputs";
    }
    try {
        (void)log_->push(
            LogLevel::ERROR, clock_->realtime_ns(),
            "a local channel's helper did not return within its bound at a "
            "stop or a channel end: the process ends with the stall's status",
            {{"MESSAGE_ID", "io-helper-stuck"},
             {"CHANNEL", channels_[index].name},
             {"CALL", name},
             {"CALL_BOUND_NS",
              std::to_string(opener_->slot(index).call_bound_ns())},
             {"WAITED_NS", std::to_string(scada::monotonic_ns() - start_ns)}});
    } catch (const std::bad_alloc&) {
        return;  // the record only: the stop goes on
    }
}

std::string_view ScanRunner::helper_name(
    std::size_t index, std::array<char, HELPER_NAME_BYTES>& name) noexcept {
    // `io.h` and at most ten digits.
    std::copy(HELPER_NAME_PREFIX.begin(), HELPER_NAME_PREFIX.end(),
              name.begin());
    const auto made = std::to_chars(name.data() + HELPER_NAME_PREFIX.size(),
                                    name.data() + name.size(), index);
    return {name.data(), static_cast<std::size_t>(made.ptr - name.data())};
}

void ScanRunner::finish_moves() noexcept {
    for (std::size_t index = 0; index < opener_->size(); ++index) {
        ChannelSlot& slot = opener_->slot(index);
        // Acquire: the scan's last call on the state happened before.
        if (slot.status() != OpenStatus::MOVING) {
            continue;
        }
        HalChannelState* const state = opener_->open_state(index);
        if (state == nullptr) {
            // Only an open channel's scan stores MOVING: a broken invariant
            // (#685, coding standard 7), not a thread that could not be
            // created.
            panic("a moving channel has no open state");
        }
        const HelperStart started = to_helper(index, *state);
        if (started == HelperStart::STARTED) {
            slot.moved();
            std::array<char, HELPER_NAME_BYTES> name{};
            note_moved(index, helper_name(index, name));
            continue;
        }
        // No helper (D-410): the scan keeps the channel, as if the rule had
        // not held, and does not move it again until the next generation.
        slot.stays();
        if (log_ != nullptr && clock_ != nullptr) {
            (void)log_->push(LogLevel::WARNING, clock_->realtime_ns(),
                             "local channel not moved to a helper: no helper "
                             "thread could be had; it stays on the scan thread",
                             {{"MESSAGE_ID", "io-channel-placement"},
                              {"CHANNEL", channels_[index].name},
                              {"PLACEMENT", "scan"},
                              {"WHY", "move_failed"},
                              {"REASON", started == HelperStart::NO_MEMORY
                                             ? "out of memory"
                                             : "thread creation failed"}});
        }
    }
}

void ScanRunner::note_moved(std::size_t index,
                            std::string_view thread) noexcept {
    const std::string_view channel = channels_[index].name;
    // Not remembered (no memory): the channel runs on its helper in this
    // generation and is placed by `placement` again in the next.
    (void)remember_moved(channel);
    if (log_ == nullptr || clock_ == nullptr || scan_ == nullptr) {
        return;
    }
    try {
        const std::string cycles =
            std::to_string(scan_->counts(index).move_window_cycles);
        const std::string slow = std::to_string(SLOW_CALLS_TO_MOVE);
        (void)log_->push(LogLevel::NOTICE, clock_->realtime_ns(),
                         "local channel moved from the scan thread to a helper "
                         "thread: its HAL calls were slow",
                         {{"MESSAGE_ID", "io-channel-moved"},
                          {"CHANNEL", channel},
                          {"SLOW_CALLS", slow},
                          {"CYCLES", cycles},
                          {"THREAD", thread}});
    } catch (const std::bad_alloc&) {
        return;  // the record is lost, as any the queue refuses; not the move
    }
}

bool ScanRunner::remember_moved(std::string_view channel) noexcept {
    try {
        if (std::ranges::find(moved_, channel) == moved_.end()) {
            moved_.emplace_back(channel);
        }
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

void ScanRunner::log_helper_started(std::string_view channel,
                                    std::size_t index) noexcept {
    if (log_ == nullptr || clock_ == nullptr) {
        return;
    }
    std::array<char, HELPER_NAME_BYTES> name{};
    const std::string_view thread = helper_name(index, name);
    (void)log_->push(LogLevel::INFO, clock_->realtime_ns(),
                     "helper thread started for a local channel",
                     {{"MESSAGE_ID", "io-helper-started"},
                      {"CHANNEL", channel},
                      {"THREAD", thread}});
}

void ScanRunner::release() noexcept {
    const bool joined = join_helpers();
    ending_.reset();
    if (!joined) {
        // A helper was given up on: its opener, mailbox and state stay, for
        // the process ends without destructors (D-359).
        [[maybe_unused]] const ChannelOpener* left = opener_.release();
    }
    opener_.reset();
    // The engine it reads goes with the scan thread.
    journal_.reset();
    scan_ = nullptr;
}

}  // namespace scada::driver::detail
