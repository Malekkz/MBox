#ifndef SCADA_DRIVER_REALTIME_THREAD_H
#define SCADA_DRIVER_REALTIME_THREAD_H

// The real-time scheduling of the scan thread (driver interface contract
// 2.5, 13.1; CS `realtime.io_priority`; #287, D-252) and the process's
// memory lock (#107, D-312); the stack prefault that goes with the lock is
// `scada/common/stack_prefault.h`.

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

// Puts the calling thread back under the normal scheduler (SCHED_OTHER),
// for work that allocates and must not starve the other threads: a scan
// thread's rebuild in place (d2d-1; D-404), before its new worker asks for
// SCHED_FIFO again. Returns 0, or the error of `pthread_setschedparam`.
[[nodiscard]] int leave_realtime() noexcept;

// Locks the process's memory, present and future, each page once it is
// first touched (`mlockall` with MCL_CURRENT, MCL_FUTURE and MCL_ONFAULT;
// D-312); 0, or the errno of the refusal (ENOMEM above RLIMIT_MEMLOCK,
// EPERM without the capability). MCL_ONFAULT bounds the physical memory,
// not the RLIMIT_MEMLOCK charge: every locked mapping counts whole. Called once
// by the process before any thread starts. A refusal is the fallback mode
// of 2.5 and 13.1, never a failed start (reference 4.3). Under a sanitizer the
// runtime's `mlockall` does nothing and answers 0.
[[nodiscard]] int lock_process_memory() noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_REALTIME_THREAD_H
