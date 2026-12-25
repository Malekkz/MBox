#include "stop_step.h"

#include "fail_safe.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/confstore/store.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/load.h"
#include "scada/driver/transport.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/scada_tag.h"

#include <sys/stat.h>
#include <ctime>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

// Why an output's on_shutdown is not written by the step.
enum class Skip : std::uint8_t { NONE, HOLD, HELD, LIMITED, NOT_COMPILED };

bool limited(const WriteLimits& limits) noexcept {
    return limits.min_interval_ns > 0 || limits.max_per_day > 0;
}

// The order on_shutdown sends, or why none is sent.
Skip choose(const CompiledDevice& device, const CompiledOutput& output,
            const OrderChoice*& choice) noexcept {
    choice = nullptr;
    const OutputFailSafe& fail_safe = output.fail_safe;
    switch (fail_safe.on_shutdown) {
        case FailSafeAction::HOLD:
            return Skip::HOLD;
        case FailSafeAction::NOT_COMPILED:
            return Skip::NOT_COMPILED;
        case FailSafeAction::SAFE:
            choice = fail_safe.safe ? &*fail_safe.safe : nullptr;
            break;
        case FailSafeAction::RELEASE:
            choice = fail_safe.release ? &*fail_safe.release : nullptr;
            break;
    }
    if (choice == nullptr) {
        // `safe` with a `hold` safe state writes nothing (CS 7.2).
        return Skip::HOLD;
    }
    if (!output.held.empty()) {
        return Skip::HELD;
    }
    if (output.point >= device.points.size() ||
        limited(device.points[output.point].write_limits)) {
        return Skip::LIMITED;
    }
    return Skip::NONE;
}

class StepLog {
public:
    StepLog(LogQueue* log, const Clock& clock) noexcept
        : log_(log), clock_(&clock) {}

    void skipped(const CompiledOutput& output, Skip why) noexcept {
        if (log_ == nullptr) {
            return;
        }
        std::string_view reason = "its on_shutdown is not compiled";
        if (why == Skip::HELD) {
            reason = output.held.text();
        } else if (why == Skip::LIMITED) {
            reason = "it has write_limits, whose budget ended with scada-io";
        }
        (void)log_->push(
            LogLevel::WARNING, clock_->realtime_ns(),
            "output's on_shutdown not carried out by the stop step",
            {{"MESSAGE_ID", "io-safe-not-carried-out"},
             {"OUTPUT", output.name},
             {"REASON", reason}});
    }

    void not_written(const CompiledOutput& output,
                     HalWriteResult result) noexcept {
        if (log_ == nullptr) {
            return;
        }
        std::string_view word = "unknown";
        if (result == HalWriteResult::REFUSED) {
            word = "refused";
        } else if (result == HalWriteResult::NOT_WRITTEN) {
            word = "not_written";
        }
        (void)log_->push(LogLevel::ERROR, clock_->realtime_ns(),
                         "output's on_shutdown write failed in the stop step",
                         {{"MESSAGE_ID", "io-safe-write-failed"},
                          {"OUTPUT", output.name},
                          {"RESULT", word}});
    }

    void channel(const CompiledChannel& channel, std::string_view what,
                 LogLevel level) noexcept {
        if (log_ == nullptr) {
            return;
        }
        (void)log_->push(level, clock_->realtime_ns(),
                         "channel not served by the stop step",
                         {{"MESSAGE_ID", "io-safe-channel"},
                          {"CHANNEL", channel.name},
                          {"STATE", what}});
    }

    void done(const StopStepReport& report) noexcept {
        if (log_ == nullptr) {
            return;
        }
        try {
            const std::string written = std::to_string(report.written);
            const std::string failed =
                std::to_string(report.not_written + report.held +
                               report.limited + report.not_compiled);
            const std::string not_opened =
                std::to_string(report.not_opened + report.not_begun);
            // Not a failure: no line of theirs is on the unit (D-351).
            const std::string absent = std::to_string(report.absent);
            (void)log_->push(LogLevel::NOTICE, clock_->realtime_ns(),
                             "stop step done",
                             {{"MESSAGE_ID", "io-safe-done"},
                              {"WRITTEN", written},
                              {"NOT_CARRIED_OUT", failed},
                              {"CHANNELS_NOT_SERVED", not_opened},
                              {"CHANNELS_ABSENT", absent}});
        } catch (const std::bad_alloc&) {
            return;
        }
    }

private:
    LogQueue* log_;
    const Clock* clock_;
};

// One output to write: its device, output and HalWrite.
struct Planned {
    const CompiledOutput* output = nullptr;
    HalWrite write{};
};

// The writes of `channel`, its skipped outputs logged and counted; every
// output's at_start set to HOLD for the open.
void plan_channel(CompiledChannel& channel, std::vector<Planned>& planned,
                  StopStepReport& report, StepLog& log) {
    planned.clear();
    std::uint32_t first_point = 0;
    for (CompiledDevice& device : channel.devices) {
        for (CompiledOutput& output : device.outputs) {
            output.fail_safe.at_start = AtStart::HOLD;
            if (!device.enabled) {
                continue;  // its lines are not in the open (D-334)
            }
            const OrderChoice* choice = nullptr;
            const Skip why = choose(device, output, choice);
            if (why == Skip::HOLD) {
                continue;
            }
            if (why != Skip::NONE) {
                if (why == Skip::HELD) {
                    ++report.held;
                } else if (why == Skip::LIMITED) {
                    ++report.limited;
                } else {
                    ++report.not_compiled;
                }
                log.skipped(output, why);
                continue;
            }
            planned.push_back(Planned{
                .output = &output,
                .write =
                    HalWrite{.point = first_point + output.point,
                             .value = fail_safe_raw(device.points[output.point],
                                                    output, *choice)}});
        }
        first_point += static_cast<std::uint32_t>(device.points.size());
    }
}

// Closes an opened channel on every exit, an exception included, as 13.5
// asks after a successful open (the systems review of PR 361).
class CloseOnExit {
public:
    CloseOnExit(const Hal& hal, const CompiledChannel& channel,
                HalChannelState& state) noexcept
        : hal_(&hal), channel_(&channel), state_(&state) {}
    ~CloseOnExit() { hal_->close_channel(*channel_, *state_); }
    CloseOnExit(const CloseOnExit&) = delete;
    CloseOnExit& operator=(const CloseOnExit&) = delete;
    CloseOnExit(CloseOnExit&&) = delete;
    CloseOnExit& operator=(CloseOnExit&&) = delete;

private:
    const Hal* hal_;
    const CompiledChannel* channel_;
    HalChannelState* state_;
};

// A channel planned in the first pass whose open was FAILED: tried again.
struct Retry {
    CompiledChannel* channel = nullptr;
    std::vector<Planned> planned;
};

// One open of `channel` and, when it is OK, its writes; the lines released
// after them. Counts and logs what it writes; the open's outcome is the
// caller's to count and log.
HalStatus try_channel(const Hal& hal, const CompiledChannel& channel,
                      const std::vector<Planned>& planned,
                      StopStepReport& report, StepLog& log) {
    // Everything the writes need is allocated before the open, so nothing
    // after it can fail for memory.
    std::vector<HalWrite> writes;
    writes.reserve(planned.size());
    for (const Planned& one : planned) {
        writes.push_back(one.write);
    }
    // A result the backend leaves unset reads NOT_WRITTEN; a FAILED call
    // sets each result as far as it got (13.5).
    std::vector<HalWriteResult> results(writes.size(),
                                        HalWriteResult::NOT_WRITTEN);
    std::unique_ptr<HalChannelState> state;
    const HalStatus opened = hal.open_channel(channel, state);
    if (opened != HalStatus::OK || state == nullptr) {
        if (state != nullptr) {
            // A state set with FAILED or ABSENT (a backend that broke
            // 13.5's guarantee): its lines are released all the same.
            hal.close_channel(channel, *state);
        }
        return opened == HalStatus::ABSENT ? HalStatus::ABSENT
                                           : HalStatus::FAILED;
    }
    ++report.opened;
    const CloseOnExit close(hal, channel, *state);
    if (writes.empty()) {
        return HalStatus::OK;
    }
    (void)hal.set_safe_state(channel, *state, writes, results);
    for (std::size_t i = 0; i < planned.size(); ++i) {
        if (results[i] == HalWriteResult::OK) {
            ++report.written;
        } else {
            ++report.not_written;
            log.not_written(*planned[i].output, results[i]);
        }
    }
    return HalStatus::OK;
}

// ABSENT is final: no device of the channel is on the unit, so it has no
// line for anyone to drive (the committee on #525; D-351).
void note_absent(const CompiledChannel& channel, StopStepReport& report,
                 StepLog& log) {
    ++report.absent;
    log.channel(channel, "absent", LogLevel::WARNING);
}

// The step's own pause: a sleep on the monotonic clock, resumed after a
// signal.
void sleep_for(std::int64_t pause_ns) noexcept {
    constexpr std::int64_t NS_PER_S = 1'000'000'000;
    timespec left{.tv_sec = static_cast<time_t>(pause_ns / NS_PER_S),
                  .tv_nsec = static_cast<long>(pause_ns % NS_PER_S)};
    while (::clock_nanosleep(CLOCK_MONOTONIC, 0, &left, &left) == EINTR) {
    }
}

// The channels whose open was FAILED, tried again after each pause while
// the bound allows; those still FAILED at the end are not opened.
void retry_failed(const Hal& hal, std::vector<Retry>& retries,
                  StopStepReport& report, StepLog& log, const Clock& clock,
                  std::int64_t deadline, const StopStepPause& pause) {
    while (!retries.empty() &&
           clock.monotonic_ns() + STOP_STEP_RETRY_NS < deadline) {
        if (pause) {
            pause(STOP_STEP_RETRY_NS);
        } else {
            sleep_for(STOP_STEP_RETRY_NS);
        }
        std::erase_if(retries, [&](const Retry& retry) {
            ++report.open_retries;
            const HalStatus opened =
                try_channel(hal, *retry.channel, retry.planned, report, log);
            if (opened == HalStatus::ABSENT) {
                note_absent(*retry.channel, report, log);
            }
            return opened != HalStatus::FAILED;
        });
    }
    for (const Retry& retry : retries) {
        ++report.not_opened;
        log.channel(*retry.channel, "failed", LogLevel::ERROR);
    }
}

}  // namespace

StopStepReport run_stop_step(const Hal& hal, CompiledConfig& config,
                             const Clock& clock, LogQueue* log,
                             const StopStepPause& pause) noexcept {
    StopStepReport report;
    StepLog step_log(log, clock);
    const std::int64_t deadline = clock.monotonic_ns() + STOP_STEP_BOUND_NS;
    try {
        std::vector<Retry> retries;
        for (CompiledChannel& channel : config.channels) {
            if (!channel.enabled || !channel.not_run.empty()) {
                continue;
            }
            ++report.channels;
            if (clock.monotonic_ns() >= deadline) {
                ++report.not_begun;
                step_log.channel(channel, "bound_passed", LogLevel::ERROR);
                continue;
            }
            std::vector<Planned> planned;
            plan_channel(channel, planned, report, step_log);
            const HalStatus opened =
                try_channel(hal, channel, planned, report, step_log);
            if (opened == HalStatus::ABSENT) {
                note_absent(channel, report, step_log);
            } else if (opened == HalStatus::FAILED) {
                retries.push_back(
                    Retry{.channel = &channel, .planned = std::move(planned)});
            }
        }
        retry_failed(hal, retries, report, step_log, clock, deadline, pause);
    } catch (const std::bad_alloc&) {
        // A channel whose plan could not be made is left as the stop left
        // it; the count says so.
        ++report.not_begun;
    }
    step_log.done(report);
    return report;
}

namespace {

// The link to the current generation in the base directory (TD 3.1).
constexpr std::string_view CURRENT_LINK = "current";

// True when the base directory has no `current`, the base directory itself
// missing included: only then is there no generation (13.4).
bool current_absent(const scada_attach_opts* opts) {
    const std::string base = opts != nullptr && opts->base_dir != nullptr
                                 ? std::string(opts->base_dir)
                                 : std::string(tag::DEFAULT_BASE_DIR);
    const std::string link = base + "/" + std::string(CURRENT_LINK);
    struct stat about {};
    return ::lstat(link.c_str(), &about) != 0 && errno == ENOENT;
}

}  // namespace

GenerationLook look_at_generation(const scada_attach_opts* opts) noexcept {
    GenerationLook look;
    try {
        scada_ctx* ctx = nullptr;
        errno = 0;
        const int code = opts != nullptr ? scada_tag_observe_opts(opts, &ctx)
                                         : scada_tag_observe(&ctx);
        const int error = errno;
        if (code != SCADA_OK) {
            if (code == SCADA_E_IO && error == ENOENT) {
                if (current_absent(opts)) {
                    look.kind = GenerationLook::Kind::NONE;
                    look.reason = "no current generation";
                } else {
                    look.kind = GenerationLook::Kind::DAMAGED;
                    look.reason =
                        "current names a generation whose "
                        "directory or header is gone";
                }
                return look;
            }
            look.reason = "the look at the current generation failed with " +
                          std::to_string(code) + " (errno " +
                          std::to_string(error) + ")";
            return look;
        }
        std::array<std::uint8_t, SCADA_CONFIG_HASH_SIZE> hash{};
        const int read = scada_tag_config_hash(ctx, hash.data());
        scada_tag_detach(ctx);
        if (read != SCADA_OK) {
            look.reason = "the generation's config_hash cannot be read";
            return look;
        }
        static constexpr std::string_view DIGITS = "0123456789abcdef";
        static constexpr unsigned NIBBLE_BITS = 4;
        static constexpr unsigned NIBBLE_MASK = 0x0F;
        for (const std::uint8_t byte : hash) {
            look.config_hash.push_back(DIGITS[byte >> NIBBLE_BITS]);
            look.config_hash.push_back(DIGITS[byte & NIBBLE_MASK]);
        }
        look.kind = GenerationLook::Kind::FOUND;
    } catch (const std::bad_alloc&) {
        look = GenerationLook{};
    }
    return look;
}

namespace {

std::string_view case_of(LoadOutcome outcome) noexcept {
    switch (outcome) {
        case LoadOutcome::NO_MATCH:
            return "no_match";
        case LoadOutcome::REFUSED:
            return "refused";
        case LoadOutcome::UNREADABLE:
            return "unreadable";
        case LoadOutcome::STORE_UNUSABLE:  // never from a load (D-320)
            return "store_unusable";
        case LoadOutcome::DAMAGED:
        case LoadOutcome::LOADED:
            break;
    }
    return "damaged";
}

StepLoad from_loaded(Loaded loaded, StepLoad::Source source) {
    StepLoad out;
    if (loaded.outcome != LoadOutcome::LOADED || loaded.config == nullptr) {
        out.case_name = case_of(loaded.outcome);
        out.reason = std::move(loaded.reason);
        return out;
    }
    out.source = source;
    out.config = std::move(loaded.config);
    return out;
}

StepLoad load_active(const confstore::Store& store, std::string_view process,
                     const Hal& hal, const ZoneSource& zones) {
    StepLoad out;
    out.case_name = "active_unreadable";
    // One open of the active version for the look and the hold, so that
    // `active` moving in between cannot mix two versions (the systems
    // review of PR 361).
    const Result<std::optional<HeldFile>> held =
        hold_active_file(store, process);
    if (!held.ok()) {
        out.reason = "the active version cannot be read: " +
                     std::string(held.status().message());
        return out;
    }
    const std::optional<HeldFile>& file = held.value();
    if (!file.has_value()) {
        out.source = StepLoad::Source::NO_FILE;
        out.case_name = {};
        return out;
    }
    return from_loaded(load_held(*file, process, hal, zones),
                       StepLoad::Source::ACTIVE);
}

}  // namespace

StepLoad stop_step_load(const confstore::Store& store, std::string_view process,
                        const GenerationLook& look, const Hal& hal,
                        const ZoneSource& zones) noexcept {
    try {
        switch (look.kind) {
            case GenerationLook::Kind::FOUND:
                return from_loaded(
                    load_generation(store, process, look.config_hash, hal,
                                    zones),
                    StepLoad::Source::GENERATION);
            case GenerationLook::Kind::NONE:
                return load_active(store, process, hal, zones);
            case GenerationLook::Kind::DAMAGED: {
                StepLoad out;
                out.case_name = "damaged";
                out.reason = look.reason;
                return out;
            }
            case GenerationLook::Kind::REFUSED:
                break;
        }
        if (STEP_FALLS_BACK_ON_A_REFUSED_LOOK) {
            return load_active(store, process, hal, zones);
        }
        StepLoad out;
        out.case_name = "observe_refused";
        out.reason = look.reason;
        return out;
    } catch (const std::bad_alloc&) {
        StepLoad out;
        out.case_name = "unreadable";
        return out;
    }
}

void log_step_load(const StepLoad& load, LogQueue* log,
                   const Clock& clock) noexcept {
    if (log == nullptr) {
        return;
    }
    if (load.source == StepLoad::Source::NOTHING) {
        (void)log->push(LogLevel::ERROR, clock.realtime_ns(),
                        "stop step: no configuration loaded, no output's "
                        "safe state was applied",
                        {{"MESSAGE_ID", "io-safe-not-loaded"},
                         {"CASE", load.case_name},
                         {"REASON", load.reason}});
        return;
    }
    std::string_view source = "generation";
    if (load.source == StepLoad::Source::ACTIVE) {
        source = "active";
    } else if (load.source == StepLoad::Source::NO_FILE) {
        source = "no_file";
    }
    (void)log->push(LogLevel::NOTICE, clock.realtime_ns(),
                    "stop step: configuration chosen",
                    {{"MESSAGE_ID", "io-safe-loaded"}, {"SOURCE", source}});
}

}  // namespace scada::driver::detail
