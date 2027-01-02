#ifndef SCADA_CONF_SRC_OUTPUT_RULES_H
#define SCADA_CONF_SRC_OUTPUT_RULES_H

// Stage 5 on areas, outputs and their safe states (configuration schemas
// contract 7.1 to 7.4 and 10.7; decision D-124, slice 7e-1 of #100).

#include "scada/conf/defaults.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/references.h"
#include "tag_names.h"
#include "tree_reader.h"

#include <span>
#include <string_view>

namespace scada::conf {

// Checks the outputs of `files` against their targets, and the areas.
// Adds to `diagnostics`:
// - CF-702 for a target that is not a point's own tag with `access: rw` or
//   `wo` and a value type other than STRING, at the `target`;
// - CF-703 for a target of a second output, at its `target`;
// - CF-705 for a `refresh`, or a `safe_state`, `on_shutdown`,
//   `on_control_loss` or `on_generation_change` other than `hold`, on an
//   output whose target is `dangerous`;
// - CF-706 for a `refresh` on an output whose target is `storage: nvm`;
// - CF-709 for an output with neither `feedback` nor `no_feedback`, and
//   CF-710 for one without `safe_state` whose target is not dangerous;
// - CF-711 for an output of a kind other than `setpoint` without
//   `interlocks`; an empty list is accepted without a warning (D-365);
// - CF-714 for `refresh` on a kind other than `setpoint` or with `sbo`, and
//   for `release` in a fail-safe key without `limits.release`;
// - CF-718 for `local_blocks_auto` without `local_panel`, or a
//   `local_panel.input` that is not a BOOL tag a driver reads;
// - CF-719 for a `step`, `pulse` or `trigger` output whose `safe_state` or
//   fail-safe key is not `hold`; CF-720 for a `duration` on a `pulse`;
// - CF-722 for `safe` in a fail-safe key written with `safe_state: hold`;
//   CF-723 for `release` in a fail-safe key of a kind other than
//   `setpoint`;
// - warning CW-701 for an area no `area` key names;
// - warning CW-721 for a remote switching output (a `single` or `double`
//   output on a protocol driver, not dangerous, with `safe_state` `off` or
//   `on`) whose written `on_control_loss` holds.
// The checks that read a target are not made when `tags` is not complete
// (CF-1001).
void check_output_rules(const TagNames& tags, const ExpandedTree& tree,
                        std::span<const CheckedFile> files,
                        Diagnostics& diagnostics);

// The fail-safe actions of an output by default (7.2, 7.4; ruling Q7 of
// D-124), for each key it does not write: constant texts.
struct FailSafeDefaults {
    std::string_view on_shutdown;
    std::string_view on_control_loss;     // the action
    std::string_view control_loss_after;  // empty for `hold`
    std::string_view on_generation_change;
};

// The defaults of an output of `kind` whose target is on a channel of
// `protocol`, `dangerous` or not, with `safe_state` (a scalar's text, empty
// for a map or none): a dangerous output and a `step`, `pulse` or `trigger`
// hold in every key, on every protocol; an `io` output goes safe on an
// orderly stop and at once on control lost; a remote switching output (a
// `single` or `double` on a protocol driver with `safe_state` `off` or `on`)
// holds on a stop and goes safe 30 s after control lost; any other holds.
// Every check reads the defaults from here; the expanded outputs of #102
// write them, and `scada-io` derives none itself.
[[nodiscard]] FailSafeDefaults fail_safe_defaults(std::string_view kind,
                                                  std::string_view protocol,
                                                  bool dangerous,
                                                  std::string_view safe_state);

// The fail-safe actions of an output, each as written or its default (7.2,
// 7.4; ruling Q7 of D-124): what the writer of the target does on an
// orderly stop, on control lost and on a generation change.
struct FailSafe {
    std::string_view on_shutdown;
    bool shutdown_given = false;
    std::string_view on_control_loss;
    bool loss_given = false;
    // The delay of `on_control_loss`: its `after` as written; empty when its
    // action is written without one (CF-714 for an action that is not
    // `hold`); else the default's, empty for `hold`.
    std::string_view on_control_loss_after;
    std::string_view on_generation_change;
    bool generation_given = false;
    // The first interval of the repeats of a fail-safe write and the
    // refusals after which they stop (7.2; driver interface 8.13.4), each
    // as written or its default.
    std::string_view failsafe_retry;
    std::string_view failsafe_max_refusals;
    // The fail-safe latch of control lost (7.2; D-401), each as written or
    // its default: `latch_after` defaults to LATCH_AFTER_DEFAULT when the
    // control-loss action is `safe` or `release`, else to 0 (off).
    std::string_view latch_after;
    bool latch_after_given = false;
    std::string_view latch_window;
    std::string_view latch_clear_after;
};

// The defaults of `failsafe_retry` and `failsafe_max_refusals` (7.2).
inline constexpr std::string_view FAILSAFE_RETRY_DEFAULT =
    defaults::FAILSAFE_RETRY;
inline constexpr std::string_view FAILSAFE_MAX_REFUSALS_DEFAULT =
    defaults::FAILSAFE_MAX_REFUSALS;
// The defaults of the fail-safe latch of control lost (7.2; D-401).
inline constexpr std::string_view LATCH_AFTER_DEFAULT = defaults::LATCH_AFTER;
inline constexpr std::string_view LATCH_WINDOW_DEFAULT = defaults::LATCH_WINDOW;
inline constexpr std::string_view LATCH_CLEAR_AFTER_DEFAULT =
    defaults::LATCH_CLEAR_AFTER;

// The fail-safe actions of the output at `output` of `reader`'s document,
// whose target is on a channel of `protocol` (empty when it names no tag)
// and is `dangerous` or not: each key as written, else its default from
// `fail_safe_defaults`. The views point into that document or are constant
// texts. The one place that resolves them: the checks of 7.4 and the
// `<output>.failsafe` tag of 12.5 both read them from here (#203).
[[nodiscard]] FailSafe fail_safe_actions(const detail::Reader& reader,
                                         NodeId output,
                                         std::string_view protocol,
                                         bool dangerous);

// True if an action of `fail_safe` is `safe` or `release`: the output then
// has a `<output>.failsafe` tag (12.5).
[[nodiscard]] bool has_failsafe_action(const FailSafe& fail_safe);

// True if the control-loss action of `fail_safe` is `safe` or `release`:
// its `<output>.failsafe` tag is then retained, so that the fail-safe latch
// it carries outlives a restart (12.5; D-401). It depends on the action,
// not on `latch_after`, so that turning the latch on or off does not change
// the tag set.
[[nodiscard]] bool retains_failsafe(const FailSafe& fail_safe);

}  // namespace scada::conf

#endif  // SCADA_CONF_SRC_OUTPUT_RULES_H
