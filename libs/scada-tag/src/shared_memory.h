#ifndef SCADA_TAG_SHARED_MEMORY_H
#define SCADA_TAG_SHARED_MEMORY_H

// The reviewed helpers that place contract structures on mapped memory and
// access the fields that change while other processes read them (coding
// standard, sections 5 and 9). They live in libscada-common
// (`scada/common/shared_memory.h`, D-309), shared with libscada-io's
// simulator state; this library names them here, as it did when they were
// its own. No other code in this library casts mapped bytes, and no code
// outside this library reads the tag database's mappings.

#include "layout.h"

#include "scada/common/shared_memory.h"

namespace scada::tag {

using scada::compare_exchange_shared;
using scada::copy_from;
using scada::copy_to;
using scada::fence_acquire;
using scada::fence_release;
using scada::fetch_add_shared;
using scada::fits;
using scada::load_shared;
using scada::shared_at;
using scada::store_shared;
using scada::text_at;

}  // namespace scada::tag

#endif  // SCADA_TAG_SHARED_MEMORY_H
