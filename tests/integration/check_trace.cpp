// The tracer of a check mode's system calls (see check_trace.h).

#include "check_trace.h"

#include "scada/common/fd.h"
#include "scada/test/temp_directory.h"

#include <fcntl.h>
#include <linux/openat2.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): raise and the signal numbers, with the POSIX calls of this file
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace scada::test {
namespace {

namespace fs = std::filesystem;

// The limits of a check child (configuration schemas 13.1).
constexpr rlim_t DATA_BYTES = rlim_t{512} << 20U;
constexpr rlim_t CPU_SECONDS = 10;
constexpr rlim_t OPEN_FILES = 16;
constexpr int INPUT_FD = 3;
constexpr std::size_t PATH_BYTES = 4096;
constexpr std::size_t READ_CHUNK = 65536;
// How much of a tracee's string is read at a time.
constexpr std::size_t TRACEE_CHUNK = 256;
// The stop of a system call, with PTRACE_O_TRACESYSGOOD (ptrace(2)).
constexpr int SYSCALL_STOP = SIGTRAP | 0x80;
// Where a ptrace event sits in a wait status (ptrace(2)).
constexpr int EVENT_SHIFT = 16;
// The exit status of a child whose set-up before exec failed.
constexpr int SETUP_FAILED = 120;

// The calls a check may make, as seen in its runs and no more: the start
// of a program (memory, its own signal mask, limits, the random seed), the
// read of descriptor 3 and the zone files, its two outputs, futexes of the
// C++ runtime, a signal to itself (abort) and the exit. Every other call is
// a violation. Calls an architecture lacks are left out.
const std::set<std::uint64_t>& allowed_calls() {
    static const std::set<std::uint64_t> CALLS = [] {
        std::set<std::uint64_t> calls{
            SYS_read,
            SYS_pread64,
            SYS_write,
            SYS_close,
            SYS_fstat,
            SYS_newfstatat,
            SYS_mmap,
            SYS_munmap,
            SYS_mprotect,
            SYS_brk,
            SYS_mremap,
            SYS_madvise,
            SYS_openat,
            SYS_fcntl,
            SYS_rt_sigaction,
            SYS_rt_sigprocmask,
            SYS_rt_sigreturn,
            SYS_exit,
            SYS_exit_group,
            SYS_set_tid_address,
            SYS_set_robust_list,
            SYS_prlimit64,
            SYS_getrandom,
            SYS_futex,
            SYS_faccessat,
            SYS_getpid,
            SYS_gettid,
            SYS_tgkill,
            SYS_execve,
        };
#if defined(SYS_rseq)
        calls.insert(SYS_rseq);
#endif
#if defined(SYS_statx)
        calls.insert(SYS_statx);
#endif
#if defined(SYS_openat2)
        calls.insert(SYS_openat2);
#endif
#if defined(SYS_faccessat2)
        calls.insert(SYS_faccessat2);
#endif
#if defined(SYS_arch_prctl)
        calls.insert(SYS_arch_prctl);
#endif
#if defined(SYS_access)
        calls.insert(SYS_access);
#endif
#if defined(SYS_open)
        calls.insert(SYS_open);
#endif
        return calls;
    }();
    return CALLS;
}

// Paths a check never opens: devices, GPIO and IIO files, shared memory,
// message queues, the store and the host lock's directory.
bool forbidden_path(std::string_view path) {
    for (const std::string_view prefix :
         {"/dev/", "/sys/class/gpio", "/sys/bus/iio", "/dev/shm", "/dev/mqueue",
          "/run/scada", "/var/lib/scada", "/proc/sysvipc"}) {
        if (path.starts_with(prefix)) {
            return true;
        }
    }
    return path == "/dev";
}

// The tracee's address, or a ptrace argument, as the pointer the calls
// take.
void* as_pointer(std::uint64_t value) {
    return std::bit_cast<void*>(static_cast<std::uintptr_t>(value));
}

// ptrace, the one variadic call of the tracer.
long ptrace_call(__ptrace_request request, pid_t pid, void* address,
                 void* data) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
    return ::ptrace(request, pid, address, data);
}

// A string of the tracee at `address`, up to PATH_BYTES.
std::string tracee_string(pid_t pid, std::uint64_t address) {
    std::string text;
    std::array<char, TRACEE_CHUNK> chunk{};
    while (text.size() < PATH_BYTES) {
        const iovec local{.iov_base = chunk.data(), .iov_len = chunk.size()};
        const iovec remote{.iov_base = as_pointer(address + text.size()),
                           .iov_len = chunk.size()};
        const ssize_t got = ::process_vm_readv(pid, &local, 1, &remote, 1, 0);
        if (got <= 0) {
            break;
        }
        for (ssize_t index = 0; index < got; ++index) {
            const char byte = chunk.at(static_cast<std::size_t>(index));
            if (byte == '\0') {
                return text;
            }
            text.push_back(byte);
        }
    }
    return text;
}

// The flags an open with these may not have: writing, creating, truncating.
// O_TMPFILE holds O_DIRECTORY's bit, so it is tested whole: a directory
// opened to read is no temporary file.
bool writes(std::uint64_t flags) {
    const auto mode = static_cast<int>(flags) & O_ACCMODE;
    const auto tmpfile = static_cast<std::uint64_t>(O_TMPFILE);
    return mode != O_RDONLY ||
           (flags & static_cast<std::uint64_t>(O_CREAT | O_TRUNC | O_APPEND)) !=
               0 ||
           (flags & tmpfile) == tmpfile;
}

// The six arguments of a system call, as ptrace(2) gives them.
constexpr std::size_t SYSCALL_ARG_COUNT = 6;
using SyscallArgs = std::array<std::uint64_t, SYSCALL_ARG_COUNT>;

// The path and the flags of an open, if the call is one; the flags are
// absent if they cannot be read.
struct OpenCall {
    std::uint64_t path = 0;
    std::optional<std::uint64_t> flags;
};

std::optional<OpenCall> open_call(pid_t task, std::uint64_t number,
                                  const SyscallArgs& args) {
    if (number == SYS_openat) {
        return OpenCall{.path = args[1], .flags = args[2]};
    }
#if defined(SYS_open)
    if (number == SYS_open) {
        return OpenCall{.path = args[0], .flags = args[1]};
    }
#endif
#if defined(SYS_openat2)
    if (number == SYS_openat2) {
        open_how how{};
        const iovec local{.iov_base = &how, .iov_len = sizeof(how)};
        const iovec remote{.iov_base = as_pointer(args[2]),
                           .iov_len = sizeof(how)};
        if (::process_vm_readv(task, &local, 1, &remote, 1, 0) !=
            static_cast<ssize_t>(sizeof(how))) {
            return OpenCall{.path = args[1], .flags = std::nullopt};
        }
        return OpenCall{.path = args[1], .flags = how.flags};
    }
#endif
    return std::nullopt;
}

// Why the call `number` with `args` by `task` is a violation, or nothing.
std::optional<std::string> violation(pid_t task, pid_t traced,
                                     std::uint64_t number,
                                     const SyscallArgs& args, bool after_exec) {
    const std::string call = "call " + std::to_string(number);
    if (task != traced) {
        return call + " by another task " + std::to_string(task);
    }
    if (!allowed_calls().contains(number)) {
        return call + " is not allowed";
    }
    if (number == SYS_execve && after_exec) {
        return std::string("a second execve");
    }
    if ((number == SYS_write || number == SYS_writev) && args[0] != 1 &&
        args[0] != 2) {
        return call + " writes descriptor " + std::to_string(args[0]);
    }
    if (number == SYS_tgkill && static_cast<pid_t>(args[0]) != traced) {
        return std::string("a signal to another process");
    }
    if (number == SYS_fcntl) {
        const auto command = static_cast<int>(args[1]);
        if (command != F_GETFL && command != F_GETFD && command != F_SETFD) {
            return "fcntl command " + std::to_string(command);
        }
    }
    const std::optional<OpenCall> open = open_call(task, number, args);
    if (!open.has_value()) {
        return std::nullopt;
    }
    const std::string name = tracee_string(task, open->path);
    if (!open->flags.has_value()) {
        return "an open with flags that cannot be read: " + name;
    }
    if (writes(*open->flags)) {
        return "an open to write " + name;
    }
    if (forbidden_path(name)) {
        return "an open of " + name;
    }
    return std::nullopt;
}

// Reads both outputs of the child until they close.
void drain(int out, int err, std::string& output, std::string& error) {
    std::array<pollfd, 2> fds{
        pollfd{.fd = out, .events = POLLIN, .revents = 0},
        pollfd{.fd = err, .events = POLLIN, .revents = 0}};
    std::array<char, READ_CHUNK> buffer{};
    int open_count = 2;
    while (open_count > 0) {
        if (::poll(fds.data(), fds.size(), -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        for (std::size_t index = 0; index < fds.size(); ++index) {
            pollfd& one = fds.at(index);
            if (one.fd < 0 || one.revents == 0) {
                continue;
            }
            const ssize_t got = ::read(one.fd, buffer.data(), buffer.size());
            if (got > 0) {
                (index == 0 ? output : error)
                    .append(buffer.data(), static_cast<std::size_t>(got));
            } else if (got == 0 || errno != EINTR) {
                one.fd = -1;
                --open_count;
            }
        }
    }
}

// The child: `argv` (null-terminated, made before the fork) run under the
// limits of 13.1, stopped for the tracer before its execve.
[[noreturn]] void child(char* const* argv, int input, int out, int err) {
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open has no other form
    const int null = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (null < 0 || ::dup2(null, 0) != 0 || ::dup2(out, 1) != 1 ||
        ::dup2(err, 2) != 2 ||
        (input >= 0 && ::dup2(input, INPUT_FD) != INPUT_FD)) {
        ::_exit(SETUP_FAILED);
    }
    ::close_range(input >= 0 ? INPUT_FD + 1 : INPUT_FD, ~0U, 0);
    const auto limit = [](int resource, rlim_t value) {
        const rlimit both{.rlim_cur = value, .rlim_max = value};
        return ::setrlimit(resource, &both) == 0;
    };
    if (!limit(RLIMIT_FSIZE, 0) || !limit(RLIMIT_NOFILE, OPEN_FILES) ||
        !limit(RLIMIT_DATA, DATA_BYTES) || !limit(RLIMIT_CPU, CPU_SECONDS) ||
        !limit(RLIMIT_NPROC, 1) || !limit(RLIMIT_CORE, 0)) {
        ::_exit(SETUP_FAILED);
    }
    if (ptrace_call(PTRACE_TRACEME, 0, nullptr, nullptr) != 0 ||
        ::raise(SIGSTOP) != 0) {
        ::_exit(SETUP_FAILED);
    }
    std::array<char*, 1> environment{nullptr};
    ::execve(*argv, argv, environment.data());
    ::_exit(SETUP_FAILED);
}

// The tracer's state over one run.
class Tracer {
public:
    Tracer(pid_t pid, TraceResult& result) : pid_(pid), result_(&result) {}

    // Handles the stop of `stopped` with wait status `status`; the signal
    // to deliver when it resumes.
    int on_stop(pid_t stopped, int status) {
        const int signal = WSTOPSIG(status);
        const int event = status >> EVENT_SHIFT;
        if (!started_ && stopped == pid_ && signal == SIGSTOP) {
            started_ = true;
            // NOLINTNEXTLINE(hicpp-signed-bitwise): the kernel's option bits
            const long options = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXEC |
                                 PTRACE_O_TRACECLONE | PTRACE_O_TRACEFORK |
                                 PTRACE_O_TRACEVFORK | PTRACE_O_EXITKILL;
            ptrace_call(PTRACE_SETOPTIONS, pid_, nullptr,
                        as_pointer(static_cast<std::uint64_t>(options)));
            return 0;
        }
        if (signal == SYSCALL_STOP) {
            on_call(stopped);
            return 0;
        }
        if (signal == SIGTRAP && event == PTRACE_EVENT_EXEC) {
            if (exec_seen_) {
                result_->violations.emplace_back("a second program");
            }
            exec_seen_ = true;
            return 0;
        }
        if (signal == SIGTRAP && event != 0) {
            // A clone, fork or vfork: a new task is itself a violation.
            result_->violations.emplace_back("a new task");
            return 0;
        }
        return signal == SIGTRAP || signal == SIGSTOP ? 0 : signal;
    }

    [[nodiscard]] bool exec_seen() const { return exec_seen_; }

private:
    void on_call(pid_t stopped) {
        __ptrace_syscall_info info{};
        const long size = ptrace_call(PTRACE_GET_SYSCALL_INFO, stopped,
                                      as_pointer(sizeof(info)), &info);
        if (size <= 0 || info.op != PTRACE_SYSCALL_INFO_ENTRY) {
            return;
        }
        if (exec_seen_) {
            ++result_->calls;
        }
        if (!exec_seen_ && stopped == pid_) {
            return;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel's form; `op` says the entry part is the one filled
        const auto& entry = info.entry;
        SyscallArgs args{};
        std::ranges::copy(entry.args, args.begin());
        if (const std::optional<std::string> why =
                violation(stopped, pid_, entry.nr, args, exec_seen_)) {
            result_->violations.push_back(*why);
        }
    }

    pid_t pid_;
    TraceResult* result_;
    bool started_ = false;
    bool exec_seen_ = false;
};

TraceResult trace(const std::vector<std::string>& arguments, int input) {
    TraceResult result;
    // The argument vector, made before the fork: the child only calls
    // execve with it.
    std::vector<std::string> copies(arguments);
    std::vector<char*> argv;
    argv.reserve(copies.size() + 1);
    for (std::string& argument : copies) {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    std::array<int, 2> out{-1, -1};
    std::array<int, 2> err{-1, -1};
    if (::pipe2(out.data(), O_CLOEXEC) != 0 ||
        ::pipe2(err.data(), O_CLOEXEC) != 0) {
        result.failure = "no pipes";
        return result;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        result.failure = "no fork";
        return result;
    }
    if (pid == 0) {
        child(argv.data(), input, out[1], err[1]);
    }
    ::close(out[1]);
    ::close(err[1]);
    std::thread reader(drain, out[0], err[0], std::ref(result.output),
                       std::ref(result.error));
    Tracer tracer(pid, result);
    for (;;) {
        int status = 0;
        const pid_t stopped = ::waitpid(-1, &status, __WALL);
        if (stopped < 0 && errno == EINTR) {
            continue;
        }
        if (stopped < 0) {
            result.failure = "waitpid failed";
            break;
        }
        if (WIFSTOPPED(status)) {
            const int deliver = tracer.on_stop(stopped, status);
            ptrace_call(PTRACE_SYSCALL, stopped, nullptr,
                        as_pointer(static_cast<std::uint64_t>(deliver)));
            continue;
        }
        // An exit or a death by a signal (no WCONTINUED is asked for).
        if (stopped == pid) {
            result.ran = tracer.exec_seen();
            result.exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            if (!tracer.exec_seen()) {
                result.failure = "the program never ran";
            }
            break;
        }
    }
    reader.join();
    ::close(out[0]);
    ::close(err[0]);
    return result;
}

}  // namespace

TraceResult trace_check(const fs::path& executable, std::string_view expanded) {
    std::optional<TempDirectory> temp =
        TempDirectory::create("scada-check-trace-");
    if (!temp.has_value()) {
        TraceResult result;
        result.failure = "no temporary directory";
        return result;
    }
    const fs::path file = temp.value().path() / "drv-test.json";
    std::ofstream(file, std::ios::binary) << expanded;
    fs::permissions(file, fs::perms::owner_read);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd input(::open(file.c_str(), O_RDONLY | O_CLOEXEC));
    if (!input.valid()) {
        TraceResult result;
        result.failure = "the expanded file cannot be opened";
        return result;
    }
    return trace({executable.string(), "--check"}, input.get());
}

TraceResult trace_command(const std::vector<std::string>& arguments) {
    return trace(arguments, -1);
}

}  // namespace scada::test
