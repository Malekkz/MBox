// The scheduling policy of the threads that are not real-time (see
// thread_policy.h).

#include "scada/common/thread_policy.h"

#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include <pthread.h>
#include <sched.h>

#include <cerrno>
#include <cstddef>
#include <optional>
#include <string_view>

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

std::optional<int> kept_scheduler_policy() noexcept {
    // pid 0: the calling thread.
    const int read = ::sched_getscheduler(0);
    if (read < 0) {
        return std::nullopt;
    }
    const int policy = read & ~SCHED_RESET_ON_FORK;
    if (policy == SCHED_OTHER) {
        return std::nullopt;
    }
    return policy;
}

bool resets_on_fork() noexcept {
    const int read = ::sched_getscheduler(0);
    return read >= 0 && (read & SCHED_RESET_ON_FORK) != 0;
}

namespace {

// The REASONs of the kept-policy record, whole, so that writing one
// allocates nothing, and each within a field's bytes (a longer one would be
// cut).
constexpr std::string_view REFUSED_IDLE =
    "the normal scheduler was refused: the process runs under SCHED_IDLE and "
    "may not leave it";
constexpr std::string_view REFUSED_BATCH =
    "the normal scheduler was refused: the process runs under SCHED_BATCH and "
    "may not leave it";
constexpr std::string_view REFUSED_FIFO =
    "the normal scheduler was refused: the process runs under SCHED_FIFO and "
    "may not leave it";
constexpr std::string_view REFUSED_RR =
    "the normal scheduler was refused: the process runs under SCHED_RR and may "
    "not leave it";
constexpr std::string_view REFUSED_IDLE_RESET =
    "the normal scheduler was refused: SCHED_IDLE (reset on fork) may not be "
    "left";
constexpr std::string_view REFUSED_BATCH_RESET =
    "the normal scheduler was refused: SCHED_BATCH (reset on fork) may not be "
    "left";
constexpr std::string_view REFUSED_FIFO_RESET =
    "the normal scheduler was refused: SCHED_FIFO (reset on fork) may not be "
    "left";
constexpr std::string_view REFUSED_RR_RESET =
    "the normal scheduler was refused: SCHED_RR (reset on fork) may not be "
    "left";
constexpr std::string_view REFUSED_OTHER =
    "the normal scheduler was refused: the process runs under a policy it may "
    "not leave";
static_assert(REFUSED_IDLE.size() <= LOG_MAX_VALUE_BYTES &&
              REFUSED_BATCH.size() <= LOG_MAX_VALUE_BYTES &&
              REFUSED_FIFO.size() <= LOG_MAX_VALUE_BYTES &&
              REFUSED_RR.size() <= LOG_MAX_VALUE_BYTES &&
              REFUSED_IDLE_RESET.size() <= LOG_MAX_VALUE_BYTES &&
              REFUSED_BATCH_RESET.size() <= LOG_MAX_VALUE_BYTES &&
              REFUSED_FIFO_RESET.size() <= LOG_MAX_VALUE_BYTES &&
              REFUSED_RR_RESET.size() <= LOG_MAX_VALUE_BYTES &&
              REFUSED_OTHER.size() <= LOG_MAX_VALUE_BYTES);

// The REASON for `policy`; `reset_on_fork` when it carries
// SCHED_RESET_ON_FORK.
std::string_view kept_reason(int policy, bool reset_on_fork) noexcept {
    switch (policy) {
        case SCHED_IDLE:
            return reset_on_fork ? REFUSED_IDLE_RESET : REFUSED_IDLE;
        case SCHED_BATCH:
            return reset_on_fork ? REFUSED_BATCH_RESET : REFUSED_BATCH;
        case SCHED_FIFO:
            return reset_on_fork ? REFUSED_FIFO_RESET : REFUSED_FIFO;
        case SCHED_RR:
            return reset_on_fork ? REFUSED_RR_RESET : REFUSED_RR;
        default:
            return REFUSED_OTHER;
    }
}

}  // namespace

void record_kept_scheduler_policy(Logger& logger,
                                  std::string_view message_id) noexcept {
    const std::optional<int> kept = kept_scheduler_policy();
    if (!kept) {
        return;
    }
    logger.log(LogLevel::WARNING,
               "the main thread runs under the process's own scheduling "
               "policy",
               {{"MESSAGE_ID", message_id},
                {"THREAD", "main"},
                {"REASON", kept_reason(*kept, resets_on_fork())}});
}

std::string_view scheduler_name(int policy) noexcept {
    switch (policy) {
        case SCHED_OTHER:
            return "SCHED_OTHER";
        case SCHED_BATCH:
            return "SCHED_BATCH";
        case SCHED_IDLE:
            return "SCHED_IDLE";
        case SCHED_FIFO:
            return "SCHED_FIFO";
        case SCHED_RR:
            return "SCHED_RR";
        default:
            return "unknown";
    }
}

}  // namespace scada
