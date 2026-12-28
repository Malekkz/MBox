#ifndef SCADA_IO_SRC_DESCRIBE_H
#define SCADA_IO_SRC_DESCRIBE_H

// The compile of the `io` keys (configuration schemas contract annex B,
// 0.26), for `IoHal::describe_channels`. Internal to libscada-io.

#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"

namespace scada::io::detail {

// Fills `out`'s bindings, raw kinds, outputs' `at_start` and lists, and
// `not_run` of the channels whose backend this build has not; gives the
// codes of B.5 into `errors`; `checking`, the check mode's (stage 7), also
// CF-671 for each output on a `gpio` or `iio` channel. May throw
// std::bad_alloc. INVALID_ARGUMENT when an error was given.
[[nodiscard]] Status describe(const driver::DriverConfig& config,
                              driver::CompiledConfig& out,
                              driver::ConfigErrors& errors, bool checking);

}  // namespace scada::io::detail

#endif  // SCADA_IO_SRC_DESCRIBE_H
