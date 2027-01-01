#ifndef SCADA_DRIVER_SRC_CHANNEL_OPENER_H
#define SCADA_DRIVER_SRC_CHANNEL_OPENER_H

// The open of a local channel and its hand-over to the scan thread (driver
// interface contract 13.5, "a channel open_channel could not open"; #287
// slice 287-d1, D-254). The main thread opens each channel outside the
// cycle and retries one that failed: FAILED at the channel's back-off,
// doubling from `reconnect.min` to `reconnect.max`, ABSENT at
// `reconnect.max`, so that a device plugged back in is found again. An
// opened state is handed over with one release store that the scan thread
// reads with acquire; the main thread takes no lock the cycle takes. Each
// change between not tried, failed, absent and open is logged once.
//
// A channel whose device went away after the open (a read_inputs answered
// GONE; #525, D-346) is handed back the same way in the other direction:
// the scan thread stops using the state, clears it in the slot and stores
// GONE with release; the main thread reads GONE with acquire, closes the
// channel and destroys the state, then opens it again as ABSENT, at the
// maximum back-off. Its end and its return are logged per channel, the
// first at once and then at most one summary of each per 10 s (D-344's
// limit), so that a device that comes and goes writes few records.

#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/transport.h"

#include "channel_end.h"
#include "helper_mailbox.h"
#include "log_limit.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {

// What the main thread last knew of a channel's open (13.5).
enum class OpenStatus : std::uint8_t {
    NOT_TRIED = 0,
    FAILED = 1,  // open_channel answered FAILED: its tags are BAD COMM_FAIL
    ABSENT = 2,  // open_channel answered ABSENT: its tags are 5.2's ABSENT
    OPEN = 3,    // the state was handed over
    // The scan thread handed the state back: the device went away (13.5,
    // GONE). Its points read 5.2's ABSENT, as for an ABSENT open.
    GONE = 4,
    // 13.1's slow-call rule moves the channel to a helper (D-410): the scan
    // thread made its last call on the state and the main thread gives it
    // to a helper at its next poll. The state stays in the slot, and the
    // channel stays open: only who calls the HAL changes.
    MOVING = 5,
    // open_channel answered REFUSED (#675): the configuration asks of this
    // unit what its backend cannot serve. Its tags read as for FAILED; it is
    // retried at the maximum back-off, as ABSENT, and logged once.
    REFUSED = 6,
};
static_assert(static_cast<int>(OpenStatus::MOVING) ==
              static_cast<int>(OpenStatus::GONE) + 1);
static_assert(static_cast<int>(OpenStatus::REFUSED) ==
              static_cast<int>(OpenStatus::MOVING) + 1);

// How the scan takes over a state handed to it (13.5; D-404).
enum class TakeOver : std::uint8_t {
    START = 0,   // opened at START: `at_start` was applied in the open
    REOPEN = 1,  // opened at REOPEN (D-351): a reopen's take-over
    // Reconfigured from the previous generation's state (D-404): no open was
    // made, nothing written, no record; the outputs' targets are kept.
    HANDED = 2,
};

// One channel's hand-over between the main thread and the scan thread.
class ChannelSlot {
public:
    // Room for a seed per point of the channel's `points` (D-404).
    explicit ChannelSlot(std::size_t points = 0)
        : seeds_(points), found_(points, LineLevel::NOT_KNOWN) {}
    // Main thread, before a `hand_over` as HANDED: point `point` (its index
    // in the channel) shows `seed` at the take-over (D-404). Published by
    // the release store of OPEN, as the state is.
    void seed(std::size_t point, const OutputSeed& seed) noexcept {
        if (point < seeds_.size()) {
            seeds_[point] = seed;
        }
    }
    // Main thread, before a `hand_over`: the level the open found on each
    // output line it holds, by the point's index in the channel, for the HAL
    // to set (`Hal::found_levels`; D-411). Published by the release store of
    // OPEN, as the state is; the scan thread only reads it, and the main
    // thread writes it again only once the state was given back.
    [[nodiscard]] std::span<LineLevel> found_to_set() noexcept {
        return found_;
    }
    // Main thread, as `found_to_set`, for a hand-over as HANDED: an output
    // with a seed keeps its target as it was, so no level found is shown
    // for it, whatever the backend gave (D-404, D-411).
    void forget_found_of_seeded() noexcept {
        for (std::size_t point = 0; point < seeds_.size(); ++point) {
            if (seeds_[point].has_value()) {
                found_[point] = LineLevel::NOT_KNOWN;
            }
        }
    }
    // Scan thread, after reading OPEN; or the main thread, for its records.
    // NOT_KNOWN for a point out of range.
    SCADA_RT [[nodiscard]] LineLevel found(std::size_t point) const noexcept {
        return point < found_.size() ? found_[point] : LineLevel::NOT_KNOWN;
    }
    // Scan thread, after reading OPEN with a HANDED take-over: the seeds,
    // which it takes; the main thread no longer touches them.
    SCADA_RT [[nodiscard]] std::span<std::optional<OutputSeed>>
    seeds() noexcept {
        return seeds_;
    }
    // Main thread: the last open failed with `status` (FAILED or ABSENT).
    void failed(OpenStatus status) noexcept {
        status_.store(status, std::memory_order_release);
    }
    // Main thread: the open succeeded; the scan thread owns `state` from
    // its next cycle, or the channel's helper does when `helper` is true
    // (13.1, 13.5; D-359). The placement and then the state are stored
    // before OPEN, each with release, so that a scan thread that reads OPEN
    // with acquire reads both. For a helper channel the scan keeps the state
    // only as the mark that the channel is open: it never passes it to the
    // HAL (only the helper does). `call_bound_ns` is the placement's call
    // bound, which the scan's stall rule of a helper channel reads (13.1;
    // D-359); the cap when not given, so that a stall is never early.
    // `take_over`: how the state came, which the scan's take-over follows
    // (13.5; D-351, D-404). `movable`: 13.1's slow-call rule may move the
    // channel to a helper, its placement not being an explicit `every_cycle`
    // and the channel serving no output (D-410, D-411). `kept`: the rule
    // would move it but for its outputs; its slow calls are still counted
    // and the refusal is noted once (D-411). Once, or again after `reclaim`.
    void hand_over(HalChannelState* state, bool helper = false,
                   std::int64_t call_bound_ns = MAX_CALL_BOUND_NS,
                   TakeOver take_over = TakeOver::START, bool movable = false,
                   bool kept = false) noexcept {
        call_bound_ns_.store(call_bound_ns, std::memory_order_release);
        helper_.store(helper, std::memory_order_release);
        take_over_.store(take_over, std::memory_order_release);
        movable_.store(movable, std::memory_order_release);
        kept_.store(kept, std::memory_order_release);
        state_.store(state, std::memory_order_release);
        status_.store(OpenStatus::OPEN, std::memory_order_release);
    }
    // Scan thread, after reading OPEN: the channel's calls run on its helper.
    SCADA_RT [[nodiscard]] bool on_helper() const noexcept {
        return helper_.load(std::memory_order_acquire);
    }
    // Scan thread, after reading OPEN: how the state handed over came
    // (13.5; D-351, D-404), which its take-over follows.
    SCADA_RT [[nodiscard]] TakeOver take_over() const noexcept {
        return take_over_.load(std::memory_order_acquire);
    }
    // Scan thread, after reading OPEN: 13.1's slow-call rule may move the
    // channel (its placement is not an explicit `every_cycle`; D-410).
    SCADA_RT [[nodiscard]] bool movable() const noexcept {
        return movable_.load(std::memory_order_acquire);
    }
    // Scan thread, after reading OPEN: the rule would move the channel but
    // for its outputs (D-411).
    SCADA_RT [[nodiscard]] bool kept() const noexcept {
        return kept_.load(std::memory_order_acquire);
    }
    // Scan thread, after reading OPEN: the call bound of the placement.
    SCADA_RT [[nodiscard]] std::int64_t call_bound_ns() const noexcept {
        return call_bound_ns_.load(std::memory_order_acquire);
    }

    // Scan thread: the state handed over; null until then.
    SCADA_RT [[nodiscard]] HalChannelState* state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }
    // Any thread.
    SCADA_RT [[nodiscard]] OpenStatus status() const noexcept {
        return status_.load(std::memory_order_acquire);
    }
    // Scan thread: it took the state over. Read by the main thread at the
    // stop, so that no handed-over state is closed before its on_shutdown
    // was written (13.5).
    SCADA_RT void adopt() noexcept {
        adopted_.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool adopted() const noexcept {
        return adopted_.load(std::memory_order_acquire);
    }
    // The scan thread, after the last use of the state: the device is gone
    // (13.5). On a helper channel the helper let the state go before the
    // answer the scan took (D-406), so the scan is then its holder too.
    // Only the holder writes these two stores. The state word is cleared first,
    // so that the holder's next look takes nothing over, then GONE is
    // stored with release: a main thread that reads GONE with acquire may
    // close the state, which the holder never touches again.
    SCADA_RT void give_back() noexcept {
        state_.store(nullptr, std::memory_order_release);
        status_.store(OpenStatus::GONE, std::memory_order_release);
    }
    // Scan thread, after its last HAL call on the state: 13.1's slow-call
    // rule moves the channel to a helper (D-410). One release store; the
    // scan thread makes no further call on the state, which is the main
    // thread's once it reads MOVING with acquire.
    SCADA_RT void moving() noexcept {
        status_.store(OpenStatus::MOVING, std::memory_order_release);
    }
    // Main thread, after reading MOVING and giving the state to the
    // channel's helper: its calls run there from the scan's next cycle, as
    // for a channel placed there (D-410). The call bound stays the
    // placement's. OPEN is stored last, with release.
    void moved() noexcept {
        movable_.store(false, std::memory_order_release);
        helper_.store(true, std::memory_order_release);
        status_.store(OpenStatus::OPEN, std::memory_order_release);
    }
    // Main thread, after reading MOVING when no helper could be had: the
    // state goes back to the scan thread, which never moves the channel
    // again (D-410).
    void stays() noexcept {
        movable_.store(false, std::memory_order_release);
        status_.store(OpenStatus::OPEN, std::memory_order_release);
    }
    // Main thread: the helper holding the state was given up on at a stop or
    // a channel end (D-359): the state is never closed or freed, since that
    // thread may still be in a call with it.
    void abandon() noexcept {
        abandoned_.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool abandoned() const noexcept {
        return abandoned_.load(std::memory_order_acquire);
    }
    // Main thread, after it closed the state given back: the slot is ready
    // for the next hand_over. The scan thread touches no word of the slot
    // meanwhile: it holds no state, and only reads the status.
    void reclaim() noexcept {
        adopted_.store(false, std::memory_order_release);
    }

private:
    std::atomic<HalChannelState*> state_{nullptr};
    std::atomic<OpenStatus> status_{OpenStatus::NOT_TRIED};
    std::atomic<bool> adopted_{false};
    std::atomic<bool> helper_{false};
    std::atomic<TakeOver> take_over_{TakeOver::START};
    std::atomic<bool> movable_{false};
    std::atomic<bool> kept_{false};
    std::vector<std::optional<OutputSeed>> seeds_;
    std::vector<LineLevel> found_;
    std::atomic<bool> abandoned_{false};
    std::atomic<std::int64_t> call_bound_ns_{MAX_CALL_BOUND_NS};
};

// Where the opener sends a channel that runs on a helper (13.1; D-359):
// `scada-io`'s scan runner, which owns the helpers.
class HelperHost {
public:
    HelperHost() = default;
    virtual ~HelperHost() = default;
    HelperHost(const HelperHost&) = delete;
    HelperHost& operator=(const HelperHost&) = delete;
    HelperHost(HelperHost&&) = delete;
    HelperHost& operator=(HelperHost&&) = delete;
    // Main thread, outside the cycle: channel `index`'s calls run on its
    // helper from now on, with `state`, starting the helper at the
    // channel's first use. False if no helper could be had (the open then
    // fails, FAILED).
    [[nodiscard]] virtual bool give_to_helper(
        std::size_t index, HalChannelState& state) noexcept = 0;
};

class ChannelOpener {
public:
    // `channels` must outlive the opener, as must `hal` and `clock`. One
    // slot per channel, none tried yet. May throw std::bad_alloc.
    ChannelOpener(const Hal& hal, std::span<const CompiledChannel> channels,
                  const Clock& clock);
    ChannelOpener(const ChannelOpener&) = delete;
    ChannelOpener& operator=(const ChannelOpener&) = delete;
    ChannelOpener(ChannelOpener&&) = delete;
    ChannelOpener& operator=(ChannelOpener&&) = delete;
    // Closes what close_all() did not. The scan thread must be gone.
    ~ChannelOpener();

    // Before poll(): the queue of the main thread's log records (D-148).
    void set_log(std::shared_ptr<LogQueue> queue) noexcept {
        log_ = std::move(queue);
    }

    // The slot of channel `index`, for its ScanChannel.
    [[nodiscard]] ChannelSlot& slot(std::size_t index) noexcept {
        return *slots_[index];
    }
    // The mailbox of channel `index` (D-359): made with its slot, so that a
    // channel placed on a helper has one before the engine is built.
    [[nodiscard]] HelperMailbox& mailbox(std::size_t index) noexcept {
        return *mailboxes_[index];
    }
    [[nodiscard]] std::size_t size() const noexcept { return slots_.size(); }
    // Main thread: the level that the last open of channel `index` found on
    // the line of its output `output`, counted over the channel's devices in
    // order; NOT_KNOWN out of range (D-411).
    [[nodiscard]] LineLevel found_level(std::size_t index,
                                        std::size_t output) const noexcept;

    // Main thread, outside the cycle: first takes back every state the scan
    // thread gave back (GONE: closed, destroyed, its end logged, its retry
    // at the maximum back-off), then opens every channel that is not open
    // and whose retry is due at `now` (CLOCK_MONOTONIC), handing each state
    // that opens to the scan thread, and logs the limited records' summaries
    // due. Returns the earliest retry still to come, NEVER_NS when every
    // channel is open or the opener is stopped. Allocates (open_channel
    // does); nothing after stop(). With `open` false no channel is opened:
    // only that is left out, and no retry is given for it (13.4, D-354).
    std::int64_t poll(std::int64_t now, bool open = true) noexcept;

    // Before poll(): where a channel placed on a helper goes (D-359).
    // Without a host, such a channel's open fails, FAILED.
    void set_helper_host(HelperHost* host) noexcept { helpers_ = host; }
    // Main thread: no open from now on (the stop, before the close loop;
    // the SCADA review of the 287-d plan, E).
    void stop() noexcept { stopped_ = true; }

    // Main thread, after stop() and after the scan thread is joined:
    // close_channel for every channel whose state was handed over and not
    // closed yet (one given back and not taken back included, once), then
    // the state is destroyed (13.5: after its on_shutdown writes). Returns
    // how many of them the scan thread never took over: 0 in an orderly
    // stop, whose stop cycles take over every state handed over before
    // stop().
    std::size_t close_all() noexcept;

    // Main thread, as close_all: the state of channel `index` instead of its
    // close, null when it is not open. The caller closes it (D-355).
    [[nodiscard]] std::unique_ptr<HalChannelState> take_state(
        std::size_t index) noexcept {
        if (slots_[index]->status() == OpenStatus::GONE) {
            return nullptr;  // its device went away: only to be closed
        }
        return std::move(entries_[index].state);
    }

    // Main thread, before channel `index` is opened: `state`, reconfigured
    // from the previous generation's channel (D-404), is placed and handed
    // to the scan as HANDED, with no open. Its placement is asked again; one
    // refused closes the state, and the channel's opens are reopens.
    // A state not taken (`index` out of range) is given back, for its
    // close (13.5): never dropped.
    [[nodiscard]] std::unique_ptr<HalChannelState> adopt_handed(
        std::size_t index, std::unique_ptr<HalChannelState> state) noexcept;
    // Main thread, before `adopt_handed` of `place.channel`: output `place`
    // shows `seed` at its take-over (D-404).
    void seed(const OutputAt& place, const OutputSeed& seed) noexcept;
    // Main thread: channel `index`'s open state, null when it is not open.
    // The state of a channel the scan thread set MOVING, for its helper
    // (D-410).
    [[nodiscard]] HalChannelState* open_state(std::size_t index) noexcept {
        return index < entries_.size() ? entries_[index].state.get() : nullptr;
    }
    // Main thread, before poll(): channel `index` was moved to a helper by
    // 13.1's slow-call rule, in this generation or an earlier one of the
    // process (D-410). Each open places it on a helper, WHY `moved`,
    // whatever `placement` answers; the call bound stays the placement's.
    void mark_moved(std::size_t index) noexcept {
        if (index < entries_.size()) {
            entries_[index].moved = true;
        }
    }

    // Main thread, before channel `index` is opened: its opens are reopens
    // until one succeeds. For a channel whose device answered GONE while
    // its lines were held across a generation change (D-351, D-355).
    void reopen_next(std::size_t index) noexcept {
        if (index < entries_.size()) {
            entries_[index].reopen_due = true;
        }
    }

private:
    struct Entry {
        std::unique_ptr<HalChannelState> state;
        std::int64_t next_try_ns = 0;
        std::int64_t backoff_ns = 0;
        OpenStatus logged = OpenStatus::NOT_TRIED;
        // Its device went away and it is not open again yet: an ABSENT
        // retry is not a change to log (13.5), and the open that succeeds
        // is its return.
        bool gone = false;
        // The next tries are reopens until one succeeds, which never use
        // LEVEL (D-351): after an open at LEVEL (the open after a generation
        // change, D-355) that failed, since the device may have gone away
        // and come back since; or as `reopen_next` asked.
        bool reopen_due = false;
        // Moved by 13.1's slow-call rule (D-410): placed on a helper.
        bool moved = false;
        // `io-outputs-bus-may-stall` logged: once, not at each reopen.
        bool bus_warned = false;
    };
    // The placement of a state just opened (13.1, 13.5; D-359): true if it
    // was handed over, to the scan thread or the channel's helper; false
    // if the open is to fail (a call bound above the cap, or no helper),
    // with its record logged.
    bool place(std::size_t index, HalChannelState& state,
               TakeOver take_over) noexcept;
    // The record of a placement, or of an open failed by one.
    void log_placement(std::size_t index, const HalPlacement& placed,
                       std::string_view failure) noexcept;
    // A channel with outputs, placed on the scan thread: the WARNING of 11.3
    // where its chip is not known to be on the platform bus (D-411).
    void warn_bus_may_stall(std::size_t index,
                            const HalPlacement& placed) noexcept;
    // `placed`'s WHY: `moved` for a moved channel (D-410), else its reason.
    [[nodiscard]] std::string_view why(
        std::size_t index, const HalPlacement& placed) const noexcept;
    // The kinds of the limited records (D-346).
    static constexpr std::size_t WENT = 0;
    static constexpr std::size_t RETURNED = 1;
    // `was`, when given, names what the record's WAS says instead of the
    // status before: `handed` for a channel taken over by a hand-over
    // (13.5; DI 11.3), which opened nothing on the hardware.
    void note(std::size_t index, OpenStatus status,
              std::string_view was = {}) noexcept;
    // Opens channel `index`, due at `now`: true if its state was handed
    // over, else its next try is set (13.5).
    bool try_open(std::size_t index, std::int64_t now) noexcept;
    // One event of record type `type` (WENT or RETURNED) for channel
    // `channel` at `now`, logged if the limit admits it, else held for its
    // summary (D-346).
    void note_limited(std::size_t type, std::size_t channel, std::int64_t now,
                      OpenStatus was) noexcept;
    // A state the scan thread gave back: closed and destroyed, its retry
    // set, its end logged (13.5; D-346).
    void take_back(std::size_t index, std::int64_t now) noexcept;
    // One limited record of `kind` for channel `index`, standing for
    // `episodes` events; no `was` for a summary. False if it could not be
    // queued.
    bool log_limited(std::size_t kind, std::size_t index,
                     std::uint64_t episodes,
                     std::optional<OpenStatus> was) noexcept;
    // The summaries due at `now`.
    void log_due(std::int64_t now) noexcept;

    const Hal* hal_;
    std::span<const CompiledChannel> channels_;
    const Clock* clock_;
    std::vector<std::unique_ptr<ChannelSlot>> slots_;
    std::vector<std::unique_ptr<HelperMailbox>> mailboxes_;
    std::vector<Entry> entries_;
    std::shared_ptr<LogQueue> log_;
    LogLimit limit_;
    HelperHost* helpers_ = nullptr;
    bool stopped_ = false;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_CHANNEL_OPENER_H
