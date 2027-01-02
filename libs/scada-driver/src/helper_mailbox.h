#ifndef SCADA_DRIVER_SRC_HELPER_MAILBOX_H
#define SCADA_DRIVER_SRC_HELPER_MAILBOX_H
// One channel's exchange between the scan thread and the channel's helper
// thread (driver interface contract 2.7, 13.1, 13.5; D-359). The scan
// posts a request (the fail-safe writes due, the orders' writes, a read)
// and later takes its result (the calls' statuses, the write results, the
// samples with their times). One exchange is in flight at a time, so a
// write's completion is never dropped, and neither side ever waits for the
// other: each polls one atomic, with no lock and no system call. Review by
// a person: fail-safe output behaviour.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#include "scada/common/realtime.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"

namespace scada::driver::detail {

// The two sequences sit on cache lines of their own, so that the scan's
// and the helper's stores do not share one.
inline constexpr std::size_t MAILBOX_LINE_BYTES = 64;

// What the scan asks of the helper for one exchange. Written by the scan
// thread while no exchange is in flight, read by the helper while one is.
struct HelperRequest {
    // set_safe_state's writes, then write_outputs's, each in the order the
    // scan will read their results; the first `safe_count` and
    // `write_count` entries are used.
    std::vector<HalWrite> safe;
    std::size_t safe_count = 0;
    std::vector<HalWrite> writes;
    std::size_t write_count = 0;
    bool read = false;
};

// What one HAL call of an exchange did.
struct HelperCall {
    bool made = false;  // false: the request had nothing for this call
    HalStatus status = HalStatus::FAILED;
    std::int64_t duration_ns = 0;  // CLOCK_MONOTONIC, for 13.1's slow calls
};

// What the helper answers. Written by the helper while the exchange is in
// flight, read by the scan thread once it has taken it.
struct HelperResult {
    HelperCall safe;
    HelperCall write;
    HelperCall read;
    // One result per write of the request, in its order.
    std::vector<HalWriteResult> safe_results;
    std::vector<HalWriteResult> write_results;
    // The read's samples, `sample_count` of them, and those beyond the
    // buffer, dropped and counted (5.7, 2.7).
    std::vector<DeliveredSample> samples;
    std::size_t sample_count = 0;
    std::uint64_t dropped = 0;
    // When the read was answered: the samples' own times (D-359).
    SampleTimes times{};
};

// The HAL call a helper is in (`io-helper-stuck`'s CALL, DI 11.3).
enum class HelperCallKind : std::uint8_t {
    NONE = 0,  // between calls
    SET_SAFE_STATE,
    WRITE_OUTPUTS,
    READ_INPUTS,
};

class HelperMailbox {
public:
    // Outside the cycle: room for `outputs` writes of each kind and
    // `points` samples, so that no exchange allocates (D-359). May throw
    // std::bad_alloc.
    HelperMailbox(std::size_t outputs, std::size_t points);
    HelperMailbox(const HelperMailbox&) = delete;
    HelperMailbox& operator=(const HelperMailbox&) = delete;
    HelperMailbox(HelperMailbox&&) = delete;
    HelperMailbox& operator=(HelperMailbox&&) = delete;
    ~HelperMailbox() = default;

    // ---- The scan thread ----

    // True from a post until its result is taken.
    SCADA_RT [[nodiscard]] bool in_flight() const noexcept {
        return posted_ != taken_;
    }
    // The request to fill; only while nothing is in flight. Cleared.
    SCADA_RT [[nodiscard]] HelperRequest& request() noexcept;
    // Publishes the request filled (one release store), at `now`
    // (CLOCK_MONOTONIC), from which a stall is measured. Only while
    // nothing is in flight.
    SCADA_RT void post(std::int64_t now) noexcept;
    // When the exchange in flight was posted; 0 when none is.
    SCADA_RT [[nodiscard]] std::int64_t posted_at() const noexcept {
        return in_flight() ? posted_at_ : 0;
    }
    // The result of the exchange in flight once the helper has answered it
    // (one acquire load; its sequence must equal the request's), else null.
    // The result is the scan thread's until its next post.
    SCADA_RT [[nodiscard]] const HelperResult* take() noexcept;
    // The same result without taking it: the exchange stays in flight, so
    // the scan's take still finds it. For the main thread once the scan is
    // paused and the helper joined (ScanRunner::keep, D-420).
    [[nodiscard]] const HelperResult* peek() const noexcept;
    // When the helper's call in progress, or its last, began
    // (CLOCK_MONOTONIC; one acquire load): a stall is measured from the
    // later of this and the post, per call (DI 13.1; D-359).
    SCADA_RT [[nodiscard]] std::int64_t call_started() const noexcept {
        return call_started_.load(std::memory_order_acquire);
    }
    // Any thread: the call the helper is in now, NONE between calls (one
    // acquire load). With call_started(), the main thread's bounded wait
    // for a helper at a stop (DI 13.1; D-359).
    [[nodiscard]] HelperCallKind call_in_progress() const noexcept {
        return call_kind_.load(std::memory_order_acquire);
    }

    // ---- The helper thread ----

    // The request posted and not yet answered, else null (one acquire
    // load). The helper owns it, and the result, until answer().
    SCADA_RT [[nodiscard]] const HelperRequest* next() noexcept;
    // The result to fill for the request next() gave.
    SCADA_RT [[nodiscard]] HelperResult& result() noexcept { return result_; }
    // Publishes the result (one release store of the request's sequence).
    SCADA_RT void answer() noexcept;
    // Before each HAL call of a request: the call begins at `now` (one
    // release store).
    SCADA_RT void call_starts(std::int64_t now, HelperCallKind kind) noexcept {
        call_started_.store(now, std::memory_order_release);
        call_kind_.store(kind, std::memory_order_release);
    }
    // After each HAL call of a request: none is in progress.
    SCADA_RT void call_ends() noexcept {
        call_kind_.store(HelperCallKind::NONE, std::memory_order_release);
    }

    // The room the mailbox was built with.
    [[nodiscard]] std::size_t outputs() const noexcept { return outputs_; }
    [[nodiscard]] std::size_t points() const noexcept { return points_; }

private:
    // Each written by one side and read by the other, on lines of their own.
    alignas(MAILBOX_LINE_BYTES) std::atomic<std::uint64_t> request_seq_{0};
    alignas(MAILBOX_LINE_BYTES) std::atomic<std::uint64_t> result_seq_{0};
    // The helper's, read by the scan.
    alignas(MAILBOX_LINE_BYTES) std::atomic<std::int64_t> call_started_{0};
    std::atomic<HelperCallKind> call_kind_{HelperCallKind::NONE};
    // The scan thread's own.
    alignas(MAILBOX_LINE_BYTES) std::uint64_t posted_ = 0;
    std::uint64_t taken_ = 0;
    std::int64_t posted_at_ = 0;
    // The helper's own: the request it serves or last served.
    alignas(MAILBOX_LINE_BYTES) std::uint64_t serving_ = 0;
    std::size_t outputs_;
    std::size_t points_;
    HelperRequest request_;
    HelperResult result_;
};

// The helper's work on one channel in one of its cycles (13.5's order):
// if a request is posted, set_safe_state with its fail-safe writes,
// write_outputs with its orders' writes, read_inputs if asked, each timed
// on `clock` and its start and end published (call_starts, call_ends),
// then the answer. False when no request was posted. Allocates nothing;
// the only system calls are the HAL's and the clock's.
// At a stop (D-359, the committee's ruling on the f1b plan): once `stop`
// is set, no read_inputs is made, only the request's set_safe_state and
// write_outputs, which the stop's rows need. Once `abandoned` is set (the
// main thread gave up waiting for this helper), nothing more is done after
// the call in progress: no further call, and no answer.
// GONE (13.5; D-406): the call that answers it is the channel's last. No
// further call is made in the request (a write call not made reads as not
// written), `holder`, if given, is cleared with release, then the answer is
// published, so that the helper never touches the state again before the
// main thread hands it a new one. An abandoned helper does neither.
SCADA_RT bool serve_request(
    const Hal& hal, const CompiledChannel& channel, HalChannelState& state,
    HelperMailbox& mailbox, const Clock& clock,
    const std::atomic<bool>* stop = nullptr,
    const std::atomic<bool>* abandoned = nullptr,
    std::atomic<HalChannelState*>* holder = nullptr) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_HELPER_MAILBOX_H
