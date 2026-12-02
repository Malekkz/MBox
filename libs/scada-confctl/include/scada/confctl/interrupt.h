#ifndef SCADA_CONFCTL_INTERRUPT_H
#define SCADA_CONFCTL_INTERRUPT_H

// A Ctrl-C (SIGINT) or a SIGTERM while a config command observes an apply
// (configuration schemas 13.5; the review of slice 102d, Q1; the review of
// PR 258): the observation ends at once and records `incomplete`, and the
// command then releases its locks and exits. Decision D-210.

#include <atomic>

namespace scada::confctl {

// While it lives, SIGINT and SIGTERM set a process-wide flag instead of
// ending the process; the previous dispositions come back when it goes.
// The handlers are installed without SA_RESTART, so a wait in progress
// returns early. One at a time; not real-time.
class InterruptGuard {
public:
    InterruptGuard() noexcept;
    ~InterruptGuard();
    InterruptGuard(const InterruptGuard&) = delete;
    InterruptGuard& operator=(const InterruptGuard&) = delete;
    InterruptGuard(InterruptGuard&&) = delete;
    InterruptGuard& operator=(InterruptGuard&&) = delete;

    // The flag the handlers set, false when the guard was made; for
    // `ObserveSetup::stop`.
    [[nodiscard]] static const std::atomic<bool>& flag() noexcept;
    // Whether both handlers were installed.
    [[nodiscard]] bool installed() const noexcept { return installed_; }

private:
    bool installed_ = false;
    bool restore_interrupt_ = false;
    bool restore_terminate_ = false;
};

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_INTERRUPT_H
