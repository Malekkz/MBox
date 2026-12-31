// A fixture of scada-driver-test-only-seam-call (#685): a source outside
// every tests/ directory of its tree, which itself lies under tests/, that
// calls the seam.
#ifndef SEAM_FIXTURE_CALL_SEAM_H
#define SEAM_FIXTURE_CALL_SEAM_H

struct Host {
    void start_helpers_for_tests(int start) noexcept { (void)start; }
};

inline void use(Host& host) noexcept {
    host.start_helpers_for_tests(0);
}

#endif  // SEAM_FIXTURE_CALL_SEAM_H
