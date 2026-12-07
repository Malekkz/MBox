// The probe of conformance test 29 (driver interface contract 2.5, 13.3;
// #287, D-252): the scan loop of local I/O on this program's main thread,
// which the tracer follows, between the trace markers. 300 cycles of 1 ms
// on the test HAL, every 7th read failing. It prints one line:
// "cycles=N failures=F slow=S overruns=O". The slow-call count is
// indicative only: the tracer slows every call.

#include "scan_worker.h"

#include "hal_fixture.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/test/syscall_trace.h"
#include "scan_engine.h"
#include "test_hal.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>

namespace {

using scada::driver::CompiledConfig;
using scada::driver::DeviceStatus;
using scada::driver::HalChannelState;
using scada::driver::HalStatus;
using scada::driver::ProcessedSample;
using scada::driver::SystemClock;
using scada::driver::TagSink;
using scada::driver::detail::ScanChannel;
using scada::driver::detail::ScanEngine;
using scada::driver::detail::ScanWorker;
using scada::driver::test::compile_with;
using scada::driver::test::HalCompiled;
using scada::driver::test::io_tree;
using scada::driver::test::TestHal;
using scada::driver::test::TestLines;

constexpr std::uint64_t CYCLES = 300;
constexpr std::uint64_t FAILING_EVERY = 7;
constexpr std::int64_t PERIOD_NS = 1'000'000;

// Writes nothing: the scan's own calls, not a sink's.
class NullTags final : public TagSink {
public:
    void write_point(std::uint32_t /*device*/, std::uint32_t /*point*/,
                     const ProcessedSample& /*sample*/) noexcept override {}
    void device_state(std::uint32_t /*device*/,
                      DeviceStatus /*state*/) noexcept override {}
};

}  // namespace

int main() {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, io_tree("hold"));
    if (!compiled.status.ok()) {
        (void)std::fprintf(stderr, "compile: %s\n", compiled.errors.c_str());
        return 1;
    }
    std::unique_ptr<HalChannelState> state;
    if (hal.open_channel(compiled.config.channels.at(0), state) !=
        HalStatus::OK) {
        return 1;
    }
    const SystemClock clock;
    NullTags tags;
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .state = state.get(),
                    .tags = &tags}};
    auto made = ScanEngine::create(hal, channels, clock);
    if (!made.ok()) {
        return 1;
    }
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    ScanWorker worker(*engine, PERIOD_NS, 0);
    std::uint64_t reads = 0;
    lines.before_read = [&] {
        ++reads;
        lines.lines[3].level = (reads % 2) == 0;
        if (reads % FAILING_EVERY == 0) {
            lines.failing_reads = 1;
        }
        if (reads >= CYCLES) {
            worker.request_stop();
        }
    };
    scada::test::mark_trace_begin();
    worker.run();
    scada::test::mark_trace_end();
    const auto counts = engine->counts(0);
    (void)std::printf("cycles=%llu failures=%llu slow=%llu overruns=%llu\n",
                      static_cast<unsigned long long>(worker.progress()),
                      static_cast<unsigned long long>(counts.read_failures),
                      static_cast<unsigned long long>(counts.slow_calls),
                      static_cast<unsigned long long>(worker.overruns()));
    return worker.progress() == CYCLES ? 0 : 1;
}
