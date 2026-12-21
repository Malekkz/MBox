# Local-only RT probe (#485 DIAGNOSTIC, reverted before review): records, per
# channel worker loop pass, the time, step() duration and wake lateness,
# and the time of each hand-over (adopt), into static arrays; dumps them
# at process exit to $SCADA_RT_PROBE_DIR/rtprobe-<pid>.txt.
import sys
root = sys.argv[1]
p = root + '/libs/scada-driver/src/worker.cpp'
s = open(p).read()
probe = r'''
// ---- LOCAL RT PROBE (#485 DIAGNOSTIC, reverted before review) ----
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <unistd.h>
namespace rtprobe {
constexpr std::size_t N = 4'000'000;
struct Sample { std::int64_t at, step, late; };
inline std::array<Sample, N> samples{};
inline std::atomic<std::size_t> used{0};
inline std::array<std::int64_t, 64> adopts{};
inline std::atomic<std::size_t> adopted{0};
inline std::int64_t now() noexcept {
    timespec t{};
    ::clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}
inline void add(std::int64_t at, std::int64_t step, std::int64_t late) noexcept {
    const std::size_t i = used.fetch_add(1, std::memory_order_relaxed);
    if (i < N) { samples[i] = {at, step, late}; }
}
inline void adopt_at(std::int64_t at) noexcept {
    const std::size_t i = adopted.fetch_add(1, std::memory_order_relaxed);
    if (i < adopts.size()) { adopts[i] = at; }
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
        std::snprintf(path, sizeof path, "%s/rtprobe-%d.txt", dir, static_cast<int>(::getpid()));
        FILE* f = std::fopen(path, "w");
        if (f == nullptr) { return; }
        const std::size_t a = std::min(adopted.load(), adopts.size());
        for (std::size_t i = 0; i < a; ++i) { std::fprintf(f, "A %lld\n", static_cast<long long>(adopts[i])); }
        const std::size_t n = std::min(used.load(), N);
        for (std::size_t i = 0; i < n; ++i) {
            std::fprintf(f, "S %lld %lld %lld\n", static_cast<long long>(samples[i].at),
                         static_cast<long long>(samples[i].step), static_cast<long long>(samples[i].late));
        }
        std::fclose(f);
    }
}
inline Dump dump;
}  // namespace rtprobe
extern "C" void rtprobe_dump() noexcept { rtprobe::write_all(); }
// ---- END LOCAL RT PROBE ----
'''
first_ns = s.index('namespace scada')
s = s[:first_ns] + probe + '\n' + s[first_ns:]
old = '''        const std::int64_t next = engine->step();
        moved();'''
new = '''        const std::int64_t probe_before = rtprobe::now();
        const std::int64_t next = engine->step();
        const std::int64_t probe_step = rtprobe::now() - probe_before;
        moved();'''
assert old in s; s = s.replace(old, new)
old = '''            adopt(engine);'''
new = '''            rtprobe::adopt_at(rtprobe::now());
            adopt(engine);'''
assert old in s; s = s.replace(old, new)
old = '''        wait_until(std::min(next, writer.system_due_ns()), order_wake(),
                   !stopping());
        moved();
    }'''
new = '''        const std::int64_t probe_target = std::min(next, writer.system_due_ns());
        const std::int64_t probe_called = clock_->monotonic_ns();
        wait_until(std::min(next, writer.system_due_ns()), order_wake(),
                   !stopping());
        const std::int64_t probe_woke = clock_->monotonic_ns();
        // Lateness only for a wait that reached its target (not a wake by an
        // order or a stop): woke at or after the target.
        rtprobe::add(probe_before, probe_step,
                     (probe_target > probe_called && probe_woke >= probe_target)
                         ? probe_woke - probe_target
                         : -1);
        moved();
    }'''
assert old in s; s = s.replace(old, new)
open(p, 'w').write(s)
print("probe applied to", p)
