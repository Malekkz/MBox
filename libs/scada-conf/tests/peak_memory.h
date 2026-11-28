// The peak resident memory of the test process, for the memory tests. The
// peak is the whole process's, so each memory test is an executable of its
// own.

#pragma once

#include <sys/resource.h>

#include <cstdint>

namespace scada::conf {

// The process's peak resident set in KiB, or -1 when it cannot be read.
inline std::int64_t peak_kib() {
    rusage usage{};
    if (::getrusage(RUSAGE_SELF, &usage) != 0) {
        return -1;
    }
    // KiB on Linux. glibc declares the field in a union of the C ABI.
    return usage.ru_maxrss;  // NOLINT(cppcoreguidelines-pro-type-union-access)
}

}  // namespace scada::conf
