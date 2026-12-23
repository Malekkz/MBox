// The prefault of a real-time thread's stack (stack_prefault.h; D-312).

#include "scada/common/stack_prefault.h"

#include "scada/common/large_allocator.h"

#include <gtest/gtest.h>

#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>

namespace scada {
namespace {

// The minor page faults of the calling thread so far.
std::int64_t minor_faults() noexcept {
    rusage usage{};
    if (::getrusage(RUSAGE_THREAD, &usage) != 0) {
        return -1;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the C library declares these fields of rusage inside unions
    return usage.ru_minflt;
}

constexpr std::size_t STACK_BYTES = std::size_t{1} << 21U;  // 2 MiB
constexpr std::size_t ASKED = std::size_t{1} << 20U;        // 1 MiB

// What a thread on a fresh stack saw: the faults of its first prefault,
// and of the same prefault again.
struct Faults {
    std::int64_t first = -1;
    std::int64_t again = -1;
};

void* prefault_twice(void* context) noexcept {
    auto& faults = *static_cast<Faults*>(context);
    const std::int64_t start = minor_faults();
    prefault_stack(ASKED);
    const std::int64_t after_first = minor_faults();
    prefault_stack(ASKED);
    const std::int64_t after_again = minor_faults();
    faults.first = after_first - start;
    faults.again = after_again - after_first;
    return nullptr;
}

// A stack of `STACK_BYTES` fresh pages that take no transparent huge pages,
// so that one fault maps one page whatever the kernel's huge-page settings
// (#510, D-330); null, with nothing left mapped, if the advice is refused.
void* map_stack_without_huge_pages() {
    // The checked helper of D-240: a private anonymous mapping, whole
    // pages, never touched before; it throws rather than return MAP_FAILED.
    void* const stack = large_detail::map_block(STACK_BYTES);
    if (::madvise(stack, STACK_BYTES, MADV_NOHUGEPAGE) != 0) {
        large_detail::unmap_block(stack, STACK_BYTES);
        return nullptr;
    }
    return stack;
}

// On a stack of fresh pages (mapped here, so that no stack a thread used
// before is reused), the first prefault faults the pages in, and the same
// pages touched again fault no more: a cycle that stays within them takes
// no stack fault. Without huge pages on the stack: with 16 KiB pages
// "always", 1 MiB took 67 faults instead of one a page (#510).
TEST(StackPrefault, ThePrefaultedPagesFaultNoMore) {
    void* const stack = map_stack_without_huge_pages();
    ASSERT_NE(stack, nullptr) << "madvise(MADV_NOHUGEPAGE) refused";
    pthread_attr_t attributes{};
    ASSERT_EQ(::pthread_attr_init(&attributes), 0);
    ASSERT_EQ(::pthread_attr_setstack(&attributes, stack, STACK_BYTES), 0);
    Faults faults;
    pthread_t thread{};
    const int started =
        ::pthread_create(&thread, &attributes, &prefault_twice, &faults);
    (void)::pthread_attr_destroy(&attributes);
    ASSERT_EQ(started, 0);
    ASSERT_EQ(::pthread_join(thread, nullptr), 0);
    large_detail::unmap_block(stack, STACK_BYTES);
    const long page = ::sysconf(_SC_PAGESIZE);
    ASSERT_GT(page, 0);
    // At least half the pages asked for: each page faults once with no huge
    // pages (262 faults for 256 pages here, the thread's start included).
    EXPECT_GE(faults.first, static_cast<std::int64_t>(
                                ASKED / static_cast<std::size_t>(page) / 2))
        << faults.first << " faults for " << ASKED << " bytes";
    EXPECT_EQ(faults.again, 0);
}

TEST(StackPrefault, NothingAskedTouchesNothing) {
    const std::int64_t before = minor_faults();
    prefault_stack(0);
    EXPECT_EQ(minor_faults(), before);
}

}  // namespace
}  // namespace scada
