#include "scada/driver/realtime_thread.h"

#include <pthread.h>
#include <sched.h>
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

}  // namespace scada::driver
