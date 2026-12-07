#include "scada/common/large_allocator.h"

#include <sys/mman.h>

#include <cstddef>
#include <new>

namespace scada::large_detail {

void* map_block(std::size_t bytes) {
    // MAP_PRIVATE | MAP_ANONYMOUS: zero-filled, backed by swap, not shared
    // with a child. The kernel rounds the length up to whole pages.
    void* const block = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    // NOLINTNEXTLINE(scada-banned,cppcoreguidelines-pro-type-cstyle-cast,cppcoreguidelines-pro-type-reinterpret-cast,performance-no-int-to-ptr): MAP_FAILED is a macro of the operating system that casts -1
    if (block == MAP_FAILED) {
        throw std::bad_alloc();
    }
    return block;
}

void unmap_block(void* block, std::size_t bytes) noexcept {
    // munmap fails only for an argument that was not a mapping of this
    // length, which allocate never gives.
    static_cast<void>(::munmap(block, bytes));
}

}  // namespace scada::large_detail
