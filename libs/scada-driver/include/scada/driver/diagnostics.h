#ifndef SCADA_DRIVER_DIAGNOSTICS_H
#define SCADA_DRIVER_DIAGNOSTICS_H

// The counts behind the system tags of a channel and its devices (driver
// interface contract 11.1, decision D-146). The engine keeps them; the
// worker publishes them. Nothing here allocates.

#include "scada/common/realtime.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace scada::driver {

// `sys.drv.<channel>.state`: 0 disconnected, 1 connecting, 2 connected.
enum class ChannelLink : std::uint8_t {
    DISCONNECTED = 0,  // no connection, none being made (also the back-off)
    CONNECTING = 1,    // a connect is under way
    CONNECTED = 2,
};

// The counters of one device since attach (11.1, D-146).
struct DeviceCounts {
    std::uint64_t requests = 0;    // frames sent to it
    std::uint64_t errors = 0;      // answers that are errors (D-146)
    std::uint64_t timeouts = 0;    // attempts with no answer in time
    std::uint64_t exceptions = 0;  // error answers with a protocol code
    std::uint64_t refusals = 0;    // busy and gateway answers
    std::uint64_t sentinels = 0;   // NO_VALUE samples and markers
    std::uint64_t invalid = 0;     // DEVICE_INVALID samples, non-finite values
    // STRING VALUE samples written BAD past the decoded-text bound (5.1,
    // D-238); not a system tag of 11.1.
    std::uint64_t text_over_bound = 0;
    // `SampleSink::text_used` calls past the buffer's free part, a protocol
    // fault (2.2); not a system tag of 11.1.
    std::uint64_t text_faults = 0;
    // VALUE samples of another kind than their point's raw type, refused
    // BAD and also counted in `invalid` (5.1, D-376); not a system tag of
    // 11.1.
    std::uint64_t sample_kind = 0;
    std::int64_t last_ok_time_ns = 0;  // ns UTC of the last valid answer; 0
                                       // before the first
    std::int64_t last_status = 0;      // raw code of the last error answer
};

// The average time to the first byte of a device's last RESPONSE_SAMPLES
// answered requests (`response_ms`, 11.1).
class ResponseWindow {
public:
    static constexpr std::size_t RESPONSE_SAMPLES = 100;

    // One answered request, `duration_ns` from the send to its first byte;
    // a negative time counts as 0.
    SCADA_RT void add(std::int64_t duration_ns) noexcept;

    // The average in ms; 0 before the first answer.
    [[nodiscard]] SCADA_RT double average_ms() const noexcept;

private:
    std::array<std::int64_t, RESPONSE_SAMPLES> samples_{};
    std::size_t next_ = 0;
    std::size_t count_ = 0;
};

// Events over the last RATE_SECONDS complete seconds of the monotonic clock
// (`requests_per_s`, 11.1): one bucket per second, and one more for the
// running second, which is not counted until it is complete, so that a
// steady rate reads the same at every second of it (PR 159 review S1). The
// rate is the count of the window over RATE_SECONDS; over the first
// RATE_SECONDS after the start it ramps up from 0 (D-146).
class RateWindow {
public:
    static constexpr std::int64_t RATE_SECONDS = 10;

    SCADA_RT void add(std::int64_t now_ns) noexcept;

    // Events per second over the RATE_SECONDS complete seconds before the
    // one of `now_ns`.
    [[nodiscard]] SCADA_RT double per_second(std::int64_t now_ns) noexcept;

private:
    // Empties the buckets of the seconds that passed since the last call.
    SCADA_RT void advance(std::int64_t now_ns) noexcept;

    static constexpr std::int64_t BUCKETS = RATE_SECONDS + 1;
    std::array<std::uint64_t, BUCKETS> buckets_{};
    std::int64_t second_ = 0;  // the second of the newest bucket
    bool started_ = false;
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_DIAGNOSTICS_H
