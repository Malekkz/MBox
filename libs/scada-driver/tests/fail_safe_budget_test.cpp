// The write budget of fail-safe writes (#287 slice 287-c2, D-272): each
// transition of the slot, the map of slots, and the two threads at once
// (run under ThreadSanitizer in the tsan build).

#include "fail_safe_budget.h"

#include "scada/driver/compiled.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::BudgetSlot;
using detail::BudgetTake;
using detail::BudgetUse;
using detail::FailSafeBudgets;
using detail::NO_BUDGET;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

// One channel, one device: point 0 limited, point 1 not; output 0 (safe,
// point 0) has a slot, output 1 (safe, point 1) and output 2 (no safe or
// release order, point 0) have none.
std::vector<CompiledChannel> channels() {
    CompiledDevice device;
    CompiledPoint limited;
    limited.write_limits = WriteLimits{.max_per_day = 10};
    device.points.push_back(std::move(limited));
    device.points.emplace_back();
    const OrderChoice safe{.list = OrderList::VALUE, .width = 1};
    device.outputs.resize(3);
    device.outputs[0].point = 0;
    device.outputs[0].fail_safe.safe = safe;
    device.outputs[1].point = 1;
    device.outputs[1].fail_safe.safe = safe;
    device.outputs[2].point = 0;
    std::vector<CompiledChannel> made(1);
    made[0].devices.push_back(std::move(device));
    return made;
}

TEST(FailSafeBudget, ASlotForEachLimitedOutputWithASafeAction) {
    const std::vector<CompiledChannel> made = channels();
    const FailSafeBudgets budgets(made);
    ASSERT_EQ(budgets.size(), 1U);
    EXPECT_EQ(budgets.slot_of(0, 0, 0), 0U);
    EXPECT_EQ(budgets.slot_of(0, 0, 1), NO_BUDGET);
    EXPECT_EQ(budgets.slot_of(0, 0, 2), NO_BUDGET);
    EXPECT_EQ(budgets.slot_of(0, 0, 9), NO_BUDGET);
    EXPECT_EQ(budgets.slot_of(1, 0, 0), NO_BUDGET);
    EXPECT_EQ(budgets.place(0).point, 0U);
    EXPECT_EQ(budgets.state(0), BudgetSlot::EMPTY);
}

TEST(FailSafeBudget, EmptyWantedGrantedEmpty) {
    const std::vector<CompiledChannel> made = channels();
    FailSafeBudgets budgets(made);
    std::int64_t expiry = 0;
    bool asked = false;
    EXPECT_EQ(budgets.take(0, expiry, asked), BudgetTake::WAIT);
    EXPECT_TRUE(asked);
    EXPECT_EQ(budgets.state(0), BudgetSlot::WANTED);
    // Asked once: a second take waits without asking again.
    EXPECT_EQ(budgets.take(0, expiry, asked), BudgetTake::WAIT);
    EXPECT_FALSE(asked);
    ASSERT_TRUE(budgets.grant(0, 777));
    EXPECT_EQ(budgets.state(0), BudgetSlot::GRANTED);
    EXPECT_EQ(budgets.take(0, expiry, asked), BudgetTake::SEND);
    EXPECT_EQ(expiry, 777);
    EXPECT_EQ(budgets.state(0), BudgetSlot::EMPTY);
    budgets.used(0, true, 5, expiry);
    BudgetUse use{};
    ASSERT_TRUE(budgets.take_use(use));
    EXPECT_TRUE(use.sent);
    EXPECT_EQ(use.sent_ns, 5);
    EXPECT_EQ(use.expiry_ns, 777);
    EXPECT_FALSE(budgets.take_use(use));
}

TEST(FailSafeBudget, WantedSpentThenDroppedWhenTheRowStops) {
    const std::vector<CompiledChannel> made = channels();
    FailSafeBudgets budgets(made);
    std::int64_t expiry = 0;
    bool asked = false;
    (void)budgets.take(0, expiry, asked);
    ASSERT_TRUE(budgets.spend(0));
    EXPECT_EQ(budgets.take(0, expiry, asked), BudgetTake::SPENT);
    budgets.give_back(0);
    EXPECT_EQ(budgets.state(0), BudgetSlot::EMPTY);
    BudgetUse use{};
    EXPECT_FALSE(budgets.take_use(use));  // nothing was reserved
}

TEST(FailSafeBudget, AnUnusedGrantIsReturnedAtTheEndOfTheCondition) {
    const std::vector<CompiledChannel> made = channels();
    FailSafeBudgets budgets(made);
    std::int64_t expiry = 0;
    bool asked = false;
    (void)budgets.take(0, expiry, asked);
    ASSERT_TRUE(budgets.grant(0, 900));
    budgets.give_back(0);
    EXPECT_EQ(budgets.state(0), BudgetSlot::EMPTY);
    BudgetUse use{};
    ASSERT_TRUE(budgets.take_use(use));
    EXPECT_FALSE(use.sent);
    EXPECT_EQ(use.expiry_ns, 900);
}

TEST(FailSafeBudget, OnlyAWantedSlotIsGrantedOrSpent) {
    const std::vector<CompiledChannel> made = channels();
    FailSafeBudgets budgets(made);
    EXPECT_FALSE(budgets.grant(0, 1));
    EXPECT_FALSE(budgets.spend(0));
    EXPECT_EQ(budgets.state(0), BudgetSlot::EMPTY);
    // A wish given back before the grant: the grant fails, and the command
    // thread gives its reservation back.
    std::int64_t expiry = 0;
    bool asked = false;
    (void)budgets.take(0, expiry, asked);
    budgets.give_back(0);
    EXPECT_FALSE(budgets.grant(0, 2));
}

TEST(FailSafeBudget, ACarriedGrantIsTakenOnTheNewSide) {
    const std::vector<CompiledChannel> made = channels();
    FailSafeBudgets budgets(made);
    budgets.carry_grant(0, 4242);
    std::int64_t expiry = 0;
    bool asked = false;
    EXPECT_EQ(budgets.take(0, expiry, asked), BudgetTake::SEND);
    EXPECT_EQ(expiry, 4242);
}

// The use of grant 1 is posted after the command thread's look and before
// it grants 2; the use of grant 2 follows: both wait in the ring at once,
// and neither is lost.
TEST(FailSafeBudget, TwoUsesCanWaitAtOnce) {
    const std::vector<CompiledChannel> made = channels();
    FailSafeBudgets budgets(made);
    std::int64_t expiry = 0;
    bool asked = false;
    ASSERT_EQ(budgets.take(0, expiry, asked), BudgetTake::WAIT);
    BudgetUse use{};
    ASSERT_FALSE(budgets.take_use(use));  // the look before grant 1
    ASSERT_TRUE(budgets.grant(0, 1));
    ASSERT_FALSE(budgets.take_use(use));  // the look before grant 2
    ASSERT_EQ(budgets.take(0, expiry, asked), BudgetTake::SEND);
    budgets.used(0, true, 10, expiry);
    ASSERT_EQ(budgets.take(0, expiry, asked), BudgetTake::WAIT);
    ASSERT_TRUE(budgets.grant(0, 2));
    ASSERT_EQ(budgets.take(0, expiry, asked), BudgetTake::SEND);
    budgets.used(0, true, 20, expiry);
    ASSERT_TRUE(budgets.take_use(use));
    EXPECT_EQ(use.expiry_ns, 1);
    ASSERT_TRUE(budgets.take_use(use));
    EXPECT_EQ(use.expiry_ns, 2);
    EXPECT_FALSE(budgets.take_use(use));
}

// The command thread's side of the two-thread test: grants each WANTED
// with the next expiry and counts the uses it takes.
class CommandSide {
public:
    explicit CommandSide(FailSafeBudgets& budgets) noexcept
        : budgets_(&budgets) {}

    void drain() noexcept {
        BudgetUse use{};
        while (budgets_->take_use(use)) {
            (use.sent ? taken_sent_ : taken_unsent_) += 1;
            expiry_sum_ += use.expiry_ns;
        }
    }

    void grant() noexcept {
        if (budgets_->state(0) == BudgetSlot::WANTED &&
            budgets_->grant(0, next_)) {
            ++granted_;
            grant_sum_ += next_;
            ++next_;
        }
    }

    void run(const std::atomic<bool>& done) noexcept {
        while (!done.load(std::memory_order_acquire)) {
            drain();
            grant();
        }
        drain();
    }

    [[nodiscard]] std::int64_t granted() const noexcept { return granted_; }
    [[nodiscard]] std::int64_t taken_sent() const noexcept {
        return taken_sent_;
    }
    [[nodiscard]] std::int64_t taken_unsent() const noexcept {
        return taken_unsent_;
    }
    [[nodiscard]] std::int64_t expiry_sum() const noexcept {
        return expiry_sum_;
    }
    [[nodiscard]] std::int64_t grant_sum() const noexcept { return grant_sum_; }

private:
    FailSafeBudgets* budgets_;
    std::int64_t next_ = 1;
    std::int64_t granted_ = 0;
    std::int64_t taken_sent_ = 0;
    std::int64_t taken_unsent_ = 0;
    std::int64_t expiry_sum_ = 0;  // of the uses taken
    std::int64_t grant_sum_ = 0;   // of the grants made
};

// The scan thread's side: asks and sends each round, and gives back every
// seventh round, for at least `rounds` rounds and until `least` were sent,
// however late the command thread starts. Returns the number sent.
int run_scan_side(FailSafeBudgets& budgets, int rounds, int least) noexcept {
    int sent = 0;
    for (std::int64_t round = 0; round < rounds || sent < least; ++round) {
        std::int64_t expiry = 0;
        bool asked = false;
        if (budgets.take(0, expiry, asked) == BudgetTake::SEND) {
            budgets.used(0, true, round, expiry);
            ++sent;
        }
        if (round % 7 == 0) {
            budgets.give_back(0);
        }
    }
    return sent;
}

// The scan thread asks, sends and gives back; the command thread grants
// and takes the uses: every grant is used or given back exactly once, with
// its own expiry, and no use is lost. Under ThreadSanitizer, any race of
// the slot word or the ring shows.
TEST(FailSafeBudget, TheTwoThreadsAtOnce) {
    const std::vector<CompiledChannel> made = channels();
    FailSafeBudgets budgets(made);
    constexpr int ROUNDS = 20'000;
    std::atomic<bool> done{false};
    CommandSide side(budgets);
    std::thread command([&side, &done] { side.run(done); });
    constexpr int LEAST_SENT = 1'000;
    const int sent = run_scan_side(budgets, ROUNDS, LEAST_SENT);
    done.store(true, std::memory_order_release);
    command.join();
    // What is still GRANTED after the end was granted but not used.
    std::int64_t left = 0;
    if (budgets.state(0) == BudgetSlot::GRANTED) {
        left = budgets.expiry(0);
    }
    EXPECT_EQ(side.taken_sent(), sent);
    EXPECT_EQ(side.granted(),
              side.taken_sent() + side.taken_unsent() + (left != 0 ? 1 : 0));
    EXPECT_EQ(side.grant_sum(), side.expiry_sum() + left);
    EXPECT_GE(sent, LEAST_SENT);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
