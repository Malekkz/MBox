#ifndef SCADA_DRIVER_SRC_CHANNEL_THREAD_H
#define SCADA_DRIVER_SRC_CHANNEL_THREAD_H

// The seam between the driver's main thread and the threads that serve its
// channels (#107 slice 107-c0, D-305). `Driver::Impl` keeps the
// orchestration (the attach, the owner checks, the command thread, the
// reload plan, the watchdog's decision and the order of the stop) and
// reaches the threads only through `ChannelThread`; a `ChannelRunner`
// makes them. The protocol drivers' runner makes a `Worker` per thread:
// one per owner, started at the attach to write 9.1, each given one
// channel. `scada-io`'s runner (107-c1) serves its channels from the scan
// thread. The calls are those `Driver::Impl` made on `Worker` before this
// seam, with the same contracts; `Worker` (worker.h) documents how it
// meets each. `ChannelThread` holds the calls every runner's threads
// answer; `ProtocolThread` holds those only a protocol driver's thread has
// (its channel with a transport, kept connections, the engine hand-over of
// a reload), and `Driver::Impl` reaches them only through
// `ChannelRunner::protocol`, so that no runner implements a call it has no
// use for (107-c1a, D-305).

#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"
#include "system_tags.h"
#include "tag_writer.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

struct scada_ctx;

namespace scada::driver::detail {

class SpaceNames;

class OrderLink;
struct EngineHandover;

// One thread that writes the tags of an owner and serves the channel it is
// given. Every call is the main thread's unless it says otherwise.
class ChannelThread {
public:
    // Where the thread is in its life.
    enum class Phase : std::uint8_t {
        STARTING = 1,  // writing the tags of its owner (9.1)
        WRITTEN,       // 9.1 done; waiting for a channel and its handles
        RUNNING,       // in the loop, or idle for a disabled channel
        FAILED,        // `failure()` says why; the thread has returned
        DONE,          // stopped and disconnected; the thread has returned
    };

    ChannelThread() = default;
    // Every implementation's destructor asks the thread to stop and joins
    // it only if it has returned: it never waits without a bound, since
    // `Driver::Impl` ends the process instead of waiting on a stuck thread
    // (DI 2.6, 10).
    virtual ~ChannelThread() = default;
    ChannelThread(const ChannelThread&) = delete;
    ChannelThread& operator=(const ChannelThread&) = delete;
    ChannelThread(ChannelThread&&) = delete;
    ChannelThread& operator=(ChannelThread&&) = delete;

    // Starts the thread, which writes every tag of its owner at once (9.1)
    // and waits. The caller must have blocked the stop signals (DI 2.4).
    // UNAVAILABLE if the thread cannot be had. The thread is created under
    // the normal scheduler (SCHED_OTHER) whatever the caller's policy, or
    // under the caller's where the kernel refuses that (D-349).
    [[nodiscard]] virtual Status start() noexcept = 0;

    // How the started thread was created (D-349): INHERITED only where the
    // caller may not leave SCHED_IDLE. Main thread, after `start`.
    [[nodiscard]] virtual ThreadPolicy policy() const noexcept = 0;

    // Whether `assign` gave it a channel.
    [[nodiscard]] virtual bool assigned() const noexcept = 0;
    // The owner it writes; none for a channel without a tag. Any thread.
    [[nodiscard]] virtual std::optional<std::uint16_t> owner()
        const noexcept = 0;
    // The channel it runs, valid once assigned. Any thread.
    [[nodiscard]] virtual const CompiledChannel& channel() const noexcept = 0;

    // Asks the thread to stop at its next boundary (DI 10; D-181). Any
    // thread, any number of times.
    virtual void request_stop() noexcept = 0;
    // Joins the thread if it has returned; true when it is joined (or was
    // never started).
    virtual bool join_if_returned() noexcept = 0;

    // Moves at every boundary and every wake of a wait (2.6). Any thread.
    [[nodiscard]] virtual std::uint64_t progress() const noexcept = 0;
    // Any thread. Every implementation stores each phase with release and
    // reads it with acquire: `Driver::Impl` relies on it to see, once it
    // reads FAILED, the `failure()` the thread set, and once it reads
    // WRITTEN, the thread's writes of 9.1.
    [[nodiscard]] virtual Phase phase() const noexcept = 0;
    // True once the thread has returned (FAILED or DONE). Any thread.
    [[nodiscard]] virtual bool returned() const noexcept = 0;
    // Valid once the phase is FAILED.
    [[nodiscard]] virtual const Status& failure() const noexcept = 0;
    // The stall limit of the configuration the thread runs (2.6). Any
    // thread.
    [[nodiscard]] virtual std::int64_t stall_limit_ns() const noexcept = 0;
    // Tag writes and notifies the library refused (M9). Any thread.
    [[nodiscard]] virtual std::uint64_t refused_writes() const noexcept = 0;

    // The channel's budget of device, channel and exception records per
    // period (`channel_record_budget`; DI 11.3, D-314). Main thread, at any
    // time: the thread takes it at its next step.
    virtual void set_record_budget(std::size_t budget) noexcept = 0;
};

// The calls only a protocol driver's thread has: its channel with a
// protocol and a transport, the kept connection of a generation change
// (D-226), and the engine hand-over of a live reload (DI 12; D-218). A
// local channel has no transport. It reloads by an end and an open, or
// keeps running unchanged when the io file is identical (D-324); the
// general hand-over of local channels is 107-d2.
class ProtocolThread : public ChannelThread {
public:
    // Gives the waiting thread its channel, after the checked load; all is
    // borrowed but the transport (null for a disabled channel). `kept`: a
    // connection kept across a generation change (D-226). `names`: the
    // protocol's names of its address spaces, read once per driver (D-322).
    // Once, before `set_log`, `set_link`, `prepare` and `begin`.
    virtual void assign(const CompiledChannel& channel,
                        const FrameProtocol& protocol, const SpaceNames& names,
                        std::unique_ptr<Transport> transport,
                        std::vector<DeviceCaps> caps,
                        std::int64_t stall_limit_ns,
                        std::optional<KeptState> kept) noexcept = 0;
    // The queue the thread logs into (11.3, D-148); none: it logs nothing.
    // After `assign`, before `prepare`.
    virtual void set_log(std::shared_ptr<LogQueue> queue) noexcept = 0;
    // The link to the command thread (D-151), borrowed; none: no order
    // comes. After `assign`, before `prepare`.
    virtual void set_link(OrderLink* link) noexcept = 0;
    // Allocates what the thread needs before `begin`. RESOURCE_EXHAUSTED
    // without memory.
    [[nodiscard]] virtual Status prepare() noexcept = 0;
    // Hands the thread its point handles and system tags (D-146) once it
    // is WRITTEN and assigned; it then runs. Once.
    virtual void begin(PointHandles handles,
                       SystemTagHandles system) noexcept = 0;

    // Asks the thread to keep an idle connection at its next stop (D-226).
    // Before the command thread's drain and before `request_stop`, once.
    virtual void keep_connection_at_stop() noexcept = 0;
    // The connection kept at the stop, with its counts in `counts`; null
    // when none was kept. Once the thread has returned.
    [[nodiscard]] virtual std::unique_ptr<Transport> take_kept(
        KeptState& counts) noexcept = 0;

    // --- A reload (DI 12; D-218) ---------------------------------------
    // The tag writer the running engine writes through; null before the
    // thread made it. Once RUNNING.
    [[nodiscard]] virtual TagSink* sink() noexcept = 0;
    // The running transport. Once RUNNING, while no hand-over is offered.
    [[nodiscard]] virtual Transport* transport() const noexcept = 0;
    // The queue it logs into.
    [[nodiscard]] virtual const std::shared_ptr<LogQueue>& log_queue()
        const noexcept = 0;
    // The configuration epoch of the start. Before `begin`.
    virtual void set_config_epoch(std::uint64_t epoch) noexcept = 0;
    // Hands `handover` to the thread, which takes it over at a boundary
    // and acknowledges its epoch. False, `handover` left with the caller,
    // while an earlier one is not yet taken over or taken back.
    [[nodiscard]] virtual bool offer(
        std::unique_ptr<EngineHandover>& handover) noexcept = 0;
    // The configuration epoch the thread runs. Any thread.
    [[nodiscard]] virtual std::uint64_t acknowledged_epoch() const noexcept = 0;
    // The old side of the last take-over, once let go of; null before.
    [[nodiscard]] virtual std::unique_ptr<EngineHandover>
    take_retired() noexcept = 0;
    // For tests only (DriverSettings): before `begin`.
    virtual void set_ignore_offers(bool ignore) noexcept = 0;
    virtual void set_offer_with_strings_pending(bool only) noexcept = 0;
    virtual void set_offer_gate(
        std::function<bool(std::int64_t next_ns)> gate) = 0;
};

// Makes the threads of a driver process. Stateless: the threads it makes
// are the caller's, and it holds nothing of them.
class ChannelRunner {
public:
    ChannelRunner() = default;
    virtual ~ChannelRunner() = default;
    ChannelRunner(const ChannelRunner&) = delete;
    ChannelRunner& operator=(const ChannelRunner&) = delete;
    ChannelRunner(ChannelRunner&&) = delete;
    ChannelRunner& operator=(ChannelRunner&&) = delete;

    // A thread, not started, that writes the tags of `owner` of `ctx` (none
    // for a channel without a tag) through `write`. `ctx` and `clock` are
    // borrowed and must outlive it. May throw std::bad_alloc.
    [[nodiscard]] virtual std::unique_ptr<ChannelThread> make_writer(
        scada_ctx* ctx, std::optional<std::uint16_t> owner, Clock& clock,
        TagWriteFn write) const = 0;

    // `thread`, made by this runner, as a protocol driver's thread; null
    // when this runner's threads have no protocol. The main thread calls
    // the protocol-only calls through it, and never on a thread for which
    // it answers null.
    [[nodiscard]] virtual ProtocolThread* protocol(
        ChannelThread& thread) const noexcept = 0;
};

// The protocol drivers' runner: a `Worker` per thread (worker.h). The same
// object for the whole process; it holds no state.
[[nodiscard]] const ChannelRunner& worker_runner() noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_CHANNEL_THREAD_H
