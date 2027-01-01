// scada-trace-threads NAME PROGRAM [ARGUMENT...]: runs PROGRAM and records
// the system calls of its threads named NAME (scada/test/syscall_trace.h),
// for a test that drives a process while it is traced: the test starts this
// program in the process's place. A test executable: never installed.
//
// SIGTERM is passed on to PROGRAM. Its standard error is PROGRAM's. After the
// end of PROGRAM it writes to standard output one line `thread` for each
// thread that took the name, followed by one line `NUMBER FIRST SECOND`
// for each of its calls, and exits with PROGRAM's exit code, or with 125 if
// PROGRAM could not be traced or was ended by a signal.

#include "scada/test/syscall_trace.h"

#include <signal.h>  // NOLINT(modernize-deprecated-headers): sigaction is POSIX's, declared here

#include <atomic>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <span>
#include <string>
#include <vector>

namespace {

constexpr int EXIT_NOT_TRACED = 125;
constexpr std::chrono::seconds LIMIT{120};
constexpr std::size_t FIRST_COMMAND_ARGUMENT = 2;

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): the program a signal handler passes SIGTERM to
std::atomic<int> program{0};

void pass_on(int signal_number) noexcept {
    const int pid = program.load(std::memory_order_relaxed);
    if (pid > 0) {
        static_cast<void>(::kill(pid, signal_number));
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::span<char*> words(argv, static_cast<std::size_t>(argc));
    if (words.size() <= FIRST_COMMAND_ARGUMENT) {
        std::cerr << "usage: scada-trace-threads NAME PROGRAM [ARGUMENT...]\n";
        return EXIT_NOT_TRACED;
    }
    struct sigaction action {};
    action.sa_handler = &pass_on;
    if (::sigemptyset(&action.sa_mask) != 0 ||
        ::sigaction(SIGTERM, &action, nullptr) != 0) {
        std::cerr << "scada-trace-threads: no SIGTERM handler\n";
        return EXIT_NOT_TRACED;
    }
    const std::span<char*> rest = words.subspan(FIRST_COMMAND_ARGUMENT);
    const std::vector<std::string> command(rest.begin(), rest.end());
    const scada::test::NamedThreadsResult result =
        scada::test::trace_named_threads(command, words[1], LIMIT, [](int pid) {
            program.store(pid, std::memory_order_relaxed);
        });
    program.store(0, std::memory_order_relaxed);
    if (!result.traced || !result.exit_code.has_value()) {
        std::cerr << "scada-trace-threads: "
                  << (result.traced ? "ended by a signal\n" : "not traced\n");
        return EXIT_NOT_TRACED;
    }
    for (const std::vector<scada::test::ThreadCall>& thread : result.threads) {
        std::cout << "thread\n";
        for (const scada::test::ThreadCall& call : thread) {
            std::cout << call.number << ' ' << call.first << ' ' << call.second
                      << '\n';
        }
    }
    std::cout << std::flush;
    return *result.exit_code;
}
