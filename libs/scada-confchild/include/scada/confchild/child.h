#ifndef SCADA_CONFCHILD_CHILD_H
#define SCADA_CONFCHILD_CHILD_H

// A child process of `scada-conf` that runs untrusted work: a protocol's
// check mode (stage 7) or the validation of a tree (configuration schemas
// 13.1). It runs as `scada-check` under fixed resource limits, in a process
// group of its own, with an empty environment and only the descriptors
// given, so that a fault in it takes down the child and not the caller, and
// cannot reach the version store or the tag database.
//
// The child is made with fork and exec. Between the two it makes only
// async-signal-safe system calls, so the caller may have other threads.
// The parent-death signal of 13.1 step 4 is tied by the kernel to the thread
// that forks: call `run_child` from a thread that outlives the child (it
// does, as `run_child` waits for it).

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/confchild/check_user.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confchild {

// The descriptor the child's input is given as (13.1: "the expanded file as
// descriptor 3"; the staged tree's directory for the validation child).
inline constexpr int INPUT_FD = 3;

// RLIMIT_NPROC of every child (13.1, the lead's ruling on #238): it starts
// no process of its own, so nothing it starts can leave its process group
// and outlive the kill with budgets of its own. As RLIMIT_NPROC counts the
// processes of a user, children of one user must run one at a time.
inline constexpr std::uint64_t CHILD_PROCESSES = 1;

// The defaults of ChildLimits: 13.1's open files, and a short wall-clock
// limit that a caller sets for its own work.
inline constexpr std::uint64_t DEFAULT_OPEN_FILES = 16;
inline constexpr std::chrono::milliseconds DEFAULT_WALL{1'000};

// The host-wide lock of the check children (13.1): one file, so that every
// `scada-conf` on the host, a commit, an offline validation and a boot-time
// oneshot alike, runs one child at a time. RLIMIT_NPROC 1 counts every
// process of `scada-check` on the host, not only those of one caller.
// `/run/scada` is root's, 0755 (13.2); the file is made 0600 by the first
// caller, and a file that is not a regular file of the caller with no
// group or other permission is refused, so no other user can hold it.
inline constexpr std::string_view HOST_LOCK_FILE = "/run/scada/check.lock";
// How long a child waits for the host lock before it is NOT_STARTED with
// SetupStep::HOST_LOCK: past one child's wall-clock limit of 30 s (13.1)
// and the store lock's wait of 60 s (13.2).
inline constexpr std::chrono::milliseconds DEFAULT_LOCK_WAIT{60'000};

// The host lock, held: from `take_host_lock` until it goes. Move-only.
class HostLock {
public:
    HostLock() = default;
    // True if it holds the lock.
    [[nodiscard]] bool held() const noexcept { return file_.valid(); }

private:
    friend Result<HostLock> take_host_lock(const std::string& path,
                                           std::chrono::milliseconds wait);
    explicit HostLock(Fd file) : file_(std::move(file)) {}
    Fd file_;
};

// Takes the host lock `path` (13.1): opens it O_RDONLY | O_CREAT |
// O_NOFOLLOW | O_CLOEXEC with mode 0600, refuses a file that is not a
// regular file of the caller with no group or other permission, and takes
// an exclusive flock(2), trying again every 20 ms for up to `wait`.
// UNAVAILABLE "another check is running" past the wait; FAILED_PRECONDITION
// for a file others could hold; IO_ERROR if it cannot be opened or locked;
// INVALID_ARGUMENT for a relative path or a negative wait. The lock goes
// with the descriptor, so with the process if it dies.
[[nodiscard]] Result<HostLock> take_host_lock(const std::string& path,
                                              std::chrono::milliseconds wait);

// The host lock of a test build (13.1, "A test build"), never
// HOST_LOCK_FILE, which is root's: `scada-check-test.lock` in a directory
// only the caller may write, so that no other user can make or hold it
// first, shared by every test build of that user so that its children too
// run one at a time. The directory is $XDG_RUNTIME_DIR if it is set, an
// absolute path, and a directory of the caller's without group or other
// write; else `scada-check-<euid>` in the system's temporary directory,
// made 0700 if missing. FAILED_PRECONDITION if that directory exists and is
// not the caller's, mode 0700, or is a link, with `reason` (if given) set to
// what is wrong, naming the directory and its owner or mode; IO_ERROR if it
// cannot be made.
[[nodiscard]] Result<std::string> test_build_lock_file(
    std::string* reason = nullptr);

// The largest `ChildLimits::cpu_seconds`: its hard limit, one more, stays
// below RLIM_INFINITY.
inline constexpr std::uint64_t MAX_CPU_SECONDS = ~std::uint64_t{0} - 2;

// The resource limits of a child, each set with its soft limit equal to its
// hard limit but RLIMIT_CPU, whose hard limit is one second past its soft
// one (D-418), and RLIMIT_CORE 0 always (13.1 step 2).
struct ChildLimits {
    // RLIMIT_DATA in bytes. 0, no data limit, is accepted only in a
    // sanitizer build, whose shadow memory reserves address space beyond
    // any useful bound (a build setting, never a run-time choice); every
    // other build refuses it.
    std::uint64_t data_bytes = 0;
    // RLIMIT_CPU's soft limit in seconds, at least 1 and at most
    // MAX_CPU_SECONDS: SIGXCPU there. Its hard limit, SIGKILL, is one
    // second more.
    std::uint64_t cpu_seconds = 1;
    // RLIMIT_NOFILE, at least 5 (the child's 0 to 3 and the descriptor that
    // reports a failed set-up), 6 with ChildSpec::executable_fd.
    std::uint64_t open_files = DEFAULT_OPEN_FILES;
    // RLIMIT_FSIZE in bytes; 0: the child can grow no file.
    std::uint64_t file_bytes = 0;
    // Wall-clock time from the fork, after which the process group is
    // killed with SIGKILL.
    std::chrono::milliseconds wall = DEFAULT_WALL;
};

// What to run.
struct ChildSpec {
    // Absolute path in the install tree.
    std::string executable;
    // A descriptor the caller opened on `executable`, O_RDONLY | O_CLOEXEC |
    // O_NOFOLLOW, or -1. If given, the child runs this descriptor
    // (execveat with AT_EMPTY_PATH), not the path, so what runs is the
    // file the caller opened (and perhaps digested): `executable` is then
    // argv[0] only. Held as descriptor 5, close-on-exec, from step 1 to
    // exec; ChildLimits::open_files must then be at least 6. A program run
    // this way must be a binary, not a script, as the descriptor is gone
    // when an interpreter would open it.
    int executable_fd = -1;
    // argv[1] onwards; argv[0] is `executable`.
    std::vector<std::string> arguments;
    // A descriptor the parent opened, given to the child as INPUT_FD; -1 for
    // none. The child gets no other descriptor but its standard streams:
    // standard input /dev/null, standard output and error pipes to the
    // parent.
    int input = -1;
    ChildLimits limits;
    // Standard output is kept up to this many bytes, at least 1; one more
    // ends the child (Ending::OUTPUT_OVER).
    std::size_t output_limit = 0;
    // If set, standard output is handed to it as it is read, in chunks of
    // at most 16 KiB, instead of being kept in ChildOutcome::output, so that
    // a large output is never held (the validation child's parts, 13.1);
    // `output_limit` still bounds it in total. False from it ends the child
    // (Ending::OUTPUT_REFUSED) and nothing more is handed to it; the caller
    // keeps its own reason. It runs on the calling thread.
    std::function<bool(std::string_view)> output_sink;
    // Standard error is kept up to this many bytes and the rest read and
    // dropped, for the caller's log; it is never parsed (13.1). What is
    // kept is made safe to log: see ChildOutcome::errors.
    std::size_t error_limit = 0;
    // The host-wide lock file, an absolute path: HOST_LOCK_FILE as root,
    // `test_build_lock_file()` in a test build. Held, with flock(2), from
    // before the fork until the child is reaped. Not used, and may be
    // empty, when `held_lock` is given.
    std::string host_lock;
    // A host lock the caller took and holds across the child, and around
    // work of its own before and after (the files of stage 7's checks):
    // run_child then takes none. It must be held.
    const HostLock* held_lock = nullptr;
    // How long to wait for the lock, from 0 (try once).
    std::chrono::milliseconds lock_wait = DEFAULT_LOCK_WAIT;
    // The child's /proc/self/oom_score_adj, 0 to 1000, written after its
    // limits; nothing keeps the parent's. The validation child has 1000, so
    // that on a small unit the kernel kills it before any control process
    // (the review of 102c-5).
    std::optional<int> oom_score_adj;
};

// The user of the child and how it gets it.
struct ChildTarget {
    Drop drop = Drop::TO_CHECK_USER;
    // TO_CHECK_USER: the check user. CALLER_TEST_BUILD: the caller's real
    // uid and gid, which the child is verified to have.
    ChildUser user;
};

// The steps between fork and exec (13.1), in order, for a set-up that
// failed. The child exits before exec at the first that fails.
enum class SetupStep : unsigned char {
    NONE,
    // Before the fork: the host lock was held by another check past
    // `lock_wait` (EWOULDBLOCK), or its file could not be opened or is not
    // a private regular file of the caller (error 0).
    HOST_LOCK,
    DESCRIPTORS,    // the standard streams, INPUT_FD, close_range (step 1)
    PROCESS_GROUP,  // setpgid
    SIGNALS,        // the signal mask emptied, every disposition default
    DIRECTORY,      // chdir("/")
    LIMITS,         // setrlimit (step 2)
    OOM_SCORE,      // /proc/self/oom_score_adj
    GROUPS,         // setgroups (step 3)
    GID,            // setgid
    UID,            // setuid
    DEATH_SIGNAL,   // PR_SET_PDEATHSIG (step 4)
    PARENT_GONE,    // getppid is not the parent that forked
    NO_NEW_PRIVS,   // PR_SET_NO_NEW_PRIVS (step 5)
    VERIFY_UIDS,    // getresuid (step 6)
    VERIFY_GIDS,    // getresgid
    VERIFY_GROUPS,  // getgroups
    VERIFY_CAPABILITIES,  // the effective and permitted sets (capget)
    VERIFY_AMBIENT,       // the ambient set
    VERIFY_SETUID,        // setuid(0) succeeded
    EXEC,                 // execve, or execveat of ChildSpec::executable_fd
};

// The name of `step`, for a reason: "setuid", "verify capabilities".
[[nodiscard]] const char* to_string(SetupStep step) noexcept;

// How the child ended.
enum class Ending : unsigned char {
    EXITED,          // `code` is its exit status
    SIGNALED,        // `code` is the signal (SIGXCPU at the CPU limit)
    TIMED_OUT,       // killed after `limits.wall`, before or after exec
    OUTPUT_OVER,     // killed after more than `output_limit` bytes of output
    OUTPUT_REFUSED,  // killed after `output_sink` refused its output
    NOT_STARTED,  // a set-up step failed; `step` and `error_number` say which
};

struct ChildOutcome {
    Ending ending = Ending::NOT_STARTED;
    int code = 0;
    SetupStep step = SetupStep::NONE;
    // errno of the failed step, 0 for a check that found a wrong value.
    int error_number = 0;
    // The child's user and system CPU time (wait4), scaled to the
    // scheduler's runtime: on a loaded machine it can be well short of the
    // tick-sampled time the CPU limit is measured on (D-418).
    std::chrono::microseconds cpu_time{0};
    // The steady time from just before the fork to just after the reap.
    std::chrono::microseconds wall_time{0};
    // An upper bound of the child's peak resident set in KiB (wait4's
    // ru_maxrss), for a caller's report only: the count starts at the fork,
    // so it can hold the forking parent's resident set from before the
    // exec (the review of PR 260, N2).
    std::uint64_t peak_rss_kib = 0;
    std::string output;
    // Bytes of standard output read, kept or handed to `output_sink`, up to
    // `output_limit` (one read more for OUTPUT_OVER).
    std::uint64_t output_bytes = 0;
    // Standard error, up to `error_limit` bytes, with every byte that is
    // not printable ASCII written `\xHH` and a backslash `\\`: control
    // characters and terminal escapes cannot reach a log (one line, no
    // escape sequence).
    std::string errors;
    // True if standard error had more than `error_limit` bytes.
    bool errors_cut = false;
};

// How `outcome` ended, in words for CF-1012 (13.1; the table in the
// library's README): "it exceeded its CPU limit of 10 s", "it tried to
// write a file", "it ran past its wall-clock limit of 30 s", "it wrote
// more than 1048576 bytes to its standard output", "its output was
// refused" (the caller's sink), "it could not start:
// setuid (Operation not permitted)", "it could not start: another check is
// running" (the host lock), "it ended by signal 11", "it exited with
// status 127". A caller reports CF-1012 for any end but exits 0, 1
// and 2 of the program it ran, and for exit 2, never a refusal of the tree.
[[nodiscard]] std::string describe(const ChildOutcome& outcome,
                                   const ChildLimits& limits);

// Starts `spec` as `target`, waits for it to end, and returns how it ended
// with what it wrote. Calls run one at a time across the process (a second
// waits for the first) and across the host (`spec.host_lock`, a bounded
// wait): RLIMIT_NPROC 1 counts the processes of a user. Between
// fork and exec the child, in this order: puts /dev/null, the pipes and
// `spec.input` on 0 to 3 and closes every other descriptor (close_range; the
// descriptor that reports a failed set-up closes at exec); makes itself a
// process group; sets the limits; drops to `target` (setgroups(0), setgid,
// setuid; skipped for CALLER_TEST_BUILD); sets PR_SET_PDEATHSIG to SIGKILL and
// exits if its parent is no longer the one that forked it; sets
// PR_SET_NO_NEW_PRIVS; verifies its real, effective and saved uids and gids are
// `target.user`'s, that it has no supplementary group (TO_CHECK_USER), no
// effective, permitted or ambient capability, and that setuid(0) fails; and
// execs `spec.executable` with an empty environment. The process group is
// killed when the child ends, at the wall-clock limit, or when its output
// passes its limit.
//
// The wait for the set-up report, before exec, is bounded by the
// wall-clock limit too: a child stuck before exec (a hung path) is killed
// and ends TIMED_OUT. Between fork and exec the child also empties its
// signal mask, sets every signal's disposition to default and changes to
// `/`; its limits include RLIMIT_NPROC CHILD_PROCESSES.
//
// INVALID_ARGUMENT for a relative executable or lock file, a negative lock
// wait, a negative input other than -1, an output limit of 0, no data limit
// outside a sanitizer build, or limits outside their ranges; IO_ERROR or
// RESOURCE_EXHAUSTED if the pipes or the process cannot be made. A child that
// fails is an outcome, not an error.
[[nodiscard]] Result<ChildOutcome> run_child(const ChildSpec& spec,
                                             const ChildTarget& target);

}  // namespace scada::confchild

#endif  // SCADA_CONFCHILD_CHILD_H
