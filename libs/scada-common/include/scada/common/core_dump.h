#ifndef SCADA_COMMON_CORE_DUMP_H
#define SCADA_COMMON_CORE_DUMP_H

// Core dumps of a child that scada-conf runs under its limits (configuration
// schemas 13.1; D-418). The CPU limit ends such a child with SIGXCPU, whose
// default action dumps core. RLIMIT_CORE 0 stops a core file, but the kernel
// ignores it for a `core_pattern` that pipes to a helper, which would then
// start for every check past its CPU limit.

#include "scada/common/status.h"

namespace scada {

// Makes the calling process non-dumpable (PR_SET_DUMPABLE 0): no core file
// and no `core_pattern` helper, whatever ends it. execve resets the flag,
// so a program calls this itself, on its main thread before any other
// thread exists, first in the mode that runs as such a child, and exits
// with an error if it fails: such a child reads no input before. IO_ERROR
// if the kernel refuses, with errno as it set it.
[[nodiscard]] Status forbid_core_dump() noexcept;

}  // namespace scada

#endif  // SCADA_COMMON_CORE_DUMP_H
