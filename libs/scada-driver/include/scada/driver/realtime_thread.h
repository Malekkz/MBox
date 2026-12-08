#ifndef SCADA_DRIVER_REALTIME_THREAD_H
#define SCADA_DRIVER_REALTIME_THREAD_H

// The real-time scheduling of the scan thread (driver interface contract
// 2.5, 13.1; CS `realtime.io_priority`; #287, D-252). Locking memory is the
// process's, at start (#107), not this helper's.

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

}  // namespace scada::driver

#endif  // SCADA_DRIVER_REALTIME_THREAD_H
