#ifndef SCADA_DRIVER_SRC_KEPT_LINES_H
#define SCADA_DRIVER_SRC_KEPT_LINES_H

// The lines of the local outputs that stay across a generation change
// (driver interface contract 13.5; #107, D-355). Review by a person:
// fail-safe output behaviour, restart behaviour.
//
// Between the join of the old generation's scan thread and the open under
// the new one, the main thread alone holds these lines open: no other thread
// has their states any more, so there is one writer. It writes them in one
// case only, when the generation change passes its limit (CS 13.5, G6). Once
// the new configuration is ready the lines are closed, and the opener opens
// them right after, each output at the level written last.

#include "channel_end.h"
#include "fail_safe.h"
#include "scada/common/log.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scada/driver/transport.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {

class KeptLines {
public:
    // `hal` and `clock` outlive it; `log` may be null.
    KeptLines(const Hal& hal, const Clock& clock,
              std::shared_ptr<LogQueue> log) noexcept
        : hal_(&hal), clock_(&clock), log_(std::move(log)) {}
    KeptLines(const KeptLines&) = delete;
    KeptLines& operator=(const KeptLines&) = delete;
    KeptLines(KeptLines&&) = delete;
    KeptLines& operator=(KeptLines&&) = delete;
    // As `end`: no line is left held, and none released without its end.
    ~KeptLines();

    // Before any output ends: the outputs that stay, of `config`, which every
    // call reads until the lines are closed and which outlives it or is given
    // to it by `own`. Takes all the memory `hold` and `written` need, so that
    // no line is lost for want of it once the scan is joined. May throw
    // std::bad_alloc, and then holds nothing.
    void plan(const CompiledConfig& config, std::span<const OutputAt> staying);
    // Whether channel `index` has an output that stays.
    [[nodiscard]] bool plans(std::size_t index) const noexcept;
    // The state of channel `index`, planned, whose scan thread is joined.
    // `gone`: a call on it answered GONE that the scan never took over, or
    // the scan gave it back (null `state`, which the opener closes): no call
    // is made on it but its close, and its opens under the next
    // configuration are reopens (`reopens`; D-351, D-406).
    void hold(std::size_t index, std::unique_ptr<HalChannelState> state,
              bool gone = false) noexcept;
    // The value the scan wrote last to the line of each output planned, by
    // `last_written(place)`; none on a channel held gone, whose levels are
    // no longer known (D-351).
    template <typename LastWritten>
    void written(const LastWritten& last_written) noexcept {
        for (Output& output : outputs_) {
            output.written = gone_while_held(output.place.channel)
                                 ? std::nullopt
                                 : last_written(output.place);
        }
    }
    // The outputs of channels never opened have no line to hold: forgotten.
    void drop_not_held() noexcept;
    // The seed of each output planned, by `output_seed(place)`, from the
    // engine that ran it (D-404).
    template <typename Seeds>
    void seeds(const Seeds& output_seed) noexcept {
        for (Output& output : outputs_) {
            output.seed = output_seed(output.place);
        }
    }
    // The configuration planned, now this object's: no one else keeps it.
    void own(std::unique_ptr<CompiledConfig> config) noexcept {
        owned_ = std::move(config);
    }
    [[nodiscard]] bool empty() const noexcept { return channels_.empty(); }

    // The limit of the change has passed (G6): every output that stays and
    // has a safe value is written to it, once, whatever its
    // `on_generation_change`, journalled and logged. The next call does
    // nothing.
    void limit_passed() noexcept;
    // The limit passed before the scan was joined, which was told to write
    // and may have stopped first: only the outputs whose line is not at the
    // safe value yet are written, so none twice.
    void limit_passed_before() noexcept;

    // The new configuration, before its channels are opened: each output
    // that stays is given its level (AtStart::LEVEL), or `hold` when none is
    // known; never its `at_start`. One whose channel went GONE while held is
    // given what a reopen requests: SAFE where it has a safe value, else
    // `hold`, never LEVEL (D-351). One the new configuration does not serve
    // after all ends when the lines are closed.
    void hand_over(CompiledConfig& next) noexcept;
    // After `hand_over`: the channels of the new configuration, by index,
    // that have an output whose channel went GONE while held. Their opens
    // are reopens (D-351), so that the scan's take-over is a reopen's too.
    [[nodiscard]] std::span<const std::size_t> reopens() const noexcept {
        return reopens_;
    }

    // Before `hand_over`: the lines each channel served in both versions
    // hands over, as `gone_lines` classified them at the load (D-404).
    void correspond(std::vector<LineHandOver> handovers) noexcept {
        handovers_ = std::move(handovers);
    }
    // A state handed to the new configuration's channel `index` (D-404).
    struct Handed {
        std::size_t index = 0;
        std::unique_ptr<HalChannelState> state;
    };
    // After `hand_over` and the running record of `next` (D-354; D-404's
    // step 5), before the opener opens: first every channel held releases
    // the lines `next` does not keep, and one that is not handed over is
    // ended and closed; then each is reconfigured to its channel of `next`
    // (D-404). OK: the state is kept for `take_handed`, and each output
    // RECONFIGURE logged. FAILED, of either half: the state is closed at
    // once, the channel is one of `reopens`, and the fallback is counted in
    // `failures` and logged (WARNING).
    void reconfigure(const CompiledConfig& next,
                     std::uint64_t& failures) noexcept;
    // The states `reconfigure` handed over, given up to the caller.
    [[nodiscard]] std::vector<Handed> take_handed() noexcept {
        return std::exchange(handed_, {});
    }
    // An output of `next` and the target it takes over (D-404).
    struct SeedAt {
        OutputAt place;
        OutputSeed seed;
    };
    // After `reconfigure`: each output of a channel handed over that keeps
    // an old output's line, with that output's seed, its level last written
    // by `limit` included; given up to the caller, before the hand-over.
    [[nodiscard]] std::vector<SeedAt> take_seeds() noexcept {
        return std::exchange(seeds_, {});
    }
    // Closes every line, right before the opener opens them again: first
    // each output that `hand_over` found gone writes its `on_shutdown`.
    void close() noexcept;

    // The process ends, or no configuration follows: every output writes
    // its `on_shutdown` once, then the lines are closed.
    void end() noexcept;

private:
    struct Held {
        std::size_t index = 0;
        std::unique_ptr<HalChannelState> state;
        bool gone = false;  // a call answered GONE
        // Set by `hand_over`: the handover of its lines, none when gone.
        const LineHandOver* handover = nullptr;
    };
    struct Output {
        OutputAt place;
        std::optional<RawValue> written;
        bool gone = false;
        std::optional<OutputSeed> seed;
        bool touched = false;  // written here, after the scan ended
    };

    // Writes `choice` to the line of `output`, once; journalled and logged
    // under `condition`.
    void write(Output& output, const OrderChoice& choice,
               FailSafeCondition condition) noexcept;
    // The `on_shutdown` of `output`; with `hold` its level is reported.
    void end_output(Output& output) noexcept;
    // Writes the safe value of each output that has one; `all`, or only
    // those not at it.
    void limit(bool all) noexcept;
    void release() noexcept;
    // `reconfigure`'s first half for `held`, which has its state still: its
    // lines not kept released, or its state closed.
    void release_channel(Held& held, const CompiledConfig& next,
                         std::uint64_t& failures) noexcept;
    // The fallback of `held`, handed over to `channel`, for `reason`.
    void fall_back(Held& held, std::string_view channel,
                   std::string_view reason, std::uint64_t& failures) noexcept;
    void close_held(Held& held) noexcept;
    // The `on_shutdown` of each output of channel `channel` that `hand_over`
    // found gone, once.
    void end_gone(std::size_t channel) noexcept;
    // `io-output-reconfigured` for each output of `channel` whose line
    // `changes` has RECONFIGURE (11.3).
    void log_reconfigured(const CompiledChannel& channel,
                          std::span<const LineChange> changes) const noexcept;
    // `io-channel-reopened` (11.3, NOTICE): a channel whose backend does not
    // reconfigure, opened again as a REOPEN.
    void log_reopened(std::string_view channel) const noexcept;
    // `io-channel-handover-failed` (11.3): `reason` is the call that failed,
    // `count` the process's total.
    void log_handover_failed(std::string_view channel, std::string_view reason,
                             std::uint64_t count) const noexcept;
    // Whether channel `channel` is held and a call on it answered GONE.
    [[nodiscard]] bool gone_while_held(std::size_t channel) const noexcept;

    const Hal* hal_;
    const Clock* clock_;
    std::shared_ptr<LogQueue> log_;
    const CompiledConfig* config_ = nullptr;  // from the plan to the close
    std::unique_ptr<CompiledConfig> owned_;   // the same, once given
    std::vector<Held> channels_;
    std::vector<Output> outputs_;
    std::vector<std::size_t> reopens_;  // set by hand_over and reconfigure
    std::vector<LineHandOver> handovers_;
    std::vector<Handed> handed_;
    std::vector<SeedAt> seeds_;
    // The seeds of the outputs of `next`'s channel handed over from `held`.
    void seed_outputs(const Held& held, const CompiledConfig& next) noexcept;
    // The index of an old output's point in its channel, device by device.
    [[nodiscard]] std::uint32_t flat_point(
        const OutputAt& place) const noexcept;
    bool limited_ = false;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_KEPT_LINES_H
