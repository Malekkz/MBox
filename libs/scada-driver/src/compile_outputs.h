#ifndef SCADA_DRIVER_SRC_COMPILE_OUTPUTS_H
#define SCADA_DRIVER_SRC_COMPILE_OUTPUTS_H

// The compile step's outputs (configuration schemas 7.1, 7.2, 13.3; driver
// interface contract 8; D-185, slice 8a-2c-1): each output of the file is
// placed on its target point before the protocol's `configure`, which
// compiles its lists of writes (D-180), and its command data is compiled
// after it.

#include "binding.h"
#include "compile_reader.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace scada::driver::detail {

// Where an output of the file stands in the compiled configuration: its
// node, the item's index in `outputs` (which indexes the authority and
// fail-safe tables), and its place in `out`.
struct OutputPlace {
    conf::NodeId node = 0;
    std::size_t item = 0;
    std::size_t channel = 0;
    std::size_t device = 0;
    std::size_t output = 0;
};

// Before `configure`: each item of the file's `outputs`, in its order,
// becomes a CompiledOutput of its target's device, with its target point,
// `kind`, `on_only`, control model and `select_timeout`. A target that is
// no point of this file, or that another output already has (CF-703), is
// refused at `target`; nothing refused reaches `configure` (the caller
// stops when `reader` refused).
std::vector<OutputPlace> place_outputs(Reader& reader, conf::NodeId root,
                                       CompiledConfig& out);

// After `configure`: the command data of each placed output: its raw
// width, `limits`, `feedback`, the area authority of `authority` and the
// fail-safe data of `fail_safe` (CS 13.3), both of which must pair with
// `outputs` by name, with `refresh` and the orders of `safe_state` and
// `limits.release`. A target or a value the contract refuses is refused
// again at its place (a second line behind validation); an action whose
// order cannot be sent is CF-643. A target whose value list `protocol`
// cannot write (`Binding::writable_shape`, `check_writable_outputs`) is
// CF-641 at `target` (the review of 8a-4, Q3).
void compile_outputs(Reader& reader, std::span<const OutputPlace> places,
                     std::span<const conf::OutputAuthority> authority,
                     std::span<const conf::FailSafeActions> fail_safe,
                     const Binding& binding, CompiledConfig& out);

// The tag value a read of `raw` gives `point` (contract 5): a `{ raw }`
// safe or release pattern is written as it stands, so the tag shows what
// reading it back would show. Processed on a state of its own. None for a
// STRING point, whose text would point into that state (#415); the compile
// treats such an order as one that cannot be sent.
std::optional<TagValue> read_back_value(const CompiledPoint& point,
                                        const RawValue& raw);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMPILE_OUTPUTS_H
