#ifndef SCADA_TEST_SYSCALL_TRACE_H
#define SCADA_TEST_SYSCALL_TRACE_H

// Test support: run a program and record the system calls it makes inside
// the parts it marks. This is the instrumentation behind conformance test
// 22 of the tag database contract: functions marked real-time safe make no
// system call. Linux 5.3 or newer; needs permission to trace a child
// process, which a normal user has unless kernel.yama.ptrace_scope is 2 or 3.
// If the kernel refuses it, the reason is written to standard error and
// `traced` is false.
//
// The traced program calls `mark_trace_begin()` before and
// `mark_trace_end()` after the code under test. Each marker is itself a
// system call (a seek on a descriptor that cannot exist), which is how the
// tracer sees it.
//
// `trace_named_threads` is a second way to use it, for a program that cannot
// carry markers (`scada-io`; conformance test 29 of the driver interface
// contract): it follows every thread and records those of one name. The
// marked trace does not follow threads.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::test {

// What a traced run did.
struct TraceResult {
    // False if the program could not be started or traced; nothing else
    // is filled then.
    bool traced = false;
    // The exit code, or nothing if a signal ended the program, which
    // includes the time limit.
    std::optional<int> exit_code;
    // Its standard output, at most 64 KiB.
    std::string out;
    // How many marked parts it ran through, begin to end.
    int marked_parts = 0;
    // The number of every system call entered inside a marked part, in
    // order. Numbers are those of the architecture (<sys/syscall.h>).
    std::vector<long> syscalls;
    // The first argument of each of them, in the same order, its low 32
    // bits as an int: the descriptor a `read` or `write` used (conformance
    // test 29; D-265). Meaningless for a call whose first argument is not
    // a descriptor.
    std::vector<int> first_descriptors;
};

// Runs `command`, the program followed by its arguments, with its standard
// output captured, and traces the thread that starts it. The program is
// ended by a signal if it runs longer than `limit`. Threads the program
// starts are not traced. The program should print little: output beyond
// 64 KiB blocks it until the limit.
[[nodiscard]] TraceResult trace_marked_syscalls(
    std::span<const std::string> command, std::chrono::seconds limit);

// One system call of a thread followed by name.
struct ThreadCall {
    long number = 0;  // the architecture's (<sys/syscall.h>)
    // Its first argument, the low 32 bits as an int, as in
    // `TraceResult::first_descriptors`.
    int first = 0;
    // Its second argument, whole: a policy, an ioctl's request (d2d-2's
    // traced rebuild, C++'s conditions 2 and 4).
    std::uint64_t second = 0;
};

// What a run traced by thread name did.
struct NamedThreadsResult {
    // False if the program could not be started or traced to its end;
    // nothing else is to be relied on then.
    bool traced = false;
    // The exit code, or nothing if a signal ended the program, which
    // includes the time limit.
    std::optional<int> exit_code;
    // Its standard output, at most 64 KiB, read after its end.
    std::string out;
    // One entry for each thread that took the name, in the order they took
    // it, with every system call it entered from then on.
    std::vector<std::vector<ThreadCall>> threads;
};

// Runs `command` as `trace_marked_syscalls` does, but follows every thread
// it starts, and records each one that gives itself the name `name`
// (prctl PR_SET_NAME, as pthread_setname_np does on the calling thread), from
// that moment on. A name inherited from the thread that started it, or given
// by another thread, does not count. Processes it forks are not followed.
// `on_start`, if set, is called with the program's process id before the
// program runs, so that the caller can pass signals on. The calling thread
// must have no other child process: the tracer waits for all of them.
[[nodiscard]] NamedThreadsResult trace_named_threads(
    std::span<const std::string> command, std::string_view name,
    std::chrono::seconds limit, const std::function<void(int)>& on_start = {});

// A stop of a thread followed by `trace_every_call`. The thread does not go
// on until the visitor returns; the others run.
struct CallStop {
    enum class Kind : std::uint8_t {
        ENTRY,   // before the call: nothing of it has happened
        RETURN,  // after it, with `result`
        ENDING,  // the first thread ends: the process's files are still open
    };
    Kind kind = Kind::ENTRY;
    int process = 0;  // the program's process id
    // The call, at its entry and at its return alike (<sys/syscall.h>).
    long number = 0;
    static constexpr std::size_t ARGUMENTS = 6;
    std::array<std::uint64_t, ARGUMENTS> arguments{};
    std::int64_t result = 0;  // negative: the error, as the kernel gives it
};

// What a run followed call by call did.
struct FollowedResult {
    // False if the program could not be started or traced to its end.
    bool traced = false;
    // The exit code, or nothing if a signal ended the program, which
    // includes the time limit.
    std::optional<int> exit_code;
    // The signal that ended it, 0 for none.
    int signal = 0;
};

// Runs `command` and follows every thread it starts, as
// `trace_named_threads` does, but calls `visit` at every system call's entry
// and return, and once when the first thread ends. Its standard output is
// the caller's own. For a test that must look at the outside world at a
// chosen call of a process: what it holds at the entry of a `close`, for
// one, before the kernel lets it go. A program ended by SIGKILL may end
// without the ENDING stop. Like every trace here, it is killed if the tracer
// ends first (PTRACE_O_EXITKILL).
[[nodiscard]] FollowedResult trace_every_call(
    std::span<const std::string> command, std::chrono::seconds limit,
    const std::function<void(int)>& on_start,
    const std::function<void(const CallStop&)>& visit);

// The markers, for the traced program. Each makes one system call and
// nothing else.
void mark_trace_begin() noexcept;
void mark_trace_end() noexcept;

}  // namespace scada::test

#endif  // SCADA_TEST_SYSCALL_TRACE_H
