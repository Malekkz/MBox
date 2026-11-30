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

#include "scada/common/result.h"
#include "scada/confchild/check_user.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace scada::confchild {

// The descriptor the child's input is given as (13.1: "the expanded file as
// descriptor 3"; the staged tree's directory for the validation child).
inline constexpr int INPUT_FD = 3;

// The defaults of ChildLimits: 13.1's open files, and a short wall-clock
// limit that a caller sets for its own work.
inline constexpr std::uint64_t DEFAULT_OPEN_FILES = 16;
inline constexpr std::chrono::milliseconds DEFAULT_WALL{1'000};

// The resource limits of a child, each set with its soft limit equal to its
// hard limit, and RLIMIT_CORE 0 always (13.1 step 2).
struct ChildLimits {
    // RLIMIT_DATA in bytes; 0 sets none (the sanitizer builds, whose shadow
    // memory reserves address space beyond any useful bound).
    std::uint64_t data_bytes = 0;
    // RLIMIT_CPU in seconds, at least 1.
    std::uint64_t cpu_seconds = 1;
    // RLIMIT_NOFILE, at least 5 (the child's 0 to 3 and the descriptor that
    // reports a failed set-up).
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
    // argv[1] onwards; argv[0] is `executable`.
    std::vector<std::string> arguments;
    // A descriptor the parent opened, given to the child as INPUT_FD; -1 for
    // none. The child gets no other descriptor but its standard streams:
    // standard input /dev/null, standard output and error pipes to the
    // parent.
    int input = -1;
    ChildLimits limits;
    // Standard output is kept up to this many bytes; one more ends the
    // child (Ending::OUTPUT_OVER).
    std::size_t output_limit = 0;
    // Standard error is kept up to this many bytes and the rest read and
    // dropped, for the caller's log; it is never parsed (13.1).
    std::size_t error_limit = 0;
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
    DESCRIPTORS,    // the standard streams, INPUT_FD, close_range (step 1)
    PROCESS_GROUP,  // setpgid
    LIMITS,         // setrlimit (step 2)
    GROUPS,         // setgroups (step 3)
    GID,            // setgid
    UID,            // setuid
    DEATH_SIGNAL,   // PR_SET_PDEATHSIG (step 4)
    PARENT_GONE,    // getppid is not the parent that forked
    NO_NEW_PRIVS,   // PR_SET_NO_NEW_PRIVS (step 5)
    VERIFY_UIDS,    // getresuid (step 6)
    VERIFY_GIDS,    // getresgid
    VERIFY_GROUPS,  // getgroups
    VERIFY_CAPABILITIES,  // capget and the ambient set
    VERIFY_SETUID,        // setuid(0) succeeded
    EXEC,                 // execve
};

// The name of `step`, for a reason: "setuid", "verify capabilities".
[[nodiscard]] const char* to_string(SetupStep step) noexcept;

// How the child ended.
enum class Ending : unsigned char {
    EXITED,       // `code` is its exit status
    SIGNALED,     // `code` is the signal (SIGKILL for RLIMIT_CPU's hard end)
    TIMED_OUT,    // killed after `limits.wall`
    OUTPUT_OVER,  // killed after more than `output_limit` bytes of output
    NOT_STARTED,  // a set-up step failed; `step` and `error_number` say which
};

struct ChildOutcome {
    Ending ending = Ending::NOT_STARTED;
    int code = 0;
    SetupStep step = SetupStep::NONE;
    // errno of the failed step, 0 for a check that found a wrong value.
    int error_number = 0;
    std::string output;
    std::string errors;
    // True if standard error had more than `error_limit` bytes.
    bool errors_cut = false;
};

// Starts `spec` as `target`, waits for it to end, and returns how it ended
// with what it wrote. Between fork and exec the child, in this order: puts
// /dev/null, the pipes and `spec.input` on 0 to 3 and closes every other
// descriptor (close_range; the descriptor that reports a failed set-up
// closes at exec); makes itself a process group; sets the limits; drops to
// `target` (setgroups(0), setgid, setuid; skipped for CALLER_TEST_BUILD);
// sets PR_SET_PDEATHSIG to SIGKILL and exits if its parent is no longer the
// one that forked it; sets PR_SET_NO_NEW_PRIVS; verifies its real,
// effective and saved uids and gids are `target.user`'s, that it has no
// supplementary group (TO_CHECK_USER), no effective, permitted or ambient
// capability, and that setuid(0) fails; and execs `spec.executable` with an
// empty environment. The process group is killed when the child ends, at
// the wall-clock limit, or when its output passes its limit.
//
// INVALID_ARGUMENT for a relative executable, a negative input other than
// -1, or limits outside their ranges; IO_ERROR or RESOURCE_EXHAUSTED if the
// pipes or the process cannot be made. A child that fails is an outcome,
// not an error.
[[nodiscard]] Result<ChildOutcome> run_child(const ChildSpec& spec,
                                             const ChildTarget& target);

}  // namespace scada::confchild

#endif  // SCADA_CONFCHILD_CHILD_H
