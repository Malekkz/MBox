#ifndef SCADA_COMMON_THREAD_POLICY_H
#define SCADA_COMMON_THREAD_POLICY_H

// The scheduling policy of the threads that are not real-time (#544,
// D-349). A thread created with default attributes takes its creator's
// policy and priority: in a process started under a real-time policy, its
// ordinary threads would compete with the I/O scan. These calls give them
// the normal scheduler (SCHED_OTHER, priority 0) whatever their creator's.
// The nice value is not a policy: a thread keeps its creator's either way.

#include "scada/common/result.h"

#include <pthread.h>

#include <cstddef>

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

}  // namespace scada

#endif  // SCADA_COMMON_THREAD_POLICY_H
