// scada-tag-test-retainer: a process of the integration tests of retained
// values and the generation change (contract, sections 11.3 and 12). It
// attaches through the C interface and, every <period> ms, writes the next
// number to the INT64 tag <tag>, GOOD, then calls notify and writes its
// heartbeat. Test code; not installed.
//
// Usage: scada-tag-test-retainer <base directory> <retain directory>
//            <process> <tag> <period in ms> [<age bound in ns>]
//
// The uid of scada-tagd is taken to be the user of the caller. With an age
// bound it attaches with scada_tag_attach_retain and that bound on <tag>
// (contract 1.2, section 12). At attach it prints "attached value=<v>
// quality=<q> flags=<f> judged=<j> judged_known=<k> origin=<o>
// alive_unusable=<a> ambiguous=<m>", what the tag held after attach, the
// `judged_by`, `judged_age_known` and `origin` of its retain information and
// the `alive_unusable` and `ambiguous_restores` of its retain status (which
// path judged the age, #394; " status=failed" in place of those two if the
// status could not be read), then " boottime=<ns> boot_id=<id>", its own
// CLOCK_BOOTTIME and boot id read just after the attach, against which an
// alive entry's boot time can be compared (#394), and goes on counting from <v>
// + 1. When its heartbeat reports RETIRING it stops writing, prints "leaving
// last=<v>" with the last value it wrote, detaches, attaches again to `current`
// (section 11.3, step 2), resolves the tag again and prints the "attached" line
// anew.
//
// On SIGTERM it detaches, prints "stopped last=<v>" and exits with code 0. Exit
// code 1: an error; 2: wrong arguments.

#include "scada/tag/scada_tag.h"

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

constexpr int EXIT_FAILED = 1;
constexpr int EXIT_USAGE = 2;
constexpr std::size_t ARGUMENTS = 6;
constexpr std::size_t ARGUMENTS_WITH_BOUND = 7;
// Positions of the arguments after the program name.
constexpr std::size_t ARG_BASE = 1;
constexpr std::size_t ARG_RETAIN = 2;
constexpr std::size_t ARG_PROCESS = 3;
constexpr std::size_t ARG_TAG = 4;
constexpr std::size_t ARG_PERIOD = 5;
constexpr std::size_t ARG_BOUND = 6;
constexpr std::uint64_t MAX_PERIOD_MS = 60'000;
constexpr long NANOSECONDS_PER_MILLISECOND = 1'000'000;
constexpr long MILLISECONDS_PER_SECOND = 1000;

bool parse_period(std::string_view text, std::uint64_t& value) {
    const std::from_chars_result parsed =
        std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} &&
           parsed.ptr == text.data() + text.size() && value > 0 &&
           value <= MAX_PERIOD_MS;
}

bool parse_bound(std::string_view text, std::int64_t& value) {
    const std::from_chars_result parsed =
        std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} &&
           parsed.ptr == text.data() + text.size() && value > 0;
}

// CLOCK_BOOTTIME in ns, or -1 if it cannot be read.
std::int64_t boottime_ns() {
    timespec now{};
    if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0) {
        return -1;
    }
    constexpr std::int64_t NS_PER_S = 1'000'000'000;
    return (std::int64_t{now.tv_sec} * NS_PER_S) + std::int64_t{now.tv_nsec};
}

// The kernel's boot id as it spells it, or "unknown".
std::string boot_id() {
    std::ifstream file("/proc/sys/kernel/random/boot_id");
    std::string text;
    if (!std::getline(file, text) || text.empty()) {
        return "unknown";
    }
    return text;
}

// Attaches, with `bound` on `tag` if it is above 0, resolves the tag and
// prints what it holds. False on an error.
bool attach(const scada_attach_opts& opts, const std::string& process,
            const std::string& tag, std::int64_t bound, scada_ctx*& ctx,
            std::uint32_t& handle, std::int64_t& value) {
    const scada_retain_bound bounds{.tag_name = tag.c_str(),
                                    .max_age_ns = bound};
    if (const int code =
            bound > 0 ? scada_tag_attach_retain(process.c_str(), &opts, &bounds,
                                                1, &ctx)
                      : scada_tag_attach_opts(process.c_str(), &opts, &ctx);
        code != SCADA_OK) {
        std::cerr << "scada-tag-test-retainer: attach failed: " << code << '\n';
        return false;
    }
    scada_value read{};
    if (scada_tag_resolve(ctx, tag.c_str(), &handle) != SCADA_OK ||
        scada_tag_read(ctx, handle, &read) != SCADA_OK) {
        std::cerr << "scada-tag-test-retainer: cannot read " << tag << '\n';
        return false;
    }
    value = static_cast<std::int64_t>(read.value);
    scada_tag_retain_info_t info{};
    static_cast<void>(scada_tag_retain_info(ctx, handle, &info));
    scada_retain_status_t status{};
    const bool status_read = scada_tag_retain_status(ctx, &status) == SCADA_OK;
    std::cout << "attached value=" << value
              << " quality=" << unsigned{read.quality}
              << " flags=" << read.quality_flags
              << " judged=" << unsigned{info.judged_by}
              << " judged_known=" << unsigned{info.judged_age_known}
              << " origin=" << unsigned{info.origin};
    // Zeros that look like counts would mislead (the C++ review of PR 397).
    if (status_read) {
        std::cout << " alive_unusable=" << status.alive_unusable
                  << " ambiguous=" << status.ambiguous_restores;
    } else {
        std::cout << " status=failed";
    }
    std::cout << " boottime=" << boottime_ns() << " boot_id=" << boot_id()
              << '\n'
              << std::flush;
    return true;
}

int run(std::span<const std::string_view> args) {
    std::uint64_t period = 0;
    std::int64_t bound = 0;
    if (!parse_period(args[ARG_PERIOD], period) ||
        (args.size() == ARGUMENTS_WITH_BOUND &&
         !parse_bound(args[ARG_BOUND], bound))) {
        std::cerr << "scada-tag-test-retainer: bad argument\n";
        return EXIT_USAGE;
    }
    sigset_t signals{};
    if (::sigemptyset(&signals) != 0 || ::sigaddset(&signals, SIGTERM) != 0 ||
        ::pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
        return EXIT_FAILED;
    }
    const std::string base(args[ARG_BASE]);
    const std::string retain(args[ARG_RETAIN]);
    const std::string process(args[ARG_PROCESS]);
    const std::string tag(args[ARG_TAG]);
    const scada_attach_opts opts{.base_dir = base.c_str(),
                                 .retain_dir = retain.c_str(),
                                 .tagd_uid = ::geteuid()};
    scada_ctx* ctx = nullptr;
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    std::int64_t value = 0;
    if (!attach(opts, process, tag, bound, ctx, handle, value)) {
        return EXIT_FAILED;
    }
    timespec wait{};
    wait.tv_sec = static_cast<std::time_t>(period / MILLISECONDS_PER_SECOND);
    wait.tv_nsec = static_cast<long>(period % MILLISECONDS_PER_SECOND) *
                   NANOSECONDS_PER_MILLISECOND;
    for (;;) {
        if (scada_tag_heartbeat(ctx) == SCADA_E_RETIRING) {
            std::cout << "leaving last=" << value << '\n' << std::flush;
            scada_tag_detach(ctx);
            if (!attach(opts, process, tag, bound, ctx, handle, value)) {
                return EXIT_FAILED;
            }
        } else {
            scada_value next{};
            next.type = SCADA_TYPE_INT64;
            next.quality = SCADA_QUALITY_GOOD;
            next.value = static_cast<std::uint64_t>(value + 1);
            if (scada_tag_write(ctx, handle, &next) == SCADA_OK) {
                ++value;
            }
            static_cast<void>(scada_tag_notify(ctx));
        }
        const int signal = ::sigtimedwait(&signals, nullptr, &wait);
        if (signal == SIGTERM) {
            scada_tag_detach(ctx);
            std::cout << "stopped last=" << value << '\n' << std::flush;
            return 0;
        }
        if (signal < 0 && errno != EAGAIN && errno != EINTR) {
            return EXIT_FAILED;
        }
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    // argv is the one C array the language hands us; wrapped with its length
    // at once, as in the other helpers.
    const std::span<char*> raw_args(
        argv, argc > 0 ? static_cast<std::size_t>(argc) : 0);
    const std::vector<std::string_view> args(raw_args.begin(), raw_args.end());
    if (args.size() != ARGUMENTS && args.size() != ARGUMENTS_WITH_BOUND) {
        std::cerr << "usage: scada-tag-test-retainer <base directory> "
                     "<retain directory> <process> <tag> <period in ms> "
                     "[<age bound in ns>]\n";
        return EXIT_USAGE;
    }
    return run(args);
}
