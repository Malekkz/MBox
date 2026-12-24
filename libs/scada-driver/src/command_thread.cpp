#include "command_thread.h"

#include "command_core.h"
#include "command_link.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace scada::driver::detail {

namespace {

constexpr std::string_view PROCESS_PREFIX = "drv-";
// The thread's name, a literal, so that its data ends with the zero; the
// kernel keeps 15 characters.
constexpr std::string_view THREAD_NAME = "commands";
// The workers' stack, 256 KiB: scada-io locks its memory, and the whole
// stack counts against its limit (D-312). The sanitizer builds give more.
constexpr std::size_t STACK_BYTES = SCADA_DRIVER_WORKER_STACK_BYTES;
// The longest wait: a second, so that held results are posted again and
// the notify of a reader comes about once a second (TD 8.4).
constexpr int WAIT_MS = 1000;
// While results are held for a retry: wake at least this often, so that
// one is posted soon after its queue has room.
constexpr int RETRY_WAIT_MS = 50;
// How soon a fail-safe write budget still asked for is looked at again
// (D-272): the scan thread asks once, and the limits may allow it later.
constexpr int BUDGET_WAIT_MS = 100;
// `begin_stop` waits at most this for the thread's first part of the stop.
constexpr int BEGIN_STOP_WAIT_MS = 1000;
constexpr std::int64_t NOTIFY_PERIOD_NS = 1'000'000'000;
// The requests taken from one queue in one wake, at most (D-151): a
// stopped queue returns at once without a record, so the loop must end.
constexpr int TAKES_PER_WAKE = 1024;

std::string protocol_of(const std::string& process) {
    std::string_view name = process;
    if (name.starts_with(PROCESS_PREFIX)) {
        name.remove_prefix(PROCESS_PREFIX.size());
    }
    return std::string(name);
}

void clear(int descriptor) noexcept {
    std::uint64_t count = 0;
    if (::read(descriptor, &count, sizeof(count)) < 0) {
        return;  // EAGAIN: not readable
    }
}

void raise(int descriptor) noexcept {
    const std::uint64_t one = 1;
    if (::write(descriptor, &one, sizeof(one)) < 0) {
        return;  // EAGAIN: readable already
    }
}

}  // namespace

std::string request_queue_name(const std::string& process,
                               const std::string& source) {
    return "cmd." + protocol_of(process) + "." + source;
}

std::string result_queue_name(const std::string& process,
                              const std::string& source) {
    return "result." + protocol_of(process) + "." + source;
}

CommandThread::CommandThread(scada_ctx* ctx, const CompiledConfig& config,
                             std::vector<OrderLink*> links, const Clock& clock)
    : ctx_(ctx),
      config_(&config),
      links_(std::move(links)),
      clock_(&clock),
      outcome_fd_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)),
      stop_fd_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)),
      drained_fd_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)),
      // The bases are made before the members: the core may hold them.
      core_(std::make_unique<CommandCore>(
          config, std::span<OrderLink* const>(links_),
          static_cast<CommandReads&>(*this), static_cast<ResultPort&>(*this))),
      current_(core_.get()) {}

CommandThread::~CommandThread() {
    stop();
    for (scada_queue* queue : requests_) {
        scada_queue_close(queue);
    }
    for (scada_queue* queue : results_) {
        scada_queue_close(queue);
    }
    if (waitset_ != nullptr) {
        scada_waitset_destroy(waitset_);
    }
    // What a reload left here: offered and never taken over, or retired
    // and never taken back.
    const std::unique_ptr<CommandReload> offered(
        offered_.exchange(nullptr, std::memory_order_acquire));
    const std::unique_ptr<CommandReload> retired(
        retired_.exchange(nullptr, std::memory_order_acquire));
}

Status CommandThread::open(const std::string& process,
                           std::span<const std::string> sources,
                           std::string& detail) noexcept {
    try {
        // Every `detail` is assigned in the try: it allocates.
        if (!outcome_fd_.valid() || !stop_fd_.valid() || !drained_fd_.valid()) {
            detail = "no eventfd for the command thread";
            return {StatusCode::UNAVAILABLE,
                    "no eventfd for the command thread"};
        }
        if (scada_waitset_create(ctx_, &waitset_) != SCADA_OK) {
            detail = "cannot create the command thread's wait set";
            return {StatusCode::UNAVAILABLE, "no wait set"};
        }
        for (const std::string& source : sources) {
            const std::string request = request_queue_name(process, source);
            const std::string result = result_queue_name(process, source);
            scada_queue* taken = nullptr;
            scada_queue* answers = nullptr;
            int code = scada_queue_open(ctx_, request.c_str(), &taken);
            if (code == SCADA_OK) {
                requests_.push_back(taken);
                code = scada_queue_open(ctx_, result.c_str(), &answers);
                if (code != SCADA_OK) {
                    detail = "cannot open the queue " + result + " (code " +
                             std::to_string(code) + ")";
                    return {StatusCode::NOT_FOUND, "a result queue"};
                }
                results_.push_back(answers);
            } else {
                detail = "cannot open the queue " + request + " (code " +
                         std::to_string(code) + ")";
                return {StatusCode::NOT_FOUND, "a request queue"};
            }
            if (scada_waitset_add_queue(waitset_, taken) != SCADA_OK) {
                detail = "cannot wait on the queue " + request;
                return {StatusCode::UNAVAILABLE, "a wait set source"};
            }
        }
        // The library's thread starts here, inheriting the blocked
        // signals; no source can be added from now on.
        if (scada_waitset_fd(waitset_, &waitset_fd_) != SCADA_OK) {
            detail = "no descriptor for the command thread's wait set";
            return {StatusCode::UNAVAILABLE, "no wait set descriptor"};
        }
    } catch (const std::exception&) {
        detail = "out of memory opening the queues";
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
    return {};
}

void CommandThread::add_target(std::uint32_t handle, TargetRef target) {
    core_->add_target(handle, target);
}

void CommandThread::add_output(const CompiledOutput& output,
                               OutputHandles handles) {
    outputs_.insert_or_assign(&output, handles);
}

Status CommandThread::start() noexcept {
    pthread_attr_t attributes{};
    if (::pthread_attr_init(&attributes) != 0) {
        return {StatusCode::UNAVAILABLE, "no thread attributes"};
    }
    // The normal scheduler, whatever the creator's: by default a thread
    // inherits, so a process started under a real-time policy would run its
    // commands beside the scan (D-335).
    const sched_param normal{};
    const bool prepared =
        ::pthread_attr_setstacksize(&attributes, STACK_BYTES) == 0 &&
        ::pthread_attr_setinheritsched(&attributes, PTHREAD_EXPLICIT_SCHED) ==
            0 &&
        ::pthread_attr_setschedpolicy(&attributes, SCHED_OTHER) == 0 &&
        ::pthread_attr_setschedparam(&attributes, &normal) == 0;
    const int created = prepared
                            ? ::pthread_create(
                                  &thread_, &attributes,
                                  [](void* self) -> void* {
                                      static_cast<CommandThread*>(self)->run();
                                      return nullptr;
                                  },
                                  this)
                            : -1;
    // Destroying attributes that were initialised cannot fail.
    (void)::pthread_attr_destroy(&attributes);
    if (created != 0) {
        return {StatusCode::UNAVAILABLE, "cannot start the command thread"};
    }
    started_ = true;
    return {};
}

bool CommandThread::begin_drain(bool retiring) noexcept {
    if (!started_) {
        return true;
    }
    retiring_.store(retiring, std::memory_order_release);
    draining_.store(true, std::memory_order_release);
    if (stop_fd_.valid()) {
        raise(stop_fd_.get());
    }
    // Bounded: the thread wakes at once, and its first part waits for
    // nothing.
    pollfd entry{.fd = drained_fd_.get(), .events = POLLIN, .revents = 0};
    return ::poll(&entry, 1, BEGIN_STOP_WAIT_MS) > 0;
}

std::size_t CommandThread::held_by_workers() const noexcept {
    return held_.load(std::memory_order_acquire);
}

void CommandThread::stop() noexcept {
    stopping_.store(true, std::memory_order_release);
    if (stop_fd_.valid()) {
        raise(stop_fd_.get());
    }
    if (started_) {
        (void)::pthread_join(thread_, nullptr);
        started_ = false;
    }
}

void CommandThread::run() noexcept {
    // For tools, as the scan thread's name; one not set stops nothing.
    (void)::pthread_setname_np(::pthread_self(), THREAD_NAME.data());
    std::array<pollfd, 3> waits{
        {{.fd = waitset_fd_, .events = POLLIN, .revents = 0},
         {.fd = outcome_fd_.get(), .events = POLLIN, .revents = 0},
         {.fd = stop_fd_.get(), .events = POLLIN, .revents = 0}}};
    bool taking = true;
    while (!stopping_.load(std::memory_order_acquire)) {
        int timeout = core_->held() > 0 ? RETRY_WAIT_MS : WAIT_MS;
        if (budget_waiting_) {
            timeout = std::min(timeout, BUDGET_WAIT_MS);
        }
        if (next_selection_) {
            // Woken at a selection's timeout, so that its end is logged
            // then (rule 5; Q6).
            timeout = wait_ms_until(*next_selection_, clock_->monotonic_ns(),
                                    timeout);
        }
        // An interruption or a failure is a wake like any other: the
        // queues are looked at with time-out 0 either way.
        (void)::poll(waits.data(), waits.size(), timeout);
        if (waitset_fd_ >= 0) {
            clear(waitset_fd_);
        }
        clear(outcome_fd_.get());
        if (stopping_.load(std::memory_order_acquire)) {
            break;
        }
        // Between requests: nothing is half taken (D-217).
        const bool holding = taking &&
                             !draining_.load(std::memory_order_acquire) &&
                             adopt_reload();
        if (taking && draining_.load(std::memory_order_acquire)) {
            taking = false;
            drain();
        }
        if (taking && !holding && (!take_gate_ || take_gate_())) {
            take_requests();
        }
        finish_wake(holding);
    }
    // The end of the stop: what the workers answered is posted; an order
    // still held by a worker stays unanswered (D-151, D-181).
    core_->abandon(clock_->monotonic_ns(), clock_->realtime_ns());
    if (selection_log_) {
        selection_log_->flush();
    }
    (void)scada_tag_notify(ctx_);
    raise(drained_fd_.get());
}

namespace {
// The records read from one queue at a generation change, at most: far
// more than a queue holds, so that a broken queue cannot hold the drain.
constexpr std::size_t ABORT_READS_MAX = std::size_t{1} << 20U;
}  // namespace

void CommandThread::drain() noexcept {
    // The stop's first part (DI 10; D-181): no request is taken from now
    // on, the queued orders are answered ABORTED, and the outcomes of the
    // orders the workers hold are answered as they come, until `stop`.
    clear(stop_fd_.get());
    const bool retiring = retiring_.load(std::memory_order_acquire);
    if (retiring) {
        abort_queued();
        core_->clear_selections(clock_->monotonic_ns());
    }
    core_->stop_taking(clock_->monotonic_ns(), clock_->realtime_ns());
    held_.store(core_->in_flight() + core_->held(), std::memory_order_release);
    (void)scada_tag_notify(ctx_);
    if (drain_hold_ && retiring) {
        drain_hold_();
    }
    raise(drained_fd_.get());
}

void CommandThread::abort_queued() noexcept {
    scada_write_request request{};
    for (std::size_t source = 0; source < requests_.size(); ++source) {
        // RETIRING once the library has answered ABORTED what was queued
        // (TD 9.5); a request handed over before that is answered here,
        // never dispatched. Bounded by the queue's records, and by the
        // retirement the main thread already saw.
        for (std::size_t read = 0; read < ABORT_READS_MAX; ++read) {
            const int code = scada_queue_next(requests_[source], &request,
                                              sizeof(request), 0);
            if (code == SCADA_E_LAYOUT) {
                continue;
            }
            if (code != SCADA_OK) {
                break;
            }
            core_->abort_retiring(source, request, clock_->realtime_ns());
        }
    }
}

std::optional<std::int64_t> CommandThread::sweep(std::int64_t now) noexcept {
    sweeps_.fetch_add(1, std::memory_order_release);
    return core_->sweep(now);
}

void CommandThread::take_requests() noexcept {
    scada_write_request request{};
    if (test_ports_.requests) {
        std::size_t source = 0;
        for (int taken = 0;
             taken < TAKES_PER_WAKE && test_ports_.requests(source, request);
             ++taken) {
            core_->take(source, request, clock_->monotonic_ns(),
                        clock_->realtime_ns());
        }
        return;
    }
    for (std::size_t source = 0; source < requests_.size(); ++source) {
        for (int taken = 0; taken < TAKES_PER_WAKE; ++taken) {
            const int code = scada_queue_next(requests_[source], &request,
                                              sizeof(request), 0);
            if (code == SCADA_E_LAYOUT) {
                continue;  // passed over; a stopped queue ends the bound
            }
            if (code != SCADA_OK) {
                // TIMEOUT: none left. RETIRING: nothing more is taken from
                // this generation (the change is slice 9's).
                break;
            }
            core_->take(source, request, clock_->monotonic_ns(),
                        clock_->realtime_ns());
        }
    }
}

void CommandThread::finish_wake(bool holding) noexcept {
    const std::int64_t now = clock_->monotonic_ns();
    core_->collect(now, clock_->realtime_ns());
    core_->retry(now);
    // The fail-safe write budgets the scan thread asked for (D-272).
    budget_waiting_ = core_->serve_fail_safe(now);
    // Selections whose timeout passed or whose mode or device changed end
    // now, and are logged (rule 3; Q4, Q6).
    // Not while a reload is held: a device view may show another device
    // until the thread takes the reload over (D-217).
    next_selection_ = holding ? std::nullopt : sweep(now);
    if (selection_log_) {
        selection_log_->due(now);
    }
    held_.store(core_->in_flight() + core_->held(), std::memory_order_release);
    // After the posts, and about once a second as a reader (TD 8.4).
    if (core_->take_posted() || now - last_notify_ns_ >= NOTIFY_PERIOD_NS) {
        last_notify_ns_ = now;
        // A refused notify only delays the requesters to their next wake.
        (void)scada_tag_notify(ctx_);
    }
    wakes_.fetch_add(1, std::memory_order_release);
}

std::unique_ptr<CommandReload> CommandThread::prepare_reload(
    const CompiledConfig& config, std::vector<OrderLink*> links,
    CommandCarry carry, std::uint64_t epoch) {
    auto reload = std::make_unique<CommandReload>(CommandReload::Key{});
    reload->config_ = &config;
    reload->links_ = std::move(links);
    reload->core_ = std::make_unique<CommandCore>(
        config, std::span<OrderLink* const>(reload->links_),
        static_cast<CommandReads&>(*this), static_cast<ResultPort&>(*this));
    reload->core_->set_config_epoch(epoch);
    if (selection_log_) {
        reload->log_ =
            std::make_unique<SelectionLogger>(config, log_queue_, *clock_);
        reload->core_->set_selection_log(reload->log_.get());
    }
    reload->carry_ = std::move(carry);
    reload->epoch_ = epoch;
    return reload;
}

bool CommandThread::offer_reload(
    std::unique_ptr<CommandReload>& reload) noexcept {
    if (!reload || offered_.load(std::memory_order_acquire) != nullptr ||
        retired_.load(std::memory_order_acquire) != nullptr ||
        draining_.load(std::memory_order_acquire) ||
        stopping_.load(std::memory_order_acquire)) {
        return false;
    }
    released_.store(false, std::memory_order_relaxed);
    offered_epoch_.store(reload->epoch(), std::memory_order_relaxed);
    offered_.store(reload.release(), std::memory_order_release);
    // A wake like an outcome's: the thread clears it at every wake.
    if (outcome_fd_.valid()) {
        raise(outcome_fd_.get());
    }
    return true;
}

std::unique_ptr<CommandReload> CommandThread::withdraw_reload() noexcept {
    if (released_.load(std::memory_order_acquire)) {
        return nullptr;  // the thread takes it over
    }
    std::unique_ptr<CommandReload> withdrawn(
        offered_.exchange(nullptr, std::memory_order_acq_rel));
    holding_.store(0, std::memory_order_release);
    if (outcome_fd_.valid()) {
        raise(outcome_fd_.get());  // takes requests again at once
    }
    return withdrawn;
}

void CommandThread::release_reload() noexcept {
    released_.store(true, std::memory_order_release);
    if (outcome_fd_.valid()) {
        raise(outcome_fd_.get());
    }
}

std::unique_ptr<CommandReload> CommandThread::take_retired() noexcept {
    return std::unique_ptr<CommandReload>(
        retired_.exchange(nullptr, std::memory_order_acquire));
}

bool CommandThread::adopt_reload() noexcept {
    if (offered_.load(std::memory_order_acquire) == nullptr) {
        // Withdrawn while this wake stored its hold: cleared here, at the
        // wake the withdraw raised.
        if (holding_.load(std::memory_order_relaxed) != 0) {
            holding_.store(0, std::memory_order_release);
        }
        return false;
    }
    // Only the main thread writes `released_` (false at the offer, true at
    // the release), so that a withdraw after a release always finds it.
    if (!released_.load(std::memory_order_acquire)) {
        // Not `offered->epoch_`: a withdraw may free it meanwhile.
        holding_.store(offered_epoch_.load(std::memory_order_relaxed),
                       std::memory_order_release);
        return true;
    }
    std::unique_ptr<CommandReload> next(
        offered_.exchange(nullptr, std::memory_order_acq_rel));
    if (!next) {
        return false;  // withdrawn first
    }
    // The outcomes already posted end their orders under the configuration
    // they were checked in.
    core_->collect(clock_->monotonic_ns(), clock_->realtime_ns());
    if (selection_log_) {
        selection_log_->flush();  // the old outputs' summaries
    }
    // The reads of the take-over (R-23's panel) go through the new
    // outputs' handles. Swaps, no allocation.
    std::swap(config_, next->config_);
    links_.swap(next->links_);
    outputs_.swap(next->outputs_);
    next->core_->take_over(*core_, next->carry_, clock_->monotonic_ns(),
                           clock_->realtime_ns());
    std::swap(core_, next->core_);
    std::swap(selection_log_, next->log_);
    current_.store(core_.get(), std::memory_order_release);
    acknowledged_.store(next->epoch_, std::memory_order_release);
    holding_.store(0, std::memory_order_release);
    // `next` now holds the side replaced: the main thread frees it.
    retired_.store(next.release(), std::memory_order_release);
    return false;
}

const OutputHandles* CommandThread::handles_of(
    const CompiledOutput& output) const noexcept {
    const auto found = outputs_.find(&output);
    return found == outputs_.end() ? nullptr : &found->second;
}

void CommandThread::set_log(std::shared_ptr<LogQueue> queue) {
    log_queue_ = queue;
    selection_log_ =
        std::make_unique<SelectionLogger>(*config_, std::move(queue), *clock_);
    core_->set_selection_log(selection_log_.get());
}

TagReading CommandThread::read(std::uint32_t handle) const noexcept {
    TagReading reading{};
    if (handle == SCADA_INVALID_HANDLE) {
        return reading;  // not found: fails closed
    }
    reading.code = scada_tag_read(ctx_, handle, &reading.value);
    return reading;
}

TagReading CommandThread::mode(const CompiledOutput& output) noexcept {
    if (test_ports_.reads != nullptr) {
        return test_ports_.reads->mode(output);
    }
    const OutputHandles* handles = handles_of(output);
    return handles == nullptr ? TagReading{} : read(handles->mode);
}

TagReading CommandThread::panel(const CompiledOutput& output) noexcept {
    if (test_ports_.reads != nullptr) {
        return test_ports_.reads->panel(output);
    }
    const OutputHandles* handles = handles_of(output);
    return handles == nullptr ? TagReading{} : read(handles->panel);
}

TagReading CommandThread::target(const CompiledOutput& output) noexcept {
    if (test_ports_.reads != nullptr) {
        return test_ports_.reads->target(output);
    }
    const OutputHandles* handles = handles_of(output);
    return handles == nullptr ? TagReading{} : read(handles->target);
}

int CommandThread::post(std::size_t source,
                        const scada_write_result& result) noexcept {
    if (test_ports_.results != nullptr) {
        return test_ports_.results->post(source, result);
    }
    if (source >= results_.size()) {
        return SCADA_E_INVALID;
    }
    return scada_queue_post(results_[source], &result, sizeof(result));
}

}  // namespace scada::driver::detail
