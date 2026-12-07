#ifndef SCADA_DRIVER_TESTS_HAL_FIXTURE_H
#define SCADA_DRIVER_TESTS_HAL_FIXTURE_H

// The test HAL's compiled channels, shared by the HAL and scan tests
// (#287, D-251, D-252).

#include "compile_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"

#include <optional>
#include <string>

namespace scada::driver::test {

// One channel of the test HAL: input `button` on line 3, output `lamp` on
// line 5 whose `at_start` is `at_start`, with an output `lamp_cmd` that
// is safe `off`.
inline std::string io_tree(const std::string& at_start) {
    std::string address = "{ line: 5, direction: output";
    if (!at_start.empty()) {
        address += ", at_start: " + at_start;
    }
    address += " }";
    return one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: " +
               address + " }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true }\n";
}

struct HalCompiled {
    Status status;
    CompiledConfig config;
    std::string errors;
};

inline HalCompiled compile_with(const Hal& hal, const std::string& yaml) {
    HalCompiled out;
    const std::optional<conf::ExpandedConfig> file = expanded_of(yaml);
    if (!file) {
        out.status = {StatusCode::INVALID_ARGUMENT, "no fixture"};
        return out;
    }
    conf::Diagnostics errors;
    out.status =
        compile_config(CompileSource{.file = &*file}, hal, out.config, errors);
    out.errors = joined(lines_of(errors));
    return out;
}

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_HAL_FIXTURE_H
