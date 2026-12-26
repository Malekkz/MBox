#ifndef SCADA_DRIVER_SRC_LAST_SERVED_H
#define SCADA_DRIVER_SRC_LAST_SERVED_H

// The outputs left without a writer between two lives of the process
// (driver interface contract 13.5; #107, D-355). The configuration recorded
// as last served (`running_config.h`) is compared with the one loaded at the
// start: an output it served with `on_shutdown: hold`, which the loaded one
// does not serve, was left at its level, and nothing controls it now. On the
// loader thread, before the record is replaced.

#include "scada/confstore/store.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"

#include <string>
#include <string_view>
#include <vector>

namespace scada::driver::detail {

struct LastServed {
    // The names of those outputs.
    std::vector<std::string> uncontrolled;
    // Why the recorded configuration could not be loaded, so that nothing is
    // known; empty when it was compared, or when there is no usable record.
    std::string not_compared;
};

// Compares the record in `running_dir` with `now`. A record that is missing
// or cannot be trusted gives nothing. Never throws; memory that cannot be
// had is a reason of `not_compared`.
[[nodiscard]] LastServed compare_last_served(const confstore::Store& store,
                                             std::string_view process,
                                             const std::string& running_dir,
                                             const CompiledConfig& now,
                                             const Hal& hal,
                                             const ZoneSource& zones) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_LAST_SERVED_H
