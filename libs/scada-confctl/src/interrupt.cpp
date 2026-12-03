// A Ctrl-C, SIGTERM or SIGHUP while a config command observes an apply
// (decision D-210).

#include "scada/confctl/interrupt.h"

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>

#include <array>
#include <atomic>
#include <cstddef>

namespace scada::confctl {

namespace {

// The process-wide flag of an interruption: a signal's disposition is a
// resource of the whole process, so the flag that its handler sets is too.
// A lock-free atomic is the one thing a handler may touch.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): set by a signal handler, which can reach nothing else
constinit std::atomic<bool> config_interrupted{false};
static_assert(std::atomic<bool>::is_always_lock_free);

// The signals that interrupt a config command: Ctrl-C, a stop of the
// service manager or of `kill`, and the hang-up of the terminal (an ssh
// connection that drops; the review of PR 262).
constexpr std::array<int, InterruptGuard::SIGNAL_COUNT> SIGNALS = {
    SIGINT, SIGTERM, SIGHUP};

// The dispositions to restore, one per signal of SIGNALS.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): process-wide, as the dispositions are
std::array<struct sigaction, InterruptGuard::SIGNAL_COUNT> saved{};

extern "C" void on_interrupt(int /*signal*/) {
    config_interrupted.store(true, std::memory_order_relaxed);
}

}  // namespace

InterruptGuard::InterruptGuard() noexcept {
    config_interrupted.store(false, std::memory_order_relaxed);
    struct sigaction action {};
    action.sa_handler = on_interrupt;
    static_cast<void>(::sigemptyset(&action.sa_mask));
    // No SA_RESTART: a wait in progress returns early.
    action.sa_flags = 0;
    bool every = true;
    for (std::size_t i = 0; i < SIGNAL_COUNT; ++i) {
        restore_.at(i) = ::sigaction(SIGNALS.at(i), &action, &saved.at(i)) == 0;
        every = every && restore_.at(i);
    }
    installed_ = every;
}

InterruptGuard::~InterruptGuard() {
    for (std::size_t i = 0; i < SIGNAL_COUNT; ++i) {
        if (restore_.at(i)) {
            static_cast<void>(
                ::sigaction(SIGNALS.at(i), &saved.at(i), nullptr));
        }
    }
}

const std::atomic<bool>& InterruptGuard::flag() noexcept {
    return config_interrupted;
}

}  // namespace scada::confctl
