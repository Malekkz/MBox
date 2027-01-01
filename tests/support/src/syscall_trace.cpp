#include "scada/test/syscall_trace.h"

#include "scada/test/child_process.h"

#include <fcntl.h>
#include <linux/prctl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test {

namespace {

// Descriptors that no process has: a seek on them fails and changes
// nothing.
constexpr int BEGIN_MARKER_FD = -4242;
constexpr int END_MARKER_FD = -4243;

constexpr std::size_t OUTPUT_LIMIT = std::size_t{64} * 1024;
constexpr std::size_t READ_CHUNK = 4096;
constexpr int EXIT_NOT_STARTED = 127;
// Said on standard error by the child, which knows that it was this call
// that failed.
constexpr std::string_view TRACE_REFUSED =
    "syscall_trace: the kernel refuses to let this process be traced "
    "(PTRACE_TRACEME). If kernel.yama.ptrace_scope is 2, tracing needs "
    "CAP_SYS_PTRACE; if it is 3, nothing can be traced until a reboot.\n";
// The stop a traced process makes at a system call, once
// PTRACE_O_TRACESYSGOOD is set.
constexpr int SYSCALL_STOP = SIGTRAP | 0x80;

// An argument of a system call, such as a descriptor, as the `int` the
// program passed: the kernel reports the full register.
int int_argument(std::uint64_t argument) noexcept {
    // Deliberate truncation to the low 32 bits, then the same bits as int.
    return static_cast<int>(static_cast<std::uint32_t>(argument));
}

// Everything `descriptor` holds until its other end is closed, up to
// OUTPUT_LIMIT bytes.
std::string read_all(int descriptor) {
    std::string text;
    std::array<char, READ_CHUNK> chunk{};
    while (text.size() < OUTPUT_LIMIT) {
        const ssize_t count = ::read(descriptor, chunk.data(), chunk.size());
        if (count <= 0) {
            break;
        }
        // In range: positive and at most the size of the chunk.
        text.append(chunk.data(), static_cast<std::size_t>(count));
    }
    return text;
}

// In the child, between fork and exec: only calls that are safe there.
// Never returns.
[[noreturn]] void become_traced_program(const std::vector<char*>& arguments,
                                        int output, unsigned limit_seconds) {
    // The limit survives exec: a program that hangs is ended by SIGALRM.
    ::alarm(limit_seconds);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
    if (::ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != 0) {
        // Nothing can be done about a failed write.
        const ssize_t ignored =
            ::write(STDERR_FILENO, TRACE_REFUSED.data(), TRACE_REFUSED.size());
        static_cast<void>(ignored);
    } else if (::dup2(output, STDOUT_FILENO) >= 0) {
        // Stops with SIGTRAP at the exec, where the tracer takes over.
        ::execvp(arguments.front(), arguments.data());
    }
    ::_exit(EXIT_NOT_STARTED);
}

// Looks at the system call stop the traced process `pid` is in. At the
// entry of a system call it records a marker or, inside a marked part
// (`inside`), the call itself.
void record_syscall_stop(pid_t pid, bool& inside, TraceResult& result) {
    __ptrace_syscall_info info{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
    if (::ptrace(PTRACE_GET_SYSCALL_INFO, pid, sizeof(info), &info) <= 0 ||
        info.op != PTRACE_SYSCALL_INFO_ENTRY) {
        return;  // the stop at the end of a system call
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel reports a system call entry in this member
    const auto& entry = info.entry;
    const bool is_seek = entry.nr == SYS_lseek;
    const int descriptor = int_argument(entry.args[0]);
    if (is_seek && descriptor == BEGIN_MARKER_FD) {
        inside = true;
    } else if (is_seek && descriptor == END_MARKER_FD) {
        result.marked_parts += inside ? 1 : 0;
        inside = false;
    } else if (inside) {
        // In range: a system call number is small.
        result.syscalls.push_back(static_cast<long>(entry.nr));
        result.first_descriptors.push_back(descriptor);
    }
}

// Takes over the traced process `pid`, which has stopped at its exec, with
// `options` beside those every trace has. False, with the process ended, if
// that fails.
bool begin_trace(pid_t pid, int options) {
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status)) {
        return false;  // it ended before the exec
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
    if (::ptrace(PTRACE_SETOPTIONS, pid, nullptr,
                 PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL | options) != 0) {
        static_cast<void>(::kill(pid, SIGKILL));
        static_cast<void>(::waitpid(pid, &status, 0));
        return false;
    }
    return true;
}

// Follows the traced process `pid` from its stop at exec to its end and
// fills `result`.
void follow(pid_t pid, TraceResult& result) {
    result.traced = begin_trace(pid, 0);
    bool inside = false;
    int signal_to_deliver = 0;
    while (result.traced) {
        int status = 0;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
        if (::ptrace(PTRACE_SYSCALL, pid, nullptr, signal_to_deliver) != 0 ||
            ::waitpid(pid, &status, 0) != pid) {
            result.traced = false;
            return;
        }
        signal_to_deliver = 0;
        if (WIFEXITED(status)) {
            result.exit_code = WEXITSTATUS(status);
            return;
        }
        if (!WIFSTOPPED(status)) {
            return;  // ended by a signal
        }
        if (WSTOPSIG(status) == SYSCALL_STOP) {
            record_syscall_stop(pid, inside, result);
        } else if (WSTOPSIG(status) != SIGTRAP) {
            // A signal for the program: it gets it when it continues. The
            // stop at exec is reported as SIGTRAP and is not passed on.
            signal_to_deliver = WSTOPSIG(status);
        }
    }
}

// A thread of a program followed by `follow_threads`.
struct Followed {
    // Between the entry and the end of its own PR_SET_NAME.
    bool naming = false;
    // Where its calls go, an index of `NamedThreadsResult::threads`, while it
    // has the name; nothing otherwise.
    std::optional<std::size_t> record;
};

bool is_named(pid_t tid, std::string_view name) {
    std::ifstream comm("/proc/" + std::to_string(tid) + "/comm");
    std::string line;
    return std::getline(comm, line) && line == name;
}

// Looks at the system call stop thread `tid` is in: records an entry if the
// thread has the name, and at the end of a PR_SET_NAME looks at its name.
void record_thread_stop(pid_t tid, std::string_view name, Followed& thread,
                        NamedThreadsResult& result) {
    __ptrace_syscall_info info{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
    if (::ptrace(PTRACE_GET_SYSCALL_INFO, tid, sizeof(info), &info) <= 0) {
        return;  // killed while it was stopped: its end follows
    }
    if (info.op == PTRACE_SYSCALL_INFO_EXIT && thread.naming) {
        thread.naming = false;
        if (!is_named(tid, name)) {
            thread.record.reset();
        } else if (!thread.record.has_value()) {
            thread.record = result.threads.size();
            result.threads.emplace_back();
        }
        return;
    }
    if (info.op != PTRACE_SYSCALL_INFO_ENTRY) {
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel reports a system call entry in this member
    const auto& entry = info.entry;
    const int first = int_argument(entry.args[0]);
    if (thread.record.has_value()) {
        // In range: a system call number is small.
        result.threads.at(*thread.record)
            .push_back(ThreadCall{.number = static_cast<long>(entry.nr),
                                  .first = first,
                                  .second = entry.args[1]});
    }
    thread.naming = entry.nr == SYS_prctl && first == PR_SET_NAME;
}

// The signal a stopped thread is to get when it continues, 0 for none.
// `is_new`: this is the first stop seen of it.
int signal_of_stop(int status, bool is_new) {
    constexpr int EVENT_SHIFT = 16;
    const int signal_number = WSTOPSIG(status);
    if ((status >> EVENT_SHIFT) != 0 || signal_number == SYSCALL_STOP ||
        signal_number == SIGTRAP) {
        return 0;  // the tracer's own stops
    }
    // The kernel starts a followed thread with a stop of its own.
    return is_new && signal_number == SIGSTOP ? 0 : signal_number;
}

// Lets thread `tid` run to its next stop. False if that fails for another
// reason than the end of the thread, which its next wait status tells: a
// thread that ends the process ends the stopped ones too.
// A group-stop is not held (no PTRACE_LISTEN): a SIGSTOP does not stop the
// program.
bool resume(pid_t tid, int signal_to_deliver) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
    return ::ptrace(PTRACE_SYSCALL, tid, nullptr, signal_to_deliver) == 0 ||
           errno == ESRCH;
}

// What a follower does with the stops of the threads it follows.
struct Follower {
    // At a system call stop of `tid`, or, with `ending`, at the event stop of
    // its end.
    std::function<void(pid_t tid, bool ending)> stopped;
    // `status`: its wait status.
    std::function<void(pid_t tid, int status)> ended;
};

// Follows every thread of the traced process `pid`, stopped at its exec, to
// the end of the process: false if that failed, and its exit code, if it
// had one, in `exit_code`.
bool follow_all(pid_t pid, const Follower& follower,
                std::optional<int>& exit_code) {
    constexpr int EVENT_SHIFT = 16;
    std::set<pid_t> seen{pid};
    bool traced = resume(pid, 0);
    for (;;) {
        if (!traced) {
            // Its end is still waited for, below.
            static_cast<void>(::kill(pid, SIGKILL));
        }
        int status = 0;
        const pid_t tid = ::waitpid(-1, &status, __WALL);
        if (tid < 0 && errno == EINTR) {
            continue;  // a signal of the caller's
        }
        if (tid < 0) {
            return false;
        }
        if (!WIFSTOPPED(status)) {
            seen.erase(tid);
            follower.ended(tid, status);
            if (tid != pid) {
                continue;
            }
            // The kernel reports the first thread's end after all others'.
            if (WIFEXITED(status)) {
                exit_code = WEXITSTATUS(status);
            }
            return traced;
        }
        const bool is_new = seen.insert(tid).second;
        const bool ending = status >> EVENT_SHIFT == PTRACE_EVENT_EXIT;
        if (WSTOPSIG(status) == SYSCALL_STOP || ending) {
            follower.stopped(tid, ending);
        }
        traced = resume(tid, signal_of_stop(status, is_new)) && traced;
    }
}

// Follows every thread of the traced process `pid`, stopped at its exec, to
// the end of the process, and fills `result`.
void follow_threads(pid_t pid, std::string_view name,
                    NamedThreadsResult& result) {
    std::map<pid_t, Followed> threads;
    result.traced = follow_all(
        pid,
        Follower{
            .stopped =
                [&](pid_t tid, bool /*ending*/) {
                    record_thread_stop(tid, name, threads[tid], result);
                },
            .ended = [&](pid_t tid, int /*status*/) { threads.erase(tid); }},
        result.exit_code);
}

// The stop thread `tid` is in, told to `visit`; `calls` keeps each thread's
// call from its entry to its return.
void visit_stop(pid_t pid, pid_t tid, bool ending,
                std::map<pid_t, CallStop>& calls,
                const std::function<void(const CallStop&)>& visit) {
    if (ending) {
        if (tid == pid) {
            visit(CallStop{.kind = CallStop::Kind::ENDING, .process = pid});
        }
        return;
    }
    __ptrace_syscall_info info{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
    if (::ptrace(PTRACE_GET_SYSCALL_INFO, tid, sizeof(info), &info) <= 0) {
        return;  // killed while it was stopped: its end follows
    }
    CallStop& call = calls[tid];
    if (info.op == PTRACE_SYSCALL_INFO_ENTRY) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel reports a system call entry in this member
        const auto& entry = info.entry;
        call = CallStop{.kind = CallStop::Kind::ENTRY,
                        .process = pid,
                        // In range: a system call number is small.
                        .number = static_cast<long>(entry.nr)};
        std::copy(std::begin(entry.args), std::end(entry.args),
                  call.arguments.begin());
        visit(call);
    } else if (info.op == PTRACE_SYSCALL_INFO_EXIT && call.process != 0) {
        call.kind = CallStop::Kind::RETURN;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel reports a system call's return in this member
        call.result = info.exit.rval;
        visit(call);
    }
}

// A program started for tracing, and the end of its standard output.
struct Started {
    pid_t pid = -1;
    UniqueFd output;
};

// Starts `command`, which then stops at its exec; nothing if it cannot. With
// `own_output` its standard output is the caller's, not `Started::output`.
std::optional<Started> start_traced(std::span<const std::string> command,
                                    std::chrono::seconds limit,
                                    bool own_output = false) {
    if (command.empty() || limit.count() <= 0) {
        return std::nullopt;
    }
    // The argument vector is built before the fork: no allocation after it.
    std::vector<std::string> owned(command.begin(), command.end());
    std::vector<char*> arguments;
    arguments.reserve(owned.size() + 1);
    for (std::string& argument : owned) {
        arguments.push_back(argument.data());
    }
    arguments.push_back(nullptr);

    std::array<int, 2> ends{-1, -1};
    if (::pipe2(ends.data(), O_CLOEXEC) != 0) {
        return std::nullopt;
    }
    UniqueFd read_end(ends[0]);
    const UniqueFd write_end(ends[1]);

    const pid_t pid = ::fork();
    if (pid < 0) {
        return std::nullopt;
    }
    if (pid == 0) {
        // In range: checked to be positive; seconds of a test limit.
        become_traced_program(arguments,
                              own_output ? STDOUT_FILENO : write_end.get(),
                              static_cast<unsigned>(limit.count()));
    }
    return Started{.pid = pid, .output = std::move(read_end)};
}

}  // namespace

TraceResult trace_marked_syscalls(std::span<const std::string> command,
                                  std::chrono::seconds limit) {
    TraceResult result;
    const std::optional<Started> started = start_traced(command, limit);
    if (started.has_value()) {
        follow(started->pid, result);
        result.out = read_all(started->output.get());
    }
    return result;
}

NamedThreadsResult trace_named_threads(
    std::span<const std::string> command, std::string_view name,
    std::chrono::seconds limit, const std::function<void(int)>& on_start) {
    NamedThreadsResult result;
    const std::optional<Started> started = start_traced(command, limit);
    if (!started.has_value() ||
        !begin_trace(started->pid, PTRACE_O_TRACECLONE)) {
        return result;
    }
    if (on_start) {
        on_start(started->pid);
    }
    follow_threads(started->pid, name, result);
    result.out = read_all(started->output.get());
    return result;
}

FollowedResult trace_every_call(
    std::span<const std::string> command, std::chrono::seconds limit,
    const std::function<void(int)>& on_start,
    const std::function<void(const CallStop&)>& visit) {
    FollowedResult result;
    const std::optional<Started> started = start_traced(command, limit, true);
    if (!started.has_value() ||
        !begin_trace(started->pid, PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXIT)) {
        return result;
    }
    if (on_start) {
        on_start(started->pid);
    }
    std::map<pid_t, CallStop> calls;
    result.traced = follow_all(
        started->pid,
        Follower{.stopped =
                     [&](pid_t tid, bool ending) {
                         visit_stop(started->pid, tid, ending, calls, visit);
                     },
                 .ended =
                     [&](pid_t tid, int status) {
                         calls.erase(tid);
                         if (tid == started->pid && !WIFEXITED(status)) {
                             result.signal = WTERMSIG(status);
                         }
                     }},
        result.exit_code);
    return result;
}

void mark_trace_begin() noexcept {
    static_cast<void>(::lseek(BEGIN_MARKER_FD, 0, SEEK_CUR));
}

void mark_trace_end() noexcept {
    static_cast<void>(::lseek(END_MARKER_FD, 0, SEEK_CUR));
}

}  // namespace scada::test
