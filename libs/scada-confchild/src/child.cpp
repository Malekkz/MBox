#include "scada/confchild/child.h"

#include "child_testing.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confchild/check_user.h"

#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/prctl.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace scada::confchild {
namespace {

// The child's descriptors: the standard streams, the input, and the pipe
// that reports a failed set-up (close-on-exec, so gone at exec).
constexpr int REPORT_FD = 4;
// Where the child holds ChildSpec::executable_fd until it runs it
// (close-on-exec: the program it runs does not inherit it).
constexpr int EXEC_FD = 5;
// Where the child moves the descriptors it was given before it places
// them, so that placing one never closes another.
constexpr int SCRATCH_FD = 10;
// The highest capability the ambient check asks about; the kernel answers
// EINVAL past its last one.
constexpr int MAX_CAPABILITY = 63;
constexpr std::size_t READ_BLOCK = std::size_t{16} * 1024;
constexpr int EXEC_FAILED_STATUS = 127;

// What the child writes to REPORT_FD before it exits for a failed step.
struct Report {
    unsigned char step = 0;
    int error_number = 0;
};

// Everything the child needs, made before the fork: no allocation after.
struct Prepared {
    const char* executable = nullptr;
    char* const* argv = nullptr;
    char* const* envp = nullptr;
    int null_fd = -1;
    int out_fd = -1;
    int err_fd = -1;
    int input_fd = -1;
    int report_fd = -1;
    int exec_fd = -1;
    pid_t parent = 0;
    const ChildLimits* limits = nullptr;
    // The text of `ChildSpec::oom_score_adj`, or null to leave it.
    const char* oom_score = nullptr;
    std::size_t oom_score_bytes = 0;
    const ChildTarget* target = nullptr;
    const testing::Faults* faults = nullptr;
};

// Writes `step` and errno to the report pipe and exits. Async-signal-safe.
[[noreturn]] void fail(SetupStep step, int error_number) noexcept {
    const Report report{.step = static_cast<unsigned char>(step),
                        .error_number = error_number};
    // Nothing to do if the write fails: the parent sees an exit without a
    // report and an exit status of EXEC_FAILED_STATUS.
    [[maybe_unused]] const ssize_t written =
        ::write(REPORT_FD, &report, sizeof report);
    ::_exit(EXEC_FAILED_STATUS);
}

// Moves `descriptor` above the standard streams, or keeps -1.
[[nodiscard]] int lift(int descriptor) noexcept {
    if (descriptor < 0) {
        return -1;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    return ::fcntl(descriptor, F_DUPFD_CLOEXEC, SCRATCH_FD);
}

// 13.1 step 1: 0 to 3, REPORT_FD and EXEC_FD (if given), every other
// descriptor closed.
void place_descriptors(const Prepared& prepared) noexcept {
    const int null_fd = lift(prepared.null_fd);
    const int out_fd = lift(prepared.out_fd);
    const int err_fd = lift(prepared.err_fd);
    const int input_fd = lift(prepared.input_fd);
    const int report_fd = lift(prepared.report_fd);
    const int exec_fd = lift(prepared.exec_fd);
    if (null_fd < 0 || out_fd < 0 || err_fd < 0 || report_fd < 0 ||
        (prepared.input_fd >= 0 && input_fd < 0) ||
        (prepared.exec_fd >= 0 && exec_fd < 0)) {
        ::_exit(EXEC_FAILED_STATUS);
    }
    // The report pipe first, so that every later failure is reported.
    if (::dup3(report_fd, REPORT_FD, O_CLOEXEC) != REPORT_FD) {
        ::_exit(EXEC_FAILED_STATUS);
    }
    if (::dup2(null_fd, STDIN_FILENO) != STDIN_FILENO ||
        ::dup2(out_fd, STDOUT_FILENO) != STDOUT_FILENO ||
        ::dup2(err_fd, STDERR_FILENO) != STDERR_FILENO) {
        fail(SetupStep::DESCRIPTORS, errno);
    }
    if (input_fd >= 0) {
        if (::dup2(input_fd, INPUT_FD) != INPUT_FD) {
            fail(SetupStep::DESCRIPTORS, errno);
        }
    } else {
        ::close(INPUT_FD);
    }
    int first_closed = REPORT_FD + 1;
    if (exec_fd >= 0) {
        if (::dup3(exec_fd, EXEC_FD, O_CLOEXEC) != EXEC_FD) {
            fail(SetupStep::DESCRIPTORS, errno);
        }
        first_closed = EXEC_FD + 1;
    }
    // Called through syscall() because the C library wrapper is newer than
    // some of the toolchains this builds with.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    if (::syscall(SYS_close_range, static_cast<unsigned>(first_closed), ~0U,
                  0U) != 0) {
        fail(SetupStep::DESCRIPTORS, errno);
    }
}

// The type of a resource as setrlimit takes it (an enumeration in glibc).
using Resource = decltype(RLIMIT_CORE);

// Sets `resource` to `soft` and `hard`.
[[nodiscard]] bool set_limit(Resource resource, std::uint64_t soft,
                             std::uint64_t hard) noexcept {
    const rlimit limit{.rlim_cur = static_cast<rlim_t>(soft),
                       .rlim_max = static_cast<rlim_t>(hard)};
    return ::setrlimit(resource, &limit) == 0;
}

// Sets `resource` to `value`, soft and hard.
[[nodiscard]] bool set_limit(Resource resource, std::uint64_t value) noexcept {
    return set_limit(resource, value, value);
}

// The CPU limit's hard value past its soft one. At the soft limit the kernel
// sends SIGXCPU, which ends a child with the default action and names the
// CPU limit whatever `wait4` reports (D-418); the hard limit's SIGKILL one
// second later ends only a child that caught, ignored or blocked it.
constexpr std::uint64_t CPU_HARD_EXTRA_SECONDS = 1;

// 13.1 step 2.
void set_limits(const ChildLimits& limits) noexcept {
    if (!set_limit(RLIMIT_CORE, 0) ||
        !set_limit(RLIMIT_FSIZE, limits.file_bytes) ||
        !set_limit(RLIMIT_NOFILE, limits.open_files) ||
        !set_limit(RLIMIT_CPU, limits.cpu_seconds,
                   limits.cpu_seconds + CPU_HARD_EXTRA_SECONDS) ||
        !set_limit(RLIMIT_NPROC, CHILD_PROCESSES) ||
        (limits.data_bytes != 0 &&
         !set_limit(RLIMIT_DATA, limits.data_bytes))) {
        fail(SetupStep::LIMITS, errno);
    }
}

// 13.1 step 3.
void change_user(const ChildTarget& target,
                 const testing::Faults& faults) noexcept {
    if (target.drop != Drop::TO_CHECK_USER) {
        return;
    }
    if (!faults.skip_groups && ::setgroups(0, nullptr) != 0) {
        fail(SetupStep::GROUPS, errno);
    }
    if (!faults.skip_gid && ::setgid(target.user.gid) != 0) {
        fail(SetupStep::GID, errno);
    }
    if (faults.keep_saved_uid) {
        constexpr auto UNCHANGED = static_cast<uid_t>(-1);
        if (::setresuid(target.user.uid, target.user.uid, UNCHANGED) != 0) {
            fail(SetupStep::UID, errno);
        }
    } else if (!faults.skip_uid && ::setuid(target.user.uid) != 0) {
        fail(SetupStep::UID, errno);
    }
}

// The signal mask emptied and every signal's disposition the default, so
// that a check inherits neither a blocked nor an ignored signal of the
// caller (SIGPIPE ignored, say). Async-signal-safe calls only.
void reset_signals() noexcept {
    sigset_t empty;
    if (::sigemptyset(&empty) != 0 ||
        ::pthread_sigmask(SIG_SETMASK, &empty, nullptr) != 0) {
        fail(SetupStep::SIGNALS, errno);
    }
    // SIG_DFL is the null handler (the macro is a C-style cast).
    struct sigaction initial {};
    initial.sa_handler = nullptr;
    for (int signal = 1; signal < NSIG; ++signal) {
        // SIGKILL, SIGSTOP and the signals the C library keeps for itself
        // refuse with EINVAL; every other must take the default.
        if (::sigaction(signal, &initial, nullptr) != 0 && errno != EINVAL) {
            fail(SetupStep::SIGNALS, errno);
        }
    }
}

// True if any capability of the effective or permitted set is held.
[[nodiscard]] bool holds_capability() noexcept {
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    std::array<__user_cap_data_struct, _LINUX_CAPABILITY_U32S_3> data{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    if (::syscall(SYS_capget, &header, data.data()) != 0) {
        return true;
    }
    return std::ranges::any_of(data, [](const __user_cap_data_struct& word) {
        return word.effective != 0 || word.permitted != 0;
    });
}

// True if any capability of the ambient set is held.
[[nodiscard]] bool holds_ambient() noexcept {
    for (int capability = 0; capability <= MAX_CAPABILITY; ++capability) {
        // prctl has no other form.
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
        const int set =
            ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, capability, 0, 0);
        // NOLINTEND(cppcoreguidelines-pro-type-vararg)
        if (set < 0 && errno == EINVAL) {
            break;
        }
        if (set != 0) {
            return true;
        }
    }
    return false;
}

// 13.1 step 6.
void verify(const ChildTarget& target, const testing::Faults& faults) noexcept {
    uid_t real_uid = 0;
    uid_t effective_uid = 0;
    uid_t saved_uid = 0;
    if (::getresuid(&real_uid, &effective_uid, &saved_uid) != 0) {
        fail(SetupStep::VERIFY_UIDS, errno);
    }
    const uid_t uid = target.user.uid;
    if (real_uid != uid || effective_uid != uid || saved_uid != uid ||
        uid == 0) {
        fail(SetupStep::VERIFY_UIDS, 0);
    }
    gid_t real_gid = 0;
    gid_t effective_gid = 0;
    gid_t saved_gid = 0;
    if (::getresgid(&real_gid, &effective_gid, &saved_gid) != 0) {
        fail(SetupStep::VERIFY_GIDS, errno);
    }
    const gid_t gid = target.user.gid;
    // The check user's gid is never 0 (13.1, checked before the fork too).
    if (real_gid != gid || effective_gid != gid || saved_gid != gid ||
        (target.drop == Drop::TO_CHECK_USER && gid == 0)) {
        fail(SetupStep::VERIFY_GIDS, 0);
    }
    // An unprivileged caller cannot drop its supplementary groups; the test
    // build verifies its uid and gids only (13.1, "A test build").
    if (target.drop == Drop::TO_CHECK_USER && ::getgroups(0, nullptr) != 0) {
        fail(SetupStep::VERIFY_GROUPS, 0);
    }
    if (!faults.skip_capability_sets && holds_capability()) {
        fail(SetupStep::VERIFY_CAPABILITIES, 0);
    }
    if (!faults.skip_ambient && holds_ambient()) {
        fail(SetupStep::VERIFY_AMBIENT, 0);
    }
    if (::setuid(0) == 0) {
        fail(SetupStep::VERIFY_SETUID, 0);
    }
}

// Writes the child's oom_score_adj, if one was given. Async-signal-safe.
void set_oom_score(const Prepared& prepared) noexcept {
    if (prepared.oom_score == nullptr) {
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const int file = ::open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (file < 0) {
        fail(SetupStep::OOM_SCORE, errno);
    }
    const ssize_t written =
        ::write(file, prepared.oom_score, prepared.oom_score_bytes);
    const int error = errno;
    static_cast<void>(::close(file));
    if (written != static_cast<ssize_t>(prepared.oom_score_bytes)) {
        fail(SetupStep::OOM_SCORE, written < 0 ? error : EIO);
    }
}

// The child, from the fork to exec. Async-signal-safe calls only.
[[noreturn]] void become_child(const Prepared& prepared) noexcept {
    place_descriptors(prepared);
    if (::setpgid(0, 0) != 0) {
        fail(SetupStep::PROCESS_GROUP, errno);
    }
    reset_signals();
    if (::chdir("/") != 0) {
        fail(SetupStep::DIRECTORY, errno);
    }
    set_limits(*prepared.limits);
    set_oom_score(prepared);
    change_user(*prepared.target, *prepared.faults);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,misc-include-cleaner): prctl has no other form; SIGKILL is from <csignal>, which the check does not map
    if (::prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0) {
        fail(SetupStep::DEATH_SIGNAL, errno);
    }
    // A parent that ended before the signal was set leaves the child
    // unwatched (13.1 step 4).
    if (::getppid() != prepared.parent) {
        fail(SetupStep::PARENT_GONE, 0);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        fail(SetupStep::NO_NEW_PRIVS, errno);
    }
    verify(*prepared.target, *prepared.faults);
    while (prepared.faults->hang_before_exec) {
        ::pause();
    }
    if (prepared.exec_fd >= 0) {
        // The very file the caller opened, and perhaps digested, runs, not
        // whatever its path names now. Through syscall() for the same
        // reason as close_range.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
        ::syscall(SYS_execveat, EXEC_FD, "", prepared.argv, prepared.envp,
                  AT_EMPTY_PATH);
    } else {
        ::execve(prepared.executable, prepared.argv, prepared.envp);
    }
    fail(SetupStep::EXEC, errno);
}

// A pipe whose ends are close-on-exec.
struct Pipe {
    Fd read_end;
    Fd write_end;
};

[[nodiscard]] Result<Pipe> make_pipe() {
    std::array<int, 2> ends{-1, -1};
    if (::pipe2(ends.data(), O_CLOEXEC) != 0) {
        return Status(errno == EMFILE || errno == ENFILE
                          ? StatusCode::RESOURCE_EXHAUSTED
                          : StatusCode::IO_ERROR,
                      "a pipe to the child could not be made");
    }
    return Pipe{.read_end = Fd(ends[0]), .write_end = Fd(ends[1])};
}

// The pause between two tries of the host lock: short beside the wait,
// long beside a try.
constexpr std::chrono::milliseconds LOCK_RETRY{20};
// What `lock_file` gives for a file that others could hold.
constexpr int NOT_PRIVATE = -1;

// Opens and locks `path` into `held`, waiting up to `wait`: 0, NOT_PRIVATE,
// EWOULDBLOCK past the wait, or the errno of the call that failed.
// flock(2) has no timed form, so the wait tries again every LOCK_RETRY.
[[nodiscard]] int lock_file(const std::string& path,
                            std::chrono::milliseconds wait, Fd& held) {
    // Read-only is enough for flock, and O_NOFOLLOW refuses a link.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    held = Fd(::open(path.c_str(),
                     O_RDONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY,
                     S_IRUSR | S_IWUSR));
    if (!held.valid()) {
        return errno;
    }
    // A file another user owns, or may open, could be held by that user to
    // stop every check on the host.
    struct stat status {};
    constexpr mode_t OTHERS = S_IRWXG | S_IRWXO;
    if (::fstat(held.get(), &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_uid != ::geteuid() || (status.st_mode & OTHERS) != 0) {
        held.reset();
        return NOT_PRIVATE;
    }
    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (::flock(held.get(), LOCK_EX | LOCK_NB) != 0) {
        if (errno == EINTR) {
            continue;
        }
        const int error = errno;
        const auto left = deadline - std::chrono::steady_clock::now();
        if (error != EWOULDBLOCK ||
            left <= std::chrono::steady_clock::duration::zero()) {
            held.reset();
            return error;
        }
        std::this_thread::sleep_for(
            std::min<std::chrono::steady_clock::duration>(left, LOCK_RETRY));
    }
    return 0;
}

// A child that did not start because of the host lock: `error_number`
// EWOULDBLOCK for one held elsewhere past the wait, 0 for a file others
// could hold.
[[nodiscard]] ChildOutcome lock_refused(int error_number) {
    ChildOutcome outcome;
    outcome.ending = Ending::NOT_STARTED;
    outcome.step = SetupStep::HOST_LOCK;
    outcome.error_number = error_number == NOT_PRIVATE ? 0 : error_number;
    return outcome;
}

[[nodiscard]] bool valid_lock_path(const std::string& path) {
    return !path.empty() && path.front() == '/' &&
           path.find('\0') == std::string::npos;
}

[[nodiscard]] Status check_spec(const ChildSpec& spec) {
    const ChildLimits& limits = spec.limits;
    const std::uint64_t min_open_files =
        spec.executable_fd >= 0 ? EXEC_FD + 1 : REPORT_FD + 1;
    if (spec.executable.empty() || spec.executable.front() != '/' ||
        spec.executable.find('\0') != std::string::npos) {
        return {StatusCode::INVALID_ARGUMENT,
                "the executable is not an absolute path"};
    }
    if (spec.held_lock != nullptr ? !spec.held_lock->held()
                                  : !valid_lock_path(spec.host_lock)) {
        return {StatusCode::INVALID_ARGUMENT,
                "the host lock is neither held nor an absolute path"};
    }
    if (spec.lock_wait.count() < 0) {
        return {StatusCode::INVALID_ARGUMENT, "the lock wait is negative"};
    }
    constexpr int MAX_OOM_SCORE_ADJ = 1000;
    if (spec.oom_score_adj &&
        (*spec.oom_score_adj < 0 || *spec.oom_score_adj > MAX_OOM_SCORE_ADJ)) {
        return {StatusCode::INVALID_ARGUMENT,
                "the oom score of the child is out of range"};
    }
    if (spec.input < -1) {
        return {StatusCode::INVALID_ARGUMENT, "the input is invalid"};
    }
    if (spec.executable_fd < -1) {
        return {StatusCode::INVALID_ARGUMENT,
                "the executable's descriptor is invalid"};
    }
    if (limits.cpu_seconds == 0 || limits.cpu_seconds > MAX_CPU_SECONDS ||
        limits.open_files < min_open_files || limits.wall.count() <= 0 ||
        spec.output_limit == 0) {
        return {StatusCode::INVALID_ARGUMENT,
                "a limit of the child is out of range"};
    }
#if !defined(SCADA_CONFCHILD_SANITIZER_BUILD)
    // No data limit is a build setting of the sanitizer builds only (13.1).
    if (limits.data_bytes == 0) {
        return {StatusCode::INVALID_ARGUMENT,
                "a child without a data limit outside a sanitizer build"};
    }
#endif
    for (const std::string& argument : spec.arguments) {
        if (argument.find('\0') != std::string::npos) {
            return {StatusCode::INVALID_ARGUMENT,
                    "an argument holds a NUL byte"};
        }
    }
    return {};
}

// Reads what is ready on `descriptor` into `kept`, up to `limit` bytes
// kept; true at end of file. `over` is set when more than `limit` arrived.
[[nodiscard]] bool read_some(int descriptor, std::string& kept,
                             std::size_t limit, bool& over) {
    std::array<char, READ_BLOCK> buffer{};
    const ssize_t count = ::read(descriptor, buffer.data(), buffer.size());
    if (count < 0) {
        return errno != EINTR && errno != EAGAIN;
    }
    if (count == 0) {
        return true;
    }
    const auto size = static_cast<std::size_t>(count);
    const std::size_t room = limit - std::min(limit, kept.size());
    kept.append(buffer.data(), std::min(room, size));
    if (size > room) {
        over = true;
    }
    return false;
}

// What wait4 says of a reaped child.
// The steady time from `started` to now.
[[nodiscard]] std::chrono::microseconds since(
    std::chrono::steady_clock::time_point started) noexcept {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started);
}

struct Reaped {
    std::chrono::microseconds cpu_time{0};
    std::uint64_t peak_rss_kib = 0;
};

// Reaps `pid` (wait4) and returns its user and system CPU time and an
// upper bound of its peak resident set (ru_maxrss counts from the fork).
[[nodiscard]] Reaped reap(pid_t pid, int& status) noexcept {
    rusage usage{};
    while (::wait4(pid, &status, 0, &usage) < 0 && errno == EINTR) {
    }
    const auto micros = [](const timeval& time) {
        return std::chrono::seconds(time.tv_sec) +
               std::chrono::microseconds(time.tv_usec);
    };
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): glibc declares ru_maxrss in a union with its own name
    const long peak = usage.ru_maxrss;
    return {.cpu_time = micros(usage.ru_utime) + micros(usage.ru_stime),
            .peak_rss_kib = peak > 0 ? static_cast<std::uint64_t>(peak) : 0};
}

// `text` with every byte that is not printable ASCII as `\xHH` and a
// backslash as `\\`, so that it is one line with no control character or
// terminal escape.
[[nodiscard]] std::string neutral(std::string_view text) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned char FIRST_PRINTABLE = 0x20;
    constexpr unsigned char LAST_PRINTABLE = 0x7E;
    constexpr unsigned HEX_BASE = 16;
    std::string out;
    out.reserve(text.size());
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte == '\\') {
            out += "\\\\";
        } else if (byte >= FIRST_PRINTABLE && byte <= LAST_PRINTABLE) {
            out.push_back(character);
        } else {
            out += "\\x";
            out.push_back(DIGITS[byte / HEX_BASE]);
            out.push_back(DIGITS[byte % HEX_BASE]);
        }
    }
    return out;
}

// The parent's side once the child has exec'd: reads its output and waits
// for it within the wall-clock limit.
class Watch {
public:
    Watch(const ChildSpec& spec, pid_t pid, Fd pidfd, Fd out, Fd err,
          std::chrono::steady_clock::time_point started,
          std::chrono::steady_clock::time_point deadline)
        : output_limit_(spec.output_limit),
          output_sink_(&spec.output_sink),
          error_limit_(spec.error_limit),
          pid_(pid),
          pidfd_(std::move(pidfd)),
          out_(std::move(out)),
          err_(std::move(err)),
          started_(started),
          deadline_(deadline) {}

    [[nodiscard]] ChildOutcome run(ChildOutcome outcome) {
        bool exited = false;
        while (out_.valid() || err_.valid() || !exited) {
            const auto left = deadline_ - std::chrono::steady_clock::now();
            if (left <= std::chrono::steady_clock::duration::zero()) {
                kill_group();
                killed_ = Ending::TIMED_OUT;
                break;
            }
            std::array<pollfd, 3> fds{{
                {.fd = out_.get(), .events = POLLIN, .revents = 0},
                {.fd = err_.get(), .events = POLLIN, .revents = 0},
                {.fd = exited ? -1 : pidfd_.get(),
                 .events = POLLIN,
                 .revents = 0},
            }};
            const auto wait_ms =
                std::chrono::ceil<std::chrono::milliseconds>(left).count();
            const int ready =
                ::poll(fds.data(), fds.size(), static_cast<int>(wait_ms));
            if (ready < 0 && errno != EINTR) {
                kill_group();
                break;
            }
            if (*output_sink_) {
                sink_output(fds[0], outcome);
            } else {
                take(fds[0], out_, outcome.output, output_limit_, true,
                     outcome);
            }
            take(fds[1], err_, outcome.errors, error_limit_, false, outcome);
            if (!exited && fds[2].revents != 0) {
                exited = true;
                // Whatever the child left in its group goes with it, so a
                // descendant holding a pipe cannot keep the parent waiting.
                kill_group();
            }
        }
        // Killed or not, the group is gone before the child is reaped, so
        // that its id cannot have been reused.
        kill_group();
        int status = 0;
        const Reaped reaped = reap(pid_, status);
        outcome.wall_time = since(started_);
        outcome.cpu_time = reaped.cpu_time;
        outcome.peak_rss_kib = reaped.peak_rss_kib;
        outcome.errors = neutral(outcome.errors);
        if (killed_ != Ending::EXITED) {
            outcome.ending = killed_;
            outcome.code = SIGKILL;
        } else if (WIFEXITED(status)) {
            outcome.ending = Ending::EXITED;
            outcome.code = WEXITSTATUS(status);
        } else {
            outcome.ending = Ending::SIGNALED;
            outcome.code = WTERMSIG(status);
        }
        return outcome;
    }

private:
    void kill_group() const noexcept {
        // The group and the child; ESRCH when they are gone already.
        // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
        ::kill(-pid_, SIGKILL);
        // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
        ::kill(pid_, SIGKILL);
    }

    void end_output(Ending why) {
        kill_group();
        if (killed_ == Ending::EXITED) {
            killed_ = why;
        }
        out_.reset();
    }

    // Standard output handed to the sink as it is read.
    void sink_output(const pollfd& ready, ChildOutcome& outcome) {
        if (!out_.valid() || ready.revents == 0) {
            return;
        }
        std::array<char, READ_BLOCK> buffer{};
        const ssize_t count = ::read(out_.get(), buffer.data(), buffer.size());
        if (count < 0) {
            if (errno != EINTR && errno != EAGAIN) {
                out_.reset();
            }
            return;
        }
        if (count == 0) {
            out_.reset();
            return;
        }
        const auto size = static_cast<std::size_t>(count);
        outcome.output_bytes += size;
        if (outcome.output_bytes > output_limit_) {
            end_output(Ending::OUTPUT_OVER);
            return;
        }
        if (!(*output_sink_)(std::string_view(buffer.data(), size))) {
            end_output(Ending::OUTPUT_REFUSED);
        }
    }

    void take(const pollfd& ready, Fd& stream, std::string& kept,
              std::size_t limit, bool is_output, ChildOutcome& outcome) {
        if (!stream.valid() || ready.revents == 0) {
            return;
        }
        bool over = false;
        const bool done = read_some(stream.get(), kept, limit, over);
        if (is_output) {
            outcome.output_bytes = kept.size() + (over ? 1 : 0);
        }
        if (over && is_output) {
            end_output(Ending::OUTPUT_OVER);
            return;
        }
        if (over) {
            outcome.errors_cut = true;
        }
        if (done) {
            stream.reset();
        }
    }

    std::size_t output_limit_;
    const std::function<bool(std::string_view)>* output_sink_;
    std::size_t error_limit_;
    pid_t pid_;
    Fd pidfd_;
    Fd out_;
    Fd err_;
    std::chrono::steady_clock::time_point started_;
    std::chrono::steady_clock::time_point deadline_;
    // EXITED: not killed by the parent; else why it was.
    Ending killed_ = Ending::EXITED;
};

// The child's arguments and environment as execve takes them.
struct Argv {
    std::vector<std::string> strings;
    std::vector<char*> pointers;
    std::vector<char*> environment{nullptr};
};

[[nodiscard]] Argv make_argv(const ChildSpec& spec) {
    Argv argv;
    argv.strings.reserve(spec.arguments.size() + 1);
    argv.strings.push_back(spec.executable);
    argv.strings.insert(argv.strings.end(), spec.arguments.begin(),
                        spec.arguments.end());
    for (std::string& text : argv.strings) {
        argv.pointers.push_back(text.data());
    }
    argv.pointers.push_back(nullptr);
    return argv;
}

// The three pipes to a child: standard output, standard error, and the
// report of a failed set-up step.
struct Pipes {
    Pipe out;
    Pipe err;
    Pipe report;
};

[[nodiscard]] Result<Pipes> make_pipes() {
    Result<Pipe> out = make_pipe();
    if (!out.ok()) {
        return out.status();
    }
    Result<Pipe> err = make_pipe();
    if (!err.ok()) {
        return err.status();
    }
    Result<Pipe> report = make_pipe();
    if (!report.ok()) {
        return report.status();
    }
    return Pipes{.out = std::move(out).value(),
                 .err = std::move(err).value(),
                 .report = std::move(report).value()};
}

// Waits for the report of a failed step until `deadline`: the number of
// bytes read, 0 when the pipe closed at exec, or -1 at the deadline (a
// child stuck before exec) or on an error.
[[nodiscard]] ssize_t read_report(
    const Fd& pipe, Report& failed,
    std::chrono::steady_clock::time_point deadline) {
    while (true) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= std::chrono::steady_clock::duration::zero()) {
            return -1;
        }
        pollfd ready{.fd = pipe.get(), .events = POLLIN, .revents = 0};
        const auto wait_ms =
            std::chrono::ceil<std::chrono::milliseconds>(left).count();
        const int count = ::poll(&ready, 1, static_cast<int>(wait_ms));
        if (count < 0 && errno != EINTR) {
            return -1;
        }
        if (count <= 0) {
            continue;
        }
        const ssize_t got = ::read(pipe.get(), &failed, sizeof failed);
        if (got >= 0 || errno != EINTR) {
            return got;
        }
    }
}

// Reaps a child that did not reach exec, or whose pidfd could not be made,
// and says why it did not start.
[[nodiscard]] ChildOutcome not_started(
    pid_t pid, ssize_t count, const Report& failed, bool have_pidfd,
    std::chrono::steady_clock::time_point started) {
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    ::kill(-pid, SIGKILL);
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    ::kill(pid, SIGKILL);
    int status = 0;
    ChildOutcome outcome;
    const Reaped reaped = reap(pid, status);
    outcome.wall_time = since(started);
    outcome.cpu_time = reaped.cpu_time;
    outcome.peak_rss_kib = reaped.peak_rss_kib;
    outcome.ending = Ending::NOT_STARTED;
    if (count < 0) {
        // Stuck before exec until the wall-clock limit.
        outcome.ending = Ending::TIMED_OUT;
        outcome.code = SIGKILL;
    } else if (count == static_cast<ssize_t>(sizeof failed)) {
        outcome.step = static_cast<SetupStep>(failed.step);
        outcome.error_number = failed.error_number;
    } else if (have_pidfd) {
        outcome.step = SetupStep::DESCRIPTORS;
    }
    return outcome;
}

[[nodiscard]] Result<ChildOutcome> run_unguarded(
    const ChildSpec& spec, const ChildTarget& target,
    const testing::Faults& faults) {
    if (const Status status = check_spec(spec); !status.ok()) {
        return status;
    }
    Argv argv = make_argv(spec);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd null_fd(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    if (!null_fd.valid()) {
        return Status(StatusCode::IO_ERROR, "/dev/null could not be opened");
    }
    Result<Pipes> pipes = make_pipes();
    if (!pipes.ok()) {
        return pipes.status();
    }
    Pipes& made = pipes.value();
    const std::string oom_score = spec.oom_score_adj
                                      ? std::to_string(*spec.oom_score_adj)
                                      : std::string();
    const Prepared prepared{
        .executable = argv.strings.front().c_str(),
        .argv = argv.pointers.data(),
        .envp = argv.environment.data(),
        .null_fd = null_fd.get(),
        .out_fd = made.out.write_end.get(),
        .err_fd = made.err.write_end.get(),
        .input_fd = spec.input,
        .report_fd = made.report.write_end.get(),
        .exec_fd = spec.executable_fd,
        .parent = ::getpid(),
        .limits = &spec.limits,
        .oom_score = spec.oom_score_adj ? oom_score.c_str() : nullptr,
        .oom_score_bytes = oom_score.size(),
        .target = &target,
        .faults = &faults};
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + spec.limits.wall;
    const pid_t pid = ::fork();
    if (pid < 0) {
        return Status(errno == EAGAIN || errno == ENOMEM
                          ? StatusCode::RESOURCE_EXHAUSTED
                          : StatusCode::IO_ERROR,
                      "the child could not be made");
    }
    if (pid == 0) {
        become_child(prepared);
    }
    // Also here, so that the group exists before the parent may kill it,
    // whichever runs first; EACCES once the child has exec'd, ESRCH once it
    // has gone, both harmless.
    ::setpgid(pid, pid);
    made.out.write_end.reset();
    made.err.write_end.reset();
    made.report.write_end.reset();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    Fd pidfd(static_cast<int>(::syscall(SYS_pidfd_open, pid, 0U)));
    // The report pipe closes at exec, or carries the failed step. The steps
    // before exec make system calls only, but exec itself can hang on a
    // path, so the wait has the wall-clock limit too.
    Report failed;
    const ssize_t count = read_report(made.report.read_end, failed, deadline);
    if (count != 0 || !pidfd.valid()) {
        return not_started(pid, count, failed, pidfd.valid(), started);
    }
    Watch watch(spec, pid, std::move(pidfd), std::move(made.out.read_end),
                std::move(made.err.read_end), started, deadline);
    return watch.run(ChildOutcome{});
}

}  // namespace

const char* to_string(SetupStep step) noexcept {
    switch (step) {
        case SetupStep::NONE:
            return "none";
        case SetupStep::HOST_LOCK:
            return "host lock";
        case SetupStep::PROCESS_GROUP:
            return "setpgid";
        case SetupStep::SIGNALS:
            return "signals";
        case SetupStep::DIRECTORY:
            return "chdir";
        case SetupStep::DESCRIPTORS:
            return "descriptors";
        case SetupStep::OOM_SCORE:
            return "oom score";
        case SetupStep::LIMITS:
            return "setrlimit";
        case SetupStep::GROUPS:
            return "setgroups";
        case SetupStep::GID:
            return "setgid";
        case SetupStep::UID:
            return "setuid";
        case SetupStep::DEATH_SIGNAL:
            return "parent-death signal";
        case SetupStep::PARENT_GONE:
            return "parent gone";
        case SetupStep::NO_NEW_PRIVS:
            return "no new privileges";
        case SetupStep::VERIFY_UIDS:
            return "verify uids";
        case SetupStep::VERIFY_GIDS:
            return "verify gids";
        case SetupStep::VERIFY_GROUPS:
            return "verify groups";
        case SetupStep::VERIFY_CAPABILITIES:
            return "verify capabilities";
        case SetupStep::VERIFY_AMBIENT:
            return "verify ambient capabilities";
        case SetupStep::VERIFY_SETUID:
            return "verify setuid";
        case SetupStep::EXEC:
            return "exec";
    }
    return "unknown";
}

std::string describe(const ChildOutcome& outcome, const ChildLimits& limits) {
    const auto seconds = [](auto duration) {
        return std::to_string(
                   std::chrono::duration_cast<std::chrono::seconds>(duration)
                       .count()) +
               " s";
    };
    switch (outcome.ending) {
        case Ending::NOT_STARTED:
            if (outcome.step == SetupStep::HOST_LOCK &&
                outcome.error_number == EWOULDBLOCK) {
                return {"it could not start: another check is running"};
            }
            return std::string("it could not start: ") +
                   to_string(outcome.step) +
                   (outcome.error_number != 0
                        ? " (" +
                              std::generic_category().message(
                                  outcome.error_number) +
                              ")"
                        : std::string());
        case Ending::TIMED_OUT:
            return "it ran past its wall-clock limit of " +
                   seconds(limits.wall);
        case Ending::OUTPUT_OVER:
            return "it wrote more than " +
                   std::to_string(outcome.output_bytes - 1) +
                   " bytes to its standard output";
        case Ending::OUTPUT_REFUSED:
            return {"its output was refused"};
        case Ending::SIGNALED:
            break;
        case Ending::EXITED:
            return "it exited with status " + std::to_string(outcome.code);
    }
    // The kernel sends SIGXCPU at the soft CPU limit, measured on its tick
    // samples; `wait4`'s CPU time, scaled to the scheduler's runtime, can be
    // a third short of it on a loaded machine, so the signal alone decides
    // (D-418). A SIGKILL the parent did not send, the hard limit's
    // included, is "signal 9".
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    if (outcome.code == SIGXCPU) {
        return "it exceeded its CPU limit of " +
               seconds(std::chrono::seconds(limits.cpu_seconds));
    }
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    if (outcome.code == SIGXFSZ) {
        return {"it tried to write a file"};
    }
    return "it ended by signal " + std::to_string(outcome.code);
}

Result<HostLock> take_host_lock(const std::string& path,
                                std::chrono::milliseconds wait) {
    if (!valid_lock_path(path) || wait.count() < 0) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the host lock is not an absolute path, or the wait is "
                      "negative");
    }
    Fd file;
    switch (lock_file(path, wait, file)) {
        case 0:
            return HostLock(std::move(file));
        case EWOULDBLOCK:
            return Status(StatusCode::UNAVAILABLE, "another check is running");
        case NOT_PRIVATE:
            return Status(StatusCode::FAILED_PRECONDITION,
                          "the host lock file is not a private file of the "
                          "caller");
        default:
            return Status(StatusCode::IO_ERROR,
                          "the host lock could not be opened or locked");
    }
}

namespace {

// Why `dir` is not a directory, not a link, of the caller's, that no one
// else may write (and, with `private_only`, read or enter); empty if it is.
[[nodiscard]] std::string not_callers_own(const std::string& dir,
                                          bool private_only) {
    struct stat status {};
    if (::lstat(dir.c_str(), &status) != 0) {
        return dir + " cannot be read";
    }
    if (!S_ISDIR(status.st_mode)) {
        return dir + " is not a directory (a link is not followed)";
    }
    if (status.st_uid != ::geteuid()) {
        return dir + " belongs to uid " + std::to_string(status.st_uid) +
               ", not " + std::to_string(::geteuid());
    }
    const mode_t others = private_only ? (S_IRWXG | S_IRWXO)
                                       : static_cast<mode_t>(S_IWGRP | S_IWOTH);
    if ((status.st_mode & others) != 0) {
        constexpr int OCTAL = 8;
        std::string mode;
        for (mode_t bits = status.st_mode & ALLPERMS; bits != 0;
             bits /= OCTAL) {
            mode.insert(mode.begin(), static_cast<char>('0' + bits % OCTAL));
        }
        return dir + " has mode 0" + mode + ", which others may " +
               (private_only ? "use" : "write");
    }
    return {};
}

}  // namespace

Result<std::string> test_build_lock_file(std::string* reason) {
    constexpr std::string_view NAME = "scada-check-test.lock";
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once; nothing in the library sets the environment
    const char* variable = std::getenv("XDG_RUNTIME_DIR");
    const std::string runtime = variable == nullptr ? "" : variable;
    if (runtime.starts_with('/') && not_callers_own(runtime, false).empty()) {
        return (std::filesystem::path(runtime) / NAME).string();
    }
    const std::string dir = (std::filesystem::temp_directory_path() /
                             ("scada-check-" + std::to_string(::geteuid())))
                                .string();
    if (::mkdir(dir.c_str(), S_IRWXU) != 0 && errno != EEXIST) {
        return Status(StatusCode::IO_ERROR,
                      "the directory of the test build's lock could not be "
                      "made");
    }
    if (std::string why = not_callers_own(dir, true); !why.empty()) {
        if (reason != nullptr) {
            *reason = std::move(why);
        }
        return Status(StatusCode::FAILED_PRECONDITION,
                      "the directory of the test build's lock is not the "
                      "caller's alone");
    }
    return (std::filesystem::path(dir) / NAME).string();
}

Result<ChildOutcome> run_child(const ChildSpec& spec,
                               const ChildTarget& target) {
    return testing::run_child_with_faults(spec, target, testing::Faults{});
}

namespace {

// The process-wide singleton that runs the children one at a time:
// RLIMIT_NPROC counts the processes of a user, so a second child of the
// same user at once is refused on every kernel: its setuid succeeds and
// marks it over the limit, and its execve then fails with EAGAIN (seen on
// Linux 6.18 with strace; the review of #245). The host lock does the same
// across processes.
std::mutex& one_child_at_a_time() {
    static std::mutex lock;
    return lock;
}

}  // namespace

namespace testing {

Result<ChildOutcome> run_child_with_faults(const ChildSpec& spec,
                                           const ChildTarget& target,
                                           const Faults& faults) {
    try {
        if (const Status status = check_spec(spec); !status.ok()) {
            return status;
        }
        // The process first, so that its own threads do not take turns at
        // the file; then the host. Both are held until the child is reaped.
        const std::scoped_lock one(one_child_at_a_time());
        Fd host_lock;
        if (spec.held_lock == nullptr) {
            if (const int error =
                    lock_file(spec.host_lock, spec.lock_wait, host_lock);
                error != 0) {
                return lock_refused(error);
            }
        }
        return run_unguarded(spec, target, faults);
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "no memory to run the child");
    }
}

}  // namespace testing

}  // namespace scada::confchild
