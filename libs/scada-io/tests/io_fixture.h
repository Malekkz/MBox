#ifndef SCADA_IO_TESTS_IO_FIXTURE_H
#define SCADA_IO_TESTS_IO_FIXTURE_H

// Trees of `io` channels for libscada-io's tests, compiled by the driver
// framework's compile step with the I/O HAL (#107, D-305).

#include "compile_fixture.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"
#include "scada/io/io_hal.h"

#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace scada::io::test {

// A clock the test moves.
class TestClock final : public driver::Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return now_ns;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return now_ns;
    }
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::int64_t now_ns = 1'000'000'000;
};

// One `io` channel `c1` with `channel_keys` (the inside of its map) and
// one device `d1` whose points are `points` (YAML list items indented by
// ten spaces), and `outputs` (a top-level list, or empty).
inline std::string io_tree(std::string_view channel_keys,
                           std::string_view points,
                           std::string_view outputs = {}) {
    std::string text =
        "channels:\n"
        "  - protocol: io\n"
        "    file: drivers/io/c1.yaml\n"
        "    channel: { name: c1, ";
    text += channel_keys;
    text +=
        " }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        points:\n";
    text += points;
    if (!outputs.empty()) {
        text += "outputs:\n";
        text += outputs;
    }
    return text;
}

struct IoCompiled {
    Status status;
    driver::CompiledConfig config;
    std::string errors;
    std::string warnings;
};

// `scan_period_ns`, if given: the file's `process_settings.scan_period`,
// as the loader resolved it (CS 13.3; D-317). `check`: the check mode's
// compile (stage 7), with its HAL (IoHal::CHECK).
inline IoCompiled compile_io(
    const std::string& yaml,
    std::optional<std::int64_t> scan_period_ns = std::nullopt,
    bool check = false) {
    IoCompiled out;
    std::optional<conf::ExpandedConfig> file = driver::test::expanded_of(yaml);
    if (!file) {
        out.status = {StatusCode::INVALID_ARGUMENT, "no fixture"};
        return out;
    }
    if (scan_period_ns) {
        file->process_settings.scan_period_ns = scan_period_ns;
    }
    const TestClock clock;
    const IoHal run_hal(clock);
    const IoHal check_hal(clock, IoHal::CHECK);
    const IoHal& hal = check ? check_hal : run_hal;
    conf::Diagnostics diagnostics;
    out.status = driver::compile_config(driver::CompileSource{.file = &*file},
                                        hal, out.config, diagnostics);
    conf::Report report;
    diagnostics.move_into(report);
    std::ostringstream errors;
    for (const conf::Diagnostic& each : report.errors) {
        errors << conf::format(each) << "\n";
    }
    std::ostringstream warnings;
    for (const conf::Diagnostic& each : report.warnings) {
        warnings << conf::format(each) << "\n";
    }
    out.errors = errors.str();
    out.warnings = warnings.str();
    return out;
}

}  // namespace scada::io::test

#endif  // SCADA_IO_TESTS_IO_FIXTURE_H
