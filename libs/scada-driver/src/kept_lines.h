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
    };
    struct Output {
        OutputAt place;
        std::optional<RawValue> written;
        bool gone = false;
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
    // Whether channel `channel` is held and a call on it answered GONE.
    [[nodiscard]] bool gone_while_held(std::size_t channel) const noexcept;

    const Hal* hal_;
    const Clock* clock_;
    std::shared_ptr<LogQueue> log_;
    const CompiledConfig* config_ = nullptr;  // from the plan to the close
    std::unique_ptr<CompiledConfig> owned_;   // the same, once given
    std::vector<Held> channels_;
    std::vector<Output> outputs_;
    std::vector<std::size_t> reopens_;  // set by hand_over
    bool limited_ = false;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_KEPT_LINES_H
