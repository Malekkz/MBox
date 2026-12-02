// A Ctrl-C or SIGTERM while a config command observes an apply (decision
// D-210).

#include "scada/confctl/interrupt.h"

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>

#include <atomic>

namespace scada::confctl {

namespace {

// The process-wide flag of an interruption: a signal's disposition is a
// resource of the whole process, so the flag that its handler sets is too.
// A lock-free atomic is the one thing a handler may touch.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): set by a signal handler, which can reach nothing else
constinit std::atomic<bool> config_interrupted{false};
static_assert(std::atomic<bool>::is_always_lock_free);

// The dispositions to restore.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): process-wide, as the dispositions are
struct sigaction saved_interrupt {};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): process-wide, as the dispositions are
struct sigaction saved_terminate {};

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
    restore_interrupt_ = ::sigaction(SIGINT, &action, &saved_interrupt) == 0;
    restore_terminate_ = ::sigaction(SIGTERM, &action, &saved_terminate) == 0;
    installed_ = restore_interrupt_ && restore_terminate_;
}

InterruptGuard::~InterruptGuard() {
    if (restore_interrupt_) {
        static_cast<void>(::sigaction(SIGINT, &saved_interrupt, nullptr));
    }
    if (restore_terminate_) {
        static_cast<void>(::sigaction(SIGTERM, &saved_terminate, nullptr));
    }
}

const std::atomic<bool>& InterruptGuard::flag() noexcept {
    return config_interrupted;
}

}  // namespace scada::confctl
