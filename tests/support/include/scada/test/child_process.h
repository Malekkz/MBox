#ifndef SCADA_TEST_CHILD_PROCESS_H
#define SCADA_TEST_CHILD_PROCESS_H

// Test support: start a real process and wait for what it does. Linux only.
//
// Every wait is on a condition with a timeout. Nothing here sleeps: the waits
// block in poll() until the process writes output or exits.

#include <chrono>
#include <functional>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace scada::test {

// Owns a file descriptor and closes it once.
class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int descriptor) noexcept : fd_(descriptor) {}
    ~UniqueFd() { reset(); }

    UniqueFd(UniqueFd&& other) noexcept;
    UniqueFd& operator=(UniqueFd&& other) noexcept;
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    // Closes the descriptor, if any.
    void reset() noexcept;

private:
    int fd_ = -1;
};

// How a process ended: by itself with an exit code, or by a signal.
struct ChildEnding {
    bool by_signal = false;
    // The exit code, or the number of the signal if `by_signal`.
    int number = 0;
};

// How to start a child process, beyond its command.
struct ChildOptions {
    // The child's working directory; empty to inherit the test's. A child
    // that cannot enter it does not start. A relative path of the program,
    // given or found on PATH, is taken from the test's working directory,
    // not from this one.
    std::string working_directory;
    // A descriptor of the test, above 2, that the child gets as its
    // descriptor 3 (the input of a validation or check child, 13.1); -1 for
    // none. The test keeps its own copy.
    int descriptor_3 = -1;
    // The child's RLIMIT_NOFILE, soft and hard alike, set between fork and
    // exec; 0 for the test's own (#107 107-e2b: a start or a reload over the
    // limit). The test keeps its own limit.
    std::uint64_t nofile = 0;
};

// A child process whose standard output and standard error are captured.
// Its standard input is empty. Its output pipes are grown to 1 MiB where the
// system allows, so that a child writing while the test is busy elsewhere
// is not held up by a pipe of one page (#194). If the process is still
// running when the object is destroyed, it is killed and reaped, so a
// failed test leaves nothing behind. It is also killed with SIGKILL when the
// test process ends however it ends, SIGKILL included (decision D-48). The
// kernel ties that signal to the thread that started the child, not to the
// process: start a child only from a thread that outlives it, in practice the
// main thread of the test. A child started from a worker thread is killed when
// that thread ends. Processes the child starts itself are not covered.
class ChildProcess {
public:
    // Starts `command`: the program followed by its arguments. A program
    // name without a slash is looked up on PATH. The child inherits the
    // environment. Returns nothing if `command` is empty or the process
    // could not be started. A program that cannot be executed is normally
    // reported that way too, but under a user-mode emulator it shows as a
    // process that exits with code 127. A program that resets its
    // parent-death signal, or a set-user-ID program, is not killed with the
    // test process.
    [[nodiscard]] static std::optional<ChildProcess> start(
        std::span<const std::string> command);
    // The same, with `options`.
    [[nodiscard]] static std::optional<ChildProcess> start(
        std::span<const std::string> command, const ChildOptions& options);

    ~ChildProcess();
    ChildProcess(ChildProcess&& other) noexcept;
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;
    ChildProcess& operator=(ChildProcess&&) = delete;

    // Blocks until `condition`, called with all standard output captured so
    // far, returns true. Returns false if `timeout` passes first, or if the
    // process has exited and closed its output without meeting the condition.
    [[nodiscard]] bool wait_for_output(
        const std::function<bool(std::string_view)>& condition,
        std::chrono::milliseconds timeout);

    // Same as `wait_for_output`, for the standard error stream.
    [[nodiscard]] bool wait_for_error(
        const std::function<bool(std::string_view)>& condition,
        std::chrono::milliseconds timeout);

    // Blocks until the process has exited and all its output is captured.
    // Returns its exit code, or nothing if `timeout` passes first or the
    // process was ended by a signal.
    [[nodiscard]] std::optional<int> wait_for_exit(
        std::chrono::milliseconds timeout);

    // Blocks until the process has been ended by a signal and all its output
    // is captured. Returns that signal's number, or nothing if `timeout`
    // passes first or the process exited by itself.
    [[nodiscard]] std::optional<int> wait_for_signal_exit(
        std::chrono::milliseconds timeout);

    // Blocks until the process has ended, however it ended, and all its
    // output is captured. Returns how it ended, or nothing if `timeout`
    // passes first.
    [[nodiscard]] std::optional<ChildEnding> wait_for_ending(
        std::chrono::milliseconds timeout);

    // Sends the signal `signal_number` to the process. Returns false if the
    // process has already been reaped or the signal could not be sent.
    [[nodiscard]] bool send_signal(int signal_number) noexcept;

    // The process id, for tests that look at the process from outside. It
    // may belong to another process once this one has been reaped.
    [[nodiscard]] int pid() const noexcept { return pid_; }

    // Everything captured so far, after reading what the process wrote and
    // was not yet read, without waiting: what a failure message prints is
    // then what the process had written when it was taken, not an older
    // part of it (#281, where a partial copy looked like a stalled driver).
    [[nodiscard]] const std::string& out();
    [[nodiscard]] const std::string& err();
    // Everything captured so far, without reading: from a const process,
    // possibly short of what it has written.
    [[nodiscard]] const std::string& out() const noexcept { return out_; }
    [[nodiscard]] const std::string& err() const noexcept { return err_; }

private:
    ChildProcess() = default;

    // Collects output and the exit status until `done` returns true. Returns
    // false on timeout, or when nothing further can happen.
    bool wait_until(const std::function<bool()>& done,
                    std::chrono::milliseconds timeout);
    void check_exit() noexcept;
    // Waits for the end of the process and of its output. Returns the raw
    // wait status, or nothing on timeout.
    std::optional<int> wait_for_end(std::chrono::milliseconds timeout);

    int pid_ = -1;
    // Becomes readable when the process exits, which lets poll() wait for
    // output and exit together.
    UniqueFd pidfd_;
    UniqueFd out_fd_;
    UniqueFd err_fd_;
    std::string out_;
    std::string err_;
    // The raw wait status, once the process has been reaped.
    std::optional<int> wait_status_;
};

}  // namespace scada::test

#endif  // SCADA_TEST_CHILD_PROCESS_H
