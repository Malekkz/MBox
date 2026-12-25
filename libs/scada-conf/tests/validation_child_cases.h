#ifndef SCADA_CONF_TESTS_VALIDATION_CHILD_CASES_H
#define SCADA_CONF_TESTS_VALIDATION_CHILD_CASES_H

// The tree and the check user of the validation child's tests, in-process
// and with a real child. Invented names only.

#include "expand_cases.h"
#include "scada/common/result.h"
#include "scada/confchild/check_user.h"

#include <sys/types.h>

#include <optional>
#include <string>
#include <string_view>

namespace scada::conf {

inline constexpr uid_t NOBODY_UID = 65534;
inline constexpr gid_t NOBODY_GID = 65534;

// A database whose scada-check is nobody, as root.
class NobodyDirectory final : public confchild::UserDirectory {
public:
    [[nodiscard]] Result<std::optional<confchild::ChildUser>> user(
        std::string_view name) const override {
        if (name != confchild::CHECK_USER) {
            return std::optional<confchild::ChildUser>{};
        }
        return std::optional<confchild::ChildUser>{
            confchild::ChildUser{.uid = NOBODY_UID, .gid = NOBODY_GID}};
    }
    [[nodiscard]] Result<std::optional<gid_t>> group(
        std::string_view /*name*/) const override {
        return std::optional<gid_t>{};
    }
};

inline constexpr std::string_view METER =
    "template: meter_b\nprotocol: modbus\npoints:\n"
    "  - { name: c1, access: rw, storage: volatile, address: { table: coil, "
    "register: 10 } }\n";
inline constexpr std::string_view IO_TEMPLATE =
    "template: io_b\nprotocol: io\npoints:\n"
    "  - { name: lamp, access: rw, storage: volatile, address: { line: 1, "
    "direction: output, at_start: safe } }\n";
inline constexpr std::string_view IO_CHANNEL =
    "channel: { name: local, backend: gpio, chip: gpiochip0 }\n"
    "devices:\n  - { name: ps1.io, template: io_b }\n";
inline constexpr std::string_view OUTPUTS =
    "outputs:\n"
    "  - { name: ps1.a, area: ps1, kind: single, target: ps1.m1.c1, "
    "no_feedback: true, interlocks: [], safe_state: off }\n"
    "  - { name: ps1.e, area: ps1, kind: single, target: ps1.io.lamp, "
    "no_feedback: true, interlocks: [], safe_state: off }\n";

// A tree of two processes with an output each, in one area. Areas ps2 and
// ps3 are used by nothing, so the tree is accepted with two warnings
// (CW-701), which the command-line tests count.
inline Files valid_tree() {
    return {
        {"system.yaml", std::string(SYSTEM)},
        {"areas.yaml",
         "areas:\n  ps1: { description: Station }\n"
         "  ps2: { description: Spare }\n"
         "  ps3: { description: Spare }\n"},
        {"templates/meter_b.yaml", std::string(METER)},
        {"drivers/modbus/line1.yaml",
         channel("  - name: ps1.m1\n    template: meter_b\n    unit_id: 1\n")},
        {"templates/io_b.yaml", std::string(IO_TEMPLATE)},
        {"drivers/io/local.yaml", std::string(IO_CHANNEL)},
        {"outputs/ps1.yaml", std::string(OUTPUTS)},
    };
}

}  // namespace scada::conf

#endif  // SCADA_CONF_TESTS_VALIDATION_CHILD_CASES_H
