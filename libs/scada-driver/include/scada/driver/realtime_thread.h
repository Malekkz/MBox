#ifndef SCADA_DRIVER_REALTIME_THREAD_H
#define SCADA_DRIVER_REALTIME_THREAD_H

// The real-time scheduling of the scan thread (driver interface contract
// 2.5, 13.1; CS `realtime.io_priority`; #287, D-252), the process's memory
// lock and the stack prefault that goes with it (#107, D-312).

#include <cstddef>

namespace scada::driver {

// Whether the calling thread now runs under SCHED_FIFO, and if not, why.
struct RealtimeOutcome {
    bool applied = false;
    int error = 0;  // errno of the refusal: EPERM without the capability,
                    // EINVAL for a priority out of 1 to 99
};

// Puts the calling thread under SCHED_FIFO at `priority` (1 to 99). Never
// fails hard: a refusal leaves the thread under its scheduler as it was and
// is returned, so that a runner or a test without the capability goes on
// in the fallback mode of 13.1, where slow calls are counted, never acted
// on.
[[nodiscard]] RealtimeOutcome try_realtime(int priority) noexcept;

// Locks the process's memory, present and future, each page once it is
// first touched (`mlockall` with MCL_CURRENT, MCL_FUTURE and MCL_ONFAULT;
// D-312); 0, or the errno of the refusal (ENOMEM above RLIMIT_MEMLOCK,
// EPERM without the capability). Called once by the process before any
// thread starts. A refusal is the fallback mode of 2.5 and 13.1, never a
// failed start (reference 4.3). Under a sanitizer the runtime's `mlockall`
// does nothing and answers 0.
[[nodiscard]] int lock_process_memory() noexcept;

// Touches `bytes` of the calling thread's stack below its current frame, so
// that under MCL_ONFAULT those pages are faulted in and locked before the
// first cycle, never in it (reference 4.3, "pre-faulted stacks"; D-312).
// The caller leaves a margin: `bytes` plus the caller's own frames must fit
// in the thread's stack. Called outside the cycle; makes no system call of
// its own beyond the page faults.
void prefault_stack(std::size_t bytes) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_REALTIME_THREAD_H
