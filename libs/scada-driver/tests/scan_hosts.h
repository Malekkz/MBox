#ifndef SCADA_DRIVER_TESTS_SCAN_HOSTS_H
#define SCADA_DRIVER_TESTS_SCAN_HOSTS_H

// Scan hosts for tests (D-272): every scanned channel has a host, so a test
// that wants no control says so with NoControlHost, never with a null one.

#include "scada/common/realtime.h"
#include "scan_engine.h"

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

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_SCAN_HOSTS_H
