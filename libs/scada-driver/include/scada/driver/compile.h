#ifndef SCADA_DRIVER_COMPILE_H
#define SCADA_DRIVER_COMPILE_H

// The compile step (driver interface contract 2.1, 3.1, 10, 17; decision
// D-185): the expanded file of the driver's process (configuration schemas
// contract 13.3) to the CompiledConfig the workers and the command thread
// run. Review by a person: the outputs, their select model and their
// fail-safe actions are what the driver acts on.
//
// The framework compiles the common keys of every channel, device, point,
// bit and output, each default taken from `scada/conf/defaults.h`; the
// protocol's `configure` compiles its binding of the same objects, then its
// `plan` groups each device's points into requests. The same function runs
// at start and in the check mode (`--check`), so that a file the check
// accepted is never refused at run time by the same build.
//
// Pure: no I/O, no thread, no clock. Allocates. Nothing compiled points into
// the file's Document, which the caller may free once this returns.

#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace scada::driver {

// What the compile reads. `file` is borrowed. `sources` (CS 12.3) comes
// beside the file until the load at start (8a-3) reads the file's own
// `sources` (CS 0.11); the outputs' area authority and the process settings
// of 0.11 are read by the slices that use them (8a-2c, 8a-3).
struct CompileSource {
    const conf::ExpandedConfig* file = nullptr;
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::string> sources{};
};

// The framework's own refusals (D-185), in the block CS 0.11 reserves for
// the driver framework (CF-641 to CF-649); the driver interface contract
// lists them.
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_VALUE = 641;
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_MISSING = 642;
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_FAIL_SAFE = 643;
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_TARGET = 644;

// Compiles `source` with `protocol` into `out`, built aside (the running
// configuration is never touched). OK: `out` is complete and every device
// is planned. INVALID_ARGUMENT: refused; `errors` says where and why, each
// placed as validation places it (`expanded_diagnostic`). A refusal of a
// file the check mode accepted is a fault of this build. RESOURCE_EXHAUSTED
// when memory runs out; nothing else is thrown or returned.
[[nodiscard]] Status compile_config(const CompileSource& source,
                                    const FrameProtocol& protocol,
                                    CompiledConfig& out,
                                    conf::Diagnostics& errors) noexcept;

// As above, and the file is freed as soon as the compile no longer reads
// it, before the devices are planned, so that the Document and the whole
// compiled configuration are never held at once (the memory of the check
// mode and of the start, D-185). `file` is freed whatever the outcome.
[[nodiscard]] Status compile_config(std::unique_ptr<conf::ExpandedConfig> file,
                                    const std::vector<std::string>& sources,
                                    const FrameProtocol& protocol,
                                    CompiledConfig& out,
                                    conf::Diagnostics& errors) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_COMPILE_H
