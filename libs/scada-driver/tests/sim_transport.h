#ifndef SCADA_DRIVER_TESTS_SIM_TRANSPORT_H
#define SCADA_DRIVER_TESTS_SIM_TRANSPORT_H

// A transport and a clock for the channel engine's tests: the transport
// hands each frame to a SimBus and delivers its answer after a fixed
// latency, on a clock that moves only when the engine waits. Connects can
// be refused and the peer can close, on cue. A tag sink records what the
// engine writes.

#include "loopback.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/failure.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::test {

class SimClock final : public Clock {
public:
    // CLOCK_REALTIME runs this far ahead of CLOCK_MONOTONIC.
    static constexpr std::int64_t REALTIME_OFFSET_NS = 1'000'000'000'000'000;

    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return now_ns_;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return now_ns_ + REALTIME_OFFSET_NS;
    }
    // Moves the clock forward to `time_ns`; never back.
    void advance_to(std::int64_t time_ns) noexcept {
        now_ns_ = std::max(now_ns_, time_ns);
    }

private:
    std::int64_t now_ns_ = 0;
};

class SimTransport final : public Transport {
public:
    SimTransport(SimBus& bus, SimClock& clock, std::int64_t latency_ns)
        : bus_(&bus), clock_(&clock), latency_ns_(latency_ns) {}

    // The next `count` connects are refused, each after `refuse_ns`.
    void refuse_connects(int count, std::int64_t refuse_ns) noexcept {
        refusals_ = count;
        refuse_ns_ = refuse_ns;
    }
    // The next `count` connects fail at once (no route, a port that will
    // not open): FAILED.
    void fail_connects(int count) noexcept { failures_ = count; }
    // The connects that fail fail for want of permission (`denied`).
    // The RS-485 settings and the port's path a connect reports (0.27).
    void report_rs485(Rs485 rs485, std::string port) {
        rs485_ = rs485;
        port_ = std::move(port);
    }
    [[nodiscard]] Rs485 rs485() const noexcept override { return rs485_; }
    [[nodiscard]] std::string_view port() const noexcept override {
        return port_;
    }
    void deny_access(bool denied) noexcept { denying_ = denied; }
    [[nodiscard]] bool denied() const noexcept override {
        return denying_ && last_failed_;
    }
    // Each connect takes `delay_ns`: past its deadline it is a TIMEOUT.
    void connect_delay(std::int64_t delay_ns) noexcept {
        connect_delay_ns_ = delay_ns;
    }
    // The peer closes the connection now.
    void close_by_peer() noexcept { peer_closed_ = true; }
    // Every connect and receive from now on is given up as a stop would
    // (the wake descriptor readable, DI 10).
    void abandon() noexcept { abandon_ = true; }
    // The peer closes the connection right after the next `checks` calls of
    // `closed_by_peer`, which still answer false.
    void close_by_peer_after_checks(int checks) noexcept {
        close_after_checks_ = checks;
    }
    // The next `count` connects are accepted and closed by the peer at once.
    void close_on_connect(int count) noexcept { closing_connects_ = count; }
    // Unit `unit_id` answers after `latency_ns` instead of the default.
    void latency(std::uint8_t unit_id, std::int64_t latency_ns) {
        latencies_[unit_id] = latency_ns;
    }
    // Bytes that arrive at `arrival_ns` on their own: a stale frame, a late
    // answer, noise during a quiet time.
    void inject(std::vector<std::byte> bytes, std::int64_t arrival_ns) {
        deliveries_.push_back(
            {.arrival_ns = arrival_ns, .bytes = std::move(bytes)});
    }
    // The next `count` sends are taken only in part.
    void partial_sends(int count) noexcept { partial_sends_ = count; }
    // Bytes that arrive with the next answer, in the same read: on a stream
    // the start of a later frame, on a serial line noise.
    void trailing(std::vector<std::byte> bytes) {
        trailing_ = std::move(bytes);
    }
    // The next receive starts `stall_ns` late: a worker that was not
    // scheduled in time (7.1).
    void stall_next_receive(std::int64_t stall_ns) noexcept {
        stall_ns_ = stall_ns;
    }
    // A send while bytes are still arriving collides with them: the request
    // is lost and the bus never sees it (a half-duplex line).
    void collisions(bool enabled) noexcept { collisions_ = enabled; }
    // The next request to `unit_id` gets no answer, but `after_ns` after the
    // send a burst of bytes starts that lasts `length_ns`, one byte every
    // millisecond: a late answer, or noise.
    void late_burst(std::uint8_t unit_id, std::int64_t after_ns,
                    std::int64_t length_ns) noexcept {
        burst_unit_ = unit_id;
        burst_after_ns_ = after_ns;
        burst_length_ns_ = length_ns;
    }
    // The next answer of `unit_id` arrives in pieces of `chunk_bytes`, the
    // first after the unit's latency and each next one `gap_ns` later: a
    // gateway that forwards a serial line's answer as it comes (7.1;
    // D-372).
    void chunked(std::uint8_t unit_id, std::size_t chunk_bytes,
                 std::int64_t gap_ns) noexcept {
        chunk_unit_ = unit_id;
        chunk_bytes_ = chunk_bytes;
        chunk_gap_ns_ = gap_ns;
    }
    // Bytes from `from_ns` to `to_ns`, one every millisecond.
    void noise(std::int64_t from_ns, std::int64_t to_ns);
    [[nodiscard]] std::size_t collided() const noexcept { return collided_; }
    // The next receive returns OK with no byte: a read of 0, the peer's
    // close as a socket reports it.
    void empty_read() noexcept { empty_read_ = true; }
    // The next `count` sends fail with nothing sent.
    void failed_sends(int count) noexcept { failed_sends_ = count; }

    IoStatus connect(std::int64_t deadline_ns) noexcept override;
    void close(bool abortive) noexcept override;
    [[nodiscard]] bool closed_by_peer() noexcept override {
        const bool closed = open_ && peer_closed_;
        if (close_after_checks_ > 0) {
            --close_after_checks_;
            peer_closed_ = peer_closed_ || close_after_checks_ == 0;
        }
        return closed;
    }
    IoStatus send(std::span<const std::byte> frame) noexcept override;
    // Every abort_on_close call, and the wake descriptor at each send
    // (D-181: a write step is sent with none, and abortive).
    void abort_on_close(bool abortive) noexcept override {
        aborts_.push_back(abortive);
        abortive_ = abortive;
    }
    [[nodiscard]] const std::vector<bool>& aborts() const noexcept {
        return aborts_;
    }
    [[nodiscard]] const std::vector<std::pair<int, bool>>& sends()
        const noexcept {
        return sends_;
    }
    IoStatus receive(std::span<std::byte> into, std::int64_t deadline_ns,
                     std::size_t& received) noexcept override;
    // Drops what has arrived by now; later bytes still arrive.
    bool discard_input() noexcept override;
    [[nodiscard]] int poll_fd() const noexcept override { return -1; }

    [[nodiscard]] int connects() const noexcept { return connects_; }
    [[nodiscard]] int abortive_closes() const noexcept {
        return abortive_closes_;
    }
    // Closes in order (FIN), counted whether or not it was open.
    [[nodiscard]] int orderly_closes() const noexcept {
        return orderly_closes_;
    }
    [[nodiscard]] const std::vector<std::int64_t>& connect_times()
        const noexcept {
        return connect_times_;
    }

private:
    std::vector<bool> aborts_;
    std::vector<std::pair<int, bool>> sends_;  // wake, abortive
    bool abortive_ = false;
    struct Delivery {
        std::int64_t arrival_ns = 0;
        std::vector<std::byte> bytes;
    };

    SimBus* bus_;
    SimClock* clock_;
    std::int64_t latency_ns_;
    std::map<std::uint8_t, std::int64_t> latencies_;
    bool open_ = false;
    bool peer_closed_ = false;
    bool abandon_ = false;
    int refusals_ = 0;
    std::int64_t refuse_ns_ = 0;
    std::int64_t connect_delay_ns_ = 0;
    std::uint8_t chunk_unit_ = 0;  // 0: no answer is chunked
    std::size_t chunk_bytes_ = 0;
    std::int64_t chunk_gap_ns_ = 0;
    int closing_connects_ = 0;
    int partial_sends_ = 0;
    int failures_ = 0;
    Rs485 rs485_{};
    std::string port_;
    bool denying_ = false;
    bool last_failed_ = false;
    int failed_sends_ = 0;
    int connects_ = 0;
    int abortive_closes_ = 0;
    int orderly_closes_ = 0;
    std::vector<std::int64_t> connect_times_;
    std::vector<Delivery> deliveries_;  // in order of arrival
    std::vector<std::byte> trailing_;
    int close_after_checks_ = 0;
    std::int64_t stall_ns_ = 0;
    bool collisions_ = false;
    bool empty_read_ = false;
    std::size_t collided_ = 0;
    std::uint8_t burst_unit_ = 0;
    std::int64_t burst_after_ns_ = 0;
    std::int64_t burst_length_ns_ = 0;
};

// What the engine wrote: the last write of each point, every device state
// in order, and which writes were the samples of one delivery.
class RecordingTags final : public TagSink {
public:
    // The bytes of a STRING's text kept per write, in place, so that
    // recording allocates nothing.
    static constexpr std::size_t TEXT_KEPT = 64;
    struct Written {
        tag::Quality quality = tag::Quality::BAD;
        std::uint16_t flags = 0;
        std::int64_t value = 0;
        std::int64_t time_ns = 0;  // the sample's source time
        int writes = 0;
        // A STRING's text, its first TEXT_KEPT bytes (text()).
        std::array<char, TEXT_KEPT> text_bytes{};
        std::size_t text_size = 0;
    };

    SCADA_RT void write_point(std::uint32_t device, std::uint32_t point,
                              const ProcessedSample& sample) noexcept override;
    SCADA_RT void device_state(std::uint32_t device,
                               DeviceStatus state) noexcept override {
        states_.emplace_back(device, state);
    }
    // Every `<output>.failsafe` write, in order.
    struct FailSafeWritten {
        std::uint32_t device = 0;
        std::uint32_t output = 0;
        std::int64_t state = 0;
        bool in_delivery = false;
    };
    SCADA_RT void fail_safe_state(std::uint32_t device, std::uint32_t output,
                                  std::int64_t state) noexcept override {
        fail_safe_.push_back(FailSafeWritten{.device = device,
                                             .output = output,
                                             .state = state,
                                             .in_delivery = delivering_});
    }
    [[nodiscard]] const std::vector<FailSafeWritten>& fail_safe_writes()
        const noexcept {
        return fail_safe_;
    }
    // The last `<output>.failsafe` written for the output; -1 for none.
    [[nodiscard]] std::int64_t fail_safe(std::uint32_t device,
                                         std::uint32_t output) const {
        std::int64_t last = -1;
        for (const FailSafeWritten& written : fail_safe_) {
            if (written.device == device && written.output == output) {
                last = written.state;
            }
        }
        return last;
    }
    SCADA_RT void delivery_begins() noexcept override {
        nested_ = nested_ || delivering_;
        delivering_ = true;
        begun_ = order_.size();
    }
    SCADA_RT void delivery_ends() noexcept override {
        nested_ = nested_ || !delivering_;
        delivering_ = false;
        deliveries_.emplace_back(begun_, order_.size());
    }
    // The deliveries, in order, as [first, end) ranges of order().
    [[nodiscard]] const std::vector<std::pair<std::size_t, std::size_t>>&
    deliveries() const noexcept {
        return deliveries_;
    }
    // A delivery began inside another, or one ended that had not begun.
    [[nodiscard]] bool nested() const noexcept { return nested_; }

    [[nodiscard]] Written point(std::uint32_t device,
                                std::uint32_t point) const {
        const auto found = points_.find({device, point});
        return found == points_.end() ? Written{} : found->second;
    }
    // The text point `point` of `device` was last written with, up to
    // TEXT_KEPT bytes.
    [[nodiscard]] std::string text(std::uint32_t device,
                                   std::uint32_t point) const {
        const Written written = this->point(device, point);
        return {written.text_bytes.data(), written.text_size};
    }
    [[nodiscard]] bool has_flag(std::uint32_t device, std::uint32_t index,
                                tag::QualityFlag flag) const {
        return (point(device, index).flags &
                static_cast<std::uint16_t>(flag)) != 0;
    }
    [[nodiscard]] const std::vector<std::pair<std::uint32_t, DeviceStatus>>&
    states() const noexcept {
        return states_;
    }
    void channel_link(ChannelLink link) noexcept override {
        links_.push_back(link);
    }
    [[nodiscard]] const std::vector<ChannelLink>& links() const noexcept {
        return links_;
    }
    // Every point write, in order, with what it wrote.
    struct Logged {
        std::uint32_t device = 0;
        std::uint32_t point = 0;
        Written written;
    };
    [[nodiscard]] const std::vector<Logged>& history() const noexcept {
        return history_;
    }
    // Every point write, in order: (device, point).
    [[nodiscard]] const std::vector<std::pair<std::uint32_t, std::uint32_t>>&
    order() const noexcept {
        return order_;
    }

private:
    std::vector<FailSafeWritten> fail_safe_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, Written> points_;
    std::vector<std::pair<std::uint32_t, DeviceStatus>> states_;
    std::vector<ChannelLink> links_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> order_;
    std::vector<Logged> history_;
    std::vector<std::pair<std::size_t, std::size_t>> deliveries_;
    std::size_t begun_ = 0;
    bool delivering_ = false;
    bool nested_ = false;
};

// Steps `engine` until the clock passes `end_ns`, moving the clock to each
// time the engine asks to wait for. Returns the steps taken.
std::size_t run_engine(ChannelEngine& engine, SimClock& clock,
                       std::int64_t end_ns);

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_SIM_TRANSPORT_H
