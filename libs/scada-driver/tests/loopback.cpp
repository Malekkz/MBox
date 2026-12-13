#include "loopback.h"

#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/scheduler.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace scada::driver::test {

namespace {

constexpr std::uint8_t GARBAGE_STATUS = 0xEE;

constexpr unsigned BYTE_BITS = 8;
constexpr std::uint64_t BYTE_MASK = 0xFFU;
constexpr unsigned UNIT_BITS = 16;  // a register of the test protocol
constexpr std::size_t TX_BYTES = 256;
constexpr std::size_t SINK_SAMPLES = 256;
// xorshift64's shifts (Marsaglia), and the per-mille scale of `lossy`.
constexpr unsigned XORSHIFT_A = 13;
constexpr unsigned XORSHIFT_B = 7;
constexpr unsigned XORSHIFT_C = 17;
constexpr std::uint64_t PER_MILLE = 1000;

std::uint64_t get(std::span<const std::byte> bytes, std::size_t offset,
                  std::size_t width) {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < width; ++index) {
        value = (value << BYTE_BITS) |
                std::to_integer<std::uint64_t>(bytes[offset + index]);
    }
    return value;
}

void append(std::vector<std::byte>& out, std::uint64_t value,
            std::size_t width) {
    for (std::size_t index = 0; index < width; ++index) {
        out.push_back(static_cast<std::byte>(
            (value >> (BYTE_BITS * (width - 1 - index))) & BYTE_MASK));
    }
}

std::uint32_t key_of(std::uint8_t unit_id, std::uint8_t space) {
    return (std::uint32_t{unit_id} << BYTE_BITS) | space;
}

}  // namespace

void SimBus::map(std::uint8_t unit_id, std::uint8_t space, std::uint32_t first,
                 std::uint32_t last) {
    for (std::uint32_t address = first; address <= last; ++address) {
        registers_.try_emplace(Key{key_of(unit_id, space), address}, 0);
    }
}

void SimBus::unmap(std::uint8_t unit_id, std::uint8_t space,
                   std::uint32_t address) {
    registers_.erase(Key{key_of(unit_id, space), address});
}

void SimBus::set(std::uint8_t unit_id, std::uint8_t space,
                 std::uint32_t address, std::uint16_t value) {
    registers_[Key{key_of(unit_id, space), address}] = value;
}

void SimBus::side_effect(std::uint8_t unit_id, std::uint8_t space,
                         std::uint32_t first, std::uint32_t last) {
    for (std::uint32_t address = first; address <= last; ++address) {
        clears_[Key{key_of(unit_id, space), address}] = true;
    }
}

namespace {

// The status of an answer that carries its data: OK, or the outcome every
// point has under `fault` (NO_VALUE, VALUES_INVALID).
AnswerStatus data_status(SimBus::Fault fault) noexcept {
    if (fault == SimBus::Fault::NO_VALUE) {
        return AnswerStatus::NO_VALUE;
    }
    if (fault == SimBus::Fault::VALUES_INVALID) {
        return AnswerStatus::VALUES_INVALID;
    }
    return AnswerStatus::OK;
}

// The status of a read answered as a whole on `fault`, with no data;
// none when the fault does not answer so.
std::optional<AnswerStatus> whole_status(SimBus::Fault fault) {
    switch (fault) {
        case SimBus::Fault::ABSENT:
            return AnswerStatus::ABSENT;
        case SimBus::Fault::DEVICE_INVALID:
            return AnswerStatus::DEVICE_INVALID;
        case SimBus::Fault::REFUSES_SERVICE:
            return AnswerStatus::REFUSES_SERVICE;
        case SimBus::Fault::BUSY:
            return AnswerStatus::BUSY;
        case SimBus::Fault::UNREACHABLE:
            return AnswerStatus::UNREACHABLE;
        case SimBus::Fault::TARGET_SILENT:
            return AnswerStatus::TARGET_SILENT;
        case SimBus::Fault::ECHO_MISMATCH:
            return AnswerStatus::ECHO_MISMATCH;
        default:
            return std::nullopt;
    }
}

}  // namespace

std::vector<std::byte> SimBus::answer(std::span<const std::byte> request,
                                      std::int64_t now_ns) {
    const auto tid = get(request, 0, 2);
    const auto unit_id = static_cast<std::uint8_t>(get(request, 2, 1));
    const auto space = static_cast<std::uint8_t>(get(request, 4, 1));
    const auto first = static_cast<std::uint32_t>(get(request, 5, 4));
    const auto count = static_cast<std::uint16_t>(get(request, 9, 2));
    const bool write = request[3] == WRITE_KIND;
    std::uint64_t value = 0;
    for (std::size_t index = 0;
         write && index < count &&
         REQUEST_BYTES + (2 * index) + 2 <= request.size();
         ++index) {
        value =
            (value << UNIT_BITS) | get(request, REQUEST_BYTES + (2 * index), 2);
    }
    log_.push_back(LoggedRequest{.time_ns = now_ns,
                                 .unit_id = unit_id,
                                 .space = space,
                                 .first = first,
                                 .count = count,
                                 .write = write,
                                 .value = value});
    std::vector<std::byte> out;
    const auto fault = faults_.find(unit_id);
    Fault now_fault = fault == faults_.end() ? Fault::NONE : fault->second;
    if (write) {
        return answer_write(request, unit_id, now_fault);
    }
    const auto busy = busy_at_.find(unit_id);
    if (busy != busy_at_.end() && busy->second == first) {
        now_fault = Fault::BUSY;
    }
    // A lossy unit's draw comes first, so every read of it draws.
    const auto silent = silent_from_.find(unit_id);
    if (lost(unit_id) || now_fault == Fault::SILENT ||
        (silent != silent_from_.end() && first >= silent->second.first &&
         first <= silent->second.second)) {
        return out;
    }
    append(out, tid, 2);
    append(out, unit_id, 1);
    if (now_fault == Fault::GARBAGE) {
        // A status no answer has, with data: frame_state says BROKEN.
        append(out, GARBAGE_STATUS, 1);
        append(out, 1, 2);
        append(out, 0, 2);
        return out;
    }
    if (const std::optional<AnswerStatus> status = whole_status(now_fault)) {
        append(out, static_cast<std::uint8_t>(*status), 1);
        append(out, 0, 2);
        return out;
    }
    bool mapped = true;
    bool clears = false;
    for (std::uint32_t address = first; address < first + count; ++address) {
        const Key key{key_of(unit_id, space), address};
        mapped = mapped && registers_.contains(key);
        clears = clears || clears_.contains(key);
    }
    if (!mapped) {
        append(out, static_cast<std::uint8_t>(AnswerStatus::ILLEGAL_ADDRESS),
               1);
        append(out, 0, 2);
        return out;
    }
    if (clears) {
        ++side_effect_reads_;
    }
    append(out, static_cast<std::uint8_t>(data_status(now_fault)), 1);
    append(out, count, 2);
    for (std::uint32_t address = first; address < first + count; ++address) {
        const Key key{key_of(unit_id, space), address};
        append(out, registers_[key], 2);
        if (clears_.contains(key)) {
            registers_[key] = 0;
        }
    }
    return out;
}

std::uint16_t SimBus::value(std::uint8_t unit_id, std::uint8_t space,
                            std::uint32_t address) const {
    const auto found = registers_.find(Key{key_of(unit_id, space), address});
    return found == registers_.end() ? 0 : found->second;
}

bool SimBus::lost(std::uint8_t unit_id) {
    const auto lossy = lossy_.find(unit_id);
    if (lossy == lossy_.end() || lossy->second == 0) {
        return false;
    }
    noise_state_ ^= noise_state_ << XORSHIFT_A;
    noise_state_ ^= noise_state_ >> XORSHIFT_B;
    noise_state_ ^= noise_state_ << XORSHIFT_C;
    return noise_state_ % PER_MILLE < lossy->second;
}

std::vector<std::byte> SimBus::answer_write(std::span<const std::byte> request,
                                            std::uint8_t unit_id, Fault fault) {
    note_write();
    const auto tid = get(request, 0, 2);
    const auto space = static_cast<std::uint8_t>(get(request, 4, 1));
    const auto first = static_cast<std::uint32_t>(get(request, 5, 4));
    const auto count = static_cast<std::uint16_t>(get(request, 9, 2));
    WriteAnswer how = WriteAnswer::OK;
    std::uint16_t code = 0;
    auto& script = write_script_[unit_id];
    if (!script.empty()) {
        how = script.front().first;
        code = script.front().second;
        script.erase(script.begin());
    }
    switch (fault) {
        case Fault::SILENT:
            how = WriteAnswer::SILENT;
            break;
        case Fault::BUSY:
            how = WriteAnswer::BUSY;
            break;
        case Fault::UNREACHABLE:
            how = WriteAnswer::UNREACHABLE;
            break;
        case Fault::GARBAGE:
            how = WriteAnswer::GARBAGE;
            break;
        case Fault::TARGET_SILENT:
            how = WriteAnswer::TARGET_SILENT;
            break;
        case Fault::NONE:
        case Fault::ABSENT:
        case Fault::NO_VALUE:
        case Fault::VALUES_INVALID:
        case Fault::DEVICE_INVALID:
        case Fault::REFUSES_SERVICE:
        case Fault::ECHO_MISMATCH:
            break;
    }
    std::vector<std::byte> out;
    if (how == WriteAnswer::SILENT) {
        return out;
    }
    append(out, tid, 2);
    append(out, unit_id, 1);
    AnswerStatus status = AnswerStatus::OK;
    std::uint16_t field = count;
    if (how == WriteAnswer::TARGET_SILENT) {
        status = AnswerStatus::TARGET_SILENT;
        field = 0;
    } else if (how == WriteAnswer::ECHO_OTHER) {
        field = static_cast<std::uint16_t>(count + 1);
    }
    switch (how) {
        case WriteAnswer::OK:
        case WriteAnswer::TARGET_SILENT:
        case WriteAnswer::ECHO_OTHER:
            for (std::uint32_t index = 0; index < count; ++index) {
                registers_[Key{key_of(unit_id, space), first + index}] =
                    static_cast<std::uint16_t>(get(
                        request,
                        REQUEST_BYTES + (2 * static_cast<std::size_t>(index)),
                        2));
            }
            break;
        case WriteAnswer::REFUSED:
            status = AnswerStatus::REFUSED;
            field = code;
            break;
        case WriteAnswer::BUSY:
            status = AnswerStatus::BUSY;
            field = 0;
            break;
        case WriteAnswer::UNREACHABLE:
            status = AnswerStatus::UNREACHABLE;
            field = 0;
            break;
        case WriteAnswer::GARBAGE:
            append(out, GARBAGE_STATUS, 1);
            append(out, 1, 2);
            append(out, 0, 2);
            return out;
        case WriteAnswer::SILENT:
            break;
    }
    append(out, static_cast<std::uint8_t>(status), 1);
    append(out, field, 2);
    return out;
}

Loop::Loop(const CompiledChannel& channel, const FrameProtocol& protocol,
           SimBus& bus, std::int64_t start_ns, std::int64_t exchange_ns,
           std::size_t max_pending_orders)
    : channel_(&channel),
      protocol_(&protocol),
      bus_(&bus),
      scheduler_(channel, max_pending_orders, start_ns),
      device_states_(channel.devices.size()),
      tx_(TX_BYTES),
      sink_storage_(SINK_SAMPLES),
      now_ns_(start_ns),
      exchange_ns_(exchange_ns) {}

void Loop::exchange(const Choice& choice) {
    LoopEvent event{.time_ns = now_ns_,
                    .choice = choice,
                    .result = DecodeResult::Kind::BROKEN,
                    .samples = {}};
    if (choice.kind == Choice::Kind::ORDER) {
        // The content of an order arrives with the command slices; here the
        // step is only scheduled and logged.
        events_.push_back(std::move(event));
        now_ns_ += exchange_ns_;
        return;
    }
    const CompiledDevice& device = channel_->devices[choice.device];
    const Request& request = device.plan.requests[choice.request];
    Attempt attempt;
    TxBuffer buffer{.bytes = tx_};
    const EncodeResult encoded =
        protocol_->encode(device, channel_state_, request, attempt, buffer);
    EXPECT_EQ(encoded.kind, EncodeResult::Kind::OK);
    const std::vector<std::byte> answer =
        bus_->answer(std::span(tx_).first(encoded.length), now_ns_);
    const FrameState state = protocol_->frame_state(request, attempt, answer);
    EXPECT_EQ(state.kind, FrameState::Kind::COMPLETE);
    SampleSink sink(sink_storage_);
    const DecodeResult result =
        protocol_->decode(device, device_states_[choice.device], request,
                          attempt, std::span(answer).first(state.length), sink);
    event.result = result.kind;
    event.samples.assign(sink.samples().begin(), sink.samples().end());
    if (result.kind == DecodeResult::Kind::SPLIT) {
        (void)scheduler_.refused(choice.device, choice.request);
    }
    events_.push_back(std::move(event));
    now_ns_ += exchange_ns_;
}

void Loop::run_until(std::int64_t end_ns) {
    while (now_ns_ < end_ns) {
        const Choice choice = scheduler_.take(now_ns_);
        if (choice.kind == Choice::Kind::IDLE) {
            return;
        }
        if (choice.kind == Choice::Kind::WAIT) {
            now_ns_ = choice.wake_ns;
            continue;
        }
        exchange(choice);
    }
}

}  // namespace scada::driver::test
