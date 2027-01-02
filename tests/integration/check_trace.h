#ifndef SCADA_TESTS_INTEGRATION_CHECK_TRACE_H
#define SCADA_TESTS_INTEGRATION_CHECK_TRACE_H

// A tracer of the system calls of a driver's check mode (configuration
// schemas 13.1, conformance test 22; the review of 8a-4, Q1). It runs the
// program as stage 7 runs a check child, with the expanded file read-only
// on descriptor 3, standard input /dev/null, its outputs on pipes, an empty
// environment and the limits of 13.1, and stops it at every system call
// from its first execve on (ptrace, PTRACE_GET_SYSCALL_INFO: no register
// layout, so no code for one architecture). Only the tracer runs as root,
// which it must be (D-418): the program runs as the check user stage 7
// takes as root, `scada-check` or nobody, exec'd from a descriptor opened
// before the fork, with stage 7's limits (`conf::check_limits`). A call
// outside the allowlist,
// or an allowed call with an argument outside what is allowed, is a
// violation. It follows clone, fork and exec, so a child or a second
// program is seen too (and is itself a violation).
//
// What an open gives is checked at the call's exit on the descriptor
// itself, through /proc/<pid>/fd/<n>, never on the path the call named
// (the review of PR 260, S1): it must be a regular file under the zone
// directory, the expanded file, the loader's cache, or a library the
// program's loader needs (DT_NEEDED, followed from each library opened)
// in one of the loader's directories (its cache's paths, the RUNPATH).
// A read of standard input is a violation.

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace scada::test {

struct TraceResult {
    // The program ran and its exit was seen; otherwise `failure` says why.
    bool ran = false;
    std::string failure;
    // Its exit status; -1 if it ended by a signal.
    int exit_status = -1;
    // The system calls seen from the first execve on.
    std::size_t calls = 0;
    // Each call outside the allowlist, in the order seen, with its number
    // and the argument that made it one.
    std::vector<std::string> violations;
    // It called prctl PR_SET_DUMPABLE 0 (D-418).
    bool undumpable = false;
    // It was not dumpable at its end: its /proc/<pid>/fd was root's (D-418).
    bool non_dumpable_at_exit = false;
    // Its Uid, Gid and Groups lines of /proc/<pid>/status at its execve: it
    // runs as the check user, not as the tracer's root.
    std::string credentials;
    // The files it opened, as their descriptors named them.
    std::vector<std::string> opened;
    // What it wrote to its standard output and error.
    std::string output;
    std::string error;
};

// `executable --check` on `expanded`, written to a file of mode 0400 that
// the child gets read-only as descriptor 3.
[[nodiscard]] TraceResult trace_check(const std::filesystem::path& executable,
                                      std::string_view expanded);

// `arguments` (the program first) traced the same way, with no input
// descriptor: for the tracer's own test.
[[nodiscard]] TraceResult trace_command(
    const std::vector<std::string>& arguments);

}  // namespace scada::test

#endif  // SCADA_TESTS_INTEGRATION_CHECK_TRACE_H
