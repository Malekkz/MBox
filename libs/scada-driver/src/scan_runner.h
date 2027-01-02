#ifndef SCADA_DRIVER_SRC_SCAN_RUNNER_H
#define SCADA_DRIVER_SRC_SCAN_RUNNER_H

// The runner of local I/O (#107 slice 107-c1b1, D-305): every channel of
// the process is served by one scan thread, the writer of owner
// `io.scan` (driver interface contract 13.1). The thread writes 9.1 for
// its owner first, outside SCADA_RT, then waits; once `Driver::Impl` has
// loaded the configuration and resolved the handles, it builds the tag
// sinks and the scan engine on itself (they allocate, outside the cycle)
// and only then runs its first cycle (ScanWorker::run). The main thread
// opens the channels and retries those that failed (ChannelOpener), and
// closes them after the scan thread is joined (step 5 of D-305's stop).
//
// No output until 107-c2b-3: `Driver::Impl` refuses a configuration with one
// before the assign (D-305), so in a process the fail-safe table is empty.
// What it needs of the tags is here (TagHost, `<output>.failsafe`, the
// journal; D-353), shown over the test HAL. With command
// sources each channel has its order link (107-c2a, D-335): the orders of a
// real configuration are READ_NOWs, until outputs are accepted.

#include "channel_end.h"
#include "channel_opener.h"
#include "channel_thread.h"
#include "command_link.h"
#include "fail_safe.h"
#include "fail_safe_log.h"
#include "fd_io.h"
#include "helper_thread.h"
#include "kept_lines.h"
#include "local_stop.h"
#include "log_limit.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scan_engine.h"
#include "scan_worker.h"
#include "system_tags.h"
#include "tag_host.h"
#include "tag_writer.h"

#include <pthread.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct scada_ctx;

namespace scada::driver::detail {

// The wake after a cycle: scada_tag_notify_wake, or a test's stub.
using TagWakeFn = int (*)(scada_ctx*);

// The stall limit of the scan thread (DI 13.1, 2.6): a scan thread that
// does not complete a cycle for 3 periods plus 1 s ends the process.
// Saturates.
[[nodiscard]] std::int64_t scan_stall_limit_ns(std::int64_t period_ns) noexcept;

// What the scan thread is given for one channel at its begin: the handles
// of its point tags (and its outputs' panel inputs, R-21) and of its system
// tags, resolved by the main thread; its order link, POLLED, borrowed until
// the thread is joined, null without command sources; and the generation
// and configuration epoch its orders are of (DI 9.2 step 7, D-217). A
// reload that keeps the thread keeps both (D-324); any other joins it.
struct ScanBegin {
    PointHandles points;
    SystemTagHandles system;
    // What control lost of its outputs is read from (8.13.2; D-353).
    ChannelWatch watch;
    OrderLink* link = nullptr;
    std::uint32_t generation = 0;
    std::uint64_t config_epoch = 0;
};

// The thread that writes owner `io.scan` and serves every channel.
class ScanThread final : public ChannelThread {
public:
    // `ctx`, `clock` and `hal` are borrowed and must outlive the thread.
    // `period_ns` is above 0. `wake` is called with `ctx` once after every
    // cycle (DI 2.5, D-331); a test gives a stub.
    ScanThread(scada_ctx* ctx, std::optional<std::uint16_t> owner, Clock& clock,
               TagWriteFn write, const Hal& hal, std::int64_t period_ns,
               TagWakeFn wake = &scada_tag_notify_wake) noexcept;
    // Asks the thread to stop and joins it only if it has returned
    // (channel_thread.h).
    ~ScanThread() override;
    ScanThread(const ScanThread&) = delete;
    ScanThread& operator=(const ScanThread&) = delete;
    ScanThread(ScanThread&&) = delete;
    ScanThread& operator=(ScanThread&&) = delete;

    [[nodiscard]] Status start() noexcept override;
    [[nodiscard]] ThreadPolicy policy() const noexcept override {
        return policy_;
    }
    [[nodiscard]] bool assigned() const noexcept override;
    [[nodiscard]] std::optional<std::uint16_t> owner() const noexcept override {
        return owner_;
    }
    // The first channel it serves: the name a record of the thread gives.
    [[nodiscard]] const CompiledChannel& channel() const noexcept override;
    void request_stop() noexcept override;
    bool join_if_returned() noexcept override;
    // The waits before the first cycle, then the scan's cycles.
    [[nodiscard]] std::uint64_t progress() const noexcept override;
    [[nodiscard]] Phase phase() const noexcept override {
        return phase_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool returned() const noexcept override;
    [[nodiscard]] const Status& failure() const noexcept override {
        return failure_;
    }
    // The scan's stall limit (13.1, 2.6) from ScanPeriod's limit period:
    // 3 × max(old, new) + 1 s for the cycle that straddles a re-time.
    [[nodiscard]] std::int64_t stall_limit_ns() const noexcept override;
    [[nodiscard]] std::uint64_t refused_writes() const noexcept override;
    // Any thread: the wakes after cycles (D-331), and those the library
    // refused (a futex wake the kernel refused; the consumers still wake
    // within 100 ms, TD 8.4).
    [[nodiscard]] std::uint64_t wakes() const noexcept {
        return wakes_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t refused_wakes() const noexcept {
        return refused_wakes_.load(std::memory_order_relaxed);
    }
    // Any thread: the scan period from the scan's next cycle boundary on,
    // a live re-time (D-323); before the scan runs, its first. One store to
    // the thread's ScanPeriod, the one source its worker reads: a period
    // asked for at any moment, the worker's build included, is the one
    // taken. False, and nothing changes, for a period of 0 or less.
    bool set_period(std::int64_t period_ns) noexcept;
    // The scan period's one source, which a helper reads (D-359), and the
    // SCHED_FIFO priority asked for.
    [[nodiscard]] const ScanPeriod& period() const noexcept { return period_; }
    [[nodiscard]] int priority() const noexcept { return priority_; }
    // Any thread: true once the scan's SCHED_FIFO request is decided (its
    // worker runs), with `applied` set. `self` is a ScanThread; the shape is
    // a helper's (HelperThread::Setup::scan_decided).
    static bool realtime_decided(const void* self, bool& applied) noexcept;
    // For tests only: called on the scan thread once its worker is built,
    // before the worker is published and runs; none by default. Main
    // thread, before `begin`.
    // For tests only (D-410), main thread, before `begin`: the worker arms
    // 13.1's slow-call rule whatever the scheduling
    // (ScanWorker::assume_realtime_for_tests).
    void assume_realtime_for_tests(bool assumed) noexcept {
        assume_realtime_ = assumed;
    }
    void set_built_hold(void (*hold)(void*), void* context) noexcept {
        built_hold_ = hold;
        built_hold_context_ = context;
    }
    // For tests only, main thread, before `rebuild`: called on the scan
    // thread once a rebuild has published its set, before its worker runs;
    // none by default.
    void set_rebuilt_hold(void (*hold)(void*), void* context) noexcept {
        rebuilt_hold_ = hold;
        rebuilt_hold_context_ = context;
    }
    // For tests only, main thread, before `rebuild`: called on the scan
    // thread once a rebuild's set is built aside, before its point of no
    // return (the stop check); none by default.
    void set_aside_hold(void (*hold)(void*), void* context) noexcept {
        aside_hold_ = hold;
        aside_hold_context_ = context;
    }
    // Local channels log no device records yet; kept for 107-c2b's.
    void set_record_budget(std::size_t /*budget*/) noexcept override {}

    // Main thread, once, before `begin`: the channels it serves (borrowed;
    // they outlive the thread), the opener whose slots hand their states
    // over (one per channel, in the same order), the SCHED_FIFO priority
    // asked for before the first cycle (`realtime.io_priority`, 0 for
    // none) and the queue it logs into.
    void assign(std::span<const CompiledChannel> channels,
                ChannelOpener& opener, int priority,
                std::shared_ptr<LogQueue> log) noexcept;
    // Main thread, once it is WRITTEN and assigned: the handles of each
    // channel, in channel order. The thread then builds its sinks and the
    // engine and runs. `control_attach_grace_ns` is 8.13.2 rule 3's grace,
    // counted from the engine's build.
    void begin(std::vector<ScanBegin> channels,
               std::int64_t control_attach_grace_ns = 0) noexcept;
    // A rebuild in place (d2d-1; D-404): the same thread, the only writer
    // of its owner's tags (TD 13.2), serves another configuration's
    // channels without a 9.1 and without the states of a stop.
    //
    // Main thread, while RUNNING with nothing retired: the worker's loop
    // ends at its next cycle boundary, as at a stop, but the thread then
    // publishes no stopped state and waits PAUSED for `rebuild` or a stop.
    // Once per running period; false, and nothing changes, when refused.
    [[nodiscard]] bool pause_for_rebuild() noexcept;
    // Any thread: the loop has ended for a rebuild, and the thread waits
    // (or builds): no cycle runs.
    [[nodiscard]] bool paused() const noexcept;
    // Main thread, once `paused`: the new channels, opener, priority, log
    // and handles, as `assign` and `begin` give them (borrowed; they
    // outlive the thread). Stored, then handed over with release, as
    // `begin` is. The thread builds them aside, writing nothing, checks for
    // a stop, then retires the old set and runs the new. False, and nothing
    // changes, when not paused or already given.
    // `carry`, by the new channel's index: what each takes over of the old
    // engine (ScanEngine::carry_from), so that the rebuild shows nothing on
    // any display; empty, nothing. `control_attach_grace_ns` is as
    // `begin`'s, counted from the first engine's making, whose attach time
    // the rebuilt one keeps (D-404). No default: a grace left out is one
    // ended, and an output moved.
    [[nodiscard]] bool rebuild(std::span<const CompiledChannel> channels,
                               ChannelOpener& opener, int priority,
                               std::shared_ptr<LogQueue> log,
                               std::vector<ScanBegin> begins,
                               std::vector<EngineCarry> carry,
                               std::int64_t control_attach_grace_ns) noexcept;
    // Any thread: the rebuilds run so far; the main thread swaps what it
    // keeps by channel when it sees this move (C++ (c)).
    [[nodiscard]] std::uint64_t rebuilds() const noexcept {
        return rebuilds_.load(std::memory_order_acquire);
    }
    // Main thread, once a rebuild runs: frees the old worker, engine, sinks
    // and hosts it retired, and allows the next pause. False when nothing
    // is retired.
    [[nodiscard]] bool release_retired() noexcept;
    // Main thread: where its looks at the refused regions go (#308).
    [[nodiscard]] RefusalHandover& refusals() noexcept { return refusals_; }
    // The engine once it is built, else null: for its journal, whose one
    // consumer is the main thread. It lives as long as the thread object.
    [[nodiscard]] ScanEngine* engine() noexcept {
        return engine_ready_.load(std::memory_order_acquire);
    }
    // The scan's counts of channel `index`, for its diagnostics. Any thread.
    [[nodiscard]] ScanCounts counts(std::size_t index) const noexcept;
    // The name of channel `index`; empty out of range. Any thread, once
    // assigned.
    [[nodiscard]] std::string_view channel_name(
        std::size_t index) const noexcept;
    // The name of device `device` of channel `index`; empty out of range.
    [[nodiscard]] std::string_view device_name(
        std::size_t index, std::size_t device) const noexcept;
    // The demotions of that device (D-344); none before the engine is built.
    // Any thread.
    [[nodiscard]] Demotions demotions(std::size_t index,
                                      std::size_t device) const noexcept;
    // That device's first sample of another kind than its point's raw type
    // (D-376); none before one, or before the engine is built. Any thread.
    [[nodiscard]] std::optional<SampleKindFault> sample_kind(
        std::size_t index, std::size_t device) const noexcept;
    // The outputs of channel `index`, each device's in order, the name of
    // output `output` among them (empty out of range), and its reopens at
    // hold (ScanEngine::uncertain_reopens; none before the engine is
    // built). Any thread, once assigned.
    [[nodiscard]] std::size_t output_count(std::size_t index) const noexcept;
    [[nodiscard]] std::string_view output_name(
        std::size_t index, std::size_t output) const noexcept;
    [[nodiscard]] std::uint64_t uncertain_reopens(
        std::size_t index, std::size_t output) const noexcept;

private:
    void run() noexcept;
    [[nodiscard]] bool await_begin() noexcept;
    [[nodiscard]] Status build() noexcept;
    // Logs once that the thread could not be named (`error`), after its
    // log queue is given; the scan goes on.
    void log_unnamed(int error) noexcept;
    // After each cycle, on the scan thread, so after its last channel: the
    // system tags (#518), the wake of the cycle's consumers (D-331), then
    // the sinks' refused writes.
    SCADA_RT static void after_cycle(void* self) noexcept;
    // The system tags of every channel (TagWriter::publish_local), on the
    // scan thread once the engine is built.
    SCADA_RT void publish_system(bool all, bool counters_now) noexcept;
    // After the last cycle: the counters' last values, the states after the
    // stop, and one wake-only notify (D-331). Not real-time.
    void publish_stopped() noexcept;
    // The set one assignment builds: what a rebuild makes aside, and
    // retires.
    struct Built {
        std::span<const CompiledChannel> channels;
        std::vector<std::unique_ptr<TagWriter>> sinks;
        std::vector<std::unique_ptr<ScanOrderHost>> hosts;
        std::vector<ScanChannel> served;
        std::unique_ptr<ScanEngine> engine;
        std::unique_ptr<ScanWorker> worker;
    };
    // Builds `out` for `channels` from `begins`, writing nothing (the
    // engine made with `publish` false), so that a stop may still drop it.
    // `carry` is taken over from `old`, when given.
    [[nodiscard]] Status build_aside(
        Built& out, std::span<const CompiledChannel> channels,
        ChannelOpener& opener, std::vector<ScanBegin>& begins,
        std::int64_t grace_ns, const ScanEngine* old = nullptr,
        std::span<const EngineCarry> carry = {}) noexcept;
    // Past the point of no return: the set built becomes the current one,
    // and its first states are written.
    void publish_built(Built& built) noexcept;
    // The worker's loop, then what follows it: a stop, or a pause and a
    // rebuild, again and again.
    void serve() noexcept;
    // PAUSED: waits for `rebuild` or a stop; true for a rebuild.
    [[nodiscard]] bool await_rebuild() noexcept;
    // After the last cycle of this engine (a stop, or a rebuild about to
    // retire it): every order it still holds answered once
    // (ScanEngine::answer_left; D-420, A4). This thread, outside a cycle.
    void answer_left() noexcept;
    // Builds what `rebuild` gave; false when the thread is to end.
    [[nodiscard]] bool rebuild_now() noexcept;
    void fail(Status status) noexcept;
    [[nodiscard]] bool stopping() const noexcept {
        return stop_.load(std::memory_order_acquire);
    }

    scada_ctx* ctx_;
    std::optional<std::uint16_t> owner_;
    Clock* clock_;
    TagWriteFn write_;
    TagWakeFn wake_;
    const Hal* hal_;
    // The one source of the scan period: the worker borrows it (D-323).
    ScanPeriod period_;
    int priority_ = 0;
    void (*built_hold_)(void*) = nullptr;
    void* built_hold_context_ = nullptr;
    void (*rebuilt_hold_)(void*) = nullptr;
    void (*aside_hold_)(void*) = nullptr;
    void* aside_hold_context_ = nullptr;
    void* rebuilt_hold_context_ = nullptr;
    bool assume_realtime_ = false;

    std::span<const CompiledChannel> channels_;
    ChannelOpener* opener_ = nullptr;
    std::shared_ptr<LogQueue> log_;
    std::vector<ScanBegin> begins_;
    std::int64_t grace_ns_ = 0;
    RefusalHandover refusals_;

    // Built on the thread at the begin, read by the main thread once
    // `worker_` is published.
    std::vector<std::unique_ptr<TagWriter>> sinks_;
    std::vector<std::unique_ptr<ScanOrderHost>> hosts_;  // one per channel
    std::vector<ScanChannel> served_;
    std::unique_ptr<ScanEngine> engine_;
    std::unique_ptr<ScanWorker> worker_holder_;
    std::atomic<ScanWorker*> worker_{nullptr};
    std::atomic<ScanEngine*> engine_ready_{nullptr};

    Fd stop_fd_;
    Fd begin_fd_;
    pthread_t thread_{};
    bool started_ = false;
    ThreadPolicy policy_ = ThreadPolicy::NORMAL;  // main thread
    std::atomic<bool> assigned_{false};
    std::atomic<bool> begun_{false};
    std::atomic<bool> stop_{false};
    std::atomic<Phase> phase_{Phase::STARTING};
    std::atomic<std::uint64_t> waits_{0};
    // The rebuild in place: where it is, what `rebuild` gave (written by
    // the main thread while paused, read by this one after `rebuild_given_`
    // with acquire), and the set retired.
    enum class Rebuild : std::uint8_t { NONE = 0, PAUSING, PAUSED };
    std::atomic<Rebuild> rebuild_{Rebuild::NONE};
    std::atomic<bool> rebuild_given_{false};
    std::atomic<std::uint64_t> rebuilds_{0};
    std::span<const CompiledChannel> given_channels_;
    ChannelOpener* given_opener_ = nullptr;
    int given_priority_ = 0;
    std::shared_ptr<LogQueue> given_log_;
    std::vector<ScanBegin> given_begins_;
    std::vector<EngineCarry> given_carry_;
    std::int64_t given_grace_ns_ = 0;
    // The channels the current sinks serve: the scan thread's, apart from
    // `channels_`, which the main thread replaces while paused (C++ (d)).
    std::span<const CompiledChannel> sink_channels_;
    Built retired_;
    std::atomic<bool> retired_held_{false};
    std::atomic<std::uint64_t> refused_{0};
    std::atomic<std::uint64_t> wakes_{0};
    std::atomic<std::uint64_t> refused_wakes_{0};
    Status failure_;
};

// The records of the devices' demotions and returns (D-344), apart from
// the thread and the log so that a test drives it with any clock: per
// device and kind (`io-device-demoted`, `io-device-recovered`), the first
// record at once, then at most one summary per 10 s (D-148's LogLimit),
// each with EPISODES, the events it stands for, so that a device flapping
// for ever writes at most two records of each kind per 10 s and the
// EPISODES of one kind add up to its events. Main thread.
class DemotionLog {
public:
    struct Record {
        bool demoted = false;  // `io-device-demoted`, else recovered
        std::size_t key = 0;   // the device's
        std::uint64_t episodes = 0;
    };

    // For `devices` devices, keys 0 to devices - 1. May throw bad_alloc.
    explicit DemotionLog(std::size_t devices);

    // Device `key` reads `now` at `now_ns` (monotonic): a record of each
    // kind with new events goes to `out` if the limit admits it, else its
    // events are held for the summary. Then every summary due goes to
    // `out`. `out` is appended to.
    void look(std::size_t key, Demotions now, std::int64_t now_ns,
              std::vector<Record>& out);
    // Only the summaries due by `now_ns`.
    void due(std::int64_t now_ns, std::vector<Record>& out);
    // A record that could not be logged: its events are held again.
    void give_back(const Record& record) noexcept;

private:
    static constexpr std::size_t DEMOTED = 0;
    static constexpr std::size_t RECOVERED = 1;
    std::vector<Demotions> seen_;
    LogLimit limit_;
};

// The records of helper stalls (DI 11.3, 13.1; D-359), apart from the
// thread and the log as DemotionLog is: per channel, `io-helper-stalled` for
// the stalls since the last look, the first at once, then at most one
// summary per 10 s (D-148's LogLimit), each with EPISODES, so that a
// chronically slow helper writes at most two records per 10 s and the
// EPISODES add up to its stalls. The return has no record of its own:
// `io-device-recovered` carries it. Main thread.
class StallLog {
public:
    struct Record {
        std::size_t channel = 0;
        std::uint64_t episodes = 0;
    };

    // For `channels` channels. May throw bad_alloc.
    explicit StallLog(std::size_t channels);

    // Channel `channel` has counted `stalls` stalls by `now_ns`: a record
    // of the new ones goes to `out` if the limit admits it, else they are
    // held for the summary; then every summary due goes to `out`, which is
    // appended to.
    void look(std::size_t channel, std::uint64_t stalls, std::int64_t now_ns,
              std::vector<Record>& out);
    // A record that could not be logged: its stalls are held again.
    void give_back(const Record& record) noexcept;

private:
    std::vector<std::uint64_t> seen_;
    LogLimit limit_;
};

// The runner of local I/O. Held by its `Driver::Impl`, declared before the
// threads it makes so that it outlives every one of them; the opener it
// holds is the main thread's.
// It is the opener's helper host too (D-359): it owns the helper threads,
// one per channel placed on a helper, started at that channel's first open
// on the main thread, and stopped and joined after the scan thread (D-305
// step 4), before any channel is closed.
// How a helper thread was had for a channel (D-410): STARTED, or why not,
// for `io-channel-placement`'s REASON at a move that found none.
enum class HelperStart : std::uint8_t { STARTED, NO_MEMORY, NO_THREAD };

// Makes `helper` from `setup` and starts it; `helper` is null unless
// STARTED. Main thread.
using HelperStartFn =
    HelperStart (*)(std::unique_ptr<HelperThread>& helper,
                    const HelperThread::Setup& setup) noexcept;

// The production HelperStartFn: NO_MEMORY when the helper cannot be
// allocated, NO_THREAD when its thread cannot be created.
[[nodiscard]] HelperStart start_helper_thread(
    std::unique_ptr<HelperThread>& helper,
    const HelperThread::Setup& setup) noexcept;

class ScanRunner final : public ChannelRunner, private HelperHost {
public:
    // `hal` is borrowed and outlives the runner. `period_ns` above 0.
    // `wake`: the scan threads' wake after each cycle (D-331).
    ScanRunner(const Hal& hal, std::int64_t period_ns,
               TagWakeFn wake = &scada_tag_notify_wake) noexcept
        : hal_(&hal), period_ns_(period_ns), wake_(wake) {}

    // For tests only (D-410), before `make_writer`: each scan thread made
    // from now on arms 13.1's slow-call rule whatever its scheduling
    // (DriverSettings::assume_realtime_for_tests).
    void assume_realtime_for_tests(bool assumed) noexcept {
        assume_realtime_ = assumed;
    }
    // For tests only (D-410), before the first helper starts: helpers are
    // made and started by `start` in place of start_helper_thread, so that
    // a test can make one fail. No production code calls it.
    void start_helpers_for_tests(HelperStartFn start) noexcept {
        start_helper_ = start;
    }
    // A ScanThread. May throw std::bad_alloc.
    [[nodiscard]] std::unique_ptr<ChannelThread> make_writer(
        scada_ctx* ctx, std::optional<std::uint16_t> owner, Clock& clock,
        TagWriteFn write) const override;
    // Local threads have no protocol: always null.
    [[nodiscard]] ProtocolThread* protocol(
        ChannelThread& /*thread*/) const noexcept override {
        return nullptr;
    }

    // Main thread, at the assign: `thread` (one this runner made) serves
    // every channel of `channels`, which outlive the opener. Builds the
    // opener, which logs into `main_log`. `priority`: the scan thread's
    // SCHED_FIFO priority, 0 for none. RESOURCE_EXHAUSTED without memory;
    // INVALID_ARGUMENT for a thread this runner did not make.
    [[nodiscard]] Status assign(ChannelThread& thread,
                                std::span<const CompiledChannel> channels,
                                const Clock& clock, int priority,
                                std::shared_ptr<LogQueue> main_log,
                                std::shared_ptr<LogQueue> scan_log) noexcept;
    // The rebuild in place (d2d-1; D-404), main thread. `pause` asks the
    // scan to pause (ScanThread::pause_for_rebuild); from then on `poll`
    // opens nothing and logs nothing (C++ (c)) until it sees the rebuild
    // run. False when the scan refused.
    [[nodiscard]] bool pause() noexcept;
    // Whether the scan paused, waiting for `rebuild`.
    [[nodiscard]] bool paused() const noexcept {
        return scan_ != nullptr && scan_->paused();
    }
    // Once paused, with every helper joined: the opener and the records
    // for `channels` (which outlive them) are built aside, and the scan is
    // given them (ScanThread::rebuild, with `carry`). `poll` swaps them in
    // once it sees the rebuild run. RESOURCE_EXHAUSTED without memory;
    // FAILED_PRECONDITION when not paused or a helper still runs.
    [[nodiscard]] Status rebuild(std::span<const CompiledChannel> channels,
                                 std::vector<ScanBegin> begins,
                                 std::vector<EngineCarry> carry, int priority,
                                 std::shared_ptr<LogQueue> scan_log,
                                 std::int64_t control_attach_grace_ns) noexcept;
    // `rebuild` in two (d2d-2): `prepare_rebuild` builds the opener and the
    // records aside, then `seed`, `adopt_handed` and `reopen_next` go to
    // that opener, so that the states handed over are in its slots before
    // the rebuilt scan's first cycle; `start_rebuild` gives them to the scan.
    [[nodiscard]] Status prepare_rebuild(
        std::span<const CompiledChannel> channels) noexcept;
    [[nodiscard]] Status start_rebuild(
        std::span<const CompiledChannel> channels,
        std::vector<ScanBegin> begins, std::vector<EngineCarry> carry,
        int priority, std::shared_ptr<LogQueue> scan_log,
        std::int64_t control_attach_grace_ns) noexcept;
    // A rebuild was given, and `poll` has not yet seen it run.
    [[nodiscard]] bool rebuilding() const noexcept { return next_ != nullptr; }
    // Once the rebuild runs: frees what it retired, the old opener with
    // the scan's old set, and allows the next pause. False when nothing is
    // retired.
    [[nodiscard]] bool release_retired() noexcept;
    // Main thread, outside the cycle: the opener's opens and retries
    // (13.5), then the devices' demotions logged (D-344), then the outputs
    // reopened at hold (io-output-level-uncertain; D-351), then the
    // fail-safe journal (8.13.5, D-274). Returns the earliest retry still to
    // come, NEVER_NS without an opener. With `open` false no channel is
    // opened, the rest is done, and NEVER_NS is returned (D-354).
    // With `moves` false (tests only: a move held, d2d-2), the channels the
    // scan set MOVING stay so.
    std::int64_t poll(std::int64_t now, bool open = true,
                      bool moves = true) noexcept;
    // Main thread, before channel `place.channel` takes a state handed over:
    // output `place` shows `seed` at its take-over (D-404).
    void seed(const OutputAt& place, const OutputSeed& seed) noexcept;
    // Main thread, after `assign` and before the first `poll`: channel
    // `index` takes `state`, handed over from the previous generation
    // (D-404), with no open.
    // A state not taken (no opener, or `index` out of range) is given
    // back, for its close (13.5): never dropped.
    // NOLINTNEXTLINE(readability-make-member-function-const): it changes the opener, which it reaches by a pointer
    [[nodiscard]] std::unique_ptr<HalChannelState> adopt_handed(
        std::size_t index, std::unique_ptr<HalChannelState> state) noexcept {
        ChannelOpener* const opener = target_opener();
        if (opener == nullptr) {
            return state;
        }
        return opener->adopt_handed(index, std::move(state));
    }
    // Main thread, after `assign` and before the first `poll`: channel
    // `index`'s opens are reopens until one succeeds (D-351): its device
    // answered GONE while its lines were held (KeptLines::reopens).
    // NOLINTNEXTLINE(readability-make-member-function-const): it changes the opener, which it reaches by a pointer
    void reopen_next(std::size_t index) noexcept {
        if (ChannelOpener* const opener = target_opener()) {
            opener->reopen_next(index);
        }
    }
    // The opener `seed`, `adopt_handed` and `reopen_next` go to: a rebuild's
    // prepared one, else the running one.
    // For tests: the setup of the helper channel `index` runs on, of the
    // records a rebuild prepared while one is (as `target_opener`), else of
    // the running ones; null for none.
    [[nodiscard]] const HelperThread::Setup* helper_setup(
        std::size_t index) const noexcept {
        const std::vector<std::unique_ptr<HelperThread>>& helpers =
            next_ != nullptr ? next_->helpers : helpers_;
        return index < helpers.size() && helpers[index] != nullptr
                   ? &helpers[index]->setup()
                   : nullptr;
    }
    [[nodiscard]] ChannelOpener* target_opener() const noexcept {
        if (next_ != nullptr && next_->opener != nullptr) {
            return next_->opener.get();
        }
        return opener_.get();
    }
    // Main thread: what scada_tag_map_status returned just now, for rule 2
    // of control lost (#308; D-272), stamped with the clock given at the
    // assign, by which the scan judges its age. Nothing without a scan
    // thread.
    void feed_refusal(int code, const scada_map_status& status) noexcept;
    // Main thread: no open from now on (the start of the stop).
    void stop_opening() noexcept;
    // Any thread: `thread` (one this runner made) scans at `period_ns` from
    // its next cycle boundary on (ScanThread::set_period; D-323).
    // INVALID_ARGUMENT for a thread this runner did not make or a period
    // of 0 or less.
    [[nodiscard]] static Status retime(ChannelThread& thread,
                                       std::int64_t period_ns) noexcept;
    // Main thread, once per attach, while the scan runs: the outputs end
    // (13.4, 13.5; D-355), at a process stop by `begin_stop`, once the command
    // thread is joined, or while the process goes on by `begin_end`. `end` and
    // `failures` outlive the runner's `release`. False, and nothing is begun,
    // without a scan that serves channels, or once one was begun.
    bool begin_stop(std::int64_t now, std::int64_t budget_ns) noexcept;
    bool begin_end(std::int64_t now, std::int64_t budget_ns,
                   const ChannelEnd& end, EndFailureLimit& failures) noexcept;
    // Main thread, at each tick after it: true once the writes are done or
    // the bound has passed, and when nothing was begun; then the scan thread
    // is stopped and joined, and `close_all` ends it.
    [[nodiscard]] bool step_end(std::int64_t now) noexcept;
    // Main thread, at a reload in place (d2d-2; D-404), once `step_end`
    // answered true, the scan paused and `keep` took the lines it keeps:
    // the end's journal posted, the channels left in the opener (removed
    // ones) closed after their ends, as `close_all` does; then another end
    // may be begun at the next reload. The count of states closed that the
    // scan had not taken over.
    std::size_t finish_reload_end() noexcept;
    // Main thread, at a stop while a reload's end runs (d2d-2): that end is
    // dropped, its journal posted, and the engine told to give it up, so
    // that `begin_stop` begins the stop's, which ends every output and is
    // waited for by its own request (D-419). Closes nothing.
    void abandon_end() noexcept;
    // Main thread, while the scan runs: the limit of the generation change
    // passed before it was joined (CS 13.5, G6): every row that does not end
    // goes safe.
    void generation_limit() noexcept;
    // Main thread, after the scan thread is joined and before `close_all`:
    // the open channels with an output `kept` plans, moved to it, which then
    // holds their lines (13.5, D-355). Allocates nothing.
    // A channel whose state was given back (GONE), or whose helper answered
    // GONE after the scan's last cycle (taken here, D-406), is held gone:
    // closed with no call, and reopened as a REOPEN, never at LEVEL.
    void keep(KeptLines& kept) noexcept;
    // Main thread, after the scan thread is joined (D-305 step 5): logs
    // what is left of the fail-safe journal, then closes every channel
    // opened. Returns how many states the scan thread never
    // took over.
    std::size_t close_all() noexcept;
    // Main thread, after `close_all` and once its threads are gone: the
    // opener is freed, for the next attach.
    void release() noexcept;
    // Main thread: every helper returned when asked to stop (D-359). False
    // once one was given up on: its thread, its channel's state and what
    // they borrow are left, and the process must end without destructors.
    [[nodiscard]] bool helpers_joined() const noexcept { return !stuck_; }

private:
    // Logs what `demotions_` gives for every device (D-344): the
    // demotions and returns since the last look, and the summaries due.
    void log_demotions(std::int64_t now) noexcept;
    // Logs what `stalls_` gives for every helper channel (D-359).
    void log_stalls(std::int64_t now) noexcept;
    // Logs `io-slow-calls` (DI 11.3, 13.1; D-410) for each channel's slow
    // calls on the scan thread while its rule is not armed, limited as
    // `io-helper-stalled` is, with the slowest of them (MAX_US). A helper's
    // calls are not the scan thread's, and an armed channel's are the
    // window's: neither has such a record.
    void log_slow_calls(std::int64_t now) noexcept;
    bool log_slow_call(const StallLog::Record& record) noexcept;
    // Logs `io-slow-call-move-refused` (NOTICE; DI 11.3, 13.1; D-411) once
    // per channel and generation: the rule held for a channel that serves
    // an output, which is never moved. Its slow calls stay `io-slow-calls`'.
    void log_move_refused(std::size_t index) noexcept;
    // Logs `io-sample-kind` once for each device whose scan has seen a
    // sample of another kind than its point's raw type (DI 5.1, 11.3;
    // D-376); one the queue refuses goes at a later poll.
    void log_sample_kinds() noexcept;
    bool log_stall(const StallLog::Record& record) noexcept;
    // Makes `ending_` and gives it; null when there is nothing to end.
    LocalStop* make_ending() noexcept;
    // The journal's records, if any output has a fail-safe action: as many
    // as the log queue has room for, or, with `last`, all of them.
    void drain_journal(bool last = false) noexcept;
    // Main thread, the scan and the helpers joined (keep): takes the result
    // channel `index`'s helper published and the scan never took, and says
    // whether a call of it answered GONE (D-406). False for a channel not
    // open or not on a helper.
    [[nodiscard]] bool untaken_gone(std::size_t index) noexcept;
    // HelperHost: channel `index` runs on its helper with `state` (D-359),
    // the helper started at its first use.
    [[nodiscard]] bool give_to_helper(std::size_t index,
                                      HalChannelState& state) noexcept override;
    // give_to_helper, saying why no helper could be had (D-410). Called
    // without the runner's setup, it ends the process (#685).
    [[nodiscard]] HelperStart to_helper(std::size_t index,
                                        HalChannelState& state) noexcept;
    // Stops and joins every helper (D-305 step 4); each returns at its next
    // cycle boundary, after the call it is in. The wait is bounded (DI 13.1;
    // D-359, the committee's ruling on the f1b plan): per call, a helper
    // whose call in progress has run the channel's call bound plus 1 s is
    // given up on, and none is waited for past twice its bound plus 1 s from
    // the start of the wait, so at most 11 s. One given up on is abandoned,
    // logged `io-helper-stuck`, its slot abandoned and its thread left.
    // False if one was.
    bool join_helpers() noexcept;
    // join_helpers' wait for the helper of channel `index`, asked to stop at
    // `start_ns`: true once it ended.
    bool wait_for(std::size_t index, HelperThread& helper,
                  std::int64_t start_ns) noexcept;
    void give_up(std::size_t index, std::unique_ptr<HelperThread>& helper,
                 std::int64_t start_ns) noexcept;
    // `channel`: its name, of the records the helper was built from (#687).
    void log_helper_started(std::string_view channel,
                            std::size_t index) noexcept;
    // `io.h` and at most ten digits.
    static constexpr std::size_t HELPER_NAME_BYTES = 16;
    // `io.h<index>`, the helper's thread name, in `name`'s storage.
    [[nodiscard]] static std::string_view helper_name(
        std::size_t index, std::array<char, HELPER_NAME_BYTES>& name) noexcept;
    // 13.1's move (D-410), at each poll: every channel the scan set MOVING
    // is given to its helper, the helper started if needed, and its slot set
    // OPEN on the helper; or, if no helper could be had, OPEN on the scan
    // thread again, never to move. Each move is logged and remembered.
    void finish_moves() noexcept;
    // Channel `index` moved (or, at the end of its generation, is to): its name
    // kept for every later generation (D-410), and `io-channel-moved`
    // logged with THREAD (`none` when it has no helper yet).
    void note_moved(std::size_t index, std::string_view thread) noexcept;
    // `channel` kept in the moved list, once; false if it could not be (no
    // memory).
    [[nodiscard]] bool remember_moved(std::string_view channel) noexcept;
    // One record of `record`; false if it could not be made or queued.
    bool log_record(const DemotionLog::Record& record) noexcept;
    // Logs the outputs reopened at hold since the last look (the committee
    // on #525, Q2; D-351): one WARNING `io-output-level-uncertain` per
    // output, limited as `io-device-demoted` (D-148), with EPISODES.
    void log_uncertain(std::int64_t now) noexcept;
    struct Uncertain {
        std::size_t key = 0;  // in `output_keys_`
        std::uint64_t episodes = 0;
    };
    bool log_uncertain_record(const Uncertain& record) noexcept;

    // What one assignment's channels need: the opener and the records kept
    // by channel, device and output. Built aside for a rebuild, so that the
    // swap is one move on the main thread (C++ (c)).
    struct Records {
        // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a record the runner moves whole; its destructor only orders the helpers' joins
        std::unique_ptr<ChannelOpener> opener;
        std::vector<std::pair<std::size_t, std::size_t>> keys;
        std::optional<DemotionLog> demotions;
        std::vector<bool> kinds_logged;
        std::optional<StallLog> stalls;
        std::optional<StallLog> slow;
        std::vector<std::uint64_t> slow_logged_cycles;
        std::vector<bool> refusal_logged;
        std::vector<std::pair<std::size_t, std::size_t>> output_keys;
        std::vector<std::uint64_t> uncertain_seen;
        std::optional<LogLimit> uncertain_limit;
        std::span<const CompiledChannel> channels;
        // The buffers one look reuses, with their room taken here.
        std::vector<StallLog::Record> slow_records;
        std::vector<DemotionLog::Record> records;
        std::vector<StallLog::Record> stall_records;
        std::vector<Uncertain> uncertain_records;
        std::vector<std::unique_ptr<HelperThread>> helpers;
        // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)

        Records() = default;
        Records(const Records&) = delete;
        Records& operator=(const Records&) = delete;
        Records(Records&&) noexcept = default;
        // Deleted: a defaulted move assignment would free the old opener
        // before joining its helpers (members in order), against the
        // destructor's order (C++ on PR 690).
        Records& operator=(Records&&) = delete;
        // The helpers first, each stopped and joined, while the opener whose
        // mailboxes and states they use still lives (#687; C++'s review):
        // by this order, not by the members', so a reorder cannot break it.
        ~Records() { helpers.clear(); }
    };
    // May throw std::bad_alloc.
    [[nodiscard]] Records make_records(
        std::span<const CompiledChannel> channels, const Clock& clock) const;
    // Marks on `opener` each of `channels` that 13.1's rule moved in this
    // process (`moved_`), by name: every open places it on a helper (D-410).
    void mark_moved(std::span<const CompiledChannel> channels,
                    ChannelOpener& opener) const noexcept;
    // The records made the runner's: moves only.
    void take(Records records) noexcept;
    // `poll` while a rebuild runs: swaps the records in once the scan has
    // rebuilt; true when it did (and the poll goes on).
    [[nodiscard]] bool rebuilt() noexcept;

    const Hal* hal_;
    std::int64_t period_ns_;
    TagWakeFn wake_;
    bool assume_realtime_ = false;
    HelperStartFn start_helper_ = &start_helper_thread;
    std::unique_ptr<ChannelOpener> opener_;
    // Set at the assign.
    ScanThread* scan_ = nullptr;
    const Clock* clock_ = nullptr;
    std::shared_ptr<LogQueue> log_;
    std::optional<DemotionLog> demotions_;
    std::unique_ptr<FailSafeLog> journal_;  // made at the first look
    std::optional<LocalStop> ending_;       // set by begin_stop, begin_end
    // Each device's key in `demotions_`: channel, then device.
    std::vector<std::pair<std::size_t, std::size_t>> keys_;
    std::vector<DemotionLog::Record> records_;  // one look's, reused
    // By key: the device's `io-sample-kind` was logged (D-376).
    std::vector<bool> kinds_logged_;
    std::optional<StallLog> stalls_;
    std::vector<StallLog::Record> stall_records_;  // one look's, reused
    // `io-slow-calls`' limit, the same as the stalls' (D-410); per channel,
    // the scan's cycles at the channel's last record (its CYCLES).
    std::optional<StallLog> slow_;
    std::vector<StallLog::Record> slow_records_;
    std::vector<std::uint64_t> slow_logged_cycles_;
    // Per channel: its `io-slow-call-move-refused` was logged (D-411).
    std::vector<bool> refusal_logged_;
    // The channels of the assign, and their helpers by index (null: none).
    std::span<const CompiledChannel> channels_;
    std::vector<std::unique_ptr<HelperThread>> helpers_;
    bool stuck_ = false;  // a helper was given up on
    // The names of the channels 13.1's rule moved, in any generation of the
    // process (D-410): each later open places them on a helper.
    std::vector<std::string> moved_;

    // Each output's key for `log_uncertain`: channel, then the output's
    // index within it; the reopens seen at the last look; the limit; one
    // look's records, reused.
    std::vector<std::pair<std::size_t, std::size_t>> output_keys_;
    std::vector<std::uint64_t> uncertain_seen_;
    std::optional<LogLimit> uncertain_limit_;
    std::vector<Uncertain> uncertain_records_;

    // The rebuild in place: the records built aside, the old engine whose
    // journal is drained at the swap, the scan's rebuilds seen, and the
    // old opener, alive as long as the scan's retired set.
    std::unique_ptr<Records> next_;
    ScanEngine* paused_engine_ = nullptr;
    std::uint64_t rebuilds_seen_ = 0;
    std::unique_ptr<ChannelOpener> retired_opener_;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SCAN_RUNNER_H
