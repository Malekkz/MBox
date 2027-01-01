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

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/zone_table.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace scada::driver {

// Where the compile finds the table of a time zone a device's
// `device_time` names (CS 4.6, `zone: local` with `tz`): the zone files are
// read by the caller, so that the compile stays pure. At start and in the
// check mode, the zone directory (`ZoneTable::build`); in tests, a fake.
class ZoneSource {
public:
    ZoneSource() = default;
    virtual ~ZoneSource() = default;
    ZoneSource(const ZoneSource&) = delete;
    ZoneSource& operator=(const ZoneSource&) = delete;
    ZoneSource(ZoneSource&&) = delete;
    ZoneSource& operator=(ZoneSource&&) = delete;

    // The table of the IANA zone `name`, or why there is none.
    [[nodiscard]] virtual Result<ZoneTable> zone(
        std::string_view name) const noexcept = 0;

    // True once a `zone` failed in a way that passes (UNAVAILABLE: a busy
    // directory, EIO, no memory or descriptors), so that the compile's
    // refusal is not the tree's: a driver's load retries it, a check exits
    // 2 (the lead's ruling on slice 9, Q6; D-213).
    [[nodiscard]] virtual bool transient_failure() const noexcept {
        return false;
    }
};

// What the compile reads. `file` is borrowed. `sources` (CS 12.3) comes
// beside the file until the load at start (8a-3) reads the file's own
// `sources` (CS 0.11); the outputs' area authority and the process settings
// of 0.11 are read by the slices that use them (8a-2c, 8a-3).
struct CompileSource {
    const conf::ExpandedConfig* file = nullptr;
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::string> sources{};
    // The zones of `device_time: { zone: local }`; none: such a device is
    // refused (CF-641 at its `tz`).
    const ZoneSource* zones = nullptr;
    // The work of matching health rules' `applies_to` name patterns in one
    // compile, counted as validation counts it (D-120): past it CF-113
    // refuses the file. Tests lower it.
    std::uint64_t health_pattern_work = conf::MAX_HEALTH_PATTERN_WORK;
};

// The framework's own refusals (D-185), in the block CS 0.11 reserves for
// the driver framework (CF-641 to CF-649); the driver interface contract
// lists them.
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_VALUE = 641;
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_MISSING = 642;
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_FAIL_SAFE = 643;
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_TARGET = 644;
// A channel whose stop budget exceeds STOP_BUDGET_LIMIT_NS (D-286).
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_STOP_BUDGET = 645;
// An output whose target has `invert: true` and an explicit write
// encoding (CS 4.7, A.5; #136 c69, D-363).
inline constexpr std::uint16_t FRAMEWORK_REFUSAL_INVERT_ENCODING = 646;
// CW-609 (CS 10.6; D-366): a device of a frame protocol that no request can
// probe without reading a side-effect or exclusive range (`probeable`,
// plan.h), given after the devices are planned, so at stage 7.
inline constexpr std::uint16_t FRAMEWORK_WARNING_NO_PROBE = 609;
// CW-641 (driver interface contract 6.5, 17.1; #136 D-8, D-383): an enabled
// device with `keepalive` whose plan has no keep-alive request, so none is
// ever sent.
inline constexpr std::uint16_t FRAMEWORK_WARNING_NO_KEEPALIVE = 641;
// CW-642 (driver interface contract 17.1; #136 C-10, D-385): a unit that an
// output's write list holds longer than the unit's shortest poll period or
// than its devices' `idle_timeout` or `keepalive`, given after the devices
// are planned, so at stage 7.
inline constexpr std::uint16_t FRAMEWORK_WARNING_WRITE_LIST = 642;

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
// The sources and zones are those of `settings`, whose own `file` must be
// null (INVALID_ARGUMENT otherwise).
[[nodiscard]] Status compile_config(std::unique_ptr<conf::ExpandedConfig> file,
                                    const CompileSource& settings,
                                    const FrameProtocol& protocol,
                                    CompiledConfig& out,
                                    conf::Diagnostics& errors) noexcept;

// As the two above, with a HAL's binding keys (driver interface contract
// 13.5, D-251): `describe_channels` takes the place of `configure`, every
// output line takes its value whole, and no device has planned requests
// (the scan reads every input point each cycle, 13.1).
[[nodiscard]] Status compile_config(const CompileSource& source, const Hal& hal,
                                    CompiledConfig& out,
                                    conf::Diagnostics& errors) noexcept;
[[nodiscard]] Status compile_config(std::unique_ptr<conf::ExpandedConfig> file,
                                    const CompileSource& settings,
                                    const Hal& hal, CompiledConfig& out,
                                    conf::Diagnostics& errors) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_COMPILE_H
