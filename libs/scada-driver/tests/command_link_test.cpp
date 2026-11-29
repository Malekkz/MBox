// The orders to a worker and its outcomes back (driver interface contract
// 2.4; decision D-151): the single-producer, single-consumer ring, check 10
// on the link, the wakes and the device views.

#include "../src/command_link.h"
#include "../src/spsc_ring.h"

#include "scada/driver/failure.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace scada::driver::detail {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

bool readable(int descriptor) {
    pollfd entry{.fd = descriptor, .events = POLLIN, .revents = 0};
    return ::poll(&entry, 1, 0) == 1 && (entry.revents & POLLIN) != 0;
}

TEST(SpscRing, KeepsOrderAndRefusesWhenFull) {
    SpscRing<std::uint64_t> ring(3);
    EXPECT_EQ(ring.capacity(), 3U);
    std::uint64_t out = 0;
    EXPECT_FALSE(ring.pop(out));
    EXPECT_TRUE(ring.push(1));
    EXPECT_TRUE(ring.push(2));
    EXPECT_TRUE(ring.push(3));
    EXPECT_FALSE(ring.push(4));  // full: nothing taken
    ASSERT_TRUE(ring.pop(out));
    EXPECT_EQ(out, 1U);
    EXPECT_TRUE(ring.push(4));  // one place again, across the wrap
}

TEST(SpscRing, GivesBackAcrossTheWrapInOrder) {
    SpscRing<std::uint64_t> ring(2);
    std::uint64_t out = 0;
    for (std::uint64_t next = 1; next <= 5; ++next) {
        ASSERT_TRUE(ring.push(next));
        ASSERT_TRUE(ring.pop(out));
        EXPECT_EQ(out, next);
    }
    EXPECT_FALSE(ring.pop(out));
}

TEST(SpscRing, ACapacityOfZeroIsOne) {
    SpscRing<int> ring(0);
    EXPECT_EQ(ring.capacity(), 1U);
    EXPECT_TRUE(ring.push(7));
    EXPECT_FALSE(ring.push(8));
}

TEST(SpscRing, TwoThreadsPassEveryRecordOnceInOrder) {
    // One producer, one consumer, a small ring so that both wrap and the
    // ring is full and empty often; the sanitizer runs see any race.
    constexpr std::uint64_t COUNT = 200'000;
    SpscRing<std::uint64_t> ring(4);
    std::thread producer([&ring] {
        for (std::uint64_t next = 1; next <= COUNT;) {
            if (ring.push(next)) {
                ++next;
            } else {
                std::this_thread::yield();
            }
        }
    });
    std::uint64_t expected = 1;
    std::uint64_t out = 0;
    while (expected <= COUNT) {
        if (ring.pop(out)) {
            ASSERT_EQ(out, expected);
            ++expected;
        } else {
            std::this_thread::yield();
        }
    }
    producer.join();
    EXPECT_FALSE(ring.pop(out));
}

TEST(OrderLink, AdmitsUpToItsCapacityOfOrdersInFlight) {
    // Check 10 (2.4): admitted minus outcomes read, not the ring's room.
    OrderLink link(2, 1);
    ASSERT_TRUE(link.open(-1).ok());
    Order order{};
    EXPECT_TRUE(link.admit(order));
    EXPECT_TRUE(link.admit(order));
    EXPECT_FALSE(link.admit(order));  // two in flight
    Order taken{};
    ASSERT_TRUE(link.take_order(taken));
    // Taken by the worker but not answered: still in flight.
    EXPECT_FALSE(link.admit(order));
    EXPECT_EQ(link.in_flight(), 2U);
    EXPECT_TRUE(link.answer(Outcome{}));
    EXPECT_FALSE(link.admit(order));  // the outcome is not read yet
    Outcome outcome{};
    ASSERT_TRUE(link.take_outcome(outcome));
    EXPECT_EQ(link.in_flight(), 1U);
    EXPECT_TRUE(link.admit(order));
}

TEST(OrderLink, AnOrderWakesTheWorkerAndAnOutcomeTheCommandThread) {
    const int outcome_wake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    ASSERT_GE(outcome_wake, 0);
    OrderLink link(4, 1);
    ASSERT_TRUE(link.open(outcome_wake).ok());
    EXPECT_FALSE(readable(link.order_wake()));
    Order order{};
    order.slot = 3;
    ASSERT_TRUE(link.admit(order));
    EXPECT_TRUE(readable(link.order_wake()));
    Order taken{};
    ASSERT_TRUE(link.take_order(taken));
    EXPECT_EQ(taken.slot, 3U);
    EXPECT_FALSE(readable(link.order_wake()));  // cleared by the take
    EXPECT_FALSE(link.take_order(taken));
    EXPECT_FALSE(readable(outcome_wake));
    EXPECT_TRUE(link.answer(Outcome{.slot = 3}));
    EXPECT_TRUE(readable(outcome_wake));
    Outcome outcome{};
    ASSERT_TRUE(link.take_outcome(outcome));
    EXPECT_EQ(outcome.slot, 3U);
    EXPECT_FALSE(link.take_outcome(outcome));
    ::close(outcome_wake);
}

TEST(OrderLink, AWorkerThatOutlivesTheCommandThreadWakesNoOtherDescriptor) {
    // Review M4: on a stall the command thread and its eventfd go, the
    // worker and its link stay. The next descriptor made takes the closed
    // one's number; the worker's outcome must not raise it.
    const int outcome_wake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    ASSERT_GE(outcome_wake, 0);
    OrderLink link(1, 1);
    ASSERT_TRUE(link.open(outcome_wake).ok());
    ::close(outcome_wake);
    const int reused = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    ASSERT_EQ(reused, outcome_wake);  // the lowest free number
    EXPECT_TRUE(link.answer(Outcome{}));
    EXPECT_FALSE(readable(reused));
    ::close(reused);
}

TEST(DeviceView, TheEpochMovesAtEveryChangeOfState) {
    DeviceView view;
    EXPECT_EQ(view.state(), DeviceStatus::CONNECTING);  // nothing published
    EXPECT_EQ(view.epoch(), 0U);
    view.publish(DeviceStatus::CONNECTING);
    EXPECT_EQ(view.epoch(), 0U);  // no change
    view.publish(DeviceStatus::RUNNING);
    EXPECT_EQ(view.state(), DeviceStatus::RUNNING);
    EXPECT_EQ(view.epoch(), 1U);
    view.publish(DeviceStatus::RUNNING);
    EXPECT_EQ(view.epoch(), 1U);
    view.publish(DeviceStatus::INITIALISING);  // a restart
    view.publish(DeviceStatus::RUNNING);
    EXPECT_EQ(view.epoch(), 3U);
}

TEST(DeviceView, AStateAndItsEpochArePublishedAndReadTogether) {
    // D-181: one word, so that check 8 never pairs one publication's state
    // with another's epoch.
    DeviceView view;
    view.publish(DeviceStatus::RUNNING, 7);
    DeviceView::Seen seen = view.seen();
    EXPECT_EQ(seen.state, DeviceStatus::RUNNING);
    EXPECT_EQ(seen.epoch, 7U);
    view.publish(DeviceStatus::DEMOTED, 8);
    seen = view.seen();
    EXPECT_EQ(seen.state, DeviceStatus::DEMOTED);
    EXPECT_EQ(seen.epoch, 8U);
}

TEST(OrderLink, AnOrdersCellGoesToTheWorkerOrToTheStopNeverBoth) {
    // D-181 (the committee's Q3): the first claim wins; the other fails.
    OrderLink link(2, 1);
    ASSERT_TRUE(link.open(-1).ok());
    Order first{};
    Order second{};
    ASSERT_TRUE(link.admit(first));
    ASSERT_TRUE(link.admit(second));
    EXPECT_NE(first.cell, second.cell);
    EXPECT_EQ(link.holder(first.cell), Claim::QUEUED);
    EXPECT_TRUE(link.claim(first.cell, first.sequence));
    EXPECT_EQ(link.holder(first.cell), Claim::WORKER);
    EXPECT_FALSE(link.stop_claim(first.cell, first.sequence));
    EXPECT_FALSE(link.claim(first.cell, first.sequence));  // once
    EXPECT_TRUE(link.stop_claim(second.cell, second.sequence));
    EXPECT_EQ(link.holder(second.cell), Claim::STOPPED);
    EXPECT_FALSE(link.claim(second.cell, second.sequence));
}

TEST(OrderLink, AnOrderOfACellsEarlierUseNeverClaimsALaterOne) {
    // D-181: the sequence in the claim word. A capacity of one: the
    // second order takes the first one's cell once its outcome is read.
    OrderLink link(1, 1);
    ASSERT_TRUE(link.open(-1).ok());
    Order first{};
    ASSERT_TRUE(link.admit(first));
    Order taken{};
    ASSERT_TRUE(link.take_order(taken));
    ASSERT_TRUE(link.claim(taken.cell, taken.sequence));
    ASSERT_TRUE(link.answer(Outcome{.cell = taken.cell}));
    Outcome outcome{};
    ASSERT_TRUE(link.take_outcome(outcome));
    EXPECT_EQ(link.holder(first.cell), Claim::FREE);
    Order second{};
    ASSERT_TRUE(link.admit(second));
    EXPECT_EQ(second.cell, first.cell);
    EXPECT_NE(second.sequence, first.sequence);
    EXPECT_FALSE(link.claim(first.cell, first.sequence));
    EXPECT_FALSE(link.stop_claim(first.cell, first.sequence));
    EXPECT_TRUE(link.claim(second.cell, second.sequence));
}

// The two claims of the race test (D-181): one order per round, the
// command thread's side admitting it and racing the stop's claim against
// the worker's, which a second thread makes.
class ClaimRace {
public:
    explicit ClaimRace(int rounds) : rounds_(rounds), link_(1, 1) {}

    // The worker: claims the order of each round once.
    void worker() {
        for (int seen = 1; seen <= rounds_; ++seen) {
            while (round_.load(std::memory_order_acquire) < seen) {
                std::this_thread::yield();
            }
            const std::uint64_t packed =
                packed_.load(std::memory_order_acquire);
            if (link_.claim(static_cast<std::uint32_t>(packed >> CELL_SHIFT),
                            packed & SEQUENCE_MASK)) {
                worker_wins_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    // One round of the command thread's side; false if the link refused.
    bool round(int next) {
        Order order{};
        if (!link_.admit(order)) {
            return false;
        }
        packed_.store((static_cast<std::uint64_t>(order.cell) << CELL_SHIFT) |
                          order.sequence,
                      std::memory_order_release);
        round_.store(next, std::memory_order_release);
        const bool stopped = link_.stop_claim(order.cell, order.sequence);
        stop_wins_ += stopped ? 1 : 0;
        // The worker's claim of this round, won or lost.
        while (!stopped && link_.holder(order.cell) != Claim::WORKER) {
            std::this_thread::yield();
        }
        // Frees the cell for the next round: the worker's outcome, or for
        // a stopped order an outcome the test posts in its place.
        Order taken{};
        Outcome outcome{};
        return link_.take_order(taken) &&
               link_.answer(Outcome{.cell = order.cell}) &&
               link_.take_outcome(outcome);
    }

    [[nodiscard]] bool open() noexcept { return link_.open(-1).ok(); }
    [[nodiscard]] int wins() const noexcept {
        return stop_wins_ + worker_wins_.load();
    }

private:
    static constexpr unsigned CELL_SHIFT = 48;
    static constexpr std::uint64_t SEQUENCE_MASK = (1ULL << CELL_SHIFT) - 1;
    int rounds_;
    OrderLink link_;
    std::atomic<std::uint64_t> packed_{0};
    std::atomic<int> round_{0};
    std::atomic<int> worker_wins_{0};
    int stop_wins_ = 0;
};

TEST(OrderLink, TheWorkerAndTheStopRaceAndExactlyOneWinsEachOrder) {
    // D-181: the two claims from two threads, many times over; the
    // sanitizer runs see any race on the cells.
    constexpr int ROUNDS = 20'000;
    ClaimRace race(ROUNDS);
    ASSERT_TRUE(race.open());
    std::thread worker([&race] { race.worker(); });
    bool all = true;
    for (int next = 1; next <= ROUNDS && all; ++next) {
        all = race.round(next);
    }
    worker.join();
    ASSERT_TRUE(all);
    EXPECT_EQ(race.wins(), ROUNDS);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
