// The scheduling policy of the threads that are not real-time (see
// thread_policy.h).

#include "scada/common/thread_policy.h"

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <pthread.h>
#include <sched.h>

#include <cerrno>
#include <cstddef>

namespace scada {

namespace {

// Creates the thread with `stack_bytes` of stack, under SCHED_OTHER
// priority 0 when `explicit_normal`, else with the creator's policy. The
// error of pthread_create, or -1 when the attributes could not be set.
int create(pthread_t& thread, std::size_t stack_bytes, void* (*body)(void*),
           void* arg, bool explicit_normal) noexcept {
    pthread_attr_t attributes{};
    if (::pthread_attr_init(&attributes) != 0) {
        return -1;
    }
    const sched_param normal{};
    bool prepared = ::pthread_attr_setstacksize(&attributes, stack_bytes) == 0;
    if (explicit_normal) {
        prepared =
            prepared &&
            ::pthread_attr_setinheritsched(&attributes,
                                           PTHREAD_EXPLICIT_SCHED) == 0 &&
            ::pthread_attr_setschedpolicy(&attributes, SCHED_OTHER) == 0 &&
            ::pthread_attr_setschedparam(&attributes, &normal) == 0;
    }
    const int created =
        prepared ? ::pthread_create(&thread, &attributes, body, arg) : -1;
    // Destroying attributes that were initialised cannot fail.
    (void)::pthread_attr_destroy(&attributes);
    return created;
}

}  // namespace

Result<ThreadPolicy> start_normal_thread(pthread_t& thread,
                                         std::size_t stack_bytes,
                                         void* (*body)(void*),
                                         void* arg) noexcept {
    pthread_t started{};
    const int created = create(started, stack_bytes, body, arg, true);
    if (created == 0) {
        thread = started;
        return ThreadPolicy::NORMAL;
    }
    // EPERM: the creator is under SCHED_IDLE and may not leave it (its nice
    // value is outside RLIMIT_NICE, and it lacks CAP_SYS_NICE). Its own
    // policy is the one it may give.
    if (created == EPERM &&
        create(started, stack_bytes, body, arg, false) == 0) {
        thread = started;
        return ThreadPolicy::INHERITED;
    }
    return Status{StatusCode::UNAVAILABLE, "cannot start a thread"};
}

int use_normal_scheduler() noexcept {
    const sched_param normal{};
    return ::pthread_setschedparam(::pthread_self(), SCHED_OTHER, &normal);
}

}  // namespace scada
