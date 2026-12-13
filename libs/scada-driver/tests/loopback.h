#ifndef SCADA_DRIVER_TESTS_LOOPBACK_H
#define SCADA_DRIVER_TESTS_LOOPBACK_H

// The in-process loopback of the conformance tests: simulated devices that
// answer the test protocol's frames (test_protocol.h) and report every
// request they receive, in order, with its time (contract section 14, item
// 11), and a loop that drives a channel's Scheduler and the protocol over
// them on an injected clock. Nothing sleeps: time moves only when the loop
// waits for the scheduler's wake time or an exchange takes its duration.

#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/protocol.h"
#include "scada/driver/scheduler.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <utility>
#include <vector>

namespace scada::driver::test {

// One request a simulated device received.
struct LoggedRequest {
    std::int64_t time_ns = 0;
    std::uint8_t unit_id = 0;
    std::uint8_t space = 0;
    std::uint32_t first = 0;
    std::uint16_t count = 0;
    bool write = false;
    std::uint64_t value = 0;  // a write's units, high first
};

// The devices on one simulated line, by unit id. A register that is not
// mapped answers as an illegal address; a side-effect range clears on read
// and counts its reads.
class SimBus {
public:
    // Maps registers `first` to `last` of `space` on `unit_id`, all 0.
    void map(std::uint8_t unit_id, std::uint8_t space, std::uint32_t first,
             std::uint32_t last);
    void set(std::uint8_t unit_id, std::uint8_t space, std::uint32_t address,
             std::uint16_t value);
    // Takes register `address` of `space` off `unit_id`: an illegal
    // address from now on, as a device reconfigured under the driver.
    void unmap(std::uint8_t unit_id, std::uint8_t space, std::uint32_t address);
    // Registers whose read clears them (6.6).
    void side_effect(std::uint8_t unit_id, std::uint8_t space,
                     std::uint32_t first, std::uint32_t last);

    // How a unit answers, for the fault tests (7.1 to 7.4).
    enum class Fault : std::uint8_t {
        NONE = 0,     // as mapped
        SILENT,       // no answer at all: a dead unit
        BUSY,         // a busy answer
        UNREACHABLE,  // a gateway's answer that it cannot reach the unit
        GARBAGE,      // a frame no answer has: broken
        ABSENT,       // an answer that the points are not on this device
        // A gateway's answer that it forwarded the request and the unit did
        // not answer (R-19); to a write, the write was executed.
        TARGET_SILENT,
        // A read answered with its data, every point "no value", or
        // reported invalid (AnswerStatus NO_VALUE, VALUES_INVALID); a write
        // as mapped.
        NO_VALUE,
        VALUES_INVALID,
        // A read answered as a whole that the device cannot serve its
        // values now (AnswerStatus DEVICE_INVALID; a Modbus exception 08);
        // a write as mapped.
        DEVICE_INVALID,
        // A read answered as a whole that the device refuses service
        // (AnswerStatus REFUSES_SERVICE; a Modbus exception 04, D-278); a
        // write as mapped.
        REFUSES_SERVICE,
        // A read answered whole with a status the test protocol decodes as
        // ECHO_MISMATCH (D-285); a write as mapped.
        ECHO_MISMATCH,
    };
    void fault(std::uint8_t unit_id, Fault fault) { faults_[unit_id] = fault; }
    // Serial noise on a live unit (#147): each read of `unit_id` gets no
    // answer with a chance of `per_mille` in 1000, by a fixed pseudo-random
    // sequence of the bus, so every run drops the same reads. 0 ends it.
    void lossy(std::uint8_t unit_id, std::uint32_t per_mille) {
        lossy_[unit_id] = per_mille;
    }
    // Requests of `unit_id` that start at a register from `first` to `last`
    // get no answer: a device that answers one block and never another.
    void silent_from(std::uint8_t unit_id, std::uint32_t first,
                     std::uint32_t last = UINT32_MAX) {
        silent_from_[unit_id] = {first, last};
    }

    // Requests of `unit_id` that start at register `first` are answered
    // busy.
    void busy_at(std::uint8_t unit_id, std::uint32_t first) {
        busy_at_[unit_id] = first;
    }

    // How the next writes to a unit are answered, in turn; once the script
    // is used up, OK (D-180). A unit-wide Fault applies first.
    enum class WriteAnswer : std::uint8_t {
        OK = 0,       // the registers are set
        REFUSED,      // refused with the code given
        BUSY,         // busy, not executed
        SILENT,       // no answer
        UNREACHABLE,  // a gateway's answer that it cannot reach the unit
        GARBAGE,      // a frame no answer has
        // The unit executes it, and a gateway answers that the unit did not
        // answer (R-19): the worst case of a forwarded write.
        TARGET_SILENT,
        // The unit executes it and answers OK with another count than the
        // request's: an echo that does not match (D-285).
        ECHO_OTHER,
    };
    void script_writes(
        std::uint8_t unit_id,
        std::vector<std::pair<WriteAnswer, std::uint16_t>> answers) {
        write_script_[unit_id] = std::move(answers);
    }
    // Counts a write frame; the count since the start.
    std::uint64_t note_write() noexcept { return ++writes_; }
    [[nodiscard]] std::uint64_t writes() const noexcept { return writes_; }
    [[nodiscard]] std::uint16_t value(std::uint8_t unit_id, std::uint8_t space,
                                      std::uint32_t address) const;

    // The answer to one request frame at `now_ns`; logs it.
    std::vector<std::byte> answer(std::span<const std::byte> request,
                                  std::int64_t now_ns);

    [[nodiscard]] const std::vector<LoggedRequest>& log() const noexcept {
        return log_;
    }
    // Requests that touched a side-effect register.
    [[nodiscard]] std::size_t side_effect_reads() const noexcept {
        return side_effect_reads_;
    }

private:
    using Key = std::pair<std::uint32_t,
                          std::uint32_t>;  // (unit << 8 | space, address)
    std::map<Key, std::uint16_t> registers_;
    std::map<Key, bool> clears_;
    std::map<std::uint8_t, Fault> faults_;
    std::map<std::uint8_t, std::pair<std::uint32_t, std::uint32_t>>
        silent_from_;
    std::map<std::uint8_t, std::uint32_t> busy_at_;
    std::map<std::uint8_t, std::uint32_t> lossy_;  // per mille
    // xorshift64 from a fixed seed (the golden ratio's bits): the same
    // drops on every standard library.
    static constexpr std::uint64_t NOISE_SEED = 0x9E3779B97F4A7C15ULL;
    std::uint64_t noise_state_ = NOISE_SEED;
    std::map<std::uint8_t, std::vector<std::pair<WriteAnswer, std::uint16_t>>>
        write_script_;
    // Whether `lossy` drops this read of `unit_id`; draws from the sequence
    // only for a lossy unit.
    bool lost(std::uint8_t unit_id);
    std::vector<std::byte> answer_write(std::span<const std::byte> request,
                                        std::uint8_t unit_id, Fault fault);
    std::vector<LoggedRequest> log_;
    std::size_t side_effect_reads_ = 0;
    std::uint64_t writes_ = 0;
};

// CS 4.6 default of `max_pending_writes`.
inline constexpr std::size_t DEFAULT_PENDING_ORDERS = 16;

// What the loop did at one choice.
struct LoopEvent {
    std::int64_t time_ns = 0;
    Choice choice;
    DecodeResult::Kind result = DecodeResult::Kind::BROKEN;
    std::vector<DeliveredSample> samples;
};

// Drives one channel: takes the scheduler's choices, encodes, lets the bus
// answer, frames and decodes, and tells the scheduler of a refused request.
class Loop {
public:
    Loop(const CompiledChannel& channel, const FrameProtocol& protocol,
         SimBus& bus, std::int64_t start_ns, std::int64_t exchange_ns,
         std::size_t max_pending_orders = DEFAULT_PENDING_ORDERS);

    // Runs until `end_ns`, or until the scheduler is idle.
    void run_until(std::int64_t end_ns);

    [[nodiscard]] Scheduler& scheduler() noexcept { return scheduler_; }
    [[nodiscard]] std::int64_t now() const noexcept { return now_ns_; }
    [[nodiscard]] const std::vector<LoopEvent>& events() const noexcept {
        return events_;
    }

private:
    void exchange(const Choice& choice);

    const CompiledChannel* channel_;
    const FrameProtocol* protocol_;
    SimBus* bus_;
    Scheduler scheduler_;
    ChannelState channel_state_;
    std::vector<DeviceState> device_states_;
    std::vector<std::byte> tx_;
    std::vector<DeliveredSample> sink_storage_;
    std::int64_t now_ns_;
    std::int64_t exchange_ns_;
    std::vector<LoopEvent> events_;
};

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_LOOPBACK_H
