#ifndef SCADA_TEST_COMPACTION_H
#define SCADA_TEST_COMPACTION_H

// The kernel setting under which the zero-fault tests' bound holds (#557,
// D-357): with vm.compact_unevictable_allowed at 1, compaction moves locked
// pages, and the next touch of a moved page is a minor fault. The tests
// keep their bound of 0 wherever they run; the pipeline sets the setting to
// 0 and requires it.

#include <string>

namespace scada::test {

// The first line of /proc/sys/vm/compact_unevictable_allowed, or "missing"
// if it cannot be read. Read only.
[[nodiscard]] std::string unevictable_compaction_setting();

// "vm.compact_unevictable_allowed=<setting> (D-357)", for a failure message
// of a zero-fault test.
[[nodiscard]] std::string unevictable_compaction_note();

// Empty if a zero-fault test may run. Otherwise why it fails at once: the
// environment has SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION=1 (the pipeline's
// hosted runners, which set the setting to 0) and the setting does not read
// 0, a missing file included. Never a reason to skip.
[[nodiscard]] std::string unevictable_compaction_refusal();

}  // namespace scada::test

#endif  // SCADA_TEST_COMPACTION_H
