// scada-common-utc-probe: the first UTC time a fresh process formats, and
// what it leaves allocated in the C library's heap (D-315). The C library's
// time zone, used through gmtime_r, reads /etc/localtime and keeps strings
// from it the first time any thread of a process uses it; the logger's
// writer thread did that on its first record, at the same moment as the
// process's own start-up allocations. Prints
// "utc-probe: <time> in use +<bytes>", or "utc-probe: unavailable" without
// mallinfo2 (glibc before 2.33), which fails the test. Test code.

#include "log_internal.h"

#include <array>
#include <cstdint>
#include <cstdio>

#if SCADA_HAVE_MALLINFO2
#include <malloc.h>
#endif

int main() {
#if SCADA_HAVE_MALLINFO2
    constexpr std::int64_t SOME_TIME_NS = 1'700'000'000'123'456'789;
    const struct mallinfo2 before = ::mallinfo2();
    std::array<char, 64> storage{};
    scada::log_internal::BoundedText text(storage);
    scada::log_internal::append_utc_time(text, SOME_TIME_NS);
    const struct mallinfo2 after = ::mallinfo2();
    const auto held = static_cast<long long>(after.uordblks + after.hblkhd) -
                      static_cast<long long>(before.uordblks + before.hblkhd);
    std::printf("utc-probe: %.*s in use %+lld\n",
                static_cast<int>(text.view().size()), text.view().data(), held);
#else
    std::puts("utc-probe: unavailable");
#endif
    return 0;
}
