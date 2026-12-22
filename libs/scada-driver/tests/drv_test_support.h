#ifndef SCADA_DRIVER_TESTS_DRV_TEST_SUPPORT_H
#define SCADA_DRIVER_TESTS_DRV_TEST_SUPPORT_H

// The parts of scada-drv-test (drv_test_main.cpp) that are logic, so that
// unit tests reach them: the command line, the thread-checked test
// protocol, the faulty transports and the factory of the transports.

#include "scada/common/log.h"
#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"
#include "test_protocol.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scada::driver::test {

// The exit status of a failed thread check (conformance test 1).
inline constexpr int EXIT_THREAD_CHECK = 3;

// How a channel's transport misbehaves, for the watchdog tests (2.6).
enum class Fault : std::uint8_t {
    NONE = 0,
    HANG,  // the first receive blocks for good, deaf to the stop
    SPIN,  // the first receive spins on the CPU for good, deaf to the stop
    // The receive after `hang_after` exchanges blocks for good, deaf to
    // the stop: a worker stuck while its devices read RUNNING, which takes
    // no order (D-151, review M1).
    HANG_AFTER,
};

// Where a channel connects, beside its compiled form.
struct Endpoint {
    bool serial = false;
    std::string host_or_path;
    std::uint32_t port_or_baud = 0;
    Fault fault = Fault::NONE;
    std::uint32_t hang_after = 0;  // HANG_AFTER: the exchanges answered
};

struct DrvTestOptions {
    DriverSettings settings;
    CompiledConfig config;
    std::vector<Endpoint> endpoints;  // one per channel
    // `--store DIR`: the configuration is loaded from the version store
    // (8a-3b), and the channels connect where `--endpoint` says, by name.
    bool from_store = false;
    std::vector<std::pair<std::string, Endpoint>> named_endpoints;
    // `--hold-load FIFO`: each load waits, on the loader thread, for one
    // byte from FIFO (the review of 8a-3, B2).
    std::string hold_fifo;
    // `--hold-load-open FIFO`: each load waits, on the loader thread, for
    // one byte from FIFO before it opens the store (#437).
    std::string hold_open_fifo;
    // `--hold-start FIFO`: the start waits, on the main thread, for one
    // byte from FIFO once `config_state` 1 is written and before the
    // workers begin (the review of PR 254, item 1).
    std::string hold_start_fifo;
    // `--hold-written FIFO`: the start waits, on the main thread, for one
    // byte from FIFO once the writer threads have started, before the wait
    // for their writes of 9.1 (the committee's delta on PR 254, item 2).
    std::string hold_written_fifo;
    // `--gate-takes PATH`: the command thread takes no request while PATH
    // exists (conformance test 30).
    std::string gate_takes;
    // `--gate-stop PATH`: at a generation change, after the drain and
    // before the workers are asked to stop, the main thread waits while
    // PATH exists, until the stop's deadline (DriverSettings::stop_hold;
    // #379).
    std::string gate_stop;
    // `--gate-drain PATH`: at a generation change, the command thread's
    // drain waits, once what was queued is answered, while PATH exists, for
    // at most 10 s (DriverSettings::drain_hold; #379).
    std::string gate_drain;
    std::string gate_offers;
    // `--gate-retries PATH`: a reload's retry that is due waits while PATH
    // exists (DriverSettings::retry_gate; D-292).
    std::string gate_retries;
    // `--gate-running-polls PATH`: the running poll of the store mode
    // (every 5 s) waits while PATH exists
    // (DriverSettings::running_poll_gate; D-320).
    std::string gate_running_polls;
    std::string gate_release;
    // `--unreadable-loads N`: the first N loads end UNREADABLE (D-213).
    std::uint32_t unreadable_loads = 0;
    // `--fault-loads PATH`: while PATH holds a count above 0, a load ends
    // UNREADABLE and the count goes down by one (D-223).
    std::string fault_loads;
    // `--fault-starts PATH`: as --fault-loads, for the start of a loaded
    // configuration (D-223).
    std::string fault_starts;
    // `--fault-starts-memory`: such a start fails as out of memory, which
    // passes (D-292, 11B), not with UNAVAILABLE, which does not.
    bool fault_starts_memory = false;
    // `--park-at-starts`: each start of a loaded configuration first starts
    // a few threads that do nothing until the run ends. They hold the
    // stacks, and so the thread ids, of the threads that ended last, so
    // that the command thread started next has another id (#324, D-260).
    bool park_at_starts = false;
    // `--unwritable-shapes`: the protocol reports no point's raw shape
    // writable (TestProtocol(bool)).
    bool unwritable_shapes = false;
    // `--not-run-rtu`: the protocol declares every `rtu` and `rtu_over_tcp`
    // channel not runnable (TestProtocol; D-244).
    bool not_run_rtu = false;
    // `--held-from REGISTER`: the protocol holds every output whose
    // target's first register is at least REGISTER (TestProtocol; D-258).
    std::optional<std::uint32_t> held_from;
    // `--fail-configure-allocation UNIT`, `--fail-plan-allocation UNIT`:
    // the protocol's configure or plan of the device of that unit makes an
    // allocation no system grants (AllocationFaults; #299, D-250).
    std::optional<std::uint8_t> fail_configure_unit;
    std::optional<std::uint8_t> fail_plan_unit;
    // `--fail-plan-allocations N`: the plan fault fires the first N times
    // only (#301, D-292); empty: every time.
    std::optional<std::uint32_t> fail_plan_times;
    // `--refuse-command-reloads PATH`: while PATH holds a count above 0,
    // the command thread is taken to refuse a reload offered to it, an
    // overlapping one (D-217, D-292), and the count goes down by one.
    std::string refuse_command_reloads;
    // `--fault-holds KIND PATH`: as --fault-loads, for the hold of the
    // running configuration's file at a reload through the detach; KIND
    // `store`, `memory`, `io` or `other-id` (D-223, D-292).
    std::string fault_holds;
    DriverSettings::HoldFault hold_fault_kind = DriverSettings::HoldFault::NONE;
    bool help = false;        // `--help`: print the usage, exit 0
    bool refuse_log = false;  // `--refuse-log MS`: see refusing_sink
    std::int64_t refuse_log_ms = 0;
};

// A sink that writes every record to `inner`, takes `delay_ms` more, as a
// slow journal would, and then reports it refused: a test sees each
// refusal in `log_dropped` and the record itself in the output, and the
// records of the stop are still on their way when the run ends (PR 182
// S1).
[[nodiscard]] std::unique_ptr<LogSink> refusing_sink(
    std::unique_ptr<LogSink> inner, std::int64_t delay_ms);

// `--fault-loads`: true when the count in `path` is above 0, which is then
// written back one less; false when the file is missing or holds 0.
[[nodiscard]] bool take_fault(const std::string& path);

// The usage text of scada-drv-test.
[[nodiscard]] std::string_view drv_test_usage() noexcept;

// Reads the command line (`args[0]` is the program); nothing on a
// malformed one, with a message on `err`. Every number is unsigned and in
// range: a sign is refused.
[[nodiscard]] std::optional<DrvTestOptions> parse_drv_test_args(
    std::span<const char* const> args, std::ostream& err);

// The test protocol, with the thread of every call checked (test 1):
// `configure`, `plan` and the caps on the thread that built it (the main
// thread, DI 2.3), `encode`, `frame_state` and `decode` on one worker
// thread per device and never on the main one. A call on another thread
// ends the process at once with EXIT_THREAD_CHECK and "thread check
// failed" on standard error.
class ThreadCheckedProtocol final : public FrameProtocol {
public:
    explicit ThreadCheckedProtocol(const CompiledConfig& config);

    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override;
    [[nodiscard]] DeviceCaps device_caps(
        const CompiledDevice& device) const noexcept override;
    [[nodiscard]] PointCaps point_caps(
        const CompiledPoint& point) const noexcept override;
    [[nodiscard]] Status plan(const CompiledDevice& device,
                              const ReadRules& rules,
                              ReadPlan& out) const noexcept override;
    SCADA_RT [[nodiscard]] EncodeResult encode(
        const CompiledDevice& device, ChannelState& channel,
        const Request& request, Attempt& attempt,
        TxBuffer& out) const noexcept override;
    SCADA_RT [[nodiscard]] FrameState frame_state(
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> received) const noexcept override;
    SCADA_RT [[nodiscard]] DecodeResult decode(
        const CompiledDevice& device, DeviceState& state,
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> frame,
        SampleSink& sink) const noexcept override;

private:
    void on_main(std::string_view call) const noexcept;
    void on_worker(const CompiledDevice& device,
                   std::string_view call) const noexcept;

    TestProtocol inner_;
    std::thread::id main_;
    std::unordered_map<const CompiledDevice*, std::size_t> slots_;
    // One per device: the first worker thread that called for it.
    mutable std::vector<std::atomic<std::thread::id>> workers_;
};

// Plans every device with `protocol`, on the calling thread; false with a
// message on `err` if one cannot be planned.
[[nodiscard]] bool plan_all(CompiledConfig& config,
                            const FrameProtocol& protocol, std::ostream& err);

// Waits until one byte can be read from the FIFO at `path`, opening it for
// reading (which waits for a writer); returns at once if it cannot be
// opened. The hold of `--hold-load`.
void hold_on_fifo(const std::string& path) noexcept;

// The transport of `channel` as `endpoint` says: a TcpTransport or a
// SerialTransport, wrapped by its fault.
[[nodiscard]] std::unique_ptr<Transport> make_transport(
    const CompiledChannel& channel, const Endpoint& endpoint,
    const Clock& clock);

// scada-drv-test's whole run, as its `main` (drv_test_main.cpp): parses
// `argv`, wires the driver and runs it; the exit status. `before_run`, if
// not null, is called once, right before the driver runs: scada-drv-test-
// counted starts counting its large allocations there (D-240).
int drv_test_run(int argc, char** argv, void (*before_run)());

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_DRV_TEST_SUPPORT_H
