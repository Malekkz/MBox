#ifndef SCADA_DRIVER_TESTS_HEAP_PROBE_H
#define SCADA_DRIVER_TESTS_HEAP_PROBE_H

// The heap probe of the counted drivers, scada-drv-test-counted and
// scada-drv-modbus-counted (#400, D-261; #485, D-282): what the C library's
// malloc heap holds, asked for from outside with SIGUSR2. Test code: no
// product code reads the allocator's figures.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <string_view>

#include <pthread.h>

namespace scada::driver::test {

// The line's start, which the memory gates look for in the driver's stderr.
inline constexpr std::string_view HEAP_PROBE_PREFIX =
    "heap probe: heap in use ";

// Answers each SIGUSR2 with one line on stderr:
// "heap probe: heap in use <u> B, held <h> B, arena <a> B, free top <t> B,
// free <f> B, VmSize <v> kB, arenas <n>". From mallinfo2: u the bytes in
// blocks in use, a the bytes the heap holds from the system (one arena:
// the brk heap), t the free top that the C library keeps untrimmed up to
// MALLOC_TRIM_THRESHOLD_, h = a - t and f the free bytes. v is the
// process's VmSize, read at the same moment, so that the gates' retained
// memory v - a + u (D-282, #485) is of one instant. n is the number of
// malloc arenas, counted from malloc_info; 0 when it could not be counted.
// Without mallinfo2 (glibc before 2.33, or another C library) the line is
// "heap probe: heap in use unavailable", which fails the gates.
//
// The figures are read on the probe's own thread, which takes SIGUSR2 with
// sigwait: never in a signal handler. The probe is built before any other
// thread starts, which then inherit SIGUSR2 blocked, so only this thread
// takes it. The probe's thread blocks every signal, so a signal meant for
// the driver (SIGTERM, which the driver blocks only later, on its own
// threads) is never delivered to it. Answering allocates nothing: the
// line is built on the stack, and malloc_info writes through a stream
// opened at construction on buffers of the probe's own. Its thread has a
// small stack of its own (PROBE_STACK_BYTES, or the system's minimum if
// larger), so that it moves no memory gate's VmPeak.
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
    struct FileCloser {
        void operator()(std::FILE* file) const noexcept;
    };

    // The probe's thread: answers each SIGUSR2 until `stop_`.
    static void* run(void* self) noexcept;
    // Writes one answer to stderr.
    void answer() noexcept;
    // The malloc arenas malloc_info lists; 0 when they could not be
    // counted.
    std::size_t arenas() noexcept;

    // malloc_info's report, of a few KiB with one arena: the stream's
    // buffer and the bytes read back.
    static constexpr std::size_t INFO_BYTES = std::size_t{64} * 1024;
    std::unique_ptr<std::array<char, INFO_BYTES>> stream_buffer_;
    std::unique_ptr<std::array<char, INFO_BYTES>> info_;
    std::unique_ptr<std::FILE, FileCloser> info_file_;
    // The thread's stack: answering took 13,544 B of it, measured through
    // tens of thousands of answers on x86-64 (#485), its 8 KiB read of
    // /proc/self/status included.
    static constexpr std::size_t PROBE_STACK_BYTES = std::size_t{64} * 1024;
    std::atomic<bool> stop_{false};
    bool started_ = false;
    pthread_t thread_{};
};

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_HEAP_PROBE_H
