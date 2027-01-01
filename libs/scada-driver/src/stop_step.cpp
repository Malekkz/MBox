#include "stop_step.h"

#include "fail_safe.h"
#include "running_config.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/load.h"
#include "scada/driver/transport.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/scada_tag.h"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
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

    void unusable(std::string_view reason) noexcept {
        if (log_ == nullptr) {
            return;
        }
        (void)log_->push(
            LogLevel::ERROR, clock_->realtime_ns(),
            "stop step: the configuration scada-io last served is not known; "
            "the current generation's or the active version's is used",
            {{"MESSAGE_ID", "io-safe-running-unusable"}, {"REASON", reason}});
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
            const std::string refused = std::to_string(report.refused);
            (void)log_->push(LogLevel::NOTICE, clock_->realtime_ns(),
                             "stop step done",
                             {{"MESSAGE_ID", "io-safe-done"},
                              {"WRITTEN", written},
                              {"NOT_CARRIED_OUT", failed},
                              {"CHANNELS_NOT_SERVED", not_opened},
                              {"CHANNELS_REFUSED", refused},
                              {"CHANNELS_ABSENT", absent}});
        } catch (const std::bad_alloc&) {
            return;
        }
    }

private:
    LogQueue* log_;
    const Clock* clock_;
};

// The STATE of `io-safe-channel` for a channel the step could not open.
[[nodiscard]] std::string_view state_name(HalStatus opened) noexcept {
    return opened == HalStatus::REFUSED ? "refused" : "failed";
}

// One output to write, and the result of its last try.
struct Planned {
    const CompiledOutput* output = nullptr;
    HalWrite write{};
    HalWriteResult last = HalWriteResult::NOT_WRITTEN;
};

// The writes of `channel`, its skipped outputs logged and counted; each
// output's `at_start` set for the open: HOLD for one to write; NOT_REQUESTED
// for any other, whose line is not touched, so that an input that a reset
// left is not made an output (13.4; CS B.4; D-411).
void plan_channel(CompiledChannel& channel, std::vector<Planned>& planned,
                  StopStepReport& report, StepLog& log) {
    planned.clear();
    std::uint32_t first_point = 0;
    for (CompiledDevice& device : channel.devices) {
        for (CompiledOutput& output : device.outputs) {
            output.fail_safe.at_start = AtStart::NOT_REQUESTED;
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
            output.fail_safe.at_start = AtStart::HOLD;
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

// One channel of the step from its first try to its last. Its lines are
// released when it is destroyed, on every exit, as 13.5 asks after a
// successful open (the systems review of PR 361).
class ChannelStep {
public:
    // The channel's plan, and all the memory its writes need, so that
    // nothing after the open can fail for memory.
    ChannelStep(const Hal& hal, CompiledChannel& channel,
                StopStepReport& report, StepLog& log)
        : hal_(&hal), channel_(&channel), report_(&report), log_(&log) {
        plan_channel(channel, planned_, report, log);
        writes_.reserve(planned_.size());
        results_.reserve(planned_.size());
    }
    ~ChannelStep() { close(); }
    ChannelStep(ChannelStep&& other) noexcept
        : hal_(other.hal_),
          channel_(other.channel_),
          report_(other.report_),
          log_(other.log_),
          planned_(std::move(other.planned_)),
          writes_(std::move(other.writes_)),
          results_(std::move(other.results_)),
          state_(std::move(other.state_)),
          opened_(other.opened_) {}
    ChannelStep(const ChannelStep&) = delete;
    ChannelStep& operator=(const ChannelStep&) = delete;
    ChannelStep& operator=(ChannelStep&&) = delete;

    // Nothing to write: the channel is then not opened (13.4; D-411).
    [[nodiscard]] bool idle() const noexcept { return planned_.empty(); }

    // One try: the open if it is not open yet, then the writes left. True
    // when another try can still help.
    [[nodiscard]] bool attempt() noexcept {
        if (state_ == nullptr) {
            opened_ = open();
            if (opened_ != HalStatus::OK) {
                // Only FAILED can pass later (a line still held, D-354);
                // ABSENT and REFUSED are final (#675).
                return opened_ == HalStatus::FAILED;
            }
        }
        write();
        if (planned_.empty()) {
            close();
        }
        return !planned_.empty();
    }

    // No try is left: what was not written is counted and logged.
    void give_up() noexcept {
        if (state_ == nullptr && opened_ == HalStatus::ABSENT) {
            // Final and no failure (the committee on #525; D-351): no
            // device of the channel is on the unit, so no line of it is
            // left to drive, and no write of it failed.
            ++report_->absent;
            log_->channel(*channel_, "absent", LogLevel::WARNING);
            planned_.clear();
            return;
        }
        if (state_ == nullptr && opened_ != HalStatus::OK) {
            ++report_->not_opened;
            if (opened_ == HalStatus::REFUSED) {
                // A failure at once (13.4; #675): no retry can help.
                ++report_->refused;
            }
            log_->channel(*channel_, state_name(opened_), LogLevel::ERROR);
        }
        fail_rest();
        close();
    }

    // The bound had passed before the first try.
    void not_begun() noexcept {
        ++report_->not_begun;
        log_->channel(*channel_, "bound_passed", LogLevel::ERROR);
        fail_rest();
    }

private:
    HalStatus open() noexcept {
        std::unique_ptr<HalChannelState> state;
        const HalStatus opened =
            hal_->open_channel(*channel_, OpenKind::START, state);
        if (opened == HalStatus::OK && state != nullptr) {
            state_ = std::move(state);
            ++report_->opened;
            return opened;
        }
        if (state != nullptr) {
            // A state set with FAILED or ABSENT (a backend that broke
            // 13.5's guarantee): its lines are released all the same.
            hal_->close_channel(*channel_, *state);
        }
        return opened == HalStatus::OK ? HalStatus::FAILED : opened;
    }

    // Sends the writes left, and keeps those that can still pass.
    void write() noexcept {
        if (planned_.empty()) {
            return;
        }
        // Within the reserved capacity. A result the backend leaves unset
        // reads NOT_WRITTEN; a FAILED call sets each result as far as it
        // got (13.5).
        writes_.clear();
        for (const Planned& one : planned_) {
            writes_.push_back(one.write);
        }
        results_.assign(planned_.size(), HalWriteResult::NOT_WRITTEN);
        (void)hal_->set_safe_state(*channel_, *state_, writes_, results_);
        std::size_t kept = 0;
        for (std::size_t i = 0; i < planned_.size(); ++i) {
            planned_[i].last = results_[i];
            if (results_[i] == HalWriteResult::OK) {
                ++report_->written;
            } else if (results_[i] == HalWriteResult::REFUSED) {
                fail(planned_[i]);
            } else {
                planned_[kept++] = planned_[i];
            }
        }
        planned_.resize(kept);
    }

    void fail(const Planned& one) noexcept {
        ++report_->not_written;
        log_->not_written(*one.output, one.last);
    }
    void fail_rest() noexcept {
        for (const Planned& one : planned_) {
            fail(one);
        }
        planned_.clear();
    }

    void close() noexcept {
        if (state_ != nullptr) {
            hal_->close_channel(*channel_, *state_);
            state_.reset();
        }
    }

    const Hal* hal_;
    const CompiledChannel* channel_;
    StopStepReport* report_;
    StepLog* log_;
    std::vector<Planned> planned_;  // the outputs still to write
    std::vector<HalWrite> writes_;
    std::vector<HalWriteResult> results_;
    std::unique_ptr<HalChannelState> state_;
    HalStatus opened_ = HalStatus::FAILED;
};

// Each channel's first try, in order; the ones another try can help go
// into `again`, which has the room.
void first_tries(const Hal& hal, CompiledConfig& config, const Clock& clock,
                 std::int64_t deadline, StopStepReport& report, StepLog& log,
                 std::vector<ChannelStep>& again) {
    for (CompiledChannel& channel : config.channels) {
        if (!channel.enabled || !channel.not_run.empty()) {
            continue;
        }
        ++report.channels;
        const bool late = clock.monotonic_ns() >= deadline;
        ChannelStep step(hal, channel, report, log);
        if (step.idle()) {
            continue;
        }
        if (late) {
            step.not_begun();
        } else if (step.attempt()) {
            again.push_back(std::move(step));
        } else {
            step.give_up();
        }
    }
}

}  // namespace

void sleep_for(std::int64_t wait_ns) noexcept {
    std::this_thread::sleep_for(std::chrono::nanoseconds(wait_ns));
}

StopStepReport run_stop_step(const Hal& hal, CompiledConfig& config,
                             const Clock& clock, LogQueue* log,
                             const StepWait& wait) noexcept {
    StopStepReport report;
    StepLog step_log(log, clock);
    const std::int64_t deadline = clock.monotonic_ns() + STOP_STEP_BOUND_NS;
    try {
        std::vector<ChannelStep> again;
        again.reserve(config.channels.size());
        first_tries(hal, config, clock, deadline, report, step_log, again);
        while (!again.empty()) {
            const std::int64_t left = deadline - clock.monotonic_ns();
            if (left <= 0) {
                break;
            }
            wait(std::min(left, STOP_STEP_RETRY_NS));
            std::vector<ChannelStep> still;
            still.reserve(again.size());
            for (ChannelStep& step : again) {
                if (step.attempt()) {
                    still.push_back(std::move(step));
                } else {
                    step.give_up();
                }
            }
            again = std::vector<ChannelStep>();
            again.swap(still);
        }
        for (ChannelStep& step : again) {
            step.give_up();
        }
    } catch (const std::bad_alloc&) {
        // A channel whose plan could not be made is left as the stop left
        // it; the count says so.
        ++report.not_begun;
        report.out_of_memory = true;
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

// The newest version that carries both hashes of `running`; NOT_FOUND when
// none does. A version that cannot be read may be the one: its error, so
// that the step does not take another configuration for it.
Result<confstore::VersionNumber> version_of(const confstore::Store& store,
                                            const RunningConfig& running) {
    const Result<confstore::VersionListing> listing = store.list_versions();
    if (!listing.ok()) {
        return listing.status();
    }
    std::vector<confstore::VersionNumber> numbers;
    for (const confstore::VersionEntry& entry : listing.value().entries) {
        if (entry.kind == confstore::EntryKind::VERSION) {
            numbers.push_back(entry.number);
        }
    }
    std::ranges::sort(numbers, std::greater<>());
    Status unread;
    for (const confstore::VersionNumber number : numbers) {
        const Result<confstore::Version> version = store.open_version(number);
        if (!version.ok()) {
            // Gone: removed by retention since the listing.
            if (version.status().code() != StatusCode::NOT_FOUND &&
                unread.ok()) {
                unread = version.status();
            }
            continue;
        }
        const confstore::Meta& meta = version.value().meta;
        if (meta.config_id == running.config_id &&
            meta.config_hash == running.config_hash) {
            return number;
        }
    }
    return unread.ok() ? Status(StatusCode::NOT_FOUND,
                                "no version is the recorded configuration")
                       : unread;
}

StepLoad running_unreadable(std::string_view reason) {
    StepLoad out;
    out.case_name = "running_unreadable";
    out.reason = "the configuration scada-io last served cannot be read: " +
                 std::string(reason);
    return out;
}

// The choice without a record (D-274).
StepLoad load_unrecorded(const confstore::Store& store,
                         std::string_view process, const GenerationLook& look,
                         const Hal& hal, const ZoneSource& zones) {
    switch (look.kind) {
        case GenerationLook::Kind::FOUND:
            return from_loaded(
                load_generation(store, process, look.config_hash, hal, zones),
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
}

}  // namespace

std::optional<StepLoad> load_running(const confstore::Store& store,
                                     std::string_view process,
                                     const RunningRead& running, const Hal& hal,
                                     const ZoneSource& zones,
                                     std::string_view& unusable) {
    const auto* const recorded = std::get_if<RunningConfig>(&running);
    if (recorded == nullptr) {
        const auto* const failure = std::get_if<RunningFailure>(&running);
        unusable =
            name_of(failure == nullptr ? RunningFailure::REFUSED : *failure);
        return std::nullopt;
    }
    const Result<confstore::VersionNumber> version =
        version_of(store, *recorded);
    if (!version.ok()) {
        if (version.status().code() == StatusCode::NOT_FOUND) {
            unusable = "no_match";
            return std::nullopt;
        }
        return running_unreadable(version.status().message());
    }
    const Result<HeldFile> held =
        hold_version_file(store, version.value(), process);
    if (!held.ok()) {
        return running_unreadable(held.status().message());
    }
    return from_loaded(load_held(held.value(), process, hal, zones),
                       StepLoad::Source::RUNNING);
}

StepLoad stop_step_load(const confstore::Store& store, std::string_view process,
                        const RunningRead& running, const GenerationLook& look,
                        const Hal& hal, const ZoneSource& zones) noexcept {
    std::string_view unusable;
    try {
        std::optional<StepLoad> recorded =
            load_running(store, process, running, hal, zones, unusable);
        if (recorded.has_value()) {
            return std::move(*recorded);
        }
        StepLoad out = load_unrecorded(store, process, look, hal, zones);
        out.running_unusable = unusable;
        return out;
    } catch (const std::bad_alloc&) {
        StepLoad out;
        out.case_name = "unreadable";
        out.running_unusable = unusable;
        return out;
    }
}

bool step_failed(const StepLoad& load, const StopStepReport& report) noexcept {
    return load.source == StepLoad::Source::NOTHING || report.not_written > 0 ||
           report.out_of_memory;
}

void log_step_load(const StepLoad& load, LogQueue* log,
                   const Clock& clock) noexcept {
    if (log == nullptr) {
        return;
    }
    if (!load.running_unusable.empty()) {
        StepLog(log, clock).unusable(load.running_unusable);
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
    if (load.source == StepLoad::Source::RUNNING) {
        source = "running";
    } else if (load.source == StepLoad::Source::ACTIVE) {
        source = "active";
    } else if (load.source == StepLoad::Source::NO_FILE) {
        source = "no_file";
    }
    (void)log->push(LogLevel::NOTICE, clock.realtime_ns(),
                    "stop step: configuration chosen",
                    {{"MESSAGE_ID", "io-safe-loaded"}, {"SOURCE", source}});
}

}  // namespace scada::driver::detail
