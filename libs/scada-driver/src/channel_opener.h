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

#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/transport.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace scada::driver::detail {

// What the main thread last knew of a channel's open (13.5).
enum class OpenStatus : std::uint8_t {
    NOT_TRIED = 0,
    FAILED = 1,  // open_channel answered FAILED: its tags are BAD COMM_FAIL
    ABSENT = 2,  // open_channel answered ABSENT: its tags are 5.2's ABSENT
    OPEN = 3,    // the state was handed over
};

// One channel's hand-over between the main thread and the scan thread.
class ChannelSlot {
public:
    // Main thread: the last open failed with `status` (FAILED or ABSENT).
    void failed(OpenStatus status) noexcept {
        status_.store(status, std::memory_order_release);
    }
    // Main thread, once: the open succeeded; the scan thread owns `state`
    // from its next cycle. One release store of each word, the state
    // first, so that a scan thread that reads OPEN reads the state too.
    void hand_over(HalChannelState* state) noexcept {
        state_.store(state, std::memory_order_release);
        status_.store(OpenStatus::OPEN, std::memory_order_release);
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

private:
    std::atomic<HalChannelState*> state_{nullptr};
    std::atomic<OpenStatus> status_{OpenStatus::NOT_TRIED};
    std::atomic<bool> adopted_{false};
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
    [[nodiscard]] std::size_t size() const noexcept { return slots_.size(); }

    // Main thread, outside the cycle: opens every channel that is not open
    // and whose retry is due at `now` (CLOCK_MONOTONIC), handing each state
    // that opens to the scan thread. Returns the earliest retry still to
    // come, NEVER_NS when every channel is open or the opener is stopped.
    // Allocates (open_channel does); nothing after stop(). With `open` false
    // no channel is opened: only that is left out, and no retry is given
    // for it (13.4, D-354).
    std::int64_t poll(std::int64_t now, bool open = true) noexcept;

    // Main thread: no open from now on (the stop, before the close loop;
    // the SCADA review of the 287-d plan, E).
    void stop() noexcept { stopped_ = true; }

    // Main thread, after stop() and after the scan thread is joined:
    // close_channel for every channel whose state was handed over, then the
    // state is destroyed (13.5: after its on_shutdown writes). Returns how
    // many of them the scan thread never took over: 0 in an orderly stop,
    // whose stop cycles take over every state handed over before stop().
    std::size_t close_all() noexcept;

private:
    struct Entry {
        std::unique_ptr<HalChannelState> state;
        std::int64_t next_try_ns = 0;
        std::int64_t backoff_ns = 0;
        OpenStatus logged = OpenStatus::NOT_TRIED;
    };
    void note(std::size_t index, OpenStatus status) noexcept;

    const Hal* hal_;
    std::span<const CompiledChannel> channels_;
    const Clock* clock_;
    std::vector<std::unique_ptr<ChannelSlot>> slots_;
    std::vector<Entry> entries_;
    std::shared_ptr<LogQueue> log_;
    bool stopped_ = false;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_CHANNEL_OPENER_H
