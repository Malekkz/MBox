#include "worker.h"

#include "channel_thread.h"
#include "command_link.h"
#include "event_log.h"
#include "log_limit.h"
#include "scada/common/log.h"

#include "pending_texts.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "system_tags.h"
#include "tag_writer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace scada::driver::detail {
namespace {

constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NEVER = std::numeric_limits<std::int64_t>::max();
// At the stop, a full log queue is waited for in steps of 5 ms, 100 at
// most: 0.5 s, well within the stop budget of 2 s, which the main thread's
// own flush of at most 1 s follows (D-148). Counted in steps, not read from
// the clock, so that a clock that does not move cannot hold the stop.
constexpr std::int64_t LOG_ROOM_STEP_NS = 5'000'000;
constexpr int LOG_ROOM_STEPS = 100;

// A worker's stack (DI 2.4): 256 KiB, a build setting; the sanitizer
// builds give it more (CMake SCADA_DRIVER_WORKER_STACK_BYTES).
constexpr std::size_t WORKER_STACK_BYTES = SCADA_DRIVER_WORKER_STACK_BYTES;

timespec to_timespec(std::int64_t duration_ns) noexcept {
    const std::int64_t clamped = std::max<std::int64_t>(duration_ns, 0);
    return timespec{.tv_sec = static_cast<time_t>(clamped / NS_PER_S),
                    .tv_nsec = static_cast<long>(clamped % NS_PER_S)};
}

// Makes `descriptor`, an eventfd, readable. A full counter (EAGAIN) is
// readable already; nothing else can fail for an eventfd we own.
void raise(const Fd& descriptor) noexcept {
    if (!descriptor.valid()) {
        return;
    }
    const std::uint64_t one = 1;
    if (::write(descriptor.get(), &one, sizeof(one)) < 0) {
        return;  // EAGAIN: already readable; the flags are read anyway
    }
}

}  // namespace

Worker::Worker(scada_ctx* ctx, std::optional<std::uint16_t> owner, Clock& clock,
               int (*write)(scada_ctx*, std::uint32_t,
                            const scada_value*)) noexcept
    : clock_(&clock), ctx_(ctx), owner_(owner), write_(write) {}

Worker::~Worker() {
    request_stop();
    // Never a join without a bound: a thread that has not returned is left
    // to the Driver, which then ends the process (driver.h).
    const bool joined = join_if_returned();
    // A hand-over offered and never taken, or taken and never taken back.
    // Freed only once the thread is gone: a thread still running could be
    // taking the offer.
    if (joined) {
        const std::unique_ptr<EngineHandover> offered(
            offered_.exchange(nullptr, std::memory_order_acquire));
        const std::unique_ptr<EngineHandover> retired(
            retired_.exchange(nullptr, std::memory_order_acquire));
    }
}

void Worker::set_log(std::shared_ptr<LogQueue> queue) noexcept {
    log_queue_ = std::move(queue);
}

void Worker::assign(const CompiledChannel& channel,
                    const FrameProtocol& protocol, const SpaceNames& names,
                    std::unique_ptr<Transport> transport,
                    std::vector<DeviceCaps> caps, std::int64_t stall_limit_ns,
                    std::optional<KeptState> kept) noexcept {
    channel_ = &channel;
    protocol_ = &protocol;
    names_ = &names;
    transport_ = std::move(transport);
    caps_ = std::move(caps);
    start_kept_ = transport_ != nullptr ? kept : std::nullopt;
    stall_limit_ns_.store(stall_limit_ns, std::memory_order_release);
    named_channel_.store(&channel, std::memory_order_release);
}

Status Worker::prepare() noexcept {
    try {
        // Its limit's table is allocated here, before the thread uses it,
        // and the table of the orders the engine holds.
        events_.emplace(*channel_, log_queue_, LOG_LIMIT_PERIOD_NS,
                        PROCESS_RECORDS_PER_PERIOD, names_);
        held_.reserve(link_ == nullptr ? 0 : link_->capacity());
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "no memory for a worker's log"};
    }
    return {};
}

Status Worker::start() noexcept {
    stop_fd_ = Fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    begin_fd_ = Fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!stop_fd_.valid() || !begin_fd_.valid()) {
        return {StatusCode::UNAVAILABLE, "no eventfd for a worker"};
    }
    pthread_attr_t attributes{};
    if (::pthread_attr_init(&attributes) != 0) {
        return {StatusCode::UNAVAILABLE, "no thread attributes"};
    }
    const bool sized =
        ::pthread_attr_setstacksize(&attributes, WORKER_STACK_BYTES) == 0;
    const int created = sized ? ::pthread_create(
                                    &thread_, &attributes,
                                    [](void* self) -> void* {
                                        static_cast<Worker*>(self)->run();
                                        return nullptr;
                                    },
                                    this)
                              : -1;
    // Destroying attributes that were initialised cannot fail.
    (void)::pthread_attr_destroy(&attributes);
    if (created != 0) {
        return {StatusCode::UNAVAILABLE, "cannot start the worker thread"};
    }
    started_ = true;
    return {};
}

void Worker::begin(PointHandles handles, SystemTagHandles system) noexcept {
    handles_ = std::move(handles);
    system_ = std::move(system);
    begun_.store(true, std::memory_order_release);
    raise(begin_fd_);
}

bool Worker::offer(std::unique_ptr<EngineHandover>& handover) noexcept {
    if (!handover || offered_.load(std::memory_order_acquire) != nullptr ||
        retired_.load(std::memory_order_acquire) != nullptr) {
        return false;
    }
    offered_.store(handover.release(), std::memory_order_release);
    // A wake like a stop's, without the stop: the begin eventfd is read by
    // nothing once the thread has begun, so the order eventfd wakes it.
    if (link_ != nullptr) {
        link_->wake_worker();
    }
    return true;
}

std::unique_ptr<Transport> Worker::take_kept(KeptState& counts) noexcept {
    if (!returned() || !kept_.has_value()) {
        return nullptr;
    }
    counts = *kept_;
    kept_.reset();
    return std::move(transport_);
}

std::unique_ptr<EngineHandover> Worker::take_retired() noexcept {
    return std::unique_ptr<EngineHandover>(
        retired_.exchange(nullptr, std::memory_order_acquire));
}

void Worker::acknowledge(EngineHandover* taken, std::uint64_t epoch) noexcept {
    retired_.store(taken, std::memory_order_release);
    acknowledged_.store(epoch, std::memory_order_release);
}

void Worker::adopt(std::unique_ptr<ChannelEngine>& engine) noexcept {
    EngineHandover* offered = offered_.load(std::memory_order_acquire);
    if (offered == nullptr || engine->order_in_progress()) {
        return;
    }
    // Built by the main thread with both; without them the offer is never
    // taken, and the reload ends as a stall (D-218).
    if (!writer_.has_value() || !offered->system.has_value() ||
        offered->engine == nullptr) {
        return;
    }
    TagWriter& writer = *writer_;
    SystemTags& system = *offered->system;
    offered->engine->set_order_host(*this);
    // Refused while an order is in progress; tried again at the next
    // boundary (D-216).
    if (!offered->engine->take_over(*engine, offered->carry)) {
        return;
    }
    offered_.store(nullptr, std::memory_order_relaxed);
    // The old engine's events, logged under its own positions first.
    hand_events(*engine);
    // The pending STRING writes view the old engine's texts: written now,
    // while it is alive, before it goes back to be freed, on every path
    // below (D-238). The loop's notify follows. Not real-time.
    writer.write_pending();
    // Swaps only: the old side goes back to the main thread, which frees it
    // (nothing is allocated or freed here).
    std::swap(engine, offered->engine);
    std::swap(channel_, offered->channel);
    named_channel_.store(channel_, std::memory_order_release);
    if (offered->stall_limit_ns > 0) {
        stall_limit_ns_.store(offered->stall_limit_ns,
                              std::memory_order_release);
    }
    std::swap(caps_, offered->caps);
    writer.rebind(offered->handles, system, offered->room);
    // The new log goes on with the old one's window (D-314).
    swap_in_log(events_, offered->events, clock_->realtime_ns());
    if (offered->transport != nullptr) {
        // A reconnect: the old transport goes back with the rest, closed
        // in order by this thread before the new one is first used
        // (`close_retired`, the committee on PR 271; D-218).
        transport_->set_wake(-1);
        std::swap(transport_, offered->transport);
        transport_->set_wake(stop_fd_.get());
    }
    engine_ = engine.get();
    // Orders still in the ring are of the old configuration: they are
    // mapped by its carry (the lead's B2).
    std::swap(older_carry_, offered->carry);
    carried_from_ = config_epoch_;
    config_epoch_ = offered->epoch;
    // The device views by the new positions, at once (the C++ review of PR
    // 267: the host's epochs are indexed by position).
    publish_states(*engine);
    writer.publish_system(*engine, *channel_, clock_->monotonic_ns(), true);
    // The loop notifies once, right after (one notify a cycle; 5.3). With
    // an old transport to close, the acknowledgement waits for the close.
    if (offered->transport != nullptr) {
        closing_ = offered;
        return;
    }
    acknowledge(offered, config_epoch_);
}

void Worker::close_retired() noexcept {
    if (closing_ == nullptr) {
        return;
    }
    // The old endpoint, closed in order (FIN, 7.3) before the new engine's
    // first step, so that a serial port's lock is free and a device that
    // takes one connection has none left over; then handed back, closed.
    closing_->transport->close(false);
    acknowledge(closing_, config_epoch_);
    closing_ = nullptr;
}

bool Worker::adopt_idle() noexcept {
    EngineHandover* offered = offered_.load(std::memory_order_acquire);
    if (offered == nullptr || !writer_.has_value() ||
        !offered->system.has_value()) {
        return false;
    }
    TagWriter& writer = *writer_;
    SystemTags& system = *offered->system;
    offered_.store(nullptr, std::memory_order_relaxed);
    std::swap(channel_, offered->channel);
    named_channel_.store(channel_, std::memory_order_release);
    if (offered->stall_limit_ns > 0) {
        stall_limit_ns_.store(offered->stall_limit_ns,
                              std::memory_order_release);
    }
    std::swap(caps_, offered->caps);
    writer.write_pending();  // none without an engine; rebind wants none
    writer.rebind(offered->handles, system, offered->room);
    std::swap(older_carry_, offered->carry);
    carried_from_ = config_epoch_;
    config_epoch_ = offered->epoch;
    writer.publish_idle(*channel_);
    acknowledge(offered, config_epoch_);
    return true;
}

EngineOrder engine_order_of(const Order& order) noexcept {
    // A READ_NOW names its point (8.14; D-183).
    const bool read_now = order.output == NO_OUTPUT;
    return EngineOrder{
        .ticket = order.ticket,
        .expiry_ns = order.request.expiry_mono_ns,
        .epoch = order.epoch,
        .pattern = order.value.pattern,
        .device = order.device,
        .output = read_now ? 0 : order.output,
        .point = order.point,
        .list = order.list,
        .width = order.value.width,
        .read_now = read_now,
        .auto_source = !read_now && order.request.source == SCADA_SOURCE_AUTO,
        .written = order.value.written};
}

bool place_ring_order(std::uint64_t order_epoch, std::uint64_t running_epoch,
                      const ChannelCarry& older, EngineOrder& order) noexcept {
    if (order_epoch == 0 || order_epoch >= running_epoch) {
        return true;  // of the running configuration
    }
    return ChannelEngine::move_order(older, order);
}

void Worker::request_stop() noexcept {
    stop_.store(true, std::memory_order_release);
    raise(stop_fd_);
}

bool Worker::join_if_returned() noexcept {
    if (!started_) {
        return true;
    }
    if (!returned()) {
        return false;
    }
    // The thread has stored its last phase and returns at once: the join
    // is bounded. A thread joined once is not joined again.
    (void)::pthread_join(thread_, nullptr);
    started_ = false;
    return true;
}

void Worker::fail(Status status) noexcept {
    failure_ = status;
    phase_.store(Phase::FAILED, std::memory_order_release);
}

void Worker::wait_until(std::int64_t next_ns, int extra,
                        bool stop_wakes) noexcept {
    const std::int64_t now = clock_->monotonic_ns();
    // Every wait at most a third of the stall limit (2.6), so that an idle
    // channel moves its counter too.
    const std::int64_t cap = now + (stall_limit_ns() / 3);
    const std::int64_t until = std::min(next_ns == NEVER ? cap : next_ns, cap);
    if (until <= now) {
        return;
    }
    std::array<pollfd, 3> entries{
        pollfd{.fd = stop_wakes ? stop_fd_.get() : -1,
               .events = POLLIN,
               .revents = 0},
        pollfd{.fd = extra, .events = POLLIN, .revents = 0},
        pollfd{.fd = -1, .events = 0, .revents = 0}};
    // On a stream only, POLLRDHUP alone: never POLLIN (transport.h).
    if (transport_ != nullptr && channel_->transport != TransportKind::SERIAL) {
        entries[2] = pollfd{
            .fd = transport_->poll_fd(), .events = POLLRDHUP, .revents = 0};
    }
    const timespec left = to_timespec(until - now);
    // An interrupted or failed wait is a wake like any other: the next
    // step decides.
    (void)::ppoll(entries.data(), entries.size(), &left, nullptr);
}

bool Worker::await_begin() noexcept {
    for (;;) {
        if (stopping()) {
            return false;
        }
        if (begun_.load(std::memory_order_acquire)) {
            return true;
        }
        // No bound: the thread is watched only once it has begun (2.6),
        // and `wait_until` reads what `assign` may be writing.
        std::array<pollfd, 2> entries{
            pollfd{.fd = stop_fd_.get(), .events = POLLIN, .revents = 0},
            pollfd{.fd = begin_fd_.get(), .events = POLLIN, .revents = 0}};
        // An interrupted or failed wait is a wake like any other.
        (void)::ppoll(entries.data(), entries.size(), nullptr, nullptr);
        moved();
    }
}

void Worker::serve(TagWriter& writer) noexcept {
    // Built on this thread: the engine's allocation is this thread's, and
    // so is every tag write (TD 13.2).
    std::unique_ptr<ChannelEngine> engine;
    try {
        engine = std::make_unique<ChannelEngine>(
            *channel_, *protocol_, *transport_, *clock_, writer,
            std::span<const DeviceCaps>(caps_));
    } catch (const std::bad_alloc&) {
        fail({StatusCode::RESOURCE_EXHAUSTED, "no memory for the engine"});
        return;
    }
    if (!engine->status().ok()) {
        fail(engine->status());
        return;
    }
    if (start_kept_.has_value()) {
        // A connection kept across the generation change (D-226): connected
        // from the first write of the system tags, its counts unchanged.
        (void)engine->start_connected(*start_kept_);
    }
    writer.seed(*engine, *channel_);
    // 9.1: "Diagnostic tags are written with their current values", after
    // the walk of the owner wrote them NOT_INIT (D-146).
    writer.publish_system(*engine, *channel_, clock_->monotonic_ns(), true);
    writer.notify();
    // A stop gives up a read in flight and a connect (DI 10, R-14); never a
    // write step, during which the engine sets the wake aside (D-181).
    transport_->set_wake(stop_fd_.get());
    engine_ = engine.get();
    engine->set_order_host(*this);
    publish_states(*engine);
    phase_.store(Phase::RUNNING, std::memory_order_release);
    // At the stop, an order whose first step was sent completes its list
    // (DI 10; the committee's MUST 2): the worker steps on until none is in
    // progress. Every order not started was claimed by the stop, which the
    // command thread made first: the engine sends nothing of it.
    while (!stopping() || engine->order_in_progress()) {
        if (stopping()) {
            // Only the steps of the orders in progress, nothing between
            // them (the committee's MUST 5 on PR 214).
            engine->finish_started();
        }
        const std::int64_t next = engine->step();
        moved();
        publish_states(*engine);
        answer_orders(engine.get());
        // A reload's hand-over, at this boundary (D-218); not at the stop.
        if (!stopping() && offers_open() &&
            (!offer_with_strings_pending_ || writer.has_pending())) {
            adopt(engine);
            // Not real-time: the close is the transport's own system call,
            // in the loop as every other I/O of the channel.
            close_retired();
        }
        writer.publish_system(*engine, *channel_, clock_->monotonic_ns(),
                              false);
        writer.notify();
        refused_.store(writer.refused(), std::memory_order_relaxed);
        hand_events(*engine);
        // After a stop the stop eventfd is readable: this wait returns at
        // once, and the loop ends at its check, or, with an order still in
        // progress, waits for its next step without it.
        wait_until(std::min(next, writer.system_due_ns()), order_wake(),
                   !stopping());
        moved();
    }
    engine_ = nullptr;
    // Kept for the next generation's engine when asked and idle (D-226):
    // open, its wake cleared, its state left showing connected.
    const bool keep = keep_at_stop_.load(std::memory_order_acquire) &&
                      !sent_at_stop_ && engine->idle_connection();
    if (!keep) {
        // Stopped at a boundary: nothing more is read. The close is orderly
        // (a FIN), but on a stream with unread bytes, an abandoned read's
        // answer, the kernel sends a reset instead.
        transport_->close(false);
    }
    transport_->set_wake(-1);
    // The counters' last values, which the period may have held back: a
    // reader after the stop sees every request the channel sent (D-146).
    writer.flush_system(*engine, *channel_, clock_->monotonic_ns());
    if (keep) {
        kept_ = KeptState{.connects = engine->counts().connects,
                          .refused = engine->counts().refused,
                          .channel_state = engine->channel_state()};
    } else {
        // The channel's state says so (11.1), and its devices' as for a
        // channel not connected (3.5; review M3).
        writer.stopped_system(*channel_);
    }
    writer.notify();
    refused_.store(writer.refused(), std::memory_order_relaxed);
    hand_events(*engine);
    // Every count the limit held, so that none is lost at the stop (11.3).
    flush_events();
}

void Worker::publish_states(const ChannelEngine& engine) noexcept {
    if (link_ == nullptr) {
        return;
    }
    publish_devices(*link_, engine.failures(), channel_->devices.size());
}

void Worker::answer_orders(ChannelEngine* engine) noexcept {
    if (link_ == nullptr) {
        return;
    }
    Order order{};
    while (link_->take_order(order)) {
        moved();
        EngineOrder taken = engine_order_of(order);
        // Of the configuration before a take-over: at its new place, or,
        // if it may not run there, ended with nothing sent (the lead's B2;
        // D-218).
        if (!place_ring_order(order.config_epoch, config_epoch_, older_carry_,
                              taken)) {
            (void)link_->refuse(order, SCADA_RESULT_ABORTED,
                                Reason::NOT_STARTED);
            continue;
        }
        // A channel without an engine (a disabled one, whose devices check
        // 8 refuses) executes nothing.
        if (engine == nullptr || !held_.hold(order)) {
            refuse(order, Reason::NOT_SUPPORTED);
            continue;
        }
        // The engine ends it once, through `claim` and `ended` (D-180); a
        // refusal at once, before this returns.
        engine->add_order(taken);
    }
}

void Worker::refuse(const Order& order, Reason reason) noexcept {
    // Nothing when the stop claimed it, and answered it.
    (void)link_->refuse(order, reason);
}

std::uint64_t Worker::epoch(std::uint32_t device) const noexcept {
    return engine_ == nullptr ? 0 : engine_->failures().epoch(device);
}

bool Worker::claim(std::uint64_t ticket) noexcept {
    return held_.claim(*link_, ticket);
}

bool Worker::auto_allowed(std::uint32_t device, std::uint32_t output) noexcept {
    // The output as the running configuration has it: an order moved over
    // a reload is checked under the new entry (R-23).
    if (channel_ == nullptr || device >= channel_->devices.size() ||
        output >= channel_->devices[device].outputs.size()) {
        return false;  // fail closed
    }
    const CompiledOutput& out = channel_->devices[device].outputs[output];
    if (!out.local_blocks_auto) {
        return true;
    }
    return writer_.has_value() &&
           auto_allowed_by(out, writer_->panel(device, output));
}

void Worker::ended(const OrderEnd& end) noexcept {
    if (end.sent &&
        (stopping() || keep_at_stop_.load(std::memory_order_acquire))) {
        // An order outstanding at the stop, answered after it: its
        // connection is not kept (D-226). The stop begins at the drain
        // (DI 9.2 step 1), before the worker is asked to stop: the main
        // thread asks it to keep its connection before the drain, so an
        // answer during the drain counts too (#379).
        sent_at_stop_ = true;
    }
    if (held_.end(*link_, end)) {
        moved();
    }
}

void Worker::flush_events() noexcept {
    if (!events_.has_value()) {
        return;
    }
    flush_at_stop(*events_, clock_->realtime_ns(), LOG_ROOM_STEPS, [this] {
        // The Logger's thread drains the queue at least every 20 ms.
        moved();
        const timespec pause{.tv_sec = 0, .tv_nsec = LOG_ROOM_STEP_NS};
        (void)::ppoll(nullptr, 0, &pause, nullptr);
    });
}

void Worker::hand_events(ChannelEngine& engine) noexcept {
    if (!events_.has_value()) {
        return;
    }
    events_->set_budget(record_budget_.load(std::memory_order_relaxed));
    const std::int64_t now = clock_->monotonic_ns();
    const std::int64_t wall = clock_->realtime_ns();
    EventRecord record;
    for (std::uint32_t device = 0; device < channel_->devices.size();
         ++device) {
        for (std::size_t kind = 0; kind < DEVICE_EVENTS; ++kind) {
            const auto which = static_cast<DeviceEvent>(kind);
            if (engine.take_event(device, which, record)) {
                events_->add(device, which, record, now, wall);
            }
        }
        ExceptionCount counted;
        for (std::size_t slot = 0; slot < EXCEPTION_SLOTS; ++slot) {
            if (engine.take_exceptions(device, slot, counted)) {
                events_->add_exceptions(device, counted, now, wall);
            }
        }
    }
    for (std::size_t kind = 0; kind < CHANNEL_EVENTS; ++kind) {
        const auto which = static_cast<ChannelEvent>(kind);
        if (engine.take_channel_event(which, record)) {
            events_->add_channel(which, record, now, wall,
                                 engine.serial_port());
        }
    }
    events_->due(now, wall);
}

void Worker::run() noexcept {
    // 9.1 first, by owner slot: before this worker waits for anything, so
    // that the tags of the previous life read GOOD for as short a time as
    // the thread's start allows (review M6).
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
    // Built here, on the thread whose writer holds it, as the engine is;
    // without memory the start fails as for the engine (serve).
    Result<PendingRoom> room =
        try_pending_room(*channel_, caps_, handles_.handles.size());
    if (!room.ok()) {
        fail(room.status());
        return;
    }
    writer_.emplace(ctx_, std::move(handles_), std::move(room).value(),
                    std::move(system_));
    TagWriter& writer = *writer_;
    if (!channel_->enabled || transport_ == nullptr) {
        // A disabled channel: its tags are this thread's and written (9.1);
        // it is never connected (CS 4.6), says so in its system tags, and
        // waits for the stop.
        writer.publish_idle(*channel_);
        writer.notify();
        if (link_ != nullptr) {
            for (std::size_t device = 0; device < link_->devices(); ++device) {
                link_->device(device).publish(DeviceStatus::DISABLED);
            }
        }
        // Counted and logged as a running channel's (review M4).
        refused_.store(writer.refused(), std::memory_order_relaxed);
        phase_.store(Phase::RUNNING, std::memory_order_release);
        while (!stopping()) {
            // Check 8 refuses every order to a disabled device; one that
            // came before the state was published still gets its outcome.
            answer_orders(nullptr);
            if (offers_open() && adopt_idle()) {
                writer.notify();
            }
            wait_until(NEVER, order_wake());
            moved();
        }
        phase_.store(Phase::DONE, std::memory_order_release);
        return;
    }
    serve(writer);
    if (phase() != Phase::FAILED) {
        phase_.store(Phase::DONE, std::memory_order_release);
    }
}

namespace {

// The protocol drivers' runner (channel_thread.h): a Worker per thread.
class WorkerRunner final : public ChannelRunner {
public:
    [[nodiscard]] std::unique_ptr<ChannelThread> make_writer(
        scada_ctx* ctx, std::optional<std::uint16_t> owner, Clock& clock,
        TagWriteFn write) const override {
        return std::make_unique<Worker>(ctx, owner, clock, write);
    }

    // Every thread this runner makes is a Worker, which is a
    // ProtocolThread.
    [[nodiscard]] ProtocolThread* protocol(
        ChannelThread& thread) const noexcept override {
        return dynamic_cast<ProtocolThread*>(&thread);
    }
};

}  // namespace

const ChannelRunner& worker_runner() noexcept {
    // Immutable and stateless: one for the process.
    static const WorkerRunner RUNNER;
    return RUNNER;
}

}  // namespace scada::driver::detail
