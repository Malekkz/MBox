#ifndef SCADA_DRIVER_SRC_SCAN_ENGINE_H
#define SCADA_DRIVER_SRC_SCAN_ENGINE_H

// The scan of local I/O (driver interface contract 13.1, 13.3, 13.5;
// #287, D-252): each cycle, per channel, the HAL reads every input point
// once, each sample goes through the processing of 5 to its tag, and the
// staleness check of 7.5 runs. The engine is built outside the cycle
// (it allocates) and scanned on the scan thread (it does not).

#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace scada::driver::detail {

// A HAL call longer than this is counted as slow (13.1).
inline constexpr std::int64_t SLOW_HAL_CALL_NS = 1'000'000;

// One channel the scan thread serves: its compiled form, the state
// open_channel gave it, which the scan thread owns from now on (13.5), and
// the sink of its tags (one per channel, as a protocol channel's).
struct ScanChannel {
    const CompiledChannel* compiled = nullptr;
    HalChannelState* state = nullptr;
    TagSink* tags = nullptr;
};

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
    // non-null compiled form, state and sink, which must outlive it, as
    // must `hal` and `clock`: one point state per point, reset at
    // `clock`'s monotonic time (9.1), and one sample buffer for the
    // channel with the most points. Out of memory: RESOURCE_EXHAUSTED; a
    // channel without its state or sink: INVALID_ARGUMENT.
    [[nodiscard]] static Result<std::unique_ptr<ScanEngine>> create(
        const Hal& hal, std::span<const ScanChannel> channels,
        const Clock& clock) noexcept;

    // One scan of every channel, on the scan thread: read_inputs, each
    // sample processed and written, a read other than OK (FAILED, or an
    // ABSENT that 13.5 allows from open_channel only) written COMM_FAIL to
    // every input point of the channel, an input an OK read left out
    // written COMM_FAIL, then the staleness check.
    // Allocates nothing; the only system calls are the HAL's and the
    // clock's.
    SCADA_RT void scan() noexcept;

    // The counts of channel `index`; zeros for an index out of range. Any
    // thread: the main thread publishes them as the channel's diagnostics
    // (13.1's slow calls; #107) while the scan thread counts.
    [[nodiscard]] ScanCounts counts(std::size_t index) const noexcept;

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
    };

    SCADA_RT void scan_channel(Channel& channel) noexcept;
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
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SCAN_ENGINE_H
