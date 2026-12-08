#ifndef SCADA_DRIVER_SRC_SCAN_ENGINE_H
#define SCADA_DRIVER_SRC_SCAN_ENGINE_H

// The scan of local I/O (driver interface contract 13.1, 13.3, 13.5;
// #287, D-252): each cycle, per channel, the orders taken are written
// (D-265), the HAL reads every input point once, each sample goes through
// the processing of 5 to its tag, and the staleness check of 7.5 runs. The
// engine is built outside the cycle (it allocates) and scanned on the scan
// thread (it does not). Review by a person: the orders are command
// handling.

#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"

#include "command_link.h"
#include "fail_safe.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace scada::driver::detail {

// A HAL call longer than this is counted as slow (13.1).
inline constexpr std::int64_t SLOW_HAL_CALL_NS = 1'000'000;

// What the fail-safe table reads of one output in one cycle (8.13.2 rules
// 1 and 2; D-272): its mode tag, and the read of the process that owns its
// auto request tag.
struct FailSafeRead {
    TagReading mode{};
    ControlRead control = ControlRead::DOWN;
};

// What the scan thread asks of its host for an order (D-265) and for the
// fail-safe table (D-272). Called on the scan thread only, never waiting.
// Every channel has one: a test that wants no control uses an explicit
// host that reads no AUTO and no controller, never a null one.
class ScanOrderHost {
public:
    ScanOrderHost() = default;
    virtual ~ScanOrderHost() = default;
    ScanOrderHost(const ScanOrderHost&) = delete;
    ScanOrderHost& operator=(const ScanOrderHost&) = delete;
    ScanOrderHost(ScanOrderHost&&) = delete;
    ScanOrderHost& operator=(ScanOrderHost&&) = delete;

    // Check 6 for an AUTO order of `output` (an index into `device`'s
    // outputs) under the configuration running now, its panel input read
    // now (8.2 check 11, R-21). False fails the order closed.
    SCADA_RT [[nodiscard]] virtual bool auto_allowed(
        std::uint32_t device, std::uint32_t output) noexcept = 0;

    // Rules 1 and 2 for `output` of `device` at `now` (CLOCK_MONOTONIC):
    // the mode tag as read now, and `read_control` of the process that
    // owns the output's `req_auto` tag. The tag-backed host is #107's.
    SCADA_RT virtual void fail_safe_read(std::uint32_t device,
                                         std::uint32_t output, std::int64_t now,
                                         FailSafeRead& out) noexcept = 0;
};

// One channel the scan thread serves: its compiled form, the state
// open_channel gave it, which the scan thread owns from now on (13.5), and
// the sink of its tags (one per channel, as a protocol channel's).
// A null `state` is a channel whose open failed (FAILED or ABSENT, 13.5):
// its devices are published CONNECTING, it is not read, and each order to
// it is refused REJECTED COMM_FAIL without a HAL call (D-265). `link`
// carries the channel's orders and their outcomes (null: no orders),
// `host`, which every channel must have, answers check 6 again and reads
// rules 1 and 2 for the fail-safe table (D-272), and an order of another
// `generation` or `config_epoch` is ended ABORTED NOT_STARTED.
struct ScanChannel {
    const CompiledChannel* compiled = nullptr;
    HalChannelState* state = nullptr;
    TagSink* tags = nullptr;
    OrderLink* link = nullptr;
    ScanOrderHost* host = nullptr;
    std::uint32_t generation = 0;
    std::uint64_t config_epoch = 0;
};

// The epoch a scanned device is published with: a local device has no
// restart, so its epoch never moves while the engine lives (D-265).
inline constexpr std::uint64_t SCAN_DEVICE_EPOCH = 1;

// What one channel's scans counted, for its diagnostics.
struct ScanCounts {
    std::uint64_t reads = 0;          // read_inputs calls
    std::uint64_t read_failures = 0;  // of them FAILED
    std::uint64_t slow_calls = 0;     // HAL calls above SLOW_HAL_CALL_NS
    // Samples naming no input point (out of range, or an output's point),
    // and samples beyond the buffer, which the sink dropped.
    std::uint64_t stray_samples = 0;
    // Input points an OK read left out, each written COMM_FAIL for that
    // scan: a backend bug must not hold a value GOOD.
    std::uint64_t missing_samples = 0;
    std::uint64_t orders_written = 0;  // orders in a write_outputs call
    std::uint64_t write_failures = 0;  // write_outputs calls FAILED
};

class ScanEngine {
    // Only create() names it, so only create() constructs an engine.
    struct Key {
        explicit Key() = default;
    };

public:
    ScanEngine(Key /*key*/, const Hal& hal, const Clock& clock) noexcept
        : hal_(&hal), clock_(&clock) {}
    ScanEngine(const ScanEngine&) = delete;
    ScanEngine& operator=(const ScanEngine&) = delete;
    ScanEngine(ScanEngine&&) = delete;
    ScanEngine& operator=(ScanEngine&&) = delete;
    ~ScanEngine() = default;

    // Outside the cycle. Builds the engine for `channels`, each with a
    // non-null compiled form and sink, which must outlive it, as must its
    // state and link, `hal` and `clock`: one point state per point, reset
    // at `clock`'s monotonic time (9.1), one sample buffer for the channel
    // with the most points, and room for the link's capacity of orders.
    // Sets each link to the deferred wake and publishes each device's
    // state (D-265). Out of memory: RESOURCE_EXHAUSTED; a channel without
    // its compiled form, sink or host: INVALID_ARGUMENT.
    [[nodiscard]] static Result<std::unique_ptr<ScanEngine>> create(
        const Hal& hal, std::span<const ScanChannel> channels,
        const Clock& clock) noexcept;

    // One scan of every channel, on the scan thread: the orders taken and
    // written (write_outputs, D-265), then read_inputs, each sample
    // processed and written, a read other than OK (FAILED, or an ABSENT
    // that 13.5 allows from open_channel only) written COMM_FAIL to every
    // input point of the channel, an input an OK read left out written
    // COMM_FAIL, then the staleness check. After every channel, if any
    // outcome was posted, one wake of the command thread (13.3, 0.16).
    // Allocates nothing; the only system calls are the HAL's, the clock's,
    // one read of each link's order eventfd and that one wake.
    SCADA_RT void scan() noexcept;

    // The counts of channel `index`; zeros for an index out of range. Any
    // thread: the main thread publishes them as the channel's diagnostics
    // (13.1's slow calls; #107) while the scan thread counts.
    [[nodiscard]] ScanCounts counts(std::size_t index) const noexcept;

    // Wakes of the command thread that failed other than with EAGAIN:
    // counted, never logged (13.3, 0.16). Any thread.
    [[nodiscard]] std::uint64_t wake_errors() const noexcept {
        return wake_errors_.load(std::memory_order_relaxed);
    }

private:
    // A point of a channel by its index within the channel (13.5).
    struct PointRef {
        std::uint32_t device = 0;
        std::uint32_t point = 0;
        bool input = false;  // read by read_inputs: no output targets it
    };

    // A channel's counts, written by the scan thread and read by any.
    struct Counters {
        std::atomic<std::uint64_t> reads{0};
        std::atomic<std::uint64_t> read_failures{0};
        std::atomic<std::uint64_t> slow_calls{0};
        std::atomic<std::uint64_t> stray_samples{0};
        std::atomic<std::uint64_t> missing_samples{0};
        std::atomic<std::uint64_t> orders_written{0};
        std::atomic<std::uint64_t> write_failures{0};
    };

    struct Channel {
        ScanChannel served{};
        std::vector<PointRef> points;  // by index within the channel
        std::vector<PointState> states;
        // The scan that last delivered each point's sample, so that an
        // input an OK read left out is found without clearing per scan.
        std::vector<std::uint64_t> delivered_in;
        std::uint64_t scans = 0;
        Counters* counters = nullptr;
        // The orders (D-265): the first point of each device by its index
        // within the channel, the orders taken and not yet ended in the
        // order they were taken, the claim table, and one write_outputs
        // call's writes, results and the indexes into `pending` they are
        // of; each reserved to the link's capacity.
        std::vector<std::uint32_t> first_point;
        std::vector<Order> pending;
        HeldOrders held;
        std::vector<HalWrite> writes;
        std::vector<HalWriteResult> results;
        std::vector<std::size_t> batch;
    };

    SCADA_RT void scan_channel(Channel& channel) noexcept;
    // scan_engine_orders.cpp. Each returns whether it posted an outcome.
    SCADA_RT static bool take_orders(Channel& channel) noexcept;
    SCADA_RT bool write_orders(Channel& channel) noexcept;
    // The refusal of order `order`, nothing sent: claimed, then ended with
    // `answer`; nothing when the stop claimed it first. True when posted.
    SCADA_RT static bool refuse(Channel& channel, const Order& order,
                                const Answer& answer) noexcept;
    // The answer of an order whose first byte may not leave now, or none.
    SCADA_RT [[nodiscard]] static std::optional<Answer> check_order(
        Channel& channel, const Order& order, std::int64_t now_ns) noexcept;
    // The tag of an order's target after its write (8.10; 13.2, 0.16).
    SCADA_RT void settle_target(Channel& channel, const Order& order,
                                HalWriteResult result) noexcept;
    SCADA_RT void deliver(Channel& channel,
                          std::span<const DeliveredSample> samples,
                          const SampleTimes& times) noexcept;
    // Writes COMM_FAIL to every input point, or with `only_missing` to
    // those the scan's OK read left out; returns how many it wrote.
    SCADA_RT std::uint64_t fail_inputs(Channel& channel,
                                       const SampleTimes& times,
                                       bool only_missing) noexcept;
    SCADA_RT void check_staleness(Channel& channel,
                                  std::int64_t now_mono_ns) noexcept;
    SCADA_RT void write(Channel& channel, std::uint32_t index) noexcept;

    const Hal* hal_;
    const Clock* clock_;
    std::vector<Channel> channels_;
    // Sized once in create() and never resized: atomics cannot move.
    std::vector<Counters> counters_;
    std::vector<DeliveredSample> samples_;
    ProcessedSample processed_{};
    std::atomic<std::uint64_t> wake_errors_{0};
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SCAN_ENGINE_H
