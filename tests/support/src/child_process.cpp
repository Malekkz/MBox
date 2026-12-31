#include "scada/test/child_process.h"

#include "exec.h"

#include <fcntl.h>
#include <sys/poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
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
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::test {

namespace {

constexpr std::size_t READ_CHUNK_SIZE = 4096;

// The exit code of a child that could not start its program, as a shell
// gives it.
constexpr int EXIT_NOT_STARTED = 127;

struct Pipe {
    UniqueFd read_end;
    UniqueFd write_end;
};

// Both ends are close-on-exec; the child gets its copy through dup2.
std::optional<Pipe> make_pipe() {
    std::array<int, 2> fds{-1, -1};
    if (::pipe2(fds.data(), O_CLOEXEC) != 0) {
        return std::nullopt;
    }
    return Pipe{UniqueFd(fds[0]), UniqueFd(fds[1])};
}

// The size an output pipe is given (#194): the default `pipe-max-size`.
// Linux makes a new pipe one page (4 KiB) once its user holds more than
// `pipe-user-pages-soft` pages of pipes, as on a runner busy with many
// tests. A child that writes more than that while the test is busy
// elsewhere, and does not read its pipes, then finds them full: the
// driver's log sink gives a record up after 100 ms (D-148), and a test
// that sums the records sees a count go missing.
constexpr int OUTPUT_PIPE_BYTES = 1 << 20;

// Grows `pipe` to OUTPUT_PIPE_BYTES; best effort, as a smaller pipe still
// works. An unprivileged process may grow a pipe up to `pipe-max-size`
// whatever its soft limit.
void grow(const UniqueFd& pipe) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    (void)::fcntl(pipe.get(), F_SETPIPE_SZ, OUTPUT_PIPE_BYTES);
}

// Only the read end: the flag is shared with every copy of a descriptor, and
// the child must keep blocking writes on its end.
bool set_non_blocking(const UniqueFd& descriptor) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    const int flags = ::fcntl(descriptor.get(), F_GETFL);
    return flags >= 0 &&
           // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
           ::fcntl(descriptor.get(), F_SETFL, flags | O_NONBLOCK) == 0;
}

// The descriptor of ChildOptions::descriptor_3 in the child.
constexpr int THIRD = 3;

// In the child, between fork and exec: `descriptor` as descriptor 3, open
// across exec, or nothing for -1. dup2 onto itself would keep
// close-on-exec, so a descriptor that is already 3 has the flag cleared.
bool give_descriptor_3(int descriptor) noexcept {
    if (descriptor < 0) {
        return true;
    }
    if (descriptor == THIRD) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
        return ::fcntl(THIRD, F_SETFD, 0) == 0;
    }
    return ::dup2(descriptor, THIRD) == THIRD;
}

// In the child, between fork and exec: its RLIMIT_NOFILE, soft and hard.
bool limit_files(std::uint64_t nofile) noexcept {
    const rlimit files{.rlim_cur = static_cast<rlim_t>(nofile),
                       .rlim_max = static_cast<rlim_t>(nofile)};
    return ::setrlimit(RLIMIT_NOFILE, &files) == 0;
}

// In the child, between fork and exec: only async-signal-safe calls.
// Never returns. If the program could not be started, writes one byte to
// `status` and exits with code 127.
[[noreturn]] void become_command(const char* program, char* const* argv,
                                 const char* directory, pid_t parent, int out,
                                 int err, int status, int descriptor_3,
                                 std::uint64_t nofile) {
    // The status pipe must survive the move to descriptor 3, so that a
    // failed exec is still reported.
    if (descriptor_3 >= 0 && status == THIRD) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
        status = ::fcntl(status, F_DUPFD_CLOEXEC, THIRD + 1);
    }
    // The child gets SIGKILL when the test process ends, however it ends
    // (decision D-48). The setting outlives exec. If the test process ended
    // before it was set, the child has another parent by now and must not
    // run at all.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,misc-include-cleaner): prctl has no other form; PR_SET_PDEATHSIG and SIGKILL are from <sys/prctl.h> and <csignal>, which the check does not map
    if (::prctl(PR_SET_PDEATHSIG, static_cast<unsigned long>(SIGKILL)) == 0 &&
        ::getppid() == parent) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const int input = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        // dup2 clears close-on-exec on the copies.
        if (input >= 0 && ::dup2(input, STDIN_FILENO) >= 0 &&
            ::dup2(out, STDOUT_FILENO) >= 0 &&
            ::dup2(err, STDERR_FILENO) >= 0 &&
            give_descriptor_3(descriptor_3) &&
            (directory == nullptr || ::chdir(directory) == 0) &&
            (nofile == 0 || limit_files(nofile))) {
            ::execve(program, argv, environ);
        }
    }
    const char failed = 1;
    // Nothing is left to do if the parent is gone; the result is kept only
    // because the release build checks that it is used.
    const ssize_t written = ::write(status, &failed, 1);
    static_cast<void>(written);
    ::_exit(EXIT_NOT_STARTED);
}

// Reads from `descriptor` until a byte arrives or end of file. True if a
// byte arrived.
bool read_byte(const UniqueFd& descriptor) {
    char byte = 0;
    while (true) {
        const ssize_t count = ::read(descriptor.get(), &byte, 1);
        if (count >= 0 || errno != EINTR) {
            return count == 1;
        }
    }
}

// Moves everything that can be read without blocking from `fd` to `sink`,
// and closes `fd` at end of file.
void drain(UniqueFd& descriptor, std::string& sink) {
    std::array<char, READ_CHUNK_SIZE> buffer{};
    while (descriptor.valid()) {
        const ssize_t count =
            ::read(descriptor.get(), buffer.data(), buffer.size());
        if (count > 0) {
            sink.append(buffer.data(), static_cast<std::size_t>(count));
        } else if (count == 0) {
            descriptor.reset();
        } else if (errno != EINTR) {
            if (errno != EAGAIN) {
                descriptor.reset();
            }
            return;
        }
    }
}

}  // namespace

UniqueFd::UniqueFd(UniqueFd&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)) {}

UniqueFd& UniqueFd::operator=(UniqueFd&& other) noexcept {
    if (this != &other) {
        reset();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

void UniqueFd::reset() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

std::optional<ChildProcess> ChildProcess::start(
    std::span<const std::string> command) {
    return start(command, ChildOptions{});
}

std::optional<ChildProcess> ChildProcess::start(
    std::span<const std::string> command, const ChildOptions& options) {
    // 0 to 2 are replaced in the child before descriptor 3 is given.
    if (command.empty() ||
        (options.descriptor_3 != -1 && options.descriptor_3 < THIRD)) {
        return std::nullopt;
    }
    std::optional<std::string> program = detail::find_program(command.front());
    if (!program.has_value()) {
        return std::nullopt;
    }
    // Before the child enters another directory: a relative program path
    // names a file from the test's working directory (#435).
    if (!options.working_directory.empty() && !program->starts_with('/')) {
        std::error_code failed;
        const std::filesystem::path absolute =
            std::filesystem::absolute(*program, failed);
        if (failed) {
            return std::nullopt;
        }
        program = absolute.string();
    }

    std::optional<Pipe> out_pipe = make_pipe();
    std::optional<Pipe> err_pipe = make_pipe();
    // Closes on a successful exec; a byte in it means the child could not
    // start the program.
    std::optional<Pipe> status_pipe = make_pipe();
    if (!out_pipe || !err_pipe || !status_pipe ||
        !set_non_blocking(out_pipe->read_end) ||
        !set_non_blocking(err_pipe->read_end)) {
        return std::nullopt;
    }
    grow(out_pipe->read_end);
    grow(err_pipe->read_end);

    // Not posix_spawn: the child has to set its parent-death signal between
    // fork and exec, which posix_spawn offers no way to do.
    const detail::ArgumentVector arguments(command);
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/types.h>, which the check does not map
    const pid_t parent = ::getpid();
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/types.h>, which the check does not map
    const pid_t pid = ::fork();
    if (pid < 0) {
        return std::nullopt;
    }
    if (pid == 0) {
        become_command(program->c_str(), arguments.get(),
                       options.working_directory.empty()
                           ? nullptr
                           : options.working_directory.c_str(),
                       parent, out_pipe->write_end.get(),
                       err_pipe->write_end.get(), status_pipe->write_end.get(),
                       options.descriptor_3, options.nofile);
    }

    // From here on a failure destroys `child`, which kills and reaps the
    // process.
    ChildProcess child;
    child.pid_ = pid;
    child.out_fd_ = std::move(out_pipe->read_end);
    child.err_fd_ = std::move(err_pipe->read_end);
    status_pipe->write_end.reset();
    if (read_byte(status_pipe->read_end)) {
        return std::nullopt;
    }
    // Called through syscall() because the C library wrapper is newer than
    // some of the toolchains this builds with.
    const auto pidfd =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
        ::syscall(SYS_pidfd_open, pid, 0U);
    child.pidfd_ = UniqueFd(static_cast<int>(pidfd));
    if (!child.pidfd_.valid()) {
        return std::nullopt;
    }
    // The write ends close as the pipes go out of scope; only the child's
    // copies stay open, so its exit shows as end of file.
    return child;
}

ChildProcess::ChildProcess(ChildProcess&& other) noexcept
    : pid_(std::exchange(other.pid_, -1)),
      pidfd_(std::move(other.pidfd_)),
      out_fd_(std::move(other.out_fd_)),
      err_fd_(std::move(other.err_fd_)),
      out_(std::move(other.out_)),
      err_(std::move(other.err_)),
      wait_status_(other.wait_status_) {}

ChildProcess::~ChildProcess() {
    if (pid_ > 0 && !wait_status_) {
        // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
        ::kill(pid_, SIGKILL);
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
    }
}

void ChildProcess::check_exit() noexcept {
    if (wait_status_) {
        return;
    }
    int status = 0;
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
    if (::waitpid(pid_, &status, WNOHANG) == pid_) {
        wait_status_ = status;
    }
}

bool ChildProcess::wait_until(const std::function<bool()>& done,
                              std::chrono::milliseconds timeout) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + timeout;

    while (true) {
        // Exit first, output second: whatever the process wrote before it
        // exited is then already in the pipes.
        check_exit();
        drain(out_fd_, out_);
        drain(err_fd_, err_);
        if (done()) {
            return true;
        }
        if (wait_status_ && !out_fd_.valid() && !err_fd_.valid()) {
            return false;
        }

        const Clock::time_point now = Clock::now();
        if (now >= deadline) {
            return false;
        }
        // Rounded up, so that the last wait does not end before the deadline.
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                  now) +
            std::chrono::milliseconds(1);

        // poll() ignores entries with a negative descriptor, so closed pipes
        // and an already reaped process need no special case.
        std::array<pollfd, 3> fds{{
            {out_fd_.get(), POLLIN, 0},
            {err_fd_.get(), POLLIN, 0},
            {wait_status_ ? -1 : pidfd_.get(), POLLIN, 0},
        }};
        const auto wait_ms =
            static_cast<int>(std::min<std::chrono::milliseconds::rep>(
                remaining.count(), 60'000));
        // An error other than an interruption would repeat at once; stop
        // instead of spinning.
        if (::poll(fds.data(), fds.size(), wait_ms) < 0 && errno != EINTR) {
            return false;
        }
    }
}

const std::string& ChildProcess::out() {
    drain(out_fd_, out_);
    return out_;
}

const std::string& ChildProcess::err() {
    drain(err_fd_, err_);
    return err_;
}

bool ChildProcess::wait_for_output(
    const std::function<bool(std::string_view)>& condition,
    std::chrono::milliseconds timeout) {
    return wait_until([&] { return condition(out_); }, timeout);
}

bool ChildProcess::wait_for_error(
    const std::function<bool(std::string_view)>& condition,
    std::chrono::milliseconds timeout) {
    return wait_until([&] { return condition(err_); }, timeout);
}

std::optional<int> ChildProcess::wait_for_end(
    std::chrono::milliseconds timeout) {
    const bool ended = wait_until(
        [this] { return wait_status_ && !out_fd_.valid() && !err_fd_.valid(); },
        timeout);
    if (!ended) {
        return std::nullopt;
    }
    return wait_status_;
}

std::optional<int> ChildProcess::wait_for_exit(
    std::chrono::milliseconds timeout) {
    const std::optional<int> ended = wait_for_end(timeout);
    if (!ended.has_value()) {
        return std::nullopt;
    }
    const int status = *ended;
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
    if (!WIFEXITED(status)) {
        return std::nullopt;
    }
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
    return WEXITSTATUS(status);
}

std::optional<int> ChildProcess::wait_for_signal_exit(
    std::chrono::milliseconds timeout) {
    const std::optional<int> ended = wait_for_end(timeout);
    if (!ended.has_value()) {
        return std::nullopt;
    }
    const int status = *ended;
    // The process is never traced or stopped here, so a status that is not
    // a normal exit is the end by a signal.
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
    if (WIFEXITED(status)) {
        return std::nullopt;
    }
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
    return WTERMSIG(status);
}

std::optional<ChildEnding> ChildProcess::wait_for_ending(
    std::chrono::milliseconds timeout) {
    const std::optional<int> ended = wait_for_end(timeout);
    if (!ended.has_value()) {
        return std::nullopt;
    }
    const int status = *ended;
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
    if (WIFEXITED(status)) {
        // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
        return ChildEnding{.by_signal = false, .number = WEXITSTATUS(status)};
    }
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
    return ChildEnding{.by_signal = true, .number = WTERMSIG(status)};
}

bool ChildProcess::send_signal(int signal_number) noexcept {
    check_exit();
    // Not after the process is reaped: its id may belong to another by then.
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    return pid_ > 0 && !wait_status_ && ::kill(pid_, signal_number) == 0;
}

}  // namespace scada::test
