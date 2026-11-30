#ifndef SCADA_DRIVER_SRC_COMPILE_RULES_H
#define SCADA_DRIVER_SRC_COMPILE_RULES_H

// The compile step's rules pass (configuration schemas 4.7 to 4.9, 5.3 to
// 5.5; D-185): after the protocol's `configure` has set each point's raw
// kind and width, the point rules that sample processing applies, and the
// tag type they give.

#include "compile_reader.h"
#include "scada/conf/node.h"
#include "scada/driver/compiled.h"

namespace scada::driver::detail {

// Compiles the rules of every point of `device`, whose node is `node`, in
// the order of the file. A refusal goes to `reader`.
void compile_device_rules(Reader& reader, conf::NodeId node,
                          CompiledDevice& device);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMPILE_RULES_H
