# DIAGNOSTIC for #485, reverted before review: counts LargeAllocator's mmap and
# munmap calls in libscada-common and writes them at exit to
# $SCADA_RT_PROBE_DIR/largecount-<pid>.txt ("M <maps> <unmaps>").
import sys
p = sys.argv[1] + '/libs/scada-common/src/large_allocator.cpp'
s = open(p).read()
head = r"""
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
namespace largecount {
inline std::atomic<unsigned long long> maps{0};
inline std::atomic<unsigned long long> unmaps{0};
}  // namespace largecount
extern "C" void largecount_dump() noexcept {
    const char* dir = std::getenv("SCADA_RT_PROBE_DIR");
    if (dir == nullptr) { return; }
    char path[512];
    std::snprintf(path, sizeof path, "%s/largecount-%d.txt", dir, static_cast<int>(::getpid()));
    FILE* f = std::fopen(path, "w");
    if (f == nullptr) { return; }
    std::fprintf(f, "M %llu %llu\n", largecount::maps.load(), largecount::unmaps.load());
    std::fclose(f);
}
namespace largecount {
// A process that returns from main writes its counts here; one that ends in
// std::_Exit through the drivers' explicit call.
struct Dump {
    ~Dump() { largecount_dump(); }
};
inline Dump dump;
}  // namespace largecount
"""
i = s.index('namespace scada'); s = s[:i] + head + '\n' + s[i:]
old = '    void* const block = ::mmap('
assert s.count(old) == 1; s = s.replace(old, '    largecount::maps.fetch_add(1, std::memory_order_relaxed);\n' + old)
old = '    static_cast<void>(::munmap(block, bytes));'
assert s.count(old) == 1; s = s.replace(old, '    largecount::unmaps.fetch_add(1, std::memory_order_relaxed);\n' + old)
open(p, 'w').write(s); print('large-allocator counts applied to', p)
