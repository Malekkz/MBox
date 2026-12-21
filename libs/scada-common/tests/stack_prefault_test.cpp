// The prefault of a real-time thread's stack (stack_prefault.h; D-312).

#include "scada/common/stack_prefault.h"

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

// On a stack of fresh pages (mapped here, so that no stack a thread used
// before is reused), the first prefault faults the pages in, and the same
// pages touched again fault no more: a cycle that stays within them takes
// no stack fault.
TEST(StackPrefault, ThePrefaultedPagesFaultNoMore) {
    void* const stack = ::mmap(nullptr, STACK_BYTES, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    // NOLINTNEXTLINE(scada-banned,cppcoreguidelines-pro-type-cstyle-cast,cppcoreguidelines-pro-type-reinterpret-cast,performance-no-int-to-ptr): MAP_FAILED is a macro of the operating system that casts -1
    ASSERT_NE(stack, MAP_FAILED);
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
    ASSERT_EQ(::munmap(stack, STACK_BYTES), 0);
    const long page = ::sysconf(_SC_PAGESIZE);
    ASSERT_GT(page, 0);
    // At least half the pages asked for (a huge page may serve several).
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
