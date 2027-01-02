#include "helper_mailbox.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"

namespace scada::driver::detail {

HelperMailbox::HelperMailbox(std::size_t outputs, std::size_t points)
    : outputs_(outputs), points_(points) {
    request_.safe.resize(outputs);
    request_.writes.resize(outputs);
    result_.safe_results.resize(outputs, HalWriteResult::NOT_WRITTEN);
    result_.write_results.resize(outputs, HalWriteResult::NOT_WRITTEN);
    result_.samples.resize(points);
}

SCADA_RT HelperRequest& HelperMailbox::request() noexcept {
    request_.safe_count = 0;
    request_.write_count = 0;
    request_.read = false;
    return request_;
}

SCADA_RT void HelperMailbox::post(std::int64_t now) noexcept {
    ++posted_;
    posted_at_ = now;
    request_seq_.store(posted_, std::memory_order_release);
}

const HelperResult* HelperMailbox::peek() const noexcept {
    if (!in_flight() ||
        result_seq_.load(std::memory_order_acquire) != posted_) {
        return nullptr;
    }
    return &result_;
}

SCADA_RT const HelperResult* HelperMailbox::take() noexcept {
    if (!in_flight() ||
        result_seq_.load(std::memory_order_acquire) != posted_) {
        return nullptr;
    }
    taken_ = posted_;
    return &result_;
}

SCADA_RT const HelperRequest* HelperMailbox::next() noexcept {
    const std::uint64_t posted = request_seq_.load(std::memory_order_acquire);
    if (posted == serving_) {
        return nullptr;  // answered already, or nothing posted
    }
    serving_ = posted;
    return &request_;
}

SCADA_RT void HelperMailbox::answer() noexcept {
    result_seq_.store(serving_, std::memory_order_release);
}

namespace {

// One write call of the request, timed; its results in `results`.
// True once the main thread has given up on this helper (D-359).
SCADA_RT bool given_up(const std::atomic<bool>* flag) noexcept {
    return flag != nullptr && flag->load(std::memory_order_acquire);
}

template <typename Call>
SCADA_RT void call_writes(const Clock& clock, HelperMailbox& mailbox,
                          HelperCallKind kind, std::span<const HalWrite> writes,
                          std::span<HalWriteResult> results, HelperCall& out,
                          const Call& call) noexcept {
    out = HelperCall{};
    if (writes.empty()) {
        return;
    }
    // A backend that leaves a result unset must not read as written.
    std::fill(results.begin(), results.end(), HalWriteResult::NOT_WRITTEN);
    const std::int64_t before = clock.monotonic_ns();
    mailbox.call_starts(before, kind);
    out.status = call(writes, results);
    mailbox.call_ends();
    out.duration_ns = clock.monotonic_ns() - before;
    out.made = true;
}

}  // namespace

SCADA_RT bool serve_request(const Hal& hal, const CompiledChannel& channel,
                            HalChannelState& state, HelperMailbox& mailbox,
                            const Clock& clock, const std::atomic<bool>* stop,
                            const std::atomic<bool>* abandoned,
                            std::atomic<HalChannelState*>* holder) noexcept {
    const HelperRequest* const request = mailbox.next();
    if (request == nullptr) {
        return false;
    }
    HelperResult& result = mailbox.result();
    result.write = HelperCall{};
    result.read = HelperCall{};
    result.sample_count = 0;
    result.dropped = 0;
    // The call that answered GONE was the channel's last (13.5; D-406): no
    // further call in this request, and the state is let go before the
    // answer, which the scan takes and then hands the state back to the
    // main thread. Checked only after the abandon: a helper given up on
    // neither lets go nor answers.
    const auto let_go = [&]() noexcept {
        if (holder != nullptr) {
            holder->store(nullptr, std::memory_order_release);
        }
        mailbox.answer();
        return true;
    };
    const std::span<const HalWrite> safe(request->safe.data(),
                                         request->safe_count);
    call_writes(clock, mailbox, HelperCallKind::SET_SAFE_STATE, safe,
                std::span(result.safe_results).first(request->safe_count),
                result.safe,
                [&](std::span<const HalWrite> writes,
                    std::span<HalWriteResult> results) noexcept {
                    return cycle_status(
                        hal.set_safe_state(channel, state, writes, results));
                });
    if (given_up(abandoned)) {
        return true;  // nothing more: no call, no answer
    }
    if (result.safe.made && result.safe.status == HalStatus::GONE) {
        // The orders' call is not made: each reads as not written.
        std::fill_n(result.write_results.begin(), request->write_count,
                    HalWriteResult::NOT_WRITTEN);
        return let_go();
    }
    const std::span<const HalWrite> writes(request->writes.data(),
                                           request->write_count);
    call_writes(clock, mailbox, HelperCallKind::WRITE_OUTPUTS, writes,
                std::span(result.write_results).first(request->write_count),
                result.write,
                [&](std::span<const HalWrite> each,
                    std::span<HalWriteResult> results) noexcept {
                    return cycle_status(
                        hal.write_outputs(channel, state, each, results));
                });
    if (given_up(abandoned)) {
        return true;
    }
    if (result.write.made && result.write.status == HalStatus::GONE) {
        return let_go();  // its results are the call's own, per line request
    }
    // At a stop only the writes the stop's rows need are made (D-359).
    if (request->read && !given_up(stop)) {
        SampleSink sink{std::span<DeliveredSample>(result.samples)};
        const std::int64_t before = clock.monotonic_ns();
        mailbox.call_starts(before, HelperCallKind::READ_INPUTS);
        result.read.status =
            cycle_status(hal.read_inputs(channel, state, sink));
        mailbox.call_ends();
        if (given_up(abandoned)) {
            return true;
        }
        result.times = SampleTimes{.receive_time_ns = clock.realtime_ns(),
                                   .receive_mono_ns = clock.monotonic_ns()};
        result.read.duration_ns = result.times.receive_mono_ns - before;
        result.read.made = true;
        result.sample_count = sink.samples().size();
        result.dropped = sink.dropped();
        if (result.read.status == HalStatus::GONE) {
            return let_go();
        }
    }
    mailbox.answer();
    return true;
}

}  // namespace scada::driver::detail
