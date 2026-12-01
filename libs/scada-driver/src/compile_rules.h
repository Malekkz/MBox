#ifndef SCADA_DRIVER_SRC_COMPILE_RULES_H
#define SCADA_DRIVER_SRC_COMPILE_RULES_H

// The compile step's rules pass (configuration schemas 4.7 to 4.9, 5.3 to
// 5.5; D-185): after the protocol's `configure` has set each point's raw
// kind and width, the point rules that sample processing applies, and the
// tag type they give.

#include "compile_reader.h"
#include "scada/conf/node.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/zone_table.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace scada::driver::detail {

// What the rules pass keeps across the devices of one compile.
struct RulesContext {
    // The zones of `device_time` (CS 4.6): asked of `source` once per name,
    // read or not, and owned by the compiled configuration (`owned`).
    const ZoneSource* source = nullptr;
    std::vector<std::unique_ptr<ZoneTable>>* owned = nullptr;
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::map<std::string, const ZoneTable*, std::less<>> by_name{};
    // A zone that could not be read, with why: refused again at each
    // device that names it, not asked again.
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::map<std::string, std::string, std::less<>> unreadable{};
    // The work of matching `applies_to` name patterns, counted as
    // validation counts it (D-120), and its limit.
    std::uint64_t pattern_work = 0;
    std::uint64_t max_pattern_work = 0;
    bool over_budget = false;
};

// Compiles the rules of every point of `device`, whose node is `node`, in
// the order of the file, then its device-level rules (`identify`,
// `restart_indication`, `health`, `device_time`). A refusal goes to
// `reader`.
void compile_device_rules(Reader& reader, conf::NodeId node,
                          CompiledDevice& device, RulesContext& context);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMPILE_RULES_H
