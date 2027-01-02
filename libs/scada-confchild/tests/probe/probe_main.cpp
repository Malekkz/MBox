// The test child of libscada-confchild: reports what it was given, or
// misbehaves on request. Not installed.
//
//   report            one `key=value` line each: uids, gids, groups,
//                     capabilities, limits, descriptors, environment,
//                     parent-death signal, no-new-privileges, process group,
//                     the input on descriptor 3, and what raising a limit and
//                     setuid(0) do
//   exit <n>          exits with status n
//   abort             ends by SIGABRT
//   spin              uses CPU until RLIMIT_CPU's soft limit ends it
//   spin-ignoring-xcpu  ignores SIGXCPU and uses CPU until the hard limit
//                     ends it
//   sleep             waits until it is killed
//   allocate          allocates and touches memory until it fails; exits 3
//   flood <n>         writes n bytes to standard output
//   flood-errors <n>  writes n bytes to standard error
//   fork              tries to start a process; prints `fork=ok` or
//                     `fork=refused`, exits 0
//   flood-forever     ignores SIGPIPE and writes to standard output until
//                     it is killed
//   escape            writes control characters and a terminal escape to
//                     standard error
//   linger <ms>       waits that long, then exits 0

#include <fcntl.h>
#include <linux/capability.h>
#include <linux/prctl.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

// RLIM_INFINITY, which the C library defines with a C-style cast.
constexpr rlim_t UNLIMITED = ~rlim_t{0};

constexpr int INPUT_FD = 3;
constexpr int ALLOCATE_FAILED = 3;
constexpr int BAD_USE = 2;
constexpr std::size_t BLOCK = 4096;
constexpr std::size_t CHUNK = std::size_t{1} << 20U;
constexpr std::size_t INPUT_BYTES = 64;
constexpr unsigned BITS_PER_WORD = 32;
constexpr int CAPABILITIES = 64;

// `text` as a number, or 0.
std::uint64_t number(std::string_view text) {
    std::uint64_t value = 0;
    const auto result =
        std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc() ? value : 0;
}

std::string limit_text(decltype(RLIMIT_CORE) resource) {
    rlimit limit{};
    if (::getrlimit(resource, &limit) != 0) {
        return "error";
    }
    const auto text = [](rlim_t value) {
        return value == UNLIMITED ? std::string("inf") : std::to_string(value);
    };
    return text(limit.rlim_cur) + ":" + text(limit.rlim_max);
}

// The open descriptors, but the one that lists them.
std::string descriptors() {
    std::vector<std::uint64_t> numbers;
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator("/proc/self/fd", error)) {
        numbers.push_back(number(entry.path().filename().string()));
    }
    std::sort(numbers.begin(), numbers.end());
    // The iterator's own descriptor was the highest while it listed.
    if (!numbers.empty()) {
        numbers.pop_back();
    }
    std::string list;
    for (const std::uint64_t value : numbers) {
        list += (list.empty() ? "" : ",") + std::to_string(value);
    }
    return list;
}

// "<effective>:<permitted>:<ambient count>".
std::string capabilities() {
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    std::array<__user_cap_data_struct, _LINUX_CAPABILITY_U32S_3> data{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    if (::syscall(SYS_capget, &header, data.data()) != 0) {
        return "error";
    }
    std::uint64_t effective = 0;
    std::uint64_t permitted = 0;
    unsigned shift = 0;
    for (const __user_cap_data_struct& word : data) {
        effective |= std::uint64_t{word.effective} << shift;
        permitted |= std::uint64_t{word.permitted} << shift;
        shift += BITS_PER_WORD;
    }
    int ambient = 0;
    for (int capability = 0; capability < CAPABILITIES; ++capability) {
        // prctl has no other form.
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
        const int set =
            ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, capability, 0, 0);
        // NOLINTEND(cppcoreguidelines-pro-type-vararg)
        if (set < 0) {
            break;
        }
        ambient += set;
    }
    return std::to_string(effective) + ":" + std::to_string(permitted) + ":" +
           std::to_string(ambient);
}

// "none", or "ro:" or "rw:" and the first bytes of descriptor 3.
std::string input() {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    const int flags = ::fcntl(INPUT_FD, F_GETFL);
    if (flags < 0) {
        return "none";
    }
    std::array<char, INPUT_BYTES> buffer{};
    const ssize_t count = ::pread(INPUT_FD, buffer.data(), buffer.size(), 0);
    const std::string mode = (flags & O_ACCMODE) == O_RDONLY ? "ro" : "rw";
    return mode + ":" +
           (count > 0
                ? std::string(buffer.data(), static_cast<std::size_t>(count))
                : std::string());
}

int prctl_get(int option) {
    int value = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    const int result = ::prctl(option, &value, 0, 0, 0);
    return result < 0 ? -1 : value;
}

std::size_t variables(char** environment) {
    std::size_t count = 0;
    while (environment != nullptr &&
           std::span(environment, count + 1).back() != nullptr) {
        ++count;
    }
    return count;
}

// How many signals are blocked.
int blocked_signals() {
    sigset_t mask;
    if (::sigemptyset(&mask) != 0 ||
        ::pthread_sigmask(SIG_BLOCK, nullptr, &mask) != 0) {
        return -1;
    }
    int count = 0;
    for (int signal = 1; signal < NSIG; ++signal) {
        count += sigismember(&mask, signal) == 1 ? 1 : 0;
    }
    return count;
}

// SIG_IGN, which the C library defines with a C-style cast: the handler
// whose value is 1.
sighandler_t ignore_handler() {
    return std::bit_cast<sighandler_t>(std::uintptr_t{1});
}

// How many signals are ignored: those whose disposition is not the
// default, as exec keeps only SIG_IGN of a caller's dispositions.
int ignored_signals() {
    int count = 0;
    for (int signal = 1; signal < NSIG; ++signal) {
        struct sigaction current {};
        if (::sigaction(signal, nullptr, &current) == 0 &&
            current.sa_handler != nullptr) {
            ++count;
        }
    }
    return count;
}

// The process's /proc/self/oom_score_adj, as written there.
std::string oom_score() {
    std::ifstream file("/proc/self/oom_score_adj");
    std::string text;
    std::getline(file, text);
    return text;
}

int report(char** environment) {
    uid_t ruid = 0;
    uid_t euid = 0;
    uid_t suid = 0;
    gid_t rgid = 0;
    gid_t egid = 0;
    gid_t sgid = 0;
    ::getresuid(&ruid, &euid, &suid);
    ::getresgid(&rgid, &egid, &sgid);
    // Raising the hard data limit must fail for an unprivileged process.
    rlimit data{};
    ::getrlimit(RLIMIT_DATA, &data);
    const rlimit raised{.rlim_cur = UNLIMITED, .rlim_max = UNLIMITED};
    const bool raise_ok =
        data.rlim_max != UNLIMITED && ::setrlimit(RLIMIT_DATA, &raised) == 0;
    const bool setuid_ok = ::setuid(0) == 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    const int no_new_privs = ::prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
    std::cout << "uids=" << ruid << ":" << euid << ":" << suid << "\n"
              << "gids=" << rgid << ":" << egid << ":" << sgid << "\n"
              << "groups=" << ::getgroups(0, nullptr) << "\n"
              << "capabilities=" << capabilities() << "\n"
              << "core=" << limit_text(RLIMIT_CORE) << "\n"
              << "fsize=" << limit_text(RLIMIT_FSIZE) << "\n"
              << "nofile=" << limit_text(RLIMIT_NOFILE) << "\n"
              << "cpu=" << limit_text(RLIMIT_CPU) << "\n"
              << "data=" << limit_text(RLIMIT_DATA) << "\n"
              << "descriptors=" << descriptors() << "\n"
              << "environment=" << variables(environment) << "\n"
              << "death=" << prctl_get(PR_GET_PDEATHSIG) << "\n"
              << "nnp=" << no_new_privs << "\n"
              << "group_leader=" << (::getpgrp() == ::getpid() ? 1 : 0) << "\n"
              << "input=" << input() << "\n"
              << "raise_data=" << (raise_ok ? "ok" : "refused") << "\n"
              << "setuid0=" << (setuid_ok ? "ok" : "refused") << "\n"
              << "nproc=" << limit_text(RLIMIT_NPROC) << "\n"
              << "blocked=" << blocked_signals() << "\n"
              << "ignored=" << ignored_signals() << "\n"
              << "cwd=" << std::filesystem::current_path().string() << "\n"
              << "oom=" << oom_score() << "\n";
    std::cout.flush();
    return 0;
}

void write_all(int descriptor, std::uint64_t bytes) {
    const std::string block(BLOCK, 'x');
    while (bytes > 0) {
        const auto now =
            static_cast<std::size_t>(std::min<std::uint64_t>(bytes, BLOCK));
        const ssize_t written = ::write(descriptor, block.data(), now);
        if (written <= 0) {
            return;
        }
        bytes -= static_cast<std::uint64_t>(written);
    }
}

[[noreturn]] void wait_forever() {
    while (true) {
        ::poll(nullptr, 0, -1);
    }
}

[[noreturn]] void spin() {
    volatile std::uint64_t counter = 0;
    while (true) {
        counter = counter + 1;
    }
}

// A child that ignores the soft CPU limit's SIGXCPU: only the hard limit's
// SIGKILL ends it (D-418). Returns only if the signal cannot be ignored.
int spin_ignoring_xcpu() {
    struct sigaction ignore {};
    ignore.sa_handler = ignore_handler();
    // NOLINTNEXTLINE(misc-include-cleaner): SIGXCPU is from <csignal>, which the check does not map
    if (::sigaction(SIGXCPU, &ignore, nullptr) != 0) {
        return BAD_USE;
    }
    spin();
}

int allocate() {
    std::vector<std::vector<char>> kept;
    try {
        while (true) {
            // Filled, so that the pages are used, not only reserved.
            kept.emplace_back(CHUNK, 1);
        }
    } catch (const std::bad_alloc&) {
        return ALLOCATE_FAILED;
    }
}

}  // namespace

int main(int argc, char** argv, char** environment) {
    const std::span<char*> all(argv, static_cast<std::size_t>(argc));
    const std::vector<std::string_view> args(all.begin() + 1, all.end());
    if (args.empty()) {
        return BAD_USE;
    }
    const std::string_view mode = args[0];
    const std::string_view value = args.size() > 1 ? args[1] : "0";
    if (mode == "report") {
        return report(environment);
    }
    if (mode == "exit") {
        return static_cast<int>(number(value));
    }
    if (mode == "abort") {
        std::abort();
    }
    if (mode == "spin") {
        spin();
    }
    if (mode == "spin-ignoring-xcpu") {
        return spin_ignoring_xcpu();
    }
    if (mode == "sleep") {
        wait_forever();
    }
    if (mode == "allocate") {
        return allocate();
    }
    if (mode == "flood") {
        write_all(STDOUT_FILENO, number(value));
        return 0;
    }
    if (mode == "flood-errors") {
        write_all(STDERR_FILENO, number(value));
        return 0;
    }
    if (mode == "fork") {
        const pid_t child = ::fork();
        if (child == 0) {
            ::_exit(0);
        }
        std::cout << "fork=" << (child < 0 ? "refused" : "ok") << "\n";
        return 0;
    }
    if (mode == "flood-forever") {
        struct sigaction ignore {};
        ignore.sa_handler = ignore_handler();
        if (::sigaction(SIGPIPE, &ignore, nullptr) != 0) {
            return BAD_USE;
        }
        const std::string block(BLOCK, 'x');
        while (true) {
            [[maybe_unused]] const ssize_t written =
                ::write(STDOUT_FILENO, block.data(), block.size());
        }
    }
    if (mode == "linger") {
        ::poll(nullptr, 0, static_cast<int>(number(value)));
        return 0;
    }
    if (mode == "escape") {
        constexpr std::string_view TEXT = "\x1b[31mred\n\x07\\";
        [[maybe_unused]] const ssize_t written =
            ::write(STDERR_FILENO, TEXT.data(), TEXT.size());
        return 0;
    }
    return BAD_USE;
}
