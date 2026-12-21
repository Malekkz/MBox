# Local-only RT probe of the scan loop (#485 DIAGNOSTIC, reverted before review): per cycle,
# the wake time, its lateness against the deadline and the scan's duration, into a
# static array dumped at exit to $SCADA_RT_PROBE_DIR/scanprobe-<pid>.txt.
import sys
root = sys.argv[1]
p = root + '/libs/scada-driver/src/scan_worker.cpp'
s = open(p).read()
probe = r'''
// ---- LOCAL SCAN PROBE (#485 DIAGNOSTIC, reverted before review) ----
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <sched.h>
#include <unistd.h>
namespace scanprobe {
constexpr std::size_t N = 2'000'000;
struct Sample { std::int64_t at, late, scan; };
inline std::array<Sample, N> samples{};
inline std::atomic<std::size_t> used{0};
inline int policy = -1;
inline void add(std::int64_t at, std::int64_t late, std::int64_t scan) noexcept {
    const std::size_t i = used.fetch_add(1, std::memory_order_relaxed);
    if (i < N) { samples[i] = {at, late, scan}; }
}
void write_all() noexcept;
struct Dump {
    ~Dump() { write_all(); }
};
inline void write_all() noexcept {
    {
        const char* dir = std::getenv("SCADA_RT_PROBE_DIR");
        if (dir == nullptr) { return; }
        char path[512];
        std::snprintf(path, sizeof path, "%s/scanprobe-%d.txt", dir, static_cast<int>(::getpid()));
        FILE* f = std::fopen(path, "w");
        if (f == nullptr) { return; }
        std::fprintf(f, "P %d\n", policy);
        const std::size_t n = std::min(used.load(), N);
        for (std::size_t i = 0; i < n; ++i) {
            std::fprintf(f, "C %lld %lld %lld\n", static_cast<long long>(samples[i].at),
                         static_cast<long long>(samples[i].late), static_cast<long long>(samples[i].scan));
        }
        std::fclose(f);
    }
}
inline Dump dump;
}  // namespace scanprobe
extern "C" void scanprobe_dump() noexcept { scanprobe::write_all(); }
// ---- END LOCAL SCAN PROBE ----
'''
i = s.index('namespace scada')
s = s[:i] + probe + '\n' + s[i:]
old = '''    while (!stop_.load(std::memory_order_acquire)) {
        engine_->scan();'''
new = '''    scanprobe::policy = ::sched_getscheduler(0);
    std::int64_t probe_deadline = next;
    while (!stop_.load(std::memory_order_acquire)) {
        const std::int64_t probe_woke = now_ns();
        engine_->scan();
        scanprobe::add(probe_woke, probe_woke - probe_deadline, now_ns() - probe_woke);'''
assert s.count(old) == 1; s = s.replace(old, new)
old2 = '''        const timespec until = to_timespec(next);'''
new2 = '''        probe_deadline = next;
        const timespec until = to_timespec(next);'''
assert s.count(old2) == 1; s = s.replace(old2, new2)
old3 = '''            next = now;
            continue;'''
new3 = '''            next = now;
            probe_deadline = now;
            continue;'''
assert s.count(old3) == 1; s = s.replace(old3, new3)
open(p, 'w').write(s)
print('scan probe applied to', p)
