#ifndef SCADA_TEST_SCHEDULING_H
#define SCADA_TEST_SCHEDULING_H

// Test support: the scheduling policy a thread is created under (#544,
// D-349). A test starts the thread from a creator under another policy,
// SCHED_BATCH for a real-time one (it needs no privilege), and reads the
// policy the thread runs under.

#include <sys/types.h>

#include <functional>
#include <string>
#include <string_view>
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

// The calling thread under `policy` (priority 0) for the object's life,
// then back under SCHED_OTHER: a process started meanwhile starts under
// `policy` (#545, D-360). The calling thread itself, not one of its own,
// because ChildProcess's parent-death signal goes with the thread that
// started the child, which must outlive it.
class UnderPolicy {
public:
    explicit UnderPolicy(int policy) noexcept;
    ~UnderPolicy();
    UnderPolicy(const UnderPolicy&) = delete;
    UnderPolicy& operator=(const UnderPolicy&) = delete;
    UnderPolicy(UnderPolicy&&) = delete;
    UnderPolicy& operator=(UnderPolicy&&) = delete;
    // Whether the policy was set.
    [[nodiscard]] bool set() const noexcept { return set_; }

private:
    bool set_ = false;
};

// The threads of process `pid` that do not run under SCHED_OTHER (#545,
// D-360), each as "<tid> <name> <policy>"; a thread named `realtime_name`
// may run under SCHED_FIFO too and is left out then. One line "cannot read
// /proc/<pid>/task" when the threads cannot be listed. Empty when every
// thread is normal.
[[nodiscard]] std::vector<std::string> threads_off_the_normal_scheduler(
    pid_t pid, std::string_view realtime_name = {});

}  // namespace scada::test

#endif  // SCADA_TEST_SCHEDULING_H
