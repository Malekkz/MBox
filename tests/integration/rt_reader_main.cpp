// scada-tag-rt-reader: the real-time readers of conformance test 26 of the
// tag database contract (section 15, false trips). Test code; not
// installed.
//
// Usage: scada-tag-rt-reader <base dir> <process> <prefix> <owners> <tags>
//            <readers> <max seconds> <phase> [<cycle ms> <slice> fifo|other]
//
// Attaches as <process>, which the tag set marks REALTIME, resolves the
// <tags> tags of the simulation <prefix> with <owners> owners in one
// process (scada-sim's names, pattern CHECK), and starts <readers> reader
// threads under SCHED_FIFO, reader i on the i-th processor it may use,
// modulo their number. Each is a control task: every CYCLE it reads the
// next SLICE tags with scada_tag_read_many and checks every value, then
// waits for the start of its next cycle. The main thread writes the
// heartbeat every BEAT from its attach on, under SCHED_FIFO once the
// readers start.
//
// The last three arguments, all or none, change that load for the
// sanitizer smoke test (D-333), which is not conformance test 26: a cycle
// of <cycle ms> instead of 10 ms, <slice> tags per cycle instead of 5,000,
// and `other` to run every thread under SCHED_OTHER, without the privilege
// for SCHED_FIFO; `fifo` is the default.
//
// <phase> is where in the owners' 1 ms tick the readers wake (#336, D-289):
// `sweep` moves each reader's wake SWEEP_STEP_NS on at every cycle, so one
// run covers every phase, as CI gates it; `held` sweeps for HOLD_AFTER
// cycles, then wakes each reader at the peak of the owners' writes it
// sampled, the worst phase, and counts its reads and SCADA_E_BUSY from
// then on apart (held_reads=, held_busy=), as the 600 s measurement runs
// report it.
//
// It prints "running" once every reader has done a cycle. On SIGTERM it
// stops the readers, prints one line of counts and exits with code 0:
//   reads= busy= torn= backwards= down= errors= cycles= overruns=
//   longest_cycle_us= realtime= timeout_ms= writes_peak_us= realtime_moved_us=
//   held_reads= held_busy=
//   busy_<i>= wake_after_peak_us_<i>= phases_<i>= strays_<i>=
//   wakes_<i>=<20 counts> (for each reader i)
//
// The phase figures explain the count of SCADA_E_BUSY (#336). scada-sim's
// paced owners write at the start of each 1 ms tick, and a reader that
// wakes while the owners write preempts one in the middle of a write. With
// a wake every 10 ms exactly, that phase would stay the same for a whole
// run and decide its count; hence the two phases above. writes_peak_us is
// where in the 1 ms tick of CLOCK_REALTIME the owners write most, from the
// update times of a sample of the values read; wake_after_peak_us_<i> is
// how long after the peak, modulo 1 ms, reader i's last cycle started;
// phases_<i> is in how many of the 20 bins of 50 us of the tick its cycles
// started; wakes_<i> how many cycles started in each of those bins, and
// strays_<i> how many aimed at no phase (the first, and each that followed
// an overrun at once). The sweep's 37 us
// steps hold because the readers run under SCHED_FIFO, whose sleeps have no
// timer slack; a normal thread's 50 us of slack would blur them. Without
// SCHED_FIFO the helper does not run (exit code 1), so no run sweeps without
// it. realtime_moved_us is how far CLOCK_REALTIME moved against CLOCK_MONOTONIC
// during the run, at most over the readers: a step of time synchronisation
// in the middle of a run shows there, and the phase figures of that run are
// not to be trusted beyond it.
// Exit code 1: an error; 2: wrong arguments.
//
// It cannot hang the machine. RLIMIT_RTTIME stops it, with SIGXCPU and
// then SIGKILL, if a thread runs under SCHED_FIFO for RT_TIME_LIMIT without
// blocking. It ends by itself after <max seconds> even without SIGTERM.
// Without the privilege for SCHED_FIFO it exits with code 1.

#include "scada/sim/layout.h"
#include "scada/sim/pattern.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/cpu_affinity.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/resource.h>
#include <time.h>  // NOLINT(modernize-deprecated-headers): clock_nanosleep is declared here, not in <ctime>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

constexpr int EXIT_FAILED = 1;
constexpr int EXIT_USAGE = 2;
constexpr std::size_t ARGUMENTS = 9;
constexpr std::size_t ARGUMENTS_WITH_LOAD = 12;
constexpr std::size_t PHASE_ARGUMENT = 8;  // the index of <phase>
// A fast task (reference 15.2: 10 ms).
constexpr std::int64_t CYCLE_NS = 10'000'000;
// Tags one reader reads in one cycle, READ_BATCH at a time: with 4 readers
// and 50,000 tags every tag is read about every 25 cycles.
constexpr std::size_t SLICE = 5000;
// The bounds of <cycle ms> and <slice>.
constexpr std::uint64_t MAX_CYCLE_MS = 1000;
constexpr std::uint64_t MAX_SLICE = 1'000'000;
constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::size_t READ_BATCH = 500;
// The heartbeat period: below a third of the 500 ms timeout of a real-time
// process (section 10.1).
constexpr std::int64_t BEAT_NS = 100'000'000;
// The main thread asks for the state of the attachment about once a second
// (section 13: a process that writes no tags).
constexpr std::uint64_t BEATS_PER_STATUS = 10;
// Priorities under SCHED_FIFO: the readers above the main thread.
constexpr int READER_PRIORITY = 20;
constexpr int MAIN_PRIORITY = 10;
// CPU time a thread may use under SCHED_FIFO without blocking, in us.
constexpr rlim_t RT_TIME_LIMIT_US = 500'000;
constexpr rlim_t RT_TIME_HARD_LIMIT_US = 1'000'000;
constexpr std::uint64_t MAX_SECONDS = 3600;
constexpr std::uint64_t MAX_READERS = 64;
constexpr std::uint64_t MAX_OWNERS = 4096;
constexpr std::uint64_t MAX_TAGS = 1'000'000;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NS_PER_US = 1000;
// The tick of scada-sim's paced owners (scada-sim's writer.cpp), in us: the
// period of the phase figures.
constexpr std::int64_t TICK_US = 1000;
constexpr std::int64_t TICK_NS = TICK_US * NS_PER_US;
constexpr std::size_t TICK_SLOTS = TICK_US;
// The width of the window that finds the peak of the owners' writes, in
// us.
constexpr std::size_t PEAK_US = 20;
// How far each cycle's start moves on in the tick in `sweep`, in ns: a
// cycle is then 10.037 ms, still a 10 ms task. The k-th cycle aims at
// k x 37 us of the tick, whatever came before (an overrun included). 37 us and
// the 1 ms tick have no common factor, so the wake visits every microsecond of
// the tick in 1,000 cycles and every PHASE_BIN_US of it in 27.
constexpr std::int64_t SWEEP_STEP_NS = 37'000;
// The width of the bins of the phases a reader woke at, in us.
constexpr std::int64_t PHASE_BIN_US = 50;
constexpr std::size_t PHASE_BINS = TICK_US / PHASE_BIN_US;
// Cycles swept in `held` before the readers hold at the peak: 2 s, enough
// samples to find it.
constexpr std::uint64_t HOLD_AFTER = 200;
// One read in this many is sampled for the update time. A prime, so that
// the tags sampled move from cycle to cycle.
constexpr std::uint64_t SAMPLE_EVERY = 61;

enum class Phase : std::uint8_t { SWEEP, HELD };

// What each reader does in a cycle, and under which policy every thread
// runs: conformance test 26's by default.
struct Load {
    std::int64_t cycle_ns = CYCLE_NS;
    std::size_t slice = SLICE;
    bool fifo = true;  // SCHED_FIFO, or SCHED_OTHER
};

std::optional<std::uint64_t> parse_number(std::string_view text,
                                          std::uint64_t max) {
    std::uint64_t value = 0;
    const std::from_chars_result parsed =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value > max) {
        return std::nullopt;
    }
    return value;
}

std::int64_t realtime_ns() {
    timespec now{};
    static_cast<void>(::clock_gettime(CLOCK_REALTIME, &now));
    return (now.tv_sec * NS_PER_S) + now.tv_nsec;
}

// `time_ns` modulo `period_ns`, from 0 to `period_ns` - 1.
std::int64_t phase_of(std::int64_t time_ns, std::int64_t period_ns) {
    return ((time_ns % period_ns) + period_ns) % period_ns;
}

std::int64_t monotonic_ns() {
    timespec now{};
    static_cast<void>(::clock_gettime(CLOCK_MONOTONIC, &now));
    return (now.tv_sec * NS_PER_S) + now.tv_nsec;
}

timespec to_timespec(std::int64_t time_ns) {
    return {.tv_sec = time_ns / NS_PER_S, .tv_nsec = time_ns % NS_PER_S};
}

// What one reader found. Written by its thread only; read by the main
// thread once the thread is joined, but for `cycles`.
struct Counts {
    std::uint64_t reads = 0;
    std::uint64_t busy = 0;
    std::uint64_t torn = 0;
    std::uint64_t backwards = 0;
    std::uint64_t down = 0;
    std::uint64_t errors = 0;
    std::uint64_t overruns = 0;
    std::int64_t longest_cycle_ns = 0;
    // CLOCK_REALTIME of the start of the reader's last cycle, modulo
    // TICK_NS.
    std::int64_t wake_phase_ns = 0;
    // CLOCK_REALTIME of the start of the reader's current cycle.
    std::int64_t cycle_start_realtime_ns = 0;
    // The least and the greatest CLOCK_REALTIME minus CLOCK_MONOTONIC seen
    // at a cycle start: how far time synchronisation moved the clock.
    std::int64_t offset_min_ns = 0;
    std::int64_t offset_max_ns = 0;
    // The update times of the first value of each batch read, modulo
    // TICK_NS, counted per microsecond.
    std::array<std::uint32_t, TICK_SLOTS> update_phase_us{};
    // The cycles that started in each PHASE_BIN_US of the tick.
    std::array<std::uint64_t, PHASE_BINS> wake_bins{};
    // The cycles that aimed at no phase: the first, and each that followed
    // an overrun at once.
    std::uint64_t strays = 0;
    // What the next cycle aims at in the tick, in ns; -1 for none.
    std::int64_t aim_ns = -1;
    // Reads and SCADA_E_BUSY once the reader holds at the peak (`held`).
    bool holding = false;
    std::int64_t held_peak_ns = 0;  // where in the tick it holds
    std::uint64_t held_reads = 0;
    std::uint64_t held_busy = 0;
    std::atomic<std::uint64_t> cycles{0};
};

// Puts the calling thread on `cpu` if it is not negative, and under
// SCHED_FIFO at `priority` if `fifo`.
bool make_real_time(int priority, int cpu, bool fifo) {
    const std::array<int, 1> only{cpu};
    if (cpu >= 0 && !scada::test::pin_this_thread(only)) {
        return false;
    }
    if (!fifo) {
        return true;
    }
    const sched_param parameter{.sched_priority = priority};
    return ::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &parameter) ==
           0;
}

// Judges one read of a tag whose value was `last` at the read before, and
// sets `last` to its value now.
void judge(int status, const scada_value& value, std::uint64_t& last,
           Counts& counts) {
    ++counts.reads;
    if (counts.holding) {
        ++counts.held_reads;
    }
    if (status != SCADA_OK) {
        ++(status == SCADA_E_BUSY ? counts.busy : counts.errors);
        if (status == SCADA_E_BUSY && counts.holding) {
            ++counts.held_busy;
        }
        return;
    }
    if ((value.quality_flags & SCADA_FLAG_OWNER_DOWN) != 0) {
        ++counts.down;
        return;
    }
    if (!scada::sim::is_check_value(value)) {
        ++counts.torn;
    }
    if (value.value < last) {
        ++counts.backwards;
    }
    last = value.value;
}

// Counts where in the owners' tick `value` was written, if the owners
// wrote it while no reader ran: in the second half of the reader's 10 ms
// cycle, long after its start, when the owners write on their own
// schedule. A write the readers delayed lands after their cycles, wherever
// the readers woke, and would make the peak follow the readers.
void sample_update_time(int status, const scada_value& value,
                        std::int64_t cycle_ns, Counts& counts) {
    // A value not yet written, before the owners start, has no update time
    // of theirs.
    if (status != SCADA_OK ||
        (value.quality_flags & SCADA_FLAG_NOT_INIT) != 0 ||
        value.update_time_ns == 0 ||
        phase_of(value.update_time_ns - counts.cycle_start_realtime_ns,
                 cycle_ns) < cycle_ns / 2) {
        return;
    }
    // In range: phase_of gives 0 to TICK_NS - 1.
    ++counts.update_phase_us.at(static_cast<std::size_t>(
        phase_of(value.update_time_ns, TICK_NS) / NS_PER_US));
}

// Reads `load.slice` tags of `handles` from `next` on, wrapping at the
// end, and judges every value. Returns where the next slice begins.
std::size_t read_slice(scada_ctx* ctx, std::span<const std::uint32_t> handles,
                       std::size_t next, std::span<std::uint64_t> last,
                       const Load& load, Counts& counts) {
    std::array<scada_value, READ_BATCH> values{};
    std::array<int, READ_BATCH> status{};
    for (std::size_t done = 0; done < load.slice;) {
        const std::size_t count =
            std::min({READ_BATCH, load.slice - done, handles.size() - next});
        static_cast<void>(
            scada_tag_read_many(ctx, handles.subspan(next, count).data(), count,
                                values.data(), status.data()));
        for (std::size_t i = 0; i < count; ++i) {
            if (counts.reads % SAMPLE_EVERY == 0) {
                sample_update_time(status.at(i), values.at(i), load.cycle_ns,
                                   counts);
            }
            judge(status.at(i), values.at(i), last[next + i], counts);
        }
        done += count;
        next = (next + count) % handles.size();
    }
    return next;
}

// The start of the PEAK_US wide window of the tick, in us, that holds the
// most sampled update times of all readers; 0 without a sample.
std::int64_t writes_peak_of(std::span<const Counts> counts) {
    std::array<std::uint64_t, TICK_SLOTS> all{};
    for (const Counts& count : counts) {
        for (std::size_t us = 0; us < TICK_SLOTS; ++us) {
            all.at(us) += count.update_phase_us.at(us);
        }
    }
    std::uint64_t window = 0;
    for (std::size_t us = 0; us < PEAK_US; ++us) {
        window += all.at(us);
    }
    std::uint64_t most = window;
    std::size_t peak = 0;
    for (std::size_t us = 1; us < TICK_SLOTS; ++us) {
        window -= all.at(us - 1);
        window += all.at((us + PEAK_US - 1) % TICK_SLOTS);
        if (window > most) {
            most = window;
            peak = us;
        }
    }
    return static_cast<std::int64_t>(peak);
}

// The start of the cycle after the one that started at `cycle_start`, by
// `phase` (see the top of this file), with `offset_ns` CLOCK_REALTIME
// minus CLOCK_MONOTONIC. Starts holding at the peak in `held` once
// HOLD_AFTER cycles were swept.
std::int64_t next_cycle_start(std::int64_t cycle_start, std::int64_t offset_ns,
                              Phase phase, std::int64_t cycle_ns,
                              Counts& counts) {
    const std::int64_t next = cycle_start + cycle_ns;
    if (phase == Phase::HELD && !counts.holding &&
        counts.cycles.load(std::memory_order_relaxed) >= HOLD_AFTER) {
        counts.holding = true;
        counts.held_peak_ns = writes_peak_of(std::span(&counts, 1)) * NS_PER_US;
    }
    // Sweeping, the k-th cycle aims at k x SWEEP_STEP_NS of the tick, so an
    // overrun, which starts a cycle at once, costs one wake out of step and
    // the sequence goes on (#336, the review of PR 423): without overruns
    // it is SWEEP_STEP_NS on from the cycle before, 10 ms being whole ticks.
    // In range: the count of cycles of a run is far below 2^63 / 37,000.
    const std::int64_t target =
        counts.holding ? counts.held_peak_ns
                       : static_cast<std::int64_t>(
                             counts.cycles.load(std::memory_order_relaxed) %
                             static_cast<std::uint64_t>(TICK_US)) *
                             SWEEP_STEP_NS % TICK_NS;
    counts.aim_ns = target;
    // The first instant from `next` on whose phase in CLOCK_REALTIME's tick
    // is the target.
    return next +
           phase_of(target - phase_of(next + offset_ns, TICK_NS), TICK_NS);
}

// One reader: a control task that reads `load.slice` tags every
// `load.cycle_ns`, its wake moved in the tick by `phase`, from tag `first`
// on, until `stop` is set or `end_ns` passes.
void read_cycles(scada_ctx* ctx, std::span<const std::uint32_t> handles,
                 std::size_t first, std::int64_t end_ns, Phase phase,
                 const Load& load, const std::atomic<bool>& stop,
                 Counts& counts) {
    std::vector<std::uint64_t> last(handles.size(), 0);
    std::size_t next = first % handles.size();
    std::int64_t cycle_start = monotonic_ns();
    bool first_cycle = true;
    // Acquire: pairs with the release store of the main thread.
    while (!stop.load(std::memory_order_acquire) && cycle_start < end_ns) {
        // CLOCK_REALTIME minus CLOCK_MONOTONIC, for the phase of the cycle
        // start against the update times the owners write, which are of
        // CLOCK_REALTIME. Taken again at every cycle: time synchronisation
        // slews CLOCK_REALTIME during a run (at 10 ppm, 6 ms in a 600 s
        // run, far more than the phase figures resolve) or steps it.
        const std::int64_t offset_ns = realtime_ns() - monotonic_ns();
        counts.offset_min_ns =
            first_cycle ? offset_ns : std::min(counts.offset_min_ns, offset_ns);
        counts.offset_max_ns =
            first_cycle ? offset_ns : std::max(counts.offset_max_ns, offset_ns);
        first_cycle = false;
        counts.cycle_start_realtime_ns = cycle_start + offset_ns;
        counts.wake_phase_ns =
            phase_of(counts.cycle_start_realtime_ns, TICK_NS);
        // In range: phase_of gives 0 to TICK_NS - 1.
        constexpr std::int64_t BIN_NS = PHASE_BIN_US * NS_PER_US;
        ++counts.wake_bins.at(
            static_cast<std::size_t>(counts.wake_phase_ns / BIN_NS));
        if (counts.aim_ns < 0) {
            ++counts.strays;
        }
        next = read_slice(ctx, handles, next, last, load, counts);
        const std::int64_t took = monotonic_ns() - cycle_start;
        counts.longest_cycle_ns = std::max(counts.longest_cycle_ns, took);
        // Relaxed: the main thread only waits for the count to grow.
        counts.cycles.fetch_add(1, std::memory_order_relaxed);
        cycle_start = next_cycle_start(cycle_start, offset_ns, phase,
                                       load.cycle_ns, counts);
        if (monotonic_ns() > cycle_start) {
            // The cycle overran its period: start the next one now.
            ++counts.overruns;
            counts.aim_ns = -1;
            cycle_start = monotonic_ns();
            continue;
        }
        // The wait of a control task for its next cycle, not a wait for
        // something to happen.
        const timespec wake = to_timespec(cycle_start);
        while (::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &wake,
                                 nullptr) == EINTR) {
        }
    }
}

// The handles of every tag of the simulation `layout`, or nothing. Called
// just after attaching; writes the heartbeat every BEAT_NS meanwhile, as a
// real-time process must from its attach on: resolving 50,000 names took
// 500 ms under asan, longer than the timeout of 500 ms (#515, D-333).
std::optional<std::vector<std::uint32_t>> resolve_all(
    scada_ctx* ctx, const scada::sim::Layout& layout) {
    std::vector<std::uint32_t> handles;
    handles.reserve(layout.tags);
    std::int64_t last_beat_ns = monotonic_ns();
    for (std::uint32_t owner = 0; owner < layout.owners; ++owner) {
        for (std::uint64_t tag = 0;
             tag < scada::sim::tags_of_owner(layout, owner); ++tag) {
            std::uint32_t handle = SCADA_INVALID_HANDLE;
            const std::string name = scada::sim::tag_name(layout, owner, tag);
            if (scada_tag_resolve(ctx, name.c_str(), &handle) != SCADA_OK) {
                std::cerr << "scada-tag-rt-reader: cannot resolve " << name
                          << "\n";
                return std::nullopt;
            }
            handles.push_back(handle);
            if (monotonic_ns() - last_beat_ns >= BEAT_NS) {
                static_cast<void>(scada_tag_heartbeat(ctx));
                last_beat_ns = monotonic_ns();
            }
        }
    }
    return handles;
}

struct Arguments {
    std::string base;
    std::string process;
    scada::sim::Layout layout;
    std::size_t readers = 0;
    std::uint64_t max_seconds = 0;
    Phase phase = Phase::SWEEP;
    Load load;
};

std::optional<Arguments> parse(std::span<const std::string_view> args) {
    if (args.size() != ARGUMENTS && args.size() != ARGUMENTS_WITH_LOAD) {
        return std::nullopt;
    }
    const std::optional<std::uint64_t> owners =
        parse_number(args[4], MAX_OWNERS);
    const std::optional<std::uint64_t> tags = parse_number(args[5], MAX_TAGS);
    const std::optional<std::uint64_t> readers =
        parse_number(args[6], MAX_READERS);
    const std::optional<std::uint64_t> seconds =
        parse_number(args[7], MAX_SECONDS);
    if (!owners || !tags || !readers || !seconds || *owners == 0 ||
        *tags < *owners || *readers == 0 || *seconds == 0 ||
        (args[PHASE_ARGUMENT] != "sweep" && args[PHASE_ARGUMENT] != "held")) {
        return std::nullopt;
    }
    Arguments parsed;
    parsed.base = std::string(args[1]);
    parsed.process = std::string(args[2]);
    // In range: at most MAX_OWNERS.
    parsed.layout = {.prefix = std::string(args[3]),
                     .processes = 1,
                     .owners = static_cast<std::uint32_t>(*owners),
                     .tags = *tags,
                     .patterns = {scada::sim::Pattern::CHECK}};
    parsed.readers = *readers;
    parsed.max_seconds = *seconds;
    parsed.phase = args[PHASE_ARGUMENT] == "held" ? Phase::HELD : Phase::SWEEP;
    if (args.size() == ARGUMENTS_WITH_LOAD) {
        const std::optional<std::uint64_t> cycle_ms =
            parse_number(args[PHASE_ARGUMENT + 1], MAX_CYCLE_MS);
        const std::optional<std::uint64_t> slice =
            parse_number(args[PHASE_ARGUMENT + 2], MAX_SLICE);
        const std::string_view policy = args[PHASE_ARGUMENT + 3];
        if (!cycle_ms || !slice || *cycle_ms == 0 || *slice == 0 ||
            (policy != "fifo" && policy != "other")) {
            return std::nullopt;
        }
        // In range: at most MAX_CYCLE_MS and MAX_SLICE.
        parsed.load = {
            .cycle_ns = static_cast<std::int64_t>(*cycle_ms) * NS_PER_MS,
            .slice = static_cast<std::size_t>(*slice),
            .fifo = policy == "fifo"};
    }
    return parsed;
}

// Writes the heartbeat at once and then every BEAT_NS until SIGTERM or
// `end_ns`, and tells once every reader has done a cycle. False if waiting
// failed. The beat at once: the readers' start comes after the last beat of
// resolve_all, and a wait of BEAT_NS on top would stretch that gap (D-333).
bool beat_until_stopped(scada_ctx* ctx, const sigset_t& signals,
                        std::int64_t end_ns, std::span<const Counts> counts) {
    const timespec beat = to_timespec(BEAT_NS);
    bool running = false;
    static_cast<void>(scada_tag_heartbeat(ctx));
    for (std::uint64_t beats = 0; monotonic_ns() < end_ns; ++beats) {
        if (::sigtimedwait(&signals, nullptr, &beat) >= 0) {
            return true;
        }
        if (errno != EAGAIN && errno != EINTR) {
            std::cerr << "scada-tag-rt-reader: waiting failed\n";
            return false;
        }
        static_cast<void>(scada_tag_heartbeat(ctx));
        if (beats % BEATS_PER_STATUS == 0) {
            scada_status status{};
            static_cast<void>(scada_tag_status(ctx, &status));
        }
        if (!running && std::ranges::all_of(counts, [](const Counts& count) {
                return count.cycles.load(std::memory_order_relaxed) != 0;
            })) {
            running = true;
            std::cout << "running\n" << std::flush;
        }
    }
    return true;
}

// `counts` as "a,b,c".
std::string joined(std::span<const std::uint64_t> counts) {
    std::string text;
    for (const std::uint64_t count : counts) {
        text += (text.empty() ? "" : ",") + std::to_string(count);
    }
    return text;
}

void print_counts(scada_ctx* ctx, std::span<const Counts> counts) {
    Counts all;
    std::uint64_t cycles = 0;
    for (const Counts& count : counts) {
        all.reads += count.reads;
        all.busy += count.busy;
        all.torn += count.torn;
        all.backwards += count.backwards;
        all.down += count.down;
        all.errors += count.errors;
        all.overruns += count.overruns;
        all.held_reads += count.held_reads;
        all.held_busy += count.held_busy;
        all.longest_cycle_ns =
            std::max(all.longest_cycle_ns, count.longest_cycle_ns);
        cycles += count.cycles.load(std::memory_order_relaxed);
    }
    // How the process table has this process: REALTIME, and its timeout.
    scada_status status{};
    scada_proc_status_t own{};
    static_cast<void>(scada_tag_status(ctx, &status));
    static_cast<void>(scada_proc_status(ctx, status.process_index, &own));
    std::cout << "reads=" << all.reads << " busy=" << all.busy
              << " torn=" << all.torn << " backwards=" << all.backwards
              << " down=" << all.down << " errors=" << all.errors
              << " cycles=" << cycles << " overruns=" << all.overruns
              << " longest_cycle_us=" << all.longest_cycle_ns / NS_PER_US
              << " realtime=" << int{own.realtime}
              << " timeout_ms=" << own.heartbeat_timeout_ms;
    const std::int64_t peak_us = writes_peak_of(counts);
    std::int64_t offset_moved_ns = 0;
    for (const Counts& count : counts) {
        offset_moved_ns = std::max(offset_moved_ns,
                                   count.offset_max_ns - count.offset_min_ns);
    }
    std::cout << " writes_peak_us=" << peak_us
              << " realtime_moved_us=" << offset_moved_ns / NS_PER_US
              << " held_reads=" << all.held_reads
              << " held_busy=" << all.held_busy;
    for (std::size_t i = 0; i < counts.size(); ++i) {
        const Counts& count = counts[i];
        std::cout << " busy_" << i << "=" << count.busy
                  << " wake_after_peak_us_" << i << "="
                  << phase_of((count.wake_phase_ns / NS_PER_US) - peak_us,
                              TICK_US)
                  << " phases_" << i << "="
                  << std::ranges::count_if(
                         count.wake_bins,
                         [](std::uint64_t started) { return started != 0; })
                  << " strays_" << i << "=" << count.strays << " wakes_" << i
                  << "=" << joined(count.wake_bins);
    }
    std::cout << "\n" << std::flush;
}

int run(std::span<const std::string_view> args) {
    const std::optional<Arguments> parsed = parse(args);
    if (!parsed.has_value()) {
        std::cerr << "usage: scada-tag-rt-reader <base dir> <process> <prefix> "
                     "<owners> <tags> <readers> <max seconds> sweep|held "
                     "[<cycle ms> <slice> fifo|other]\n";
        return EXIT_USAGE;
    }
    // The watchdog of a real-time thread that does not block.
    const rlimit limit{.rlim_cur = RT_TIME_LIMIT_US,
                       .rlim_max = RT_TIME_HARD_LIMIT_US};
    if (::setrlimit(RLIMIT_RTTIME, &limit) != 0) {
        std::cerr << "scada-tag-rt-reader: cannot limit the real-time CPU "
                     "time\n";
        return EXIT_FAILED;
    }
    sigset_t signals{};
    if (::sigemptyset(&signals) != 0 || ::sigaddset(&signals, SIGTERM) != 0 ||
        ::pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
        std::cerr << "scada-tag-rt-reader: cannot block signals\n";
        return EXIT_FAILED;
    }
    const scada_attach_opts options{.base_dir = parsed->base.c_str(),
                                    .retain_dir = nullptr,
                                    .tagd_uid = std::int64_t{::geteuid()}};
    scada_ctx* ctx = nullptr;
    const int attached =
        scada_tag_attach_opts(parsed->process.c_str(), &options, &ctx);
    if (attached != SCADA_OK) {
        std::cerr << "scada-tag-rt-reader: attach failed with code " << attached
                  << "\n";
        return EXIT_FAILED;
    }
    std::cout << "attached\n" << std::flush;
    const std::optional<std::vector<std::uint32_t>> handles =
        resolve_all(ctx, parsed->layout);
    const std::vector<int> cpus = scada::test::allowed_cpus();
    if (!handles.has_value() || cpus.empty() ||
        !make_real_time(MAIN_PRIORITY, -1, parsed->load.fifo)) {
        std::cerr << "scada-tag-rt-reader: cannot resolve or cannot run under "
                     "SCHED_FIFO\n";
        scada_tag_detach(ctx);
        return EXIT_FAILED;
    }

    // In range: at most MAX_SECONDS.
    const std::int64_t end_ns =
        monotonic_ns() +
        (static_cast<std::int64_t>(parsed->max_seconds) * NS_PER_S);
    std::vector<Counts> counts(parsed->readers);
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> failed{0};
    bool good = true;
    {
        std::vector<std::jthread> readers;
        readers.reserve(parsed->readers);
        for (std::size_t i = 0; i < parsed->readers; ++i) {
            const int cpu = cpus.at(i % cpus.size());
            const std::size_t first = i * (handles->size() / parsed->readers);
            readers.emplace_back([ctx, &handles, first, end_ns, cpu, &stop,
                                  &failed, phase = parsed->phase,
                                  &load = parsed->load, &count = counts.at(i)] {
                if (!make_real_time(READER_PRIORITY, cpu, load.fifo)) {
                    failed.fetch_add(1);
                    return;
                }
                read_cycles(ctx, *handles, first, end_ns, phase, load, stop,
                            count);
            });
        }
        good = beat_until_stopped(ctx, signals, end_ns, counts);
        // Release: the readers load with acquire.
        stop.store(true, std::memory_order_release);
    }
    if (failed.load() != 0) {
        std::cerr << "scada-tag-rt-reader: a reader could not run under "
                     "SCHED_FIFO\n";
        good = false;
    }
    print_counts(ctx, counts);
    scada_tag_detach(ctx);
    return good ? 0 : EXIT_FAILED;
}

}  // namespace

int main(int argc, char** argv) {
    const std::span<char*> raw(argv, static_cast<std::size_t>(argc));
    std::vector<std::string_view> args(raw.begin(), raw.end());
    return run(args);
}
