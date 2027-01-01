// scada-io-counted: scada-io's `run_process` with a scan period of 1 ms
// compiled in and the allocations of its scan thread counted, for the
// process row of conformance test 3 (driver interface contract 2.5, 15;
// D-305, D-312). A test executable only: never installed, not built under
// a sanitizer, whose runtime allocates on every thread.
//
// The C library's allocator (`malloc`, `calloc`, `realloc`, `aligned_alloc`,
// `posix_memalign`, `memalign`) and every mapping are wrapped by the linker
// (--wrap), as in scada-driver-scan-alloc-test, and every form of
// `operator new` is replaced: plain, array, aligned and nothrow. A call counts
// while counting is armed and the calling thread is the scan thread, `io.scan`.
// SIGUSR1 arms it; the test sends it once the scan runs, after the build of its
// sinks, which allocates outside the cycle. Each `clock_nanosleep` of the scan
// thread while armed is a cycle. Once 10,000 cycles have been counted,
// `alloc: cycles-reached` is written to standard error by a thread of its
// own. After the run, the main thread writes
// `alloc: cycles=N allocations=M minflt=F retimed=R`: F is the scan thread's
// own minor page faults (getrusage, RUSAGE_THREAD) from its first armed sleep
// to its 10,000th, or `unmeasured` when it did not get there.
//
// The scan is re-timed twice inside the counted cycles (D-323): to 2 ms at a
// progress of 3,000, back to 1 ms at 3,500. R counts the armed sleeps whose
// deadline is exactly RETIMED_NS after the one before: only a re-time to it
// spaces deadlines so, since an overrun's reset of the next wake to the
// present one is never that exact (ScanPeriod).
//
// The wake-only notify (D-331): the tag library's clock check is kept due
// throughout (TestHooks::clock_check_interval_ns of 1 ns), so a scan
// thread that ran it would allocate here; `scada_tag_notify_wake` is
// wrapped by the linker and its calls on the armed scan thread are counted,
// `wakes=W`. The line then gives the lateness of the scan thread's armed
// sleeps, the time from each deadline to the return of its
// `clock_nanosleep`: `late_us=P50/P99/MAX` in microseconds, measured only,
// for D-331's comparison.
//
// The system tags of the channels and devices (#518, D-344): their
// counters are written every 10 s (D-389), all channels in the same cycle.
// `scada_tag_write` is wrapped too, and each armed cycle's work (from the
// return of one sleep to the next sleep) and its writes are kept. A cycle
// with COUNTER_WRITES more writes than the median cycle, or more, is one
// that wrote counters: those write 9 or 10 tags here, where a state's or a
// status's change writes 1 to 4 more than the median (measured, D-389). The
// line ends with `cycle_us=P50/P99/MAX` of every cycle's work,
// `counter_cycles=K`, `counter_us=P50/P99/MAX` of those K cycles' work, in
// microseconds, measured only, for the jitter of D-344, and `armed_ms=T`,
// the milliseconds from the first armed wake to the last.
//
// The source of a minor fault (#557, D-357): the reporter thread snapshots
// the process's mappings and present pages when the first armed cycle has
// slept and again when the cycles are reached, and every 20 ms keeps the
// scan thread's faults and the kernel's migration and compaction counters
// (fault_capture.h). After the run, main writes `minflt-env:` with the
// kernel settings that decide whether a locked page can change under the
// process, and, when F is not 0, `minflt-source:` lines with what changed.
// With SCADA_IO_COUNTED_TOUCH set, the scan thread writes one page that
// nothing touched before, at its 5,000th armed sleep, and main writes
// `fault-test: touched=ADDRESS`: the test of the capture itself.

#include "fault_capture.h"
#include "scada/io/process.h"
#include "scada/tag/scada_tag.h"

#include <linux/prctl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): sigaction is POSIX's, declared here
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <time.h>  // NOLINT(modernize-deprecated-headers): clock_nanosleep is POSIX's, declared here

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
extern "C" {
void* __real_malloc(std::size_t size);
void* __real_calloc(std::size_t count, std::size_t size);
void* __real_realloc(void* memory, std::size_t size);
void* __real_aligned_alloc(std::size_t alignment, std::size_t size);
int __real_posix_memalign(void** memory, std::size_t alignment,
                          std::size_t size);
void* __real_memalign(std::size_t alignment, std::size_t size);
void* __real_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
int __real_clock_nanosleep(clockid_t clock, int flags, const timespec* request,
                           timespec* remain);
int __real_scada_tag_notify_wake(scada_ctx* ctx);
int __wrap_scada_tag_notify_wake(scada_ctx* ctx);
int __real_scada_tag_write(scada_ctx* ctx, std::uint32_t handle,
                           const scada_value* value);
int __wrap_scada_tag_write(scada_ctx* ctx, std::uint32_t handle,
                           const scada_value* value);
void* __wrap_malloc(std::size_t size);
void* __wrap_calloc(std::size_t count, std::size_t size);
void* __wrap_realloc(void* memory, std::size_t size);
void* __wrap_aligned_alloc(std::size_t alignment, std::size_t size);
int __wrap_posix_memalign(void** memory, std::size_t alignment,
                          std::size_t size);
void* __wrap_memalign(std::size_t alignment, std::size_t size);
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
int __wrap_clock_nanosleep(clockid_t clock, int flags, const timespec* request,
                           timespec* remain);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

namespace {

constexpr std::string_view SCAN_THREAD_NAME = "io.scan";
constexpr std::int64_t PERIOD_NS = 1'000'000;   // 1 ms
constexpr std::uint64_t CYCLES = 10'000;        // DI 15, test 3
constexpr std::int64_t RETIMED_NS = 2'000'000;  // 2 ms
constexpr std::uint64_t RETIME_AT = 3'000;
constexpr std::uint64_t RETIME_BACK_AT = 3'500;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::size_t PAGE_BYTES = 4096;
constexpr std::uint64_t TOUCH_AT = 5'000;

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): the counters of this test program, reached from the wrapped allocator
std::atomic<bool> armed{false};
std::atomic<std::uint64_t> allocations{0};
std::atomic<std::uint64_t> cycles{0};
std::atomic<bool> finished{false};
// The scan thread's minor faults at its first armed sleep, and their count
// from there to its CYCLES-th; NOT_MEASURED until then.
constexpr std::uint64_t NOT_MEASURED =
    std::numeric_limits<std::uint64_t>::max();
std::atomic<std::uint64_t> faults_at_first{0};
std::atomic<std::uint64_t> faults{NOT_MEASURED};
// The scan thread's last armed deadline, and the armed sleeps RETIMED_NS
// after the one before; written by the scan thread only.
std::atomic<std::int64_t> last_deadline{0};
std::atomic<std::uint64_t> retimed{0};
// The wakes of the armed scan thread, and the lateness of its armed
// sleeps in ns, by cycle; written by the scan thread only, read by main
// after the run.
std::atomic<std::uint64_t> wakes{0};
std::array<std::int64_t, CYCLES> lateness_ns{};
std::atomic<std::uint64_t> late_count{0};
// Each armed cycle's work in ns and its tag writes, by cycle; the writes
// of the cycle under way, and the time its sleep returned. The scan thread
// only, read by main after the run.
std::array<std::int64_t, CYCLES> work_ns{};
std::array<std::uint32_t, CYCLES> cycle_writes{};
std::atomic<std::uint32_t> writes_now{0};
std::atomic<std::int64_t> woke_ns{0};
std::atomic<std::int64_t> first_woke_ns{0};
// A cycle that wrote counters writes at least this many tags more than the
// median cycle (D-389).
constexpr std::uint32_t COUNTER_WRITES = 5;
// The self-test of the capture: whether the scan thread touches `untouched`
// at its TOUCH_AT-th armed sleep, and the page it touches, which nothing
// else does.
std::atomic<bool> touch{false};
alignas(PAGE_BYTES) std::array<std::atomic<char>, PAGE_BYTES> untouched{};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

// Whether the calling thread is the scan thread, read once per thread when
// first asked while armed: the scan thread names itself before anything
// else, and counting is armed long after.
// The kernel's 16 bytes of a thread name, with the zero (prctl(2)).
constexpr std::size_t THREAD_NAME_BYTES = 16;

enum class Kind : std::uint8_t { UNKNOWN, SCAN, OTHER };

bool on_scan_thread() noexcept {
    thread_local Kind kind = Kind::UNKNOWN;
    if (kind == Kind::UNKNOWN) {
        std::array<char, THREAD_NAME_BYTES> name{};
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
        const bool read = ::prctl(PR_GET_NAME, name.data()) == 0;
        kind = read && std::string_view(name.data()) == SCAN_THREAD_NAME
                   ? Kind::SCAN
                   : Kind::OTHER;
    }
    return kind == Kind::SCAN;
}

void count_if_armed() noexcept {
    if (armed.load(std::memory_order_relaxed) && on_scan_thread()) {
        allocations.fetch_add(1, std::memory_order_relaxed);
    }
}

void* counted(std::size_t size) {
    count_if_armed();
    void* memory = __real_malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

// The aligned forms: `aligned_alloc` takes a size that is a multiple of the
// alignment.
void* counted_aligned(std::size_t size, std::align_val_t alignment) {
    count_if_armed();
    const auto align = static_cast<std::size_t>(alignment);
    const std::size_t rounded = (size == 0 ? 1 : size) + align - 1;
    void* memory = __real_aligned_alloc(align, rounded - rounded % align);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

// The calling thread's minor faults so far (getrusage(2), RUSAGE_THREAD), or
// NOT_MEASURED if the call fails.
std::uint64_t own_minor_faults() noexcept {
    rusage usage{};
    if (::getrusage(RUSAGE_THREAD, &usage) != 0) {
        return NOT_MEASURED;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the C library declares these fields of rusage inside unions
    return static_cast<std::uint64_t>(usage.ru_minflt);
}

void arm(int /*signal*/) noexcept {
    armed.store(true, std::memory_order_relaxed);
}

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): started by the hook, joined by main
std::thread reporter;
// The capture of #557, written by the reporter thread and read by main
// after joining it: the two snapshots and the ticks between them, a ring
// of TICKS (20 ms each, longer than the counted cycles), `next_tick` the
// place of the next.
constexpr std::size_t TICKS = 4096;
scada::io::counted::Snapshot armed_snapshot;
scada::io::counted::Snapshot reached_snapshot;
std::vector<scada::io::counted::Tick> ticks;
std::size_t next_tick = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void keep_tick(scada::io::counted::Tick tick) {
    if (ticks.size() < TICKS) {
        ticks.push_back(std::move(tick));
    } else {
        ticks[next_tick % TICKS] = std::move(tick);
    }
    ++next_tick;
}

// The ticks oldest first.
std::vector<scada::io::counted::Tick> ticks_in_order() {
    if (ticks.size() < TICKS) {
        return ticks;
    }
    std::vector<scada::io::counted::Tick> ordered;
    for (std::size_t index = 0; index < TICKS; ++index) {
        ordered.push_back(ticks[(next_tick + index) % TICKS]);
    }
    return ordered;
}

// Writes `alloc: cycles-reached` once the cycles are counted, or nothing if
// the run ends first, and takes the capture of #557 on the way: the armed
// snapshot after the first armed sleep, a tick each poll, the reached
// snapshot before the line (the test stops the process on it). Polls: this
// thread is the test program's own, not the scan's, and its wait is no
// part of what is measured.
void report_cycles() {
    constexpr std::chrono::milliseconds POLL{20};
    ticks.reserve(TICKS);
    int scan_tid = 0;
    while (!finished.load(std::memory_order_acquire)) {
        const std::uint64_t counted_cycles =
            cycles.load(std::memory_order_relaxed);
        if (scan_tid == 0 && armed.load(std::memory_order_relaxed)) {
            scan_tid =
                scada::io::counted::find_thread(std::string(SCAN_THREAD_NAME));
        }
        if (scan_tid != 0 && counted_cycles > 0 && !armed_snapshot.taken) {
            // A tick first, discarded: its first run maps and allocates
            // what later ticks reuse, so that the snapshots do not count it.
            static_cast<void>(
                scada::io::counted::take_tick(scan_tid, counted_cycles));
            armed_snapshot =
                scada::io::counted::take_snapshot(scan_tid, counted_cycles);
        }
        if (armed_snapshot.taken) {
            keep_tick(scada::io::counted::take_tick(scan_tid, counted_cycles));
        }
        if (counted_cycles >= CYCLES) {
            // A last tick at the end of the window, so that a fault after
            // the poll before it is placed too.
            keep_tick(scada::io::counted::take_tick(scan_tid, counted_cycles));
            reached_snapshot =
                scada::io::counted::take_snapshot(scan_tid, counted_cycles);
            std::cerr << "alloc: cycles-reached\n" << std::flush;
            return;
        }
        std::this_thread::sleep_for(POLL);
    }
}

void before_run() {
    reporter = std::thread(&report_cycles);
}

// The median, 99th percentile and maximum of the recorded lateness, in
// microseconds, as "P50/P99/MAX"; "unmeasured" without a sleep recorded.
// Main thread, after the run.
std::string lateness_text() {
    const std::size_t count = std::min<std::size_t>(
        late_count.load(std::memory_order_relaxed), lateness_ns.size());
    if (count == 0) {
        return "unmeasured";
    }
    std::vector<std::int64_t> sorted(
        lateness_ns.begin(),
        lateness_ns.begin() + static_cast<std::ptrdiff_t>(count));
    std::ranges::sort(sorted);
    constexpr std::int64_t NS_PER_US = 1'000;
    constexpr std::size_t HUNDRED = 100;
    constexpr std::size_t MEDIAN = 50;
    constexpr std::size_t P99 = 99;
    const auto percentile = [&](std::size_t percent) {
        return sorted[std::min(count - 1, (count * percent) / HUNDRED)] /
               NS_PER_US;
    };
    return std::to_string(percentile(MEDIAN)) + "/" +
           std::to_string(percentile(P99)) + "/" +
           std::to_string(sorted.back() / NS_PER_US);
}

// P50/P99/MAX of `values` in microseconds; "unmeasured" when empty.
std::string spread_us(std::vector<std::int64_t> values) {
    if (values.empty()) {
        return "unmeasured";
    }
    std::ranges::sort(values);
    constexpr std::int64_t NS_PER_US = 1'000;
    constexpr std::size_t HUNDRED = 100;
    constexpr std::size_t MEDIAN = 50;
    constexpr std::size_t P99 = 99;
    const auto percentile = [&](std::size_t percent) {
        return values[std::min(values.size() - 1,
                               (values.size() * percent) / HUNDRED)] /
               NS_PER_US;
    };
    return std::to_string(percentile(MEDIAN)) + "/" +
           std::to_string(percentile(P99)) + "/" +
           std::to_string(values.back() / NS_PER_US);
}

// "cycle_us=... counter_cycles=K counter_us=... armed_ms=T": the work of
// every recorded cycle, and of those that wrote counters, and the time from
// the first armed wake to the last.
// Main thread, after the run.
std::string work_text() {
    const std::size_t count = std::min<std::size_t>(
        late_count.load(std::memory_order_relaxed), work_ns.size());
    std::vector<std::int64_t> all;
    std::vector<std::uint32_t> writes;
    // The first cycle has no work before it.
    for (std::size_t cycle = 1; cycle < count; ++cycle) {
        all.push_back(work_ns.at(cycle));
        writes.push_back(cycle_writes.at(cycle));
    }
    std::vector<std::uint32_t> sorted = writes;
    std::ranges::sort(sorted);
    const std::uint32_t median = sorted.empty() ? 0 : sorted[sorted.size() / 2];
    std::vector<std::int64_t> counters;
    for (std::size_t index = 0; index < writes.size(); ++index) {
        if (writes[index] >= median + COUNTER_WRITES) {
            counters.push_back(all[index]);
        }
    }
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    const std::int64_t first = first_woke_ns.load(std::memory_order_relaxed);
    const std::int64_t armed_ms =
        first > 0
            ? (woke_ns.load(std::memory_order_relaxed) - first) / NS_PER_MS
            : 0;
    return "cycle_us=" + spread_us(all) +
           " counter_cycles=" + std::to_string(counters.size()) +
           " counter_us=" + spread_us(counters) +
           " armed_ms=" + std::to_string(armed_ms);
}

}  // namespace

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
void* __wrap_malloc(std::size_t size) {
    count_if_armed();
    return __real_malloc(size);
}
void* __wrap_calloc(std::size_t count, std::size_t size) {
    count_if_armed();
    return __real_calloc(count, size);
}
void* __wrap_realloc(void* memory, std::size_t size) {
    count_if_armed();
    return __real_realloc(memory, size);
}
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset) {
    count_if_armed();
    return __real_mmap(address, length, protection, flags, descriptor, offset);
}
void* __wrap_aligned_alloc(std::size_t alignment, std::size_t size) {
    count_if_armed();
    return __real_aligned_alloc(alignment, size);
}
int __wrap_posix_memalign(void** memory, std::size_t alignment,
                          std::size_t size) {
    count_if_armed();
    return __real_posix_memalign(memory, alignment, size);
}
void* __wrap_memalign(std::size_t alignment, std::size_t size) {
    count_if_armed();
    return __real_memalign(alignment, size);
}
int __wrap_clock_nanosleep(clockid_t clock, int flags, const timespec* request,
                           timespec* remain) {
    if (armed.load(std::memory_order_relaxed) && on_scan_thread()) {
        // Only the scan thread reads its faults, at its first armed sleep
        // and at its CYCLES-th: two system calls in the run, outside the
        // cycles between them.
        const std::uint64_t before =
            cycles.fetch_add(1, std::memory_order_relaxed);
        if (before == TOUCH_AT && touch.load(std::memory_order_relaxed)) {
            untouched.at(PAGE_BYTES / 2).store(1, std::memory_order_relaxed);
        }
        if (before == 0) {
            faults_at_first.store(own_minor_faults(),
                                  std::memory_order_relaxed);
        } else if (before + 1 == CYCLES) {
            const std::uint64_t first =
                faults_at_first.load(std::memory_order_relaxed);
            const std::uint64_t now = own_minor_faults();
            if (first != NOT_MEASURED && now != NOT_MEASURED) {
                faults.store(now - first, std::memory_order_relaxed);
            }
        }
        const std::int64_t deadline =
            (static_cast<std::int64_t>(request->tv_sec) * NS_PER_S) +
            request->tv_nsec;
        if (before > 0 &&
            deadline - last_deadline.load(std::memory_order_relaxed) ==
                RETIMED_NS) {
            retimed.fetch_add(1, std::memory_order_relaxed);
        }
        last_deadline.store(deadline, std::memory_order_relaxed);
        // The work of the cycle that ends here, and its writes (#518).
        timespec start{};
        const std::int64_t woke_before =
            woke_ns.load(std::memory_order_relaxed);
        if (before < CYCLES && woke_before > 0 &&
            ::clock_gettime(CLOCK_MONOTONIC, &start) == 0) {
            work_ns.at(before) =
                (static_cast<std::int64_t>(start.tv_sec) * NS_PER_S) +
                start.tv_nsec - woke_before;
            cycle_writes.at(before) =
                writes_now.exchange(0, std::memory_order_relaxed);
        }
        const int slept = __real_clock_nanosleep(clock, flags, request, remain);
        timespec woke{};
        if (before < CYCLES && ::clock_gettime(CLOCK_MONOTONIC, &woke) == 0) {
            const std::int64_t woke_at =
                (static_cast<std::int64_t>(woke.tv_sec) * NS_PER_S) +
                woke.tv_nsec;
            lateness_ns.at(before) = woke_at - deadline;
            woke_ns.store(woke_at, std::memory_order_relaxed);
            if (before == 0) {
                first_woke_ns.store(woke_at, std::memory_order_relaxed);
            }
            late_count.fetch_add(1, std::memory_order_relaxed);
        }
        return slept;
    }
    return __real_clock_nanosleep(clock, flags, request, remain);
}
int __wrap_scada_tag_write(scada_ctx* ctx, std::uint32_t handle,
                           const scada_value* value) {
    if (armed.load(std::memory_order_relaxed) && on_scan_thread()) {
        writes_now.fetch_add(1, std::memory_order_relaxed);
    }
    return __real_scada_tag_write(ctx, handle, value);
}
int __wrap_scada_tag_notify_wake(scada_ctx* ctx) {
    if (armed.load(std::memory_order_relaxed) && on_scan_thread()) {
        wakes.fetch_add(1, std::memory_order_relaxed);
    }
    return __real_scada_tag_notify_wake(ctx);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

// NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,misc-new-delete-overloads,readability-inconsistent-declaration-parameter-name,cppcoreguidelines-owning-memory): the replaced global allocator of this test program
void* operator new(std::size_t size) {
    return counted(size);
}
void* operator new[](std::size_t size) {
    return counted(size);
}
void* operator new(std::size_t size, std::align_val_t alignment) {
    return counted_aligned(size, alignment);
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return counted_aligned(size, alignment);
}
void* operator new(std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
    try {
        return counted(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
    try {
        return counted(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new(std::size_t size, std::align_val_t alignment,
                   const std::nothrow_t& /*tag*/) noexcept {
    try {
        return counted_aligned(size, alignment);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, std::align_val_t alignment,
                     const std::nothrow_t& /*tag*/) noexcept {
    try {
        return counted_aligned(size, alignment);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void operator delete(void* memory) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* memory, std::size_t /*size*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory, std::size_t /*size*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* memory, std::align_val_t /*alignment*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory, std::align_val_t /*alignment*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* memory, std::size_t /*size*/,
                     std::align_val_t /*alignment*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory, std::size_t /*size*/,
                       std::align_val_t /*alignment*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* memory, const std::nothrow_t& /*tag*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory, const std::nothrow_t& /*tag*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* memory, std::align_val_t /*alignment*/,
                     const std::nothrow_t& /*tag*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory, std::align_val_t /*alignment*/,
                       const std::nothrow_t& /*tag*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
// NOLINTEND(cppcoreguidelines-no-malloc,hicpp-no-malloc,misc-new-delete-overloads,readability-inconsistent-declaration-parameter-name,cppcoreguidelines-owning-memory)

int main(int argc, char** argv) {
    struct sigaction action {};
    action.sa_handler = &arm;
    if (::sigemptyset(&action.sa_mask) != 0 ||
        ::sigaction(SIGUSR1, &action, nullptr) != 0) {
        std::cerr << "scada-io-counted: no SIGUSR1 handler\n";
        return EXIT_FAILURE;
    }
    // The lateness array's pages faulted in here, so that the scan thread's
    // first writes to it are no faults of its own.
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read before any thread starts
    touch.store(std::getenv("SCADA_IO_COUNTED_TOUCH") != nullptr);
    lateness_ns.fill(-1);
    work_ns.fill(-1);
    cycle_writes.fill(0);
    scada::io::TestHooks hooks;
    hooks.before_run = &before_run;
    hooks.scan_period_ns = PERIOD_NS;
    hooks.clock_check_interval_ns = 1;  // due at every look (D-331)
    hooks.scan_retimes = {
        {.after_progress = RETIME_AT, .period_ns = RETIMED_NS},
        {.after_progress = RETIME_BACK_AT, .period_ns = PERIOD_NS}};
    const int status = scada::io::run_process(
        std::span<const char* const>(argv, static_cast<std::size_t>(argc)),
        hooks);
    finished.store(true, std::memory_order_release);
    if (reporter.joinable()) {
        reporter.join();
    }
    std::cerr << "alloc: cycles=" << cycles.load()
              << " allocations=" << allocations.load() << " minflt=";
    const std::uint64_t scan_faults = faults.load();
    if (scan_faults == NOT_MEASURED) {
        std::cerr << "unmeasured";
    } else {
        std::cerr << scan_faults;
    }
    std::cerr << " retimed=" << retimed.load() << " wakes=" << wakes.load()
              << " late_us=" << lateness_text() << " " << work_text() << "\n";
    std::cerr << "minflt-env: " << scada::io::counted::kernel_settings()
              << "\n";
    if (touch.load()) {
        std::cerr << "fault-test: touched=0x" << std::hex
                  << std::bit_cast<std::uintptr_t>(untouched.data()) << std::dec
                  << "\n";
    }
    if (scan_faults != NOT_MEASURED && scan_faults != 0) {
        scada::io::counted::report(std::cerr, armed_snapshot, reached_snapshot,
                                   ticks_in_order(), faults_at_first.load(),
                                   scan_faults);
    }
    std::cerr << std::flush;
    return status;
}
