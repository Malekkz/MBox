// A fixture of scada-io-test-only-seam-call (D-415): a source outside every
// tests/ directory of its tree, which itself lies under tests/, that calls
// IoHal's test-only descriptor limit.
#ifndef SCADA_IO_SEAM_FIXTURE_H
#define SCADA_IO_SEAM_FIXTURE_H

struct Hal {
    void limit_files_for_test(int limit) noexcept { (void)limit; }
};

inline void use(Hal& hal) noexcept {
    hal.limit_files_for_test(1);
}

#endif  // SCADA_IO_SEAM_FIXTURE_H
