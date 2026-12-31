#include "scada/driver/realtime_thread.h"

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>

#include <cerrno>

namespace scada::driver {

namespace {

constexpr int LOWEST_PRIORITY = 1;
constexpr int HIGHEST_PRIORITY = 99;

}  // namespace

RealtimeOutcome try_realtime(int priority) noexcept {
    if (priority < LOWEST_PRIORITY || priority > HIGHEST_PRIORITY) {
        return RealtimeOutcome{.applied = false, .error = EINVAL};
    }
    sched_param param{};
    param.sched_priority = priority;
    const int error = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    return RealtimeOutcome{.applied = error == 0, .error = error};
}

int leave_realtime() noexcept {
    sched_param param{};
    param.sched_priority = 0;
    return pthread_setschedparam(pthread_self(), SCHED_OTHER, &param);
}

int lock_process_memory() noexcept {
    if (::mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT) == 0) {
        return 0;
    }
    return errno;
}

}  // namespace scada::driver
