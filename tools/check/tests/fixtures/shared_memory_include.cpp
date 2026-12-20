// The shared-memory helpers outside the two places section 9 allows.

#include "scada/common/shared_memory.h"  // expect: scada-shared-memory

namespace fixture {

// clang-format off
#   include   <scada/common/shared_memory.h>  // expect: scada-shared-memory
// clang-format on

}  // namespace fixture
