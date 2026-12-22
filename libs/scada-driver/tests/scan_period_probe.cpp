// The scan period as scada-drv-scan-test's scan thread really runs it
// (#107 slice 107-d1c, D-328), for the integration tests of a re-time. Each
// `clock_nanosleep` of the thread `io.scan` goes through the wrapper below
// (`--wrap` at link time). A period is the distance between two deadlines;
// one seen twice in a row, and other than the last one reported, is printed
// as the line `scan-period: ns=N` on standard error. An overrun moves one
// deadline only, so it is never reported. The wrapper is linked into this test
// executable alone, which is never installed: no product build has it.

#include <linux/prctl.h>
#include <sys/prctl.h>
#include <time.h>  // NOLINT(modernize-deprecated-headers): clock_nanosleep is POSIX's, declared here
#include <unistd.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string_view>

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
extern "C" {
int __real_clock_nanosleep(clockid_t clock, int flags, const timespec* request,
                           timespec* remain);
int __wrap_clock_nanosleep(clockid_t clock, int flags, const timespec* request,
                           timespec* remain);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

namespace {

constexpr std::string_view SCAN_THREAD_NAME = "io.scan";
constexpr std::size_t THREAD_NAME_BYTES = 16;
constexpr std::int64_t NS_PER_S = 1'000'000'000;

bool named_scan() noexcept {
    std::array<char, THREAD_NAME_BYTES> name{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    return ::prctl(PR_GET_NAME, name.data()) == 0 &&
           std::string_view(name.data()) == SCAN_THREAD_NAME;
}

// One write, so that the line stays whole beside the logger's.
void report(std::int64_t period_ns) noexcept {
    constexpr std::string_view PREFIX = "scan-period: ns=";
    constexpr std::size_t LINE_BYTES = 64;
    std::array<char, LINE_BYTES> line{};
    std::size_t used = PREFIX.copy(line.data(), PREFIX.size());
    const auto made = std::to_chars(line.data() + used,
                                    line.data() + line.size() - 1, period_ns);
    used = static_cast<std::size_t>(made.ptr - line.data());
    line.at(used) = '\n';
    // A line that cannot be written fails the test that waits for it.
    [[maybe_unused]] const ssize_t written =
        ::write(STDERR_FILENO, line.data(), used + 1);
}

// What one scan thread slept: a new thread starts anew.
struct Seen {
    std::int64_t deadline_ns = 0;
    std::int64_t period_ns = 0;
    std::int64_t reported_ns = 0;
};

void note(std::int64_t deadline_ns) noexcept {
    thread_local Seen seen;
    const std::int64_t period_ns = deadline_ns - seen.deadline_ns;
    if (period_ns == seen.period_ns && period_ns != seen.reported_ns) {
        seen.reported_ns = period_ns;
        report(period_ns);
    }
    seen.period_ns = period_ns;
    seen.deadline_ns = deadline_ns;
}

}  // namespace

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
int __wrap_clock_nanosleep(clockid_t clock, int flags, const timespec* request,
                           timespec* remain) {
    thread_local const bool scan = named_scan();
    if (scan && flags == TIMER_ABSTIME) {
        note((static_cast<std::int64_t>(request->tv_sec) * NS_PER_S) +
             request->tv_nsec);
    }
    return __real_clock_nanosleep(clock, flags, request, remain);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
