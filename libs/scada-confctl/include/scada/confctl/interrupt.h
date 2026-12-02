#ifndef SCADA_CONFCTL_INTERRUPT_H
#define SCADA_CONFCTL_INTERRUPT_H

// A Ctrl-C (SIGINT), a SIGTERM or a SIGHUP (the terminal hung up, as when
// an ssh connection drops; the review of PR 262) while a config command
// observes an apply
// (configuration schemas 13.5; the review of slice 102d, Q1; the review of
// PR 258): the observation ends at once and records `incomplete`, and the
// command then releases its locks and exits. Decision D-210.

#include <array>
#include <atomic>
#include <cstddef>

namespace scada::confctl {

// While it lives, SIGINT, SIGTERM and SIGHUP set a process-wide flag instead of
// ending the process; the previous dispositions come back when it goes.
// The handlers are installed without SA_RESTART, so a wait in progress
// returns early. One at a time; not real-time.
class InterruptGuard {
public:
    // SIGINT, SIGTERM and SIGHUP.
    static constexpr std::size_t SIGNAL_COUNT = 3;

    InterruptGuard() noexcept;
    ~InterruptGuard();
    InterruptGuard(const InterruptGuard&) = delete;
    InterruptGuard& operator=(const InterruptGuard&) = delete;
    InterruptGuard(InterruptGuard&&) = delete;
    InterruptGuard& operator=(InterruptGuard&&) = delete;

    // The flag the handlers set, false when the guard was made; for
    // `ObserveSetup::stop`.
    [[nodiscard]] static const std::atomic<bool>& flag() noexcept;
    // Whether every handler was installed.
    [[nodiscard]] bool installed() const noexcept { return installed_; }

private:
    bool installed_ = false;
    std::array<bool, SIGNAL_COUNT> restore_{};
};

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_INTERRUPT_H
