#include "log_limit.h"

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

}  // namespace

LogLimit::LogLimit(std::size_t kinds, std::size_t keys, std::int64_t period_ns)
    : kinds_(kinds),
      keys_(keys),
      period_ns_(std::max<std::int64_t>(period_ns, 1)),
      entries_(kinds * (keys + 1)) {}

bool LogLimit::admit(std::size_t kind, std::size_t key, std::int64_t now_ns,
                     std::uint64_t count) noexcept {
    if (kind >= kinds_ || key > keys_) {
        return true;
    }
    Entry& entry = entries_[index(kind, key)];
    if (entry.held == 0 && now_ns >= entry.until_ns) {
        entry.until_ns = add(now_ns, period_ns_);
        return true;
    }
    // Within the period, or after it with a summary not yet taken: the
    // summary goes first and counts this one.
    if (entry.held == 0) {
        next_due_ns_ = std::min(next_due_ns_, entry.until_ns);
    }
    entry.held += std::max<std::uint64_t>(count, 1);
    return false;
}

void LogLimit::give_back(std::size_t kind, std::size_t key,
                         std::uint64_t count) noexcept {
    if (kind >= kinds_ || key > keys_ || count == 0) {
        return;
    }
    Entry& entry = entries_[index(kind, key)];
    if (entry.held == 0) {
        next_due_ns_ = std::min(next_due_ns_, entry.until_ns);
    }
    // Held at the largest count instead of wrapping to a small one.
    constexpr std::uint64_t MOST = std::numeric_limits<std::uint64_t>::max();
    entry.held = entry.held > MOST - count ? MOST : entry.held + count;
}

void LogLimit::take(std::size_t slot, LogSummary& out) noexcept {
    Entry& entry = entries_[slot];
    out = {.kind = slot / (keys_ + 1),
           .key = slot % (keys_ + 1),
           .count = entry.held};
    entry.held = 0;
}

bool LogLimit::next_due(std::int64_t now_ns, LogSummary& out,
                        std::size_t kinds) noexcept {
    if (now_ns < next_due_ns_) {
        return false;  // the constant-time answer of most steps
    }
    // The kinds are in order in `entries_`, so the first `kinds` kinds are
    // a prefix of it.
    const std::size_t end = std::min(kinds, kinds_) * (keys_ + 1);
    // The summary whose period ended first, so that a summary held back by
    // the caller's own bound (D-306) is not passed over by a key earlier
    // in the order for ever; a tie goes to the earlier slot.
    std::size_t oldest = end;
    for (std::size_t slot = 0; slot < end; ++slot) {
        const Entry& entry = entries_[slot];
        if (entry.held != 0 && entry.until_ns <= now_ns &&
            (oldest == end || entry.until_ns < entries_[oldest].until_ns)) {
            oldest = slot;
        }
    }
    if (oldest == end) {
        if (end == entries_.size()) {
            find_next_due();
        }
        return false;
    }
    take(oldest, out);
    // The summary starts the next period.
    entries_[oldest].until_ns = add(now_ns, period_ns_);
    return true;
}

bool LogLimit::next_held(LogSummary& out) noexcept {
    for (std::size_t slot = 0; slot < entries_.size(); ++slot) {
        if (entries_[slot].held != 0) {
            take(slot, out);
            return true;
        }
    }
    return false;
}

bool LogLimit::holds() const noexcept {
    return std::any_of(entries_.begin(), entries_.end(),
                       [](const Entry& entry) { return entry.held != 0; });
}

void LogLimit::find_next_due() noexcept {
    next_due_ns_ = NEVER;
    for (const Entry& entry : entries_) {
        if (entry.held != 0) {
            next_due_ns_ = std::min(next_due_ns_, entry.until_ns);
        }
    }
}

}  // namespace scada::driver::detail
