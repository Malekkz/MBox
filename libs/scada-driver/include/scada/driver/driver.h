#ifndef SCADA_DRIVER_DRIVER_H
#define SCADA_DRIVER_DRIVER_H

// A driver process (driver interface contract 2.4, 2.6, 9.1, 10; decision
// D-142): the main thread and one worker thread per channel. A protocol's
// executable builds the compiled configuration and the transports, and
// `main` only calls `Driver::run` (CLAUDE.md: a library and a thin
// executable).
//
// The main thread blocks the stop signals and takes them from a signalfd,
// attaches to the tag database, learns the owner of each channel from its
// first tag and starts one worker per channel, which writes every tag of
// its owner at once (9.1). It then resolves the tags, checks that every tag
// of a channel has the channel's owner and that no two channels share one,
// hands each worker its handles, reports ready to the service manager, and
// then writes the heartbeat and the service manager's watchdog
// notification, and checks the workers' progress counters (the channel
// watchdog, 2.6). A worker runs its ChannelEngine, waiting between steps on
// its connection (POLLRDHUP, a stream only) and on its stop eventfd, each
// wait at most a third of the channel's stall limit; the stop eventfd also
// ends the transport's own waits (DI 10). Each worker also writes the
// system tags of its channel and devices, the main thread those of the
// process (11.1, D-146). With sources in the configuration, a command
// thread takes the write requests, checks them and hands the workers their
// orders (8; D-150, D-151); it starts once the workers run and stops before
// them.

#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace scada::driver {

// Exit statuses of a driver process.
inline constexpr int EXIT_OK = 0;     // stopped on request
inline constexpr int EXIT_ERROR = 1;  // could not start or lost the database
inline constexpr int EXIT_USAGE = 2;  // a malformed command line
// 3 is the test support's EXIT_THREAD_CHECK (drv_test_support.h), never a
// driver's: it must not be reused here.
// A worker stopped moving its progress counter (2.6). Distinct, so that the
// service manager's record of the exit tells a stall from an error.
inline constexpr int EXIT_STALL = 4;
// The HAL refused the first configuration for a limit of the process that a
// restart cannot change (`Hal::admit`; scada-io's descriptors, #107 107-e2b,
// DI 0.75). Distinct, so that the unit's RestartPreventExitStatus= names it
// and the service manager does not start the process again and again.
inline constexpr int EXIT_LIMIT = 5;

// The least stall limit (2.6).
inline constexpr std::int64_t MIN_STALL_LIMIT_NS = 1'000'000'000;

// The least stop budget (DI 10), and its part for all but a write list
// (`stop_budget_ns`): from a stop signal, or a failed start, to the
// detach. Every other wait of a worker ends at the stop (a read in flight
// and a connect are abandoned), so a worker that has not reached its
// boundary within the budget is stuck: the run then ends without joining
// it (D-142). The installed unit's stop time is above the budget (#105).
inline constexpr std::int64_t STOP_BUDGET_NS = 2'000'000'000;

// The scan period of local I/O when nothing sets another (DI 13.1: the
// fastest control task period, by default 10 ms), and the longest
// DriverSettings accepts.
inline constexpr std::int64_t DEFAULT_SCAN_PERIOD_NS = 10'000'000;
// How often a load that keeps failing for a reason that passes logs its
// WARNING `driver-load-failing` again (D-320; DI 11.3): 10 min.
inline constexpr std::int64_t FAILING_WARNING_PERIOD_NS = 600'000'000'000;
inline constexpr std::int64_t MAX_SCAN_PERIOD_NS = 1'000'000'000;
// The longest heartbeat period DriverSettings accepts.
inline constexpr std::int64_t MAX_HEARTBEAT_PERIOD_NS = 10'000'000'000;

// The stall limit of a channel (2.6): three times the longest single wait
// its worker can be in, the largest request deadline of its enabled
// devices or `connect_timeout`, whichever is longer, and at least 1 s. A
// request deadline is 7.1's two stages at their longest: a request of the
// device's largest frame (`DeviceCaps::max_frame_bytes`) on the wire, the
// larger of `timeout` and `write_timeout`, an answer of the largest frame,
// and the margin. Saturates.
[[nodiscard]] std::int64_t stall_limit_ns(
    const CompiledChannel& channel, const FrameProtocol& protocol) noexcept;

// The stop budget of a channel (DI 10; D-181, D-286): what the worker can
// take to finish at a stop the orders already sent. STOP_BUDGET_NS, plus
// the longest write list of more than one step of each of its units,
// summed, since the worker completes one unit's list in turn with
// another's, plus the longest single write of the channel, since one step
// is on the wire at a time (the owner's amended ruling of 2026-12-13). A
// list's worst is each step's whole wait, as the stall limit counts it
// with `write_timeout_per_value`, after the longest pacing of the channel
// and the device, all within SCADA_REQUEST_LIFETIME_MAX_MS: no step waits
// past its order's expiry (8.7). Disabled devices count nothing.
// Saturates.
[[nodiscard]] std::int64_t stop_budget_ns(
    const CompiledChannel& channel, const FrameProtocol& protocol) noexcept;

// The largest stop budget a channel may have (the owner's ruling of
// 2026-12-13 on #105; D-286): the installed unit's 65 s stop time
// (`TimeoutStopSec`) less 3 s, so that an orderly stop, its fail-safe
// writes included, ends before the service manager kills the process.
// Validation refuses a channel above it (CF-645, the framework's compile).
inline constexpr std::int64_t STOP_BUDGET_LIMIT_NS = 62'000'000'000;

// One part of a channel's stop budget: a unit's longest list of more than
// one step, by the index of its first device in the channel, or, `single`,
// the channel's longest single write, by the index of its device.
struct UnitBudget {
    std::size_t device = 0;
    std::int64_t longest_ns = 0;
    bool single = false;
};

// The parts of `channel`'s stop budget, by the same walk as
// `stop_budget_ns`, whose sum with STOP_BUDGET_NS that is: the units' lists
// of several steps, then the longest single write, each only when not 0.
// For the message of CF-645. Allocates; not for a worker.
[[nodiscard]] std::vector<UnitBudget> stop_budget_parts(
    const CompiledChannel& channel, const FrameProtocol& protocol);

// The driver's own check of its outputs, before it attaches, beside the
// validator's CF-702 and CF-708 (the lead's ruling on PR 214; D-181): an
// output whose `value` list a request sends (a setpoint, and a single
// without `on` and `off` encodings) targets a point whose raw shape its
// protocol can write (`PointCaps::writable_shape`, 8.4). A bit or a field
// of a register is written only through an encoding: the value list would
// write the whole register. INVALID_ARGUMENT otherwise, a target out of
// range too, with the output in `refused` when given.
[[nodiscard]] Status check_writable_outputs(
    const CompiledConfig& config, const FrameProtocol& protocol,
    const CompiledOutput** refused = nullptr) noexcept;

// The tag of a point (CS 12.4): `<device>.<point>`.
[[nodiscard]] std::string point_tag_name(const CompiledDevice& device,
                                         const CompiledPoint& point);

// Builds the connection of a channel: a TcpTransport or a SerialTransport
// from its keys (connections.h), or a test's own. Called on the main thread
// before the workers start; null refuses the channel, and the run fails.
using TransportFactory = std::function<std::unique_ptr<Transport>(
    const CompiledChannel& channel, const Clock& clock)>;

inline constexpr std::int64_t DEFAULT_HEARTBEAT_PERIOD_NS = 100'000'000;

// The memory bound of a live reload (the owner's (a); D-223): when the
// running configuration's expanded file and the new one's together reach
// this many bytes, the reload goes through the detach and reattach, so that
// the two are never held at once. 56 MiB, set from the worst tree shape
// measured: unpadded trees took 8.24 resident bytes per byte of both files,
// so within the start's 660 MiB less 64 MiB they may reach 60.2 MiB (D-223;
// the perf gate is the backstop).
inline constexpr std::uint64_t RELOAD_FALLBACK_BYTES = std::uint64_t{56} << 20U;

// The least records of a worker's log queue (D-148): about 96 KiB a worker.
// A worker logs only its devices' identity and restart events, at most one
// per kind and device per 10 s.
inline constexpr std::size_t MIN_WORKER_LOG_QUEUE = 64;
// DriverSettings::worker_log_queue: sized from the channel's devices.
inline constexpr std::size_t DEFAULT_WORKER_LOG_QUEUE = 0;

// The records of the log queue of a worker with `devices` devices:
// `setting` if not 0, else two per device and at least
// MIN_WORKER_LOG_QUEUE, at most LOG_MAX_QUEUE_CAPACITY. Two per device, so
// that a burst in which every device restarts and mismatches at once fits
// (PR 182 M2).
[[nodiscard]] std::size_t worker_log_queue_size(std::size_t setting,
                                                std::size_t devices) noexcept;

// For tests only: one re-time of the scan thread of local I/O (D-323).
struct ScanRetime {
    // Once the scan thread's progress (ChannelThread::progress: its waits,
    // then its cycles) reaches this, the main thread asks for the period.
    std::uint64_t after_progress = 0;
    // Above 0 and at most MAX_SCAN_PERIOD_NS.
    std::int64_t period_ns = DEFAULT_SCAN_PERIOD_NS;
};

struct DriverSettings {
    // `drv-<protocol>` (CS 12.2): the process name in the tag set.
    std::string process;
    // The tag database (TD 4), the retain directory (TD 12) and the user id
    // of scada-tagd; empty and -1 for the defaults of `scada_tag_attach`.
    std::string base_dir;
    std::string retain_dir;
    std::int64_t tagd_uid = -1;
    // The period of the heartbeat and of the watchdog check; well below the
    // process's heartbeat timeout in the tag set. Above 0 and at most
    // MAX_HEARTBEAT_PERIOD_NS.
    std::int64_t heartbeat_period_ns = DEFAULT_HEARTBEAT_PERIOD_NS;
    // Records each worker's log queue holds (11.3, D-148), 1 to
    // LOG_MAX_QUEUE_CAPACITY, or 0 to size each from its channel's devices
    // (`worker_log_queue_size`). Below MIN_WORKER_LOG_QUEUE for tests
    // only, which make it small to see a full queue's drops (D-148).
    std::size_t worker_log_queue = DEFAULT_WORKER_LOG_QUEUE;
    // How the system tags of 11.1 are written, those of the process and of
    // every channel: null for the tag library's `scada_tag_write`. A test
    // gives one that refuses chosen writes, so that the refused-write paths
    // run (PR 159 review; D-146). Called from the thread that owns the tag.
    int (*system_write)(scada_ctx*, std::uint32_t,
                        const scada_value*) = nullptr;
    // The version store (CS 13.2) the process's configuration is loaded
    // from, by a Driver made without one (slice 8a-3b): required there,
    // unused by a Driver given its configuration (tests, the flags of
    // `scada-drv-test`).
    std::string store_dir;
    // Local I/O only (a Driver made with a Hal): the runtime directory in
    // which the configuration served is recorded for the stop step before
    // any of its lines is opened (13.4, D-354); no line is opened while it
    // cannot be. Empty: nothing is recorded (tests of the framework).
    std::string running_dir;
    // Called on the loader thread after each load, before its result is
    // taken; empty: none. A test holds a load here (the review of 8a-3,
    // B2).
    std::function<void()> load_hold;
    // Called on the loader thread at the start of each load, before the
    // store is opened; empty: none. A test holds a load here to change the
    // store under it (#437).
    std::function<void()> load_open_hold;
    // Called on the main thread of the store mode once `config_id` and
    // `config_state` 1 are written, before any worker begins; empty: none.
    // A test holds the start here to see that no request reached a device
    // before them (the review of PR 254, item 1). The heartbeat waits too.
    std::function<void()> start_hold;
    // Called on the main thread of the store mode once the writer threads
    // have started at an attach, before the wait for their writes of 9.1;
    // empty: none. A test holds the start here to retire the generation
    // during that wait (the committee's delta on PR 254, item 2).
    std::function<void()> written_hold;
    // Asked by the command thread at each wake before it takes requests;
    // false: none is taken at that wake. Empty: always taken. A test stops
    // the takes so that a request is still queued when the generation
    // retires (conformance test 30).
    std::function<bool()> take_gate;
    // Asked on the loader thread before each load; true: that load ends
    // UNREADABLE, as one whose files cannot be read now would. Empty:
    // never. A test sees the retry of a passing failure (D-213).
    std::function<bool()> load_fault;
    // For tests only: asked on the main thread when a loaded configuration
    // starts; a status other than OK: that start fails with it, as one whose
    // channels cannot be assigned would. Empty: never. A test sees the
    // recovery after a start failure behind a detach (D-223), and one that
    // passes (RESOURCE_EXHAUSTED; D-292, 11B).
    std::function<Status()> start_fault;
    // For tests only: asked on the main thread before a reload is offered
    // to the command thread; true: taken as the command thread's refusal of
    // an overlapping reload (D-217), a failure that passes (D-292). Empty:
    // never.
    std::function<bool()> command_reload_fault;
    // For tests only: true makes the running record of a local reload in
    // place count as failed, once its outputs that go have ended (C++'s
    // condition 6; d2d-2).
    std::function<bool()> local_record_fault;
    // For tests only: where a local reload in place may be held (d2d-2).
    enum class LocalHold : std::uint8_t { ENDING, PAUSED, REBUILT };
    // For tests only: true holds a local reload in place where it is: its
    // ends begun, its scan paused, or its rebuilt scan running before the
    // command thread is released. Never looked at by a stop, which settles
    // the reload whatever this says.
    std::function<bool(LocalHold place)> local_reload_hold;
    // For tests only: true makes the rebuild of a local reload fail on the
    // scan thread, as a build without memory does (C++ (f); d2d-2).
    std::function<bool()> local_rebuild_fault;
    // For tests only: true keeps the main thread from finishing a move of a
    // channel to a helper (D-410), so that it stays MOVING. A stop's polls
    // never look at it.
    std::function<bool()> move_hold;
    // For tests only: how the hold of the running configuration's file for
    // a reload through the detach fails (D-223, D-292). NONE: as the store
    // gives it. STORE: the store's open fails with an I/O error (passes);
    // STORE_MISSING: the store is opened at a path that does not exist, a
    // refusal (ruling Q14 on #301).
    enum class HoldFault : std::uint8_t {
        NONE,
        STORE,
        STORE_MISSING,
        MEMORY,
        IO,
        OTHER_ID
    };
    // Asked on the main thread at each such hold. Empty: NONE.
    std::function<HoldFault()> hold_fault;
    // For tests only: asked on the main thread when a reload's retry is
    // due (D-292); false holds it, so that a test moves `active` during
    // the back-off. Empty: never held.
    std::function<bool()> retry_gate;
    // For tests only: the workers never take a reload's hand-over, so that
    // the main thread's bound is reached and the reload ends as a stall,
    // which restarts onto the new configuration (the lead's C; D-218).
    bool reload_ignore_offers = false;
    // For tests only: a running channel's worker takes a reload's hand-over
    // only at a boundary where a STRING write is pending, so that a test
    // reloads with one pending at the swap every time (D-238).
    bool offer_with_strings_pending = false;
    // For tests only: each attach keeps one small heap block (24 bytes)
    // alive until the next attach, so that a test runs the generation
    // change with a small long-lived block where the attach falls in the
    // heap (#294, D-240; the layout that failed PR 288's change).
    bool pin_small_block_at_attach = false;
    // The memory bound of a live reload (RELOAD_FALLBACK_BYTES); a test
    // sets a small one to force the detach and reattach on a small tree.
    // At least 1.
    std::uint64_t reload_fallback_bytes = RELOAD_FALLBACK_BYTES;
    // For tests only: asked by each worker at each boundary before it takes
    // a reload's hand-over over; false holds the hand-over there, the main
    // loop running on (the committee on PR 271, a newer active during a
    // hand-over). Empty: never held. Called on the workers' threads, with
    // the monotonic time the turn's step asks the worker to wake at (its
    // engine's `next`; INT64_MAX: none, as for a disabled channel), so that
    // a test can tell an idle turn (#622, D-400).
    std::function<bool(std::int64_t next_ns)> offer_gate;
    // For tests only: asked by the main thread once every worker took a
    // reload over, before the command thread is released; false holds the
    // release (a stop or a generation change after a take-over). Empty:
    // never held.
    std::function<bool()> release_gate;
    // For tests only: called on the main thread at a generation change once
    // the command thread has drained (DI 9.2 steps 1 to 5), before the
    // workers are asked to stop (step 6), with the stop's deadline on the
    // monotonic clock; it must return by then. A test answers a write in
    // flight between the two (D-226, #379). Empty: none.
    std::function<void(std::int64_t deadline_ns)> stop_hold;
    // For tests only: called on the command thread at a generation change's
    // drain once what was queued is answered ABORTED and notified, before
    // the drain is reported done to the main thread (DI 9.2 steps 1 to 5);
    // it must return in bounded time. A test answers a write in flight
    // during the drain (D-226, #379). Empty: none.
    std::function<void()> drain_hold;
    // The zone directory of the store mode's loads; empty: the build's
    // (`zone_directory()`, D-185). For tests only: a test changes a zone
    // file between two generations (D-213).
    std::string zone_dir;
    // For tests only, never set by a production command line: the scan
    // period of local I/O (a Driver made with a Hal only), above 0 and at
    // most MAX_SCAN_PERIOD_NS, in place of the file's
    // `process_settings.scan_period` (driver interface contract 13.1; D-317)
    // in every start and reload. None, as in the product: the file's.
    std::optional<std::int64_t> scan_period_ns;
    // For tests only, never set by a production command line: how often
    // the WARNING `driver-load-failing` of a load that keeps failing for a
    // reason that passes, and `driver-tagd-down` while scada-tagd is down,
    // are logged again (D-320, D-327; DI 11.3: 10 min). Above 0.
    std::int64_t failing_warning_period_ns = FAILING_WARNING_PERIOD_NS;
    // For tests only, never set by a production command line: asked on the
    // main thread when the running poll of the store mode (every 5 s) is
    // due; false holds that poll, so that a test tells what the poll does
    // from what a reload's own steps do (D-320). A look of the watch, a
    // retry and the look after a reload are not held. Empty: never held.
    std::function<bool()> running_poll_gate;
    // Called on the main thread each time a configuration has been served:
    // after a start, a generation change's restart, or a live reload has
    // applied. Not a test hook: `scada-io` looks at its locked memory there
    // (#107 107-e2b). Empty: nothing.
    std::function<void()> served;
    // For tests only, never set by a production command line (D-410): the
    // scan thread of local I/O arms 13.1's slow-call rule as if SCHED_FIFO
    // had been applied, whatever its scheduling. The policy itself is not
    // changed: `io-scan-realtime` and the system tags report the real one,
    // and `io-realtime-assumed` (WARNING) is logged at the scan's start.
    // Only `scada-drv-scan-test`'s parser sets it; `scada-io`'s and the
    // drivers' parsers refuse `--assume-realtime`.
    bool assume_realtime_for_tests = false;
    // For tests only: re-times of the scan thread, in order, each asked for
    // once by the main thread at its first heartbeat wake after the scan
    // thread's progress reaches it (D-323). The scan takes each at its next
    // cycle boundary. Empty: none.
    std::vector<ScanRetime> scan_retimes;
    // For tests only, never set by a production command line: above 0, the
    // tag library's clock check is due at every attach and then every
    // `clock_check_interval_ns` instead of once a minute
    // (scada::tag::testing::set_clock_check_interval, D-331), so that a
    // counted scan shows that the scan thread's wake never runs it. 0: the
    // library's minute.
    std::int64_t clock_check_interval_ns = 0;
};

// Blocks the stop signals the main thread takes from its signalfd
// (SIGTERM, SIGINT, SIGHUP) on the calling thread (DI 2.4). `main` calls it
// first, before any thread starts, the logger's included: a thread inherits
// the mask of its creator, and a stop signal sent to the process must reach
// only the signalfd, never a thread that would die of it. SIGPIPE is
// blocked as well and never taken, so that a write to a closed standard
// error or socket fails with EPIPE instead of ending the process. Every
// other signal keeps its default: SIGABRT and the fault signals end the
// process at once with a core (review M8). INTERNAL if the mask cannot be
// set.
[[nodiscard]] Status block_stop_signals() noexcept;

// How a run ended.
enum class RunEnd : std::uint8_t {
    STOPPED = 1,  // a stop signal; every worker joined, detached
    FAILED,       // could not start, or the generation retires (slice 8)
    STALLED,      // a worker stalled, or did not stop within the budget
    LIMIT_SHORT,  // the HAL refused the first configuration (`Hal::admit`)
};

// The exit status of a run that ended so: EXIT_OK, EXIT_ERROR, EXIT_STALL,
// EXIT_LIMIT.
[[nodiscard]] int exit_status(RunEnd end) noexcept;

class Driver {
public:
    // A driver that loads its configuration from `settings.store_dir`
    // (DI 10; CS 13.5, 13.7; slice 8a-3b; D-142 as amended there). The
    // main thread reports readiness to the service manager at once, with a
    // status text, and keeps its watchdog while it waits. It waits for the
    // tag database with a back-off of 1 to 10 s, and idles, trying again
    // every 5 s, while the active version has no file of the process or
    // the process is not in the generation's process table. Once attached,
    // one writer thread per owner of the process writes 9.1 at once, so
    // that no tag keeps a value of the previous life; the loader thread
    // loads the generation's file (`load_generation`) while the main thread
    // keeps the heartbeat. A load that ends while the generation retires,
    // or that no longer matches the header, is dropped and done again after
    // a new attach. A refused load is reported (`config_state` 2 and the
    // refused records) and the process waits, its tags not good, for a
    // change of `active` or `current`, polled every 5 s. A checked load
    // gives each channel to its owner's writer; `config_id` and
    // `config_state` 1 are written, then the driver runs as below. While it
    // runs, an `active` of another hash sets `config_state` 3.
    Driver(const FrameProtocol& protocol, TransportFactory transports,
           Clock& clock, DriverSettings settings, Logger* logger);

    // `config`, `protocol`, `clock` and `logger` are borrowed and must
    // outlive the Driver; `logger` may be null (nothing is logged). A
    // disabled channel gets a worker that owns and writes its tags (9.1)
    // and is never connected (CS 4.6). `settings` is checked here: a run of
    // a Driver whose settings are not valid fails at once.
    Driver(const CompiledConfig& config, const FrameProtocol& protocol,
           TransportFactory transports, Clock& clock, DriverSettings settings,
           Logger* logger);
    // Local I/O (`scada-io`; driver interface contract 13; #107, D-305): a
    // driver that loads its configuration from `settings.store_dir` as the
    // first constructor does, compiles its channels with `hal` and serves
    // every channel from one scan thread, the writer of owner `io.scan`,
    // at the file's `process_settings.scan_period`, which a reload that
    // changes nothing else re-times live (13.1). The main thread opens each
    // channel and retries one that failed (13.5). `hal`, `clock` and `logger`
    // are borrowed; `hal` must outlive `run()`, and the Driver too when `run()`
    // is not called or `joined()` is false after it. Once `run()` has
    // returned with `joined()` true, every channel is closed and the
    // Driver calls `hal` no more, so `main` may destroy the HAL before the
    // Driver, whose destructor detaches (D-305's stop: close, HAL, detach).
    // Until 107-c2b, a configuration with an output is refused at start.
    Driver(const Hal& hal, Clock& clock, DriverSettings settings,
           Logger* logger);
    ~Driver();
    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;
    Driver(Driver&&) = delete;
    Driver& operator=(Driver&&) = delete;

    // Runs the process on the calling thread, which must be its main
    // thread and have called `block_stop_signals` before any thread
    // started, until SIGTERM or SIGINT, a failure or a stall. SIGHUP, the
    // reload of 12, is taken and ignored until slice 8. A second call fails
    // at once. Every end but a stall takes the bounded stop: the workers are
    // asked to stop (a read in flight and a connect are abandoned, DI 10),
    // the heartbeat and the stall check go on, and they are joined within
    // the largest `stop_budget_ns` of the channels, logged at the start. On a
    // stall (2.6): logged with the channel's name and flushed, the other
    // workers stopped, the heartbeat and the watchdog notification stopped, and
    // STALLED returned. Whenever `joined()` is false after the run, a thread
    // still runs: the caller, `main`, must end the process at once with
    // `std::_Exit(exit_status(end))` (coding standard 7) and not destroy the
    // Driver.
    [[nodiscard]] RunEnd run() noexcept;

    // True when no thread of the Driver runs any more, so that destroying
    // it is safe and waits for nothing.
    [[nodiscard]] bool joined() const noexcept;

    // Why the run failed, after FAILED, and the same with the names and
    // numbers involved, for a person.
    [[nodiscard]] const Status& failure() const noexcept { return failure_; }
    [[nodiscard]] const std::string& failure_detail() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
    Status failure_;
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_DRIVER_H
