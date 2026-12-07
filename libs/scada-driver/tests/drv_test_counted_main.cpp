// scada-drv-test-counted: scada-drv-test with a counting operator new
// (decision D-240, #294). From right before the driver runs until it
// returns, every allocation of LARGE_BLOCK_BYTES or more through operator
// new is counted; at the end it prints
// "scada-drv-test-counted: large allocations <n>, largest <bytes>" to
// stderr. The large containers of load, compile, engine build and a
// generation change take their blocks from LargeAllocator, which maps them
// and never calls operator new for them: the count is 0 unless one of them
// went back to the heap. The code cannot call malloc, calloc or realloc
// itself (the banned-function check), so operator new sees every block it
// asks for; a linker wrap of malloc, as scada-driver-alloc-test has
// (D-236), would see nothing more. Test code; not in the sanitizer builds,
// whose runtime replaces operator new itself.

#include "drv_test_support.h"
#include "scada/common/large_allocator.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>

namespace {

// The counter of this test program, which the replaced allocator below
// must reach from every thread.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> counting{false};
std::atomic<std::size_t> large_count{0};
std::atomic<std::size_t> largest{0};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void note(std::size_t bytes) noexcept {
    if (bytes < scada::LARGE_BLOCK_BYTES ||
        !counting.load(std::memory_order_relaxed)) {
        return;
    }
    large_count.fetch_add(1, std::memory_order_relaxed);
    std::size_t seen = largest.load(std::memory_order_relaxed);
    while (seen < bytes && !largest.compare_exchange_weak(
                               seen, bytes, std::memory_order_relaxed)) {
    }
}

void* take(std::size_t bytes) noexcept {
    note(bytes);
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory,scada-banned): the replaced operator new is the allocator
    return std::malloc(bytes == 0 ? 1 : bytes);
}

void* take_aligned(std::size_t bytes, std::align_val_t align) noexcept {
    note(bytes);
    const auto alignment = static_cast<std::size_t>(align);
    const std::size_t rounded =
        ((bytes == 0 ? 1 : bytes) + alignment - 1) / alignment * alignment;
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory,scada-banned): the replaced operator new is the allocator
    return std::aligned_alloc(alignment, rounded);
}

void start_counting() {
    counting.store(true, std::memory_order_relaxed);
}

}  // namespace

// The replaceable allocation functions ([new.delete]); the deallocation
// functions free what these took.
void* operator new(std::size_t bytes) {
    void* const block = take(bytes);
    if (block == nullptr) {
        throw std::bad_alloc();
    }
    return block;
}
void* operator new[](std::size_t bytes) {
    return operator new(bytes);
}
void* operator new(std::size_t bytes, const std::nothrow_t& /*tag*/) noexcept {
    return take(bytes);
}
void* operator new[](std::size_t bytes,
                     const std::nothrow_t& /*tag*/) noexcept {
    return take(bytes);
}
void* operator new(std::size_t bytes, std::align_val_t align) {
    void* const block = take_aligned(bytes, align);
    if (block == nullptr) {
        throw std::bad_alloc();
    }
    return block;
}
void* operator new[](std::size_t bytes, std::align_val_t align) {
    return operator new(bytes, align);
}
void* operator new(std::size_t bytes, std::align_val_t align,
                   const std::nothrow_t& /*tag*/) noexcept {
    return take_aligned(bytes, align);
}
void* operator new[](std::size_t bytes, std::align_val_t align,
                     const std::nothrow_t& /*tag*/) noexcept {
    return take_aligned(bytes, align);
}
// NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory): the replaced operator delete frees what operator new took
void operator delete(void* block) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* block) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* block, std::size_t /*bytes*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* block, std::size_t /*bytes*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* block, std::align_val_t /*align*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* block, std::align_val_t /*align*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* block, std::size_t /*bytes*/,
                     std::align_val_t /*align*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* block, std::size_t /*bytes*/,
                       std::align_val_t /*align*/) noexcept {
    std::free(block);  // NOLINT(scada-banned): the replaced allocator
}
// NOLINTEND(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory)

int main(int argc, char** argv) {
    const int status =
        scada::driver::test::drv_test_run(argc, argv, &start_counting);
    counting.store(false, std::memory_order_relaxed);
    const std::string line = "scada-drv-test-counted: large allocations " +
                             std::to_string(large_count.load()) + ", largest " +
                             std::to_string(largest.load()) + "\n";
    static_cast<void>(std::fputs(line.c_str(), stderr));
    return status;
}
