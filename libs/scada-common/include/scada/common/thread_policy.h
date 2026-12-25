#ifndef SCADA_COMMON_THREAD_POLICY_H
#define SCADA_COMMON_THREAD_POLICY_H

// The scheduling policy of the threads that are not real-time (#544,
// D-349). A thread created with default attributes takes its creator's
// policy and priority: in a process started under a real-time policy, its
// ordinary threads would compete with the I/O scan. These calls give them
// the normal scheduler (SCHED_OTHER, priority 0) whatever their creator's.
// The nice value is not a policy: a thread keeps its creator's either way.

#include "scada/common/log.h"
#include "scada/common/result.h"

#include <pthread.h>

#include <cstddef>
#include <optional>
#include <string_view>

namespace scada {

// How a thread started by `start_normal_thread` is scheduled.
enum class ThreadPolicy : unsigned char {
    NORMAL,     // SCHED_OTHER, priority 0, set at its creation
    INHERITED,  // its creator's: the normal scheduler was refused (EPERM)
};

// Starts `body(arg)` on a new thread with a stack of `stack_bytes`, under
// SCHED_OTHER with priority 0 whatever the calling thread's policy
// (PTHREAD_EXPLICIT_SCHED). Leaving SCHED_IDLE without privilege needs the
// nice value within RLIMIT_NICE; when the kernel refuses (EPERM), the
// thread is started once more with the caller's policy, and INHERITED says
// so: a process started under SCHED_IDLE runs its threads under it rather
// than not at all. `thread` is set only on success. UNAVAILABLE when no
// thread could be started (no attributes, a stack size the C library
// refuses, or no thread).
[[nodiscard]] Result<ThreadPolicy> start_normal_thread(pthread_t& thread,
                                                       std::size_t stack_bytes,
                                                       void* (*body)(void*),
                                                       void* arg) noexcept;

// Puts the calling thread under SCHED_OTHER with priority 0. For a thread
// whose creation takes no attributes (std::jthread): its first statement,
// so that it runs under its creator's policy for that call only. 0, or the
// errno of the refusal (EPERM when leaving SCHED_IDLE outside RLIMIT_NICE),
// in which case the thread keeps the policy it has.
int use_normal_scheduler() noexcept;

// The calling thread's policy when it is not SCHED_OTHER; empty when it is,
// or when it cannot be read. For a service's main thread, whose first
// statement is `use_normal_scheduler()` (#545, D-360): leaving any policy
// for SCHED_OTHER is allowed without privilege except leaving SCHED_IDLE
// outside RLIMIT_NICE, and nothing else in the process sets the main
// thread's policy, so a value here means that call was refused (EPERM) and
// the main thread kept the policy the process was started with. Read once,
// when the service has a logger to record it. The policy is the kernel's
// (sched_getscheduler), not glibc's cached copy, which a change outside
// the pthread API leaves stale; SCHED_RESET_ON_FORK, which the kernel ORs
// into it for a process an rtkit-style launcher started, is masked out, so
// a normal thread with the flag is not taken for a kept policy (the review
// of PR 569).
[[nodiscard]] std::optional<int> kept_scheduler_policy() noexcept;

// Whether the calling thread's policy carries SCHED_RESET_ON_FORK, so that
// the record of a kept policy can say so. False when it cannot be read.
[[nodiscard]] bool resets_on_fork() noexcept;

// One WARNING on `logger`, "the main thread runs under the process's own
// scheduling policy", with MESSAGE_ID `message_id`, THREAD `main` and
// REASON naming the policy kept, when `kept_scheduler_policy()` has one;
// nothing otherwise. For a service's run function, once its logger exists
// (#545, D-360). Main thread only.
void record_kept_scheduler_policy(Logger& logger,
                                  std::string_view message_id) noexcept;

// The name of a scheduling policy for a record (SCHED_IDLE, SCHED_BATCH,
// SCHED_FIFO, SCHED_RR, SCHED_OTHER); "unknown" for another number.
[[nodiscard]] std::string_view scheduler_name(int policy) noexcept;

}  // namespace scada

#endif  // SCADA_COMMON_THREAD_POLICY_H
