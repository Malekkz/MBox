#include "selection_log.h"

#include "log_limit.h"
#include "scada/common/log.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

namespace scada::driver::detail {

namespace {

// The causes logged, as LogLimit's kinds: TIMEOUT to ANSWER_LOST.
constexpr auto FIRST_LOGGED = static_cast<std::size_t>(SelectionEnd::TIMEOUT);
constexpr std::size_t LOGGED_ENDS =
    static_cast<std::size_t>(SelectionEnd::ANSWER_LOST) - FIRST_LOGGED + 1;

// Decimal digits of the largest 64-bit unsigned value.
constexpr std::size_t DIGITS = 20;

// `value` in decimal, without allocating.
class Number {
public:
    explicit Number(std::uint64_t value) noexcept {
        const auto result = std::to_chars(
            buffer_.data(), buffer_.data() + buffer_.size(), value);
        length_ = static_cast<std::size_t>(result.ptr - buffer_.data());
    }
    [[nodiscard]] std::string_view view() const noexcept {
        return {buffer_.data(), length_};
    }

private:
    std::array<char, DIGITS> buffer_{};
    std::size_t length_ = 0;
};

std::size_t count_outputs(const CompiledConfig& config) noexcept {
    std::size_t outputs = 0;
    for (const CompiledChannel& channel : config.channels) {
        for (const CompiledDevice& device : channel.devices) {
            outputs += device.outputs.size();
        }
    }
    return outputs;
}

}  // namespace

std::string_view selection_end_text(SelectionEnd why) noexcept {
    switch (why) {
        case SelectionEnd::NONE:
            return "none";
        case SelectionEnd::OPERATE:
            return "operate";
        case SelectionEnd::CANCEL:
            return "cancel";
        case SelectionEnd::TIMEOUT:
            return "timeout";
        case SelectionEnd::MODE_CHANGE:
            return "mode change";
        case SelectionEnd::OWNER_DOWN:
            return "mode owner down";
        case SelectionEnd::DEVICE_RESTART:
            return "device restart";
        case SelectionEnd::RELOAD:
            return "reload";
        case SelectionEnd::ANSWER_LOST:
            return "answer lost";
    }
    return "unknown";
}

SelectionLogger::SelectionLogger(const CompiledConfig& config,
                                 std::shared_ptr<LogQueue> queue,
                                 const Clock& clock)
    : queue_(std::move(queue)),
      clock_(&clock),
      limit_(LOGGED_ENDS, count_outputs(config)) {
    names_.reserve(count_outputs(config));
    for (const CompiledChannel& channel : config.channels) {
        for (const CompiledDevice& device : channel.devices) {
            for (const CompiledOutput& output : device.outputs) {
                names_.emplace_back(output.name);
            }
        }
    }
}

void SelectionLogger::selection_ended(std::size_t output,
                                      const CompiledOutput& /*compiled*/,
                                      SelectionEnd why,
                                      std::int64_t now_ns) noexcept {
    const auto cause = static_cast<std::size_t>(why);
    if (cause < FIRST_LOGGED || output >= names_.size()) {
        return;  // asked for (OPERATE, CANCEL), or no output to name
    }
    const std::size_t kind = cause - FIRST_LOGGED;
    if (limit_.admit(kind, output, now_ns) && !push(output, why, 1)) {
        limit_.give_back(kind, output, 1);
    }
}

void SelectionLogger::due(std::int64_t now_ns) noexcept {
    LogSummary summary;
    while ((!queue_ || !queue_->full()) && limit_.next_due(now_ns, summary)) {
        const auto why = static_cast<SelectionEnd>(summary.kind + FIRST_LOGGED);
        if (!push(summary.key, why, summary.count)) {
            limit_.give_back(summary.kind, summary.key, summary.count);
        }
    }
}

void SelectionLogger::flush() noexcept {
    LogSummary summary;
    while ((!queue_ || !queue_->full()) && limit_.next_held(summary)) {
        const auto why = static_cast<SelectionEnd>(summary.kind + FIRST_LOGGED);
        if (!push(summary.key, why, summary.count)) {
            return;  // the queue counts it among its drops
        }
    }
}

bool SelectionLogger::push(std::size_t output, SelectionEnd why,
                           std::uint64_t count) noexcept {
    if (!queue_ || output >= names_.size()) {
        return true;  // nothing to log into: nothing to give back
    }
    const Number number(count);
    // Never the user: who held it is not the log's (Q6).
    return queue_->push(LogLevel::INFO, clock_->realtime_ns(),
                        "selection ended",
                        {{"MESSAGE_ID", "driver-selection-ended"},
                         {"OUTPUT", names_[output]},
                         {"REASON", selection_end_text(why)},
                         {"COUNT", number.view()}});
}

}  // namespace scada::driver::detail
