#include "local_stop.h"

#include "channel_end.h"
#include "channel_opener.h"
#include "fail_safe.h"
#include "log_limit.h"
#include "scada/common/log.h"
#include "scada/driver/compiled.h"
#include "scada/driver/reload.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/transport.h"
#include "scada/tag/types.h"
#include "scan_engine.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace scada::driver::detail {

bool EndFailureLimit::admit(std::string_view output,
                            std::int64_t now_ns) noexcept {
    try {
        const auto [found, added] =
            outputs_.try_emplace(std::string(output), Entry{});
        Entry& entry = found->second;
        if (!added && now_ns < entry.until_ns) {
            ++entry.held;
            return false;
        }
        entry.until_ns = now_ns + LOG_LIMIT_PERIOD_NS;
        return true;
    } catch (const std::bad_alloc&) {
        return true;
    }
}

std::optional<EndFailureLimit::Held> EndFailureLimit::due(std::int64_t now_ns) {
    for (auto each = outputs_.begin(); each != outputs_.end();) {
        Entry& entry = each->second;
        if (now_ns < entry.until_ns) {
            ++each;
            continue;
        }
        if (entry.held > 0) {
            Held out{.output = each->first, .count = entry.held};
            entry = Entry{.until_ns = now_ns + LOG_LIMIT_PERIOD_NS, .held = 0};
            return out;
        }
        // Quiet for a period: forgotten, so that outputs of configurations
        // long gone do not pile up.
        each = outputs_.erase(each);
    }
    return std::nullopt;
}

void log_end_failed(LogQueue* log, const Clock& clock, std::string_view output,
                    std::uint64_t count) noexcept {
    if (log == nullptr) {
        return;
    }
    constexpr std::string_view MESSAGE =
        "output's fail-safe write failed at the end of its channel: its line "
        "is released as it is";
    constexpr std::size_t DIGITS = 20;  // of a 64-bit count
    std::array<char, DIGITS> text{};
    const char* const end =
        std::to_chars(text.data(), text.data() + text.size(), count).ptr;
    const std::string_view number(text.data(), end);
    if (count > 1) {
        (void)log->push(LogLevel::ERROR, clock.realtime_ns(), MESSAGE,
                        {{"MESSAGE_ID", "io-failsafe-end-failed"},
                         {"OUTPUT", output},
                         {"COUNT", number}});
        return;
    }
    (void)log->push(
        LogLevel::ERROR, clock.realtime_ns(), MESSAGE,
        {{"MESSAGE_ID", "io-failsafe-end-failed"}, {"OUTPUT", output}});
}

namespace {

// A level as text into `out`: 0 or 1 for a line, the number for an analogue
// output; `unknown` for none.
std::string_view level_text(const std::optional<TagValue>& level,
                            std::span<char> out) noexcept {
    if (!level.has_value()) {
        return "unknown";
    }
    std::to_chars_result end{};
    switch (level->type) {
        case tag::TagType::BOOL:
            return level->b ? "1" : "0";
        case tag::TagType::INT64:
            end = std::to_chars(out.data(), out.data() + out.size(), level->i);
            break;
        case tag::TagType::UINT64:
            end = std::to_chars(out.data(), out.data() + out.size(), level->u);
            break;
        case tag::TagType::FLOAT64:
            end = std::to_chars(out.data(), out.data() + out.size(), level->f);
            break;
        case tag::TagType::STRING:
            return "unknown";  // no line holds a text
    }
    return end.ec == std::errc{} ? std::string_view(out.data(), end.ptr)
                                 : std::string_view("unknown");
}

}  // namespace

void log_uncontrolled(LogQueue* log, const Clock& clock,
                      std::string_view output,
                      const std::optional<TagValue>& level) noexcept {
    if (log == nullptr) {
        return;
    }
    constexpr std::size_t LEVEL_CHARS = 32;  // the longest shortest double: 24
    std::array<char, LEVEL_CHARS> buffer{};
    const std::string_view text = level_text(level, buffer);
    (void)log->push(LogLevel::NOTICE, clock.realtime_ns(),
                    "output's level is no longer controlled",
                    {{"MESSAGE_ID", "io-failsafe"},
                     {"OUTPUT", output},
                     {"EVENT", "uncontrolled"},
                     {"LEVEL", text}});
    (void)log->push(LogLevel::WARNING, clock.realtime_ns(),
                    "output is no longer served and holds its level: nothing "
                    "controls it",
                    {{"MESSAGE_ID", "io-output-uncontrolled"},
                     {"OUTPUT", output},
                     {"LEVEL", text}});
}

void LocalStop::begin(std::int64_t now,
                      std::int64_t remaining_budget_ns) noexcept {
    if (begun_) {
        return;
    }
    start(now, remaining_budget_ns);
    engine_->request_fail_safe_shutdown();
}

void LocalStop::begin_end(std::int64_t now, std::int64_t remaining_budget_ns,
                          const ChannelEnd& end,
                          EndFailureLimit& failures) noexcept {
    if (begun_) {
        return;
    }
    start(now, remaining_budget_ns);
    failures_ = &failures;
    end_ = &end;
    engine_->request_channel_end(end);
}

void LocalStop::start(std::int64_t now,
                      std::int64_t remaining_budget_ns) noexcept {
    begun_ = true;
    // The engine's stop cycles so far: an end of a reload in place, given
    // up for this stop (d2d-2), counted some already.
    cycles_at_start_ = engine_->stop_cycles();
    // No open from now on, before the close loop (E): a channel that opens
    // during the stop would be closed without its on_shutdown writes.
    opener_->stop();
    deadline_ns_ = now + std::clamp<std::int64_t>(remaining_budget_ns, 0,
                                                  LOCAL_STOP_BOUND_NS);
}

bool LocalStop::step(std::int64_t now) noexcept {
    if (!begun_) {
        return false;
    }
    // The command thread is joined (C): its budget service runs here, so a
    // limited on_shutdown write is granted, or FAILED when the day's
    // budget is spent.
    if (serve_) {
        serve_(now);
    }
    // Settled by a cycle that took this request: any, when none ran
    // before; else two more, since the cycle running at the request may
    // have taken the requests before it and published after it.
    const std::uint64_t needed =
        cycles_at_start_ == 0 ? 1 : cycles_at_start_ + 2;
    if (engine_->stop_cycles() >= needed && engine_->stop_settled()) {
        return true;
    }
    if (now >= deadline_ns_) {
        timed_out_ = true;
        return true;
    }
    return false;
}

LocalStopReport LocalStop::finish(
    const std::function<void(const FailSafeRecord&)>& record) noexcept {
    LocalStopReport report;
    report.timed_out = timed_out_;
    const std::int64_t now = clock_->monotonic_ns();
    const auto rows = static_cast<std::uint32_t>(engine_->fail_safe_rows());
    for (std::uint32_t row = 0; row < rows; ++row) {
        const FailSafeState state = engine_->fail_safe_state(row);
        if (failures_ != nullptr) {
            // A row still PENDING had no attempt: its channel was never
            // open, or its backend holds it. Its line was not driven, and
            // the journal says NOT_APPLIED.
            if (engine_->fail_safe_ending(row) &&
                state == FailSafeState::FAILED) {
                ++report.failed;
                end_failed(row);
            }
            continue;
        }
        if (state == FailSafeState::FAILED) {
            ++report.failed;
            log_row(row, true);
        } else if (state == FailSafeState::PENDING) {
            log_row(row, false);
        }
    }
    // The scan thread has ended: the journal's one producer is now this
    // thread (D-253).
    report.not_applied = engine_->journal_not_applied(now);
    // The write, then the journal, then the release (the owner's ruling on
    // #528). The journal is best-effort and holds nothing back (8.13.5).
    FailSafeRecord taken{};
    while (engine_->take_fail_safe_record(taken)) {
        ++report.journalled;
        if (record) {
            record(taken);
        }
    }
    report.uncontrolled = record_uncontrolled();
    // close_channel only after set_safe_state (13.5): every state the stop
    // cycles took over had its on_shutdown written or left PENDING.
    report.unadopted = opener_->close_all();
    return report;
}

std::size_t LocalStop::record_uncontrolled() noexcept {
    if (end_ == nullptr) {
        return 0;
    }
    std::size_t count = 0;
    for (const OutputAt& place : end_->gone) {
        const CompiledOutput* const output = engine_->output_at(place);
        if (output == nullptr ||
            output->fail_safe.on_shutdown != FailSafeAction::HOLD) {
            continue;
        }
        ++count;
        log_uncontrolled(log_.get(), *clock_, output->name,
                         engine_->last_level(place));
    }
    return count;
}

void LocalStop::end_failed(std::uint32_t row) noexcept {
    const CompiledOutput* output = engine_->fail_safe_output(row);
    if (output != nullptr &&
        failures_->admit(output->name, clock_->monotonic_ns())) {
        log_end_failed(log_.get(), *clock_, output->name, 1);
    }
}

void LocalStop::log_row(std::uint32_t row, bool failed) noexcept {
    if (log_ == nullptr) {
        return;
    }
    const CompiledOutput* output = engine_->fail_safe_output(row);
    const std::string_view name =
        output != nullptr ? std::string_view(output->name) : std::string_view();
    if (failed) {
        // ERROR, as the stop step's io-safe-write-failed: the output is left
        // in a state not known, with no further try (the committee on PR
        // 468; D-305).
        (void)log_->push(
            LogLevel::ERROR, clock_->realtime_ns(),
            "output's fail-safe write failed at the stop",
            {{"MESSAGE_ID", "io-failsafe-stop-failed"}, {"OUTPUT", name}});
        return;
    }
    (void)log_->push(
        LogLevel::WARNING, clock_->realtime_ns(),
        "output's fail-safe write not applied at the stop: "
        "left to the stop step",
        {{"MESSAGE_ID", "io-failsafe-not-applied"}, {"OUTPUT", name}});
}

}  // namespace scada::driver::detail
