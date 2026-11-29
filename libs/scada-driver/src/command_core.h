#ifndef SCADA_DRIVER_SRC_COMMAND_CORE_H
#define SCADA_DRIVER_SRC_COMMAND_CORE_H

// The command thread's logic (driver interface contract 2.4, 8.1, 8.2, 8.8,
// 8.9; decisions D-150, D-151), apart from its queues and its wait, so that
// a unit test drives it with fakes. Review by a person: command handling.
//
// A request taken from a `cmd` queue is resolved by its tag handle and runs
// the checks 2 to 9 (`check_request`) and 10 (room in the channel's order
// ring). A request that fails one is answered at once; one that passes is
// an order to the channel's worker. The worker's outcome ends it: the write
// limits' reservation is released when nothing was sent and counted when a
// first byte was, the rate's reference is kept or reset, and the result is
// posted. Every order ends in exactly one release or commit (D-150).
//
// A result its queue refuses as full is posted again at each wake until its
// request's expiry, then counted in `answers_dropped` (8.8); any other
// refusal is counted at once.
//
// One thread uses a CommandCore, the command thread; `answers_dropped` may
// be read from any.

#include "command_link.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace scada::driver::detail {

// What a tag handle names: a point of a device of a channel, by index, and
// the output that has it as its target, if any.
struct TargetRef {
    std::uint32_t channel = 0;
    std::uint32_t device = 0;
    std::uint32_t point = 0;
    std::uint32_t output = NO_OUTPUT;
};

// Where results go: the `result` queue of a source.
class ResultPort {
public:
    ResultPort() = default;
    virtual ~ResultPort() = default;
    ResultPort(const ResultPort&) = delete;
    ResultPort& operator=(const ResultPort&) = delete;
    ResultPort(ResultPort&&) = delete;
    ResultPort& operator=(ResultPort&&) = delete;

    // Posts `result` to the result queue of `source` (an index into the
    // sources); the library's return code (`scada_queue_post`).
    [[nodiscard]] virtual int post(
        std::size_t source, const scada_write_result& result) noexcept = 0;
};

// The results held for a retry at once, at most (D-151): 32 B each and
// their source and expiry. More full queues than this at once lose the
// rest, counted in `answers_dropped`.
inline constexpr std::size_t RETRY_CAPACITY = 4096;

// The rate's reference of an output (D-150): the value last accepted, and
// what was seen with it, so that a change of the device or the mode, or a
// value written from outside, resets it to the first-write rule.
struct RateReference {
    AcceptedValue accepted{};
    std::uint64_t epoch = 0;      // the device's (DeviceView)
    std::uint64_t mode_bits = 0;  // the mode tag's value
};

// True while `reference` still holds (D-151; the 6a-2 requirement of the
// PR 193 delta check): the device's epoch has not moved (no restart, no
// lost connection, no other change of its state), the mode tag reads the
// value it read then, and the target does not read GOOD with another value.
// A target that is not GOOD says nothing of a change and keeps it.
[[nodiscard]] bool reference_holds(const RateReference& reference,
                                   std::uint64_t epoch, const TagReading& mode,
                                   const TagReading& target,
                                   tag::TagType type) noexcept;

class CommandCore {
public:
    // `config` and every link are borrowed; one link per channel, in the
    // order of `config.channels`, each with one view per device. Makes one
    // write limiter per point with `write_limits`, and the slots of the
    // orders in flight, the channels' capacities in all. May throw
    // std::bad_alloc.
    CommandCore(const CompiledConfig& config, std::span<OrderLink* const> links,
                CommandReads& reads, ResultPort& results);

    // Names the target of `handle`. Before the first `take`; allocates.
    void add_target(std::uint32_t handle, TargetRef target);

    // A request taken from the `cmd` queue of `source` at `now_ns`
    // (monotonic; `wall_ns` the realtime clock, for the result's time):
    // answered at once, or an order to its channel's worker.
    void take(std::size_t source, const scada_write_request& request,
              std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // Every outcome the workers posted: each ends its order.
    void collect(std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // Posts again the results held for a retry; drops and counts those
    // whose request expired before `now_ns`.
    void retry(std::int64_t now_ns) noexcept;

    // The stop (D-151): every order in flight, none of which was sent
    // before slice 6b, is answered ABORTED NOT_STARTED (8.8; the request
    // was taken and not started, 9.2 step 2), its reservation released;
    // then each result held for a retry is posted once. Every post is
    // made once: a refusal, FULL included, is counted in
    // `answers_dropped`. Nothing waits. No order is taken after it.
    // From 6b an order whose first byte may be on the wire stays
    // unanswered, as 9.3 allows.
    void abandon(std::int64_t wall_ns) noexcept;

    // Results posted since the last call (for `scada_tag_notify`); clears.
    [[nodiscard]] bool take_posted() noexcept {
        const bool posted = posted_;
        posted_ = false;
        return posted;
    }

    // Results lost (8.8). Any thread.
    [[nodiscard]] std::uint64_t answers_dropped() const noexcept {
        // Relaxed: a count for a tag, ordering nothing.
        return dropped_.load(std::memory_order_relaxed);
    }
    // Results held for a retry, and orders waiting for their outcome.
    [[nodiscard]] std::size_t held() const noexcept { return retries_.size(); }
    [[nodiscard]] std::size_t in_flight() const noexcept {
        return slots_.size() - free_.size();
    }

private:
    // An order in flight: where its result goes, and what it reserved.
    struct Slot {
        bool used = false;
        std::size_t source = 0;
        std::uint64_t request_id = 0;
        std::int64_t expiry_ns = 0;
        TargetRef target{};
        WriteLimiter* limiter = nullptr;  // the reservation's, if any
    };
    struct Retry {
        std::size_t source = 0;
        std::int64_t expiry_ns = 0;
        scada_write_result result{};
    };

    // The index of a point among all points, and of an output among all
    // outputs, in the order of the channels and devices.
    [[nodiscard]] std::size_t point_index(
        const TargetRef& target) const noexcept;
    [[nodiscard]] std::size_t output_index(
        const TargetRef& target) const noexcept;
    // The resolved target of a request, with its reference checked.
    [[nodiscard]] CheckTarget resolve(const TargetRef& target,
                                      const CompiledOutput*& output) noexcept;
    void answer(std::size_t source, std::uint64_t request_id,
                std::int64_t expiry_ns, const Answer& given,
                std::int64_t wall_ns) noexcept;
    void post(std::size_t source, std::int64_t expiry_ns,
              const scada_write_result& result) noexcept;
    void dropped() noexcept {
        dropped_.fetch_add(1, std::memory_order_relaxed);
    }
    // Hands the order of a request that passed checks 2 to 9 to its
    // worker (check 10); false when its ring is full.
    [[nodiscard]] bool dispatch(std::size_t source,
                                const scada_write_request& request,
                                const TargetRef& target,
                                const CheckOutcome& outcome,
                                WriteLimiter* limiter) noexcept;
    void end(const Outcome& outcome, std::int64_t wall_ns) noexcept;

    const CompiledConfig* config_;
    std::vector<OrderLink*> links_;
    CommandReads* reads_;
    ResultPort* results_;
    std::unordered_map<std::uint32_t, TargetRef> targets_;
    // Per channel, per device: where its points and outputs start.
    std::vector<std::vector<std::size_t>> first_point_;
    std::vector<std::vector<std::size_t>> first_output_;
    std::vector<std::optional<WriteLimiter>> limiters_;     // per point
    std::vector<std::optional<RateReference>> references_;  // per output
    std::vector<Slot> slots_;
    std::vector<std::uint32_t> free_;  // free slots; reserved to their count
    std::vector<Retry> retries_;       // reserved to RETRY_CAPACITY
    std::atomic<std::uint64_t> dropped_{0};
    bool posted_ = false;
    bool abandoning_ = false;  // the stop: no result is held any more
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMMAND_CORE_H
