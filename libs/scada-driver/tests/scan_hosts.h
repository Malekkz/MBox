#ifndef SCADA_DRIVER_TESTS_SCAN_HOSTS_H
#define SCADA_DRIVER_TESTS_SCAN_HOSTS_H

// Scan hosts for tests (D-272): every scanned channel has a host, so a test
// that wants no control says so with NoControlHost, never with a null one.

#include "fail_safe.h"
#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scan_engine.h"
#include "sim_transport.h"

#include <bit>
#include <cstdint>

namespace scada::driver::test {

// Test only: no AUTO order passes check 6 again, the mode tag reads as an
// error (not AUTO, so control lost never starts) and every controller
// reads DOWN. A stop and a generation limit still act.
class NoControlHost final : public detail::ScanOrderHost {
public:
    SCADA_RT [[nodiscard]] bool auto_allowed(
        std::uint32_t /*device*/, std::uint32_t /*output*/) noexcept override {
        return false;
    }
    SCADA_RT void fail_safe_read(std::uint32_t /*device*/,
                                 std::uint32_t /*output*/, std::int64_t /*now*/,
                                 detail::FailSafeRead& out) noexcept override {
        out = detail::FailSafeRead{};
    }
};

// The one NoControlHost the tests share: it holds no state.
inline NoControlHost& no_control() {
    static NoControlHost host;
    return host;
}

// A clock the test moves; it starts at 1 s.
class StepClock final : public Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return now_ns_;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return now_ns_ + SimClock::REALTIME_OFFSET_NS;
    }
    void advance(std::int64_t by_ns) noexcept { now_ns_ += by_ns; }

private:
    static constexpr std::int64_t START_NS = 1'000'000'000;  // 1 s
    std::int64_t now_ns_ = START_NS;
};

// A host whose mode tag and controller the test sets.
class ControlHost final : public detail::ScanOrderHost {
public:
    SCADA_RT [[nodiscard]] bool auto_allowed(
        std::uint32_t /*device*/, std::uint32_t /*output*/) noexcept override {
        return allowed_;
    }
    SCADA_RT void fail_safe_read(std::uint32_t /*device*/,
                                 std::uint32_t /*output*/, std::int64_t /*now*/,
                                 detail::FailSafeRead& out) noexcept override {
        out.mode.code = SCADA_OK;
        out.mode.value.type = SCADA_TYPE_INT64;
        out.mode.value.quality = SCADA_QUALITY_GOOD;
        out.mode.value.value =
            std::bit_cast<std::uint64_t>(static_cast<std::int64_t>(
                automatic_ ? OutputMode::AUTO : OutputMode::MANUAL));
        out.control = control_;
        out.heartbeat_timeout_ns = heartbeat_timeout_ns_;
    }
    void set(bool automatic, detail::ControlRead control) noexcept {
        automatic_ = automatic;
        control_ = control;
    }
    void allow(bool allowed) noexcept { allowed_ = allowed; }
    // The owner's heartbeat timeout the host reports; 0: not known (D-276).
    void heartbeat_timeout(std::int64_t timeout_ns) noexcept {
        heartbeat_timeout_ns_ = timeout_ns;
    }

private:
    bool automatic_ = true;
    detail::ControlRead control_ = detail::ControlRead::UP;
    bool allowed_ = true;
    std::int64_t heartbeat_timeout_ns_ = 0;
};

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_SCAN_HOSTS_H
