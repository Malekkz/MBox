#ifndef SCADA_TEST_SCHEDULING_H
#define SCADA_TEST_SCHEDULING_H

// Test support: the scheduling policy a thread is created under (#544,
// D-349). A test starts the thread from a creator under another policy,
// SCHED_BATCH for a real-time one (it needs no privilege), and reads the
// policy the thread runs under.

#include <sys/types.h>

#include <functional>
#include <vector>

namespace scada::test {

// Runs `work` on a new thread put under `policy`, priority 0, first; false,
// and `work` not run, when that policy could not be set.
[[nodiscard]] bool run_under(int policy, const std::function<void()>& work);

// Whether a thread of this process may take SCHED_FIFO at `priority`: tried
// on a thread of its own, which then ends.
[[nodiscard]] bool fifo_allowed(int priority);

// The kernel's ids of this process's threads now (/proc/self/task),
// sorted. Empty if the directory cannot be read.
[[nodiscard]] std::vector<pid_t> thread_ids();

// The one id in `after` that is not in `before`; -1 if there is none or
// more than one.
[[nodiscard]] pid_t new_thread_id(const std::vector<pid_t>& before,
                                  const std::vector<pid_t>& after);

}  // namespace scada::test

#endif  // SCADA_TEST_SCHEDULING_H
