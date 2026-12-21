#ifndef SCADA_COMMON_STACK_PREFAULT_H
#define SCADA_COMMON_STACK_PREFAULT_H

// The prefault of a real-time thread's stack (reference 4.3, "pre-faulted
// stacks"; #107, D-312).

#include <cstddef>

namespace scada {

// Touches `bytes` of the calling thread's stack below its current frame, so
// that those pages are faulted in, and under a process's MCL_ONFAULT lock
// locked, now rather than in a later cycle that reaches them. The caller
// leaves a margin: `bytes` plus the caller's own frames must fit in the
// thread's stack. Called once at a thread's start, before its first cycle,
// never from SCADA_RT code; makes no system call of its own beyond the
// page faults.
void prefault_stack(std::size_t bytes) noexcept;

}  // namespace scada

#endif  // SCADA_COMMON_STACK_PREFAULT_H
