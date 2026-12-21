#ifndef SCADA_DRIVER_TESTS_COUNTING_ALLOCATOR_H
#define SCADA_DRIVER_TESTS_COUNTING_ALLOCATOR_H

// The counting operator new of the counted driver builds (D-240):
// scada-drv-test-counted and scada-drv-modbus-counted.

#include <cstddef>
#include <string>
#include <string_view>

namespace scada::driver::test {

// Counting starts and stops; from any thread.
void start_counting() noexcept;
void stop_counting() noexcept;

// Allocations of LARGE_BLOCK_BYTES or more counted, and the largest.
[[nodiscard]] std::size_t large_allocations() noexcept;
[[nodiscard]] std::size_t largest_allocation() noexcept;

// DIAGNOSTIC (PR 484, #485; revert before merge): the allocations of any
// size through operator new since the last call, and their largest.
struct RecentAllocations {
    std::size_t largest = 0;
    std::size_t bytes = 0;
    std::size_t count = 0;
};
[[nodiscard]] RecentAllocations take_recent() noexcept;

// "<program>: large allocations <n>, largest <bytes>\n", the line a
// counted build prints to stderr at its end and the perf test reads.
[[nodiscard]] std::string counted_line(std::string_view program);

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_COUNTING_ALLOCATOR_H
