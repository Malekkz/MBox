#ifndef SCADA_DRIVER_SRC_FAIL_SAFE_BUDGET_H
#define SCADA_DRIVER_SRC_FAIL_SAFE_BUDGET_H

// The write budget of fail-safe writes (driver interface contract 8.9,
// 8.13.4; CS `write_limits`, "whatever their source"; #287 slice 287-c2,
// D-272). Review by a person: fail-safe output behaviour and command
// handling.
//
// A point's write limiter belongs to the command thread (D-150). A local
// output's fail-safe write is made on the scan thread, which takes no lock.
// The two share one slot per limited output:
//
//   scan thread                         command thread
//   EMPTY   -> WANTED  (a write is due)
//                                       WANTED -> GRANTED (a reservation
//                                                 held in the limiter)
//                                       WANTED -> SPENT   (the day's budget
//                                                 is spent)
//   GRANTED -> EMPTY   (taken: the write is sent, then its use is posted)
//   GRANTED -> EMPTY   (given back at the end of the condition, posted
//   WANTED  -> EMPTY    as unused; SPENT -> EMPTY likewise)
//   SPENT   -> EMPTY
//
// Each side moves the slot only out of the states it owns, by
// compare-exchange, so neither overwrites the other. The command thread
// stores the grant's expiry before it releases GRANTED; the scan thread
// reads it after it acquires GRANTED and posts it with the use, so the
// command thread commits or releases the reservation it made whatever it
// granted since. A slot has at most two uses not yet taken: a new grant
// needs a new WANTED, which the scan thread sets only after it posted the
// last use; the command thread takes every use it sees before it grants,
// but the use of grant k can be posted after that look and before grant
// k+1 is made, so the uses of k and k+1 can both wait. The look before
// grant k+2 comes after grant k+1, so it takes the use of k. A ring of two
// records per slot never fills (D-272).

#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"

#include "spsc_ring.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace scada::driver::detail {

inline constexpr std::uint32_t NO_BUDGET = 0xFFFF'FFFFU;

enum class BudgetSlot : std::uint8_t {
    EMPTY = 0,
    WANTED = 1,
    GRANTED = 2,
    SPENT = 3,
};

// What the scan thread may do with a due fail-safe write.
enum class BudgetTake : std::uint8_t {
    SEND,   // a grant was taken: send, then post the use
    WAIT,   // asked for, or still asked for: not this cycle
    SPENT,  // the day's budget is spent: the row is FAILED (8.13.4)
};

// A use posted by the scan thread: the write of slot `slot` was sent at
// `sent_ns` (`sent`), or nothing of it was (NOT_WRITTEN, or a grant given
// back), against the reservation that expires at `expiry_ns`.
struct BudgetUse {
    std::uint32_t slot = 0;
    bool sent = false;
    std::int64_t sent_ns = 0;
    std::int64_t expiry_ns = 0;
};

class FailSafeBudgets {
public:
    // Where a slot's output is, and its target point.
    struct Place {
        std::uint32_t channel = 0;
        std::uint32_t device = 0;
        std::uint32_t output = 0;
        std::uint32_t point = 0;
    };

    // Outside the cycle; allocates, may throw std::bad_alloc. One slot per
    // output of `channels` with a safe or release order whose target point
    // has `write_limits`, in channel, device, output order. `channels` must
    // outlive this object.
    explicit FailSafeBudgets(std::span<const CompiledChannel> channels);

    [[nodiscard]] std::size_t size() const noexcept { return places_.size(); }
    // The slot of an output, or NO_BUDGET. Any thread.
    [[nodiscard]] std::uint32_t slot_of(std::uint32_t channel,
                                        std::uint32_t device,
                                        std::uint32_t output) const noexcept;
    [[nodiscard]] const Place& place(std::uint32_t slot) const noexcept {
        return places_[slot];
    }
    // The channels this was built for; any thread.
    [[nodiscard]] std::span<const CompiledChannel> channels() const noexcept {
        return channels_;
    }
    [[nodiscard]] BudgetSlot state(std::uint32_t slot) const noexcept {
        return static_cast<BudgetSlot>(
            slots_[slot].state.load(std::memory_order_acquire));
    }

    // Scan thread. SEND takes the grant (GRANTED to EMPTY) and gives its
    // expiry in `expiry_ns`; WAIT asks for one (EMPTY to WANTED, and
    // `asked` true) or keeps waiting; SPENT reports the spent budget.
    SCADA_RT [[nodiscard]] BudgetTake take(std::uint32_t slot,
                                           std::int64_t& expiry_ns,
                                           bool& asked) noexcept;
    // Scan thread: the use of a grant SEND gave.
    SCADA_RT void used(std::uint32_t slot, bool sent, std::int64_t sent_ns,
                       std::int64_t expiry_ns) noexcept;
    // Scan thread, when the row is no longer PENDING: a grant not used is
    // given back (posted unused), and a wish or a spent budget is dropped,
    // so that a new condition asks afresh.
    SCADA_RT void give_back(std::uint32_t slot) noexcept;

    // Command thread: the oldest use posted.
    [[nodiscard]] bool take_use(BudgetUse& out) noexcept;
    // Command thread: WANTED to GRANTED with the reservation that expires
    // at `expiry_ns`, or to SPENT. False when the slot was not WANTED.
    bool grant(std::uint32_t slot, std::int64_t expiry_ns) noexcept;
    bool spend(std::uint32_t slot) noexcept;
    // Command thread, at a reload (D-217) before either side runs on this
    // object: slot `slot` starts GRANTED with a reservation carried in the
    // new limiter.
    void carry_grant(std::uint32_t slot, std::int64_t expiry_ns) noexcept;
    // The expiry of a GRANTED slot's reservation; command thread.
    [[nodiscard]] std::int64_t expiry(std::uint32_t slot) const noexcept {
        return slots_[slot].expiry_ns.load(std::memory_order_relaxed);
    }

private:
    struct Slot {
        std::atomic<std::uint8_t> state{0};
        std::atomic<std::int64_t> expiry_ns{0};
    };
    // Moves `slot` from `from` to `next`; false when it was not `from`.
    bool move(std::uint32_t slot, BudgetSlot from, BudgetSlot next) noexcept;

    std::span<const CompiledChannel> channels_;
    std::vector<Place> places_;
    // The first slot of each channel's device, as an index into `outputs_`.
    std::vector<std::vector<std::uint32_t>> first_;
    std::vector<std::uint32_t> outputs_;  // the slot of each output
    // Sized once and never resized: atomics cannot move.
    std::vector<Slot> slots_;
    SpscRing<BudgetUse> uses_;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_FAIL_SAFE_BUDGET_H
