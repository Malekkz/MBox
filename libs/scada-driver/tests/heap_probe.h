#ifndef SCADA_DRIVER_TESTS_HEAP_PROBE_H
#define SCADA_DRIVER_TESTS_HEAP_PROBE_H

// The heap probe of scada-drv-test-counted (#400, D-261): what the C
// library's malloc heap holds, asked for from outside with SIGUSR2. Test
// code: no product code reads the allocator's figures.

#include <string_view>
#include <thread>

namespace scada::driver::test {

// The line's start, which the memory gate looks for in the driver's stderr.
inline constexpr std::string_view HEAP_PROBE_PREFIX =
    "scada-drv-test-counted: heap in use ";

// Answers each SIGUSR2 with one line on stderr:
// "scada-drv-test-counted: heap in use <u> B, held <h> B, arena <a> B, free
// top <t> B, free <f> B" from mallinfo2: u the bytes in blocks in use (what
// the gate holds), and for diagnosis h = a - t, the heap up to its last
// block in use without the free top that the C library keeps untrimmed up
// to MALLOC_TRIM_THRESHOLD_. Without mallinfo2 (glibc before 2.33, or
// another C library) the line is
// "scada-drv-test-counted: heap in use unavailable", which fails the gate.
// Built before any other thread starts, which then inherit SIGUSR2
// blocked, so only this probe's thread takes it. The probe's thread blocks
// every signal, so a signal meant for the driver (SIGTERM, which the driver
// blocks only later, on its own threads) is never delivered to it.
class HeapProbe {
public:
    HeapProbe();
    HeapProbe(const HeapProbe&) = delete;
    HeapProbe& operator=(const HeapProbe&) = delete;
    HeapProbe(HeapProbe&&) = delete;
    HeapProbe& operator=(HeapProbe&&) = delete;
    // Stops the probe's thread and joins it.
    ~HeapProbe();

private:
    std::jthread thread_;
};

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_HEAP_PROBE_H
