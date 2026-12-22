#pragma once

// An allocator for the large containers of configuration load and compile
// (decision D-240, #294). A block of at least LARGE_BLOCK_BYTES is a private
// anonymous mapping of its own, returned whole to the system when freed; a
// smaller one comes from operator new. Large blocks never come from the
// malloc heap, so a small long-lived block that lands where a freed
// configuration was cannot stop the next configuration from reusing the
// room: the resident peak of a generation change no longer depends on where
// small blocks fall.
//
// Not real-time: allocate and deallocate make system calls. Never use it in
// step() or SCADA_RT code. Stateless: every instance compares equal.

#include <cstddef>
#include <limits>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

namespace scada {

// The size of a page as the allocator assumes it: the largest base page of
// the targets (16 KiB on some ARM64 kernels; 4 KiB on x86-64). Mappings are
// whole pages whatever the size; this only rounds the threshold.
inline constexpr std::size_t LARGE_PAGE_BYTES = std::size_t{16} << 10U;

// Blocks of at least this many bytes are mapped: 64 KiB, a whole number of
// pages, equal to the drivers' deployed MALLOC_MMAP_THRESHOLD_ (D-263). At
// 128 KiB a block of 64 to 128 KiB went to the C library, which put it in a
// mapping or on the heap's top as the heap's layout fell, and with it
// VmPeak (#485); now no size between the two is left to placement. A fixed
// constant, never read from the environment (D-240, amended 2026-12-21).
inline constexpr std::size_t LARGE_BLOCK_BYTES = std::size_t{64} << 10U;
static_assert(LARGE_BLOCK_BYTES % LARGE_PAGE_BYTES == 0);

// The alignment every mapping is sure to have: the smallest base page of the
// targets (4 KiB). A kernel with larger pages aligns more, but a type that
// needed 16 KiB could not be served on a 4 KiB-page kernel, so the bound is
// the smallest page, not LARGE_PAGE_BYTES.
inline constexpr std::size_t LARGE_MIN_PAGE_BYTES = std::size_t{4} << 10U;

namespace large_detail {

// A mapping of at least `bytes` bytes, readable and writable, zero-filled.
// Throws std::bad_alloc if the system refuses; never returns null.
[[nodiscard]] void* map_block(std::size_t bytes);

// Returns the mapping `block` of `bytes` bytes, as given to map_block.
void unmap_block(void* block, std::size_t bytes) noexcept;

}  // namespace large_detail

// A standard allocator (C++20 [allocator.requirements]) that maps every
// block of LARGE_BLOCK_BYTES or more and takes smaller ones from operator
// new. `deallocate` chooses from the size alone, so it needs no state.
template <class T>
class LargeAllocator {
public:
    // The names below are fixed by the allocator requirements.
    using value_type = T;           // NOLINT(readability-identifier-naming)
    using size_type = std::size_t;  // NOLINT(readability-identifier-naming)
    using difference_type =         // NOLINT(readability-identifier-naming)
        std::ptrdiff_t;
    using propagate_on_container_move_assignment =  // NOLINT(readability-identifier-naming)
        std::true_type;
    using is_always_equal =  // NOLINT(readability-identifier-naming)
        std::true_type;

    static_assert(alignof(T) <= LARGE_MIN_PAGE_BYTES,
                  "a mapping is aligned to the smallest page, not more");

    constexpr LargeAllocator() noexcept = default;
    template <class U>
    // NOLINTNEXTLINE(google-explicit-constructor): rebinding is implicit by the allocator requirements
    constexpr LargeAllocator(const LargeAllocator<U>& /*other*/) noexcept {}

    // Room for `count` objects of T, uninitialised. Throws std::bad_alloc
    // when the count overflows or the system refuses; never returns null.
    [[nodiscard]] T* allocate(std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            throw std::bad_alloc();
        }
        const std::size_t bytes = count * sizeof(T);
        if (bytes >= LARGE_BLOCK_BYTES) {
            return static_cast<T*>(large_detail::map_block(bytes));
        }
        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            return static_cast<T*>(
                ::operator new(bytes, std::align_val_t{alignof(T)}));
        } else {
            // The plain form: the aligned one goes through a slower path of
            // the C library for no gain.
            return static_cast<T*>(::operator new(bytes));
        }
    }

    // Frees what `allocate(count)` returned.
    void deallocate(T* block, std::size_t count) noexcept {
        const std::size_t bytes = count * sizeof(T);
        if (bytes >= LARGE_BLOCK_BYTES) {
            large_detail::unmap_block(block, bytes);
            return;
        }
        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            ::operator delete(block, std::align_val_t{alignof(T)});
        } else {
            ::operator delete(block);
        }
    }

    template <class U>
    friend constexpr bool operator==(const LargeAllocator& /*left*/,
                                     const LargeAllocator<U>& /*right*/) {
        return true;
    }
};

// An allocator that maps every block, whatever its size (D-283): for a
// container made at every generation change whose size follows the
// configuration, so that none of it lands on the malloc heap, whose layout
// the generation-change gates hold equal from change to change (D-261).
// Contract:
// - page-granular: a block costs whole pages, at least one, and one
//   mapping (VMA) of the process's vm.max_map_count; use it for a few
//   blocks per channel, never per point or per request;
// - allocate and deallocate only where an engine or a configuration is
//   built or freed, never on the real-time path (both make system calls;
//   SCADA_RT code must not call them);
// - stateless: every instance compares equal.
template <class T>
class MappedAllocator {
public:
    // The names below are fixed by the allocator requirements.
    using value_type = T;           // NOLINT(readability-identifier-naming)
    using size_type = std::size_t;  // NOLINT(readability-identifier-naming)
    using difference_type =         // NOLINT(readability-identifier-naming)
        std::ptrdiff_t;
    using propagate_on_container_move_assignment =  // NOLINT(readability-identifier-naming)
        std::true_type;
    using is_always_equal =  // NOLINT(readability-identifier-naming)
        std::true_type;

    static_assert(alignof(T) <= LARGE_MIN_PAGE_BYTES,
                  "a mapping is aligned to the smallest page, not more");

    constexpr MappedAllocator() noexcept = default;
    template <class U>
    // NOLINTNEXTLINE(google-explicit-constructor): rebinding is implicit by the allocator requirements
    constexpr MappedAllocator(const MappedAllocator<U>& /*other*/) noexcept {}

    // A mapping with room for `count` objects of T, zero-filled. Throws
    // std::bad_alloc when the count overflows or the system refuses; never
    // returns null.
    [[nodiscard]] T* allocate(std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            throw std::bad_alloc();
        }
        return static_cast<T*>(large_detail::map_block(count * sizeof(T)));
    }

    // Frees what `allocate(count)` returned.
    void deallocate(T* block, std::size_t count) noexcept {
        large_detail::unmap_block(block, count * sizeof(T));
    }

    template <class U>
    friend constexpr bool operator==(const MappedAllocator& /*left*/,
                                     const MappedAllocator<U>& /*right*/) {
        return true;
    }
};

// The containers of the configuration that grow past the threshold. They
// stay inside the code that owns them: across a library boundary they pass
// as std::span or std::string_view (D-240).
template <class T>
using LargeVector = std::vector<T, LargeAllocator<T>>;
using LargeString =
    std::basic_string<char, std::char_traits<char>, LargeAllocator<char>>;
// A container of a generation kept off the malloc heap at any size.
template <class T>
using MappedVector = std::vector<T, MappedAllocator<T>>;

}  // namespace scada
