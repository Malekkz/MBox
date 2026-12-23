#ifndef SCADA_TAG_TESTING_H
#define SCADA_TAG_TESTING_H

// Test seams of libscada-tag that a test program outside the library needs
// on a context of the C interface. Never called by an installed program.

#include "scada/tag/scada_tag.h"

#include <cstdint>

namespace scada::tag::testing {

// Tests only (decision D-331): the clock check of `ctx` is due at once and
// then every `interval_ns` (above 0; otherwise once a minute again), so that
// a test can keep it due while it shows that scada_tag_notify_wake never
// runs it. Nothing for a NULL `ctx`.
void set_clock_check_interval(scada_ctx* ctx,
                              std::int64_t interval_ns) noexcept;

}  // namespace scada::tag::testing

#endif  // SCADA_TAG_TESTING_H
