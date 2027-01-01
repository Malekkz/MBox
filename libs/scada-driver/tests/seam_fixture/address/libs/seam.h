// A fixture of scada-driver-test-only-seam-address (#685): a source outside
// every tests/ directory of its tree that takes the seam's address, with no
// call.
#ifndef SEAM_FIXTURE_ADDRESS_SEAM_H
#define SEAM_FIXTURE_ADDRESS_SEAM_H

struct Host {
    void start_helpers_for_tests(int start) noexcept { (void)start; }
};

inline constexpr auto SEAM = &Host::start_helpers_for_tests;

#endif  // SEAM_FIXTURE_ADDRESS_SEAM_H
