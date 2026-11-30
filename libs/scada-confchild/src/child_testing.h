#ifndef SCADA_CONFCHILD_SRC_CHILD_TESTING_H
#define SCADA_CONFCHILD_SRC_CHILD_TESTING_H

// For the tests of libscada-confchild only: run_child with faults put into
// the child between fork and exec, so that a test shows each backup check
// catching a step that was skipped, and the parent's deadline catching a
// child that never reaches exec. Not installed; nothing else calls it.

#include "scada/common/result.h"
#include "scada/confchild/child.h"

namespace scada::confchild::testing {

struct Faults {
    // The child waits forever just before exec.
    bool hang_before_exec = false;
    // Steps of the drop not done.
    bool skip_groups = false;
    bool skip_gid = false;
    bool skip_uid = false;
    // setresuid(uid, uid, -1) instead of setuid(uid): the saved uid stays.
    bool keep_saved_uid = false;
    // Checks of the verification not done.
    bool skip_capability_sets = false;
    bool skip_ambient = false;
};

[[nodiscard]] Result<ChildOutcome> run_child_with_faults(
    const ChildSpec& spec, const ChildTarget& target, const Faults& faults);

}  // namespace scada::confchild::testing

#endif  // SCADA_CONFCHILD_SRC_CHILD_TESTING_H
