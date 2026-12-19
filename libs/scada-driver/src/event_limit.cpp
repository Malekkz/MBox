#include "event_limit.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace scada::driver::detail {

namespace {

constexpr std::int64_t NEVER = std::numeric_limits<std::int64_t>::max();

// `left + right`, held at the largest value instead of overflowing.
std::int64_t add(std::int64_t left, std::int64_t right) noexcept {
    return left > NEVER - right ? NEVER : left + right;
}

// `left + right`, held at the largest count instead of wrapping.
std::uint64_t add_count(std::uint64_t left, std::uint64_t right) noexcept {
    constexpr std::uint64_t MOST = std::numeric_limits<std::uint64_t>::max();
    return left > MOST - right ? MOST : left + right;
}

}  // namespace

EventLimit::EventLimit(std::size_t kinds, std::size_t keys,
                       std::int64_t period_ns)
    : kinds_(kinds),
      keys_(keys),
      period_ns_(std::max<std::int64_t>(period_ns, 1)),
      entries_(kinds * (keys + 1)),
      waiting_in_(entries_.size(), 0),
      queue_(entries_.size(), 0) {}

EventLimit::Admit EventLimit::admit(std::size_t kind, std::size_t key,
                                    std::int64_t now_ns, std::int64_t wall_ns,
                                    std::uint64_t count) noexcept {
    if (kind >= kinds_ || key > keys_) {
        return Admit::OUT;
    }
    count = std::max<std::uint64_t>(count, 1);
    const std::size_t slot = index(kind, key);
    Entry& entry = entries_[slot];
    if (waiting_in_[slot] != 0) {
        hold(entry, wall_ns, count);
        return Admit::JOINED;
    }
    if (entry.held == 0 && now_ns >= entry.until_ns) {
        entry.until_ns = add(now_ns, period_ns_);
        entry.held = count;
        entry.first_wall_ns = wall_ns;
        entry.last_wall_ns = wall_ns;
        waiting_in_[slot] = 1;
        ++waiting_;
        push_back(slot);
        return Admit::FIRST;
    }
    // Within the period, or after it with a summary not yet taken: the
    // summary goes first and counts this one.
    if (entry.held == 0) {
        next_due_ns_ = std::min(next_due_ns_, entry.until_ns);
    }
    hold(entry, wall_ns, count);
    return Admit::HELD;
}

void EventLimit::hold(Entry& entry, std::int64_t wall_ns,
                      std::uint64_t count) noexcept {
    if (entry.held == 0) {
        entry.first_wall_ns = wall_ns;
        entry.last_wall_ns = wall_ns;
    }
    entry.held = add_count(entry.held, count);
    entry.last_wall_ns = std::max(entry.last_wall_ns, wall_ns);
}

void EventLimit::take(std::size_t slot, bool first, HeldEvents& out) noexcept {
    Entry& entry = entries_[slot];
    out = {.kind = slot / (keys_ + 1),
           .key = slot % (keys_ + 1),
           .count = entry.held,
           .first_wall_ns = entry.first_wall_ns,
           .last_wall_ns = entry.last_wall_ns,
           .first = first};
    entry.held = 0;
    if (first) {
        waiting_in_[slot] = 0;
        --waiting_;
    }
}

bool EventLimit::take_first(HeldEvents& out) noexcept {
    while (queued_ != 0) {
        const std::size_t slot = queue_[head_];
        head_ = (head_ + 1) % queue_.size();
        --queued_;
        if (waiting_in_[slot] != 0) {
            take(slot, true, out);
            return true;
        }
    }
    return false;
}

bool EventLimit::take_summary(std::int64_t now_ns, HeldEvents& out) noexcept {
    if (now_ns < next_due_ns_) {
        return false;  // the constant-time answer of most steps
    }
    ++scans_;
    // The summary whose period ended first, so that none is passed over by
    // a key earlier in the order for ever; a tie goes to the earlier slot.
    const std::size_t none = entries_.size();
    std::size_t oldest = none;
    for (std::size_t slot = 0; slot < entries_.size(); ++slot) {
        const Entry& entry = entries_[slot];
        if (entry.held != 0 && waiting_in_[slot] == 0 &&
            entry.until_ns <= now_ns &&
            (oldest == none || entry.until_ns < entries_[oldest].until_ns)) {
            oldest = slot;
        }
    }
    if (oldest == none) {
        find_next_due();
        return false;
    }
    take(oldest, false, out);
    // The summary starts the next period.
    entries_[oldest].until_ns = add(now_ns, period_ns_);
    return true;
}

void EventLimit::put_back(const HeldEvents& events) noexcept {
    if (events.kind >= kinds_ || events.key > keys_ || events.count == 0) {
        return;
    }
    const std::size_t slot = index(events.kind, events.key);
    Entry& entry = entries_[slot];
    if (events.first && waiting_in_[slot] == 0) {
        // Back at the head of the queue, before the records that came
        // after it.
        entry.first_wall_ns = entry.held == 0 ? events.first_wall_ns
                                              : std::min(entry.first_wall_ns,
                                                         events.first_wall_ns);
        entry.held = add_count(entry.held, events.count);
        entry.last_wall_ns = std::max(entry.last_wall_ns, events.last_wall_ns);
        waiting_in_[slot] = 1;
        ++waiting_;
        push_front(slot);
        return;
    }
    if (entry.held == 0 && waiting_in_[slot] == 0) {
        next_due_ns_ = std::min(next_due_ns_, entry.until_ns);
    }
    entry.first_wall_ns =
        entry.held == 0 ? events.first_wall_ns
                        : std::min(entry.first_wall_ns, events.first_wall_ns);
    entry.held = add_count(entry.held, events.count);
    entry.last_wall_ns = std::max(entry.last_wall_ns, events.last_wall_ns);
}

bool EventLimit::next_held(HeldEvents& out) noexcept {
    for (std::size_t slot = 0; slot < entries_.size(); ++slot) {
        if (entries_[slot].held != 0) {
            take(slot, waiting_in_[slot] != 0, out);
            return true;
        }
    }
    // Nothing is held: the queue's places are all passed over.
    head_ = 0;
    queued_ = 0;
    next_due_ns_ = NEVER;
    return false;
}

bool EventLimit::holds() const noexcept {
    return std::any_of(entries_.begin(), entries_.end(),
                       [](const Entry& entry) { return entry.held != 0; });
}

void EventLimit::find_next_due() noexcept {
    ++scans_;
    next_due_ns_ = NEVER;
    for (std::size_t slot = 0; slot < entries_.size(); ++slot) {
        const Entry& entry = entries_[slot];
        if (entry.held != 0 && waiting_in_[slot] == 0) {
            next_due_ns_ = std::min(next_due_ns_, entry.until_ns);
        }
    }
}

// The ring has one place per entry and an entry waits at most once, so it
// never overflows; a place passed over at the stop is reclaimed when
// `next_held` finds nothing left.
void EventLimit::push_back(std::size_t slot) noexcept {
    if (queued_ == queue_.size()) {
        return;
    }
    queue_[(head_ + queued_) % queue_.size()] =
        static_cast<std::uint32_t>(slot);
    ++queued_;
}

void EventLimit::push_front(std::size_t slot) noexcept {
    if (queued_ == queue_.size()) {
        return;
    }
    head_ = (head_ + queue_.size() - 1) % queue_.size();
    queue_[head_] = static_cast<std::uint32_t>(slot);
    ++queued_;
}

}  // namespace scada::driver::detail
