// The orders to a worker and its outcomes back (driver interface contract
// 2.4; decision D-151): the single-producer, single-consumer ring, check 10
// on the link, the wakes and the device views.

#include "../src/command_link.h"
#include "../src/spsc_ring.h"

#include "scada/common/fd.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/failure.h"
#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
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

// The longest a test spins for the other thread (the committee's SHOULD
// 11 on PR 214): a bound, not a wait for things; past it the test fails
// instead of hanging.
constexpr std::chrono::seconds SPIN_LIMIT{60};

std::chrono::steady_clock::time_point spin_deadline() {
    return std::chrono::steady_clock::now() + SPIN_LIMIT;
}

bool past(std::chrono::steady_clock::time_point deadline) {
    return std::chrono::steady_clock::now() > deadline;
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
    const auto deadline = spin_deadline();
    std::thread producer([&ring, deadline] {
        for (std::uint64_t next = 1; next <= COUNT && !past(deadline);) {
            if (ring.push(next)) {
                ++next;
            } else {
                std::this_thread::yield();
            }
        }
    });
    std::uint64_t expected = 1;
    std::uint64_t out = 0;
    bool in_order = true;
    while (expected <= COUNT && in_order && !past(deadline)) {
        if (ring.pop(out)) {
            in_order = out == expected;
            ++expected;
        } else {
            std::this_thread::yield();
        }
    }
    producer.join();
    EXPECT_TRUE(in_order) << "record " << out << " for " << expected - 1;
    EXPECT_EQ(expected, COUNT + 1)
        << "not all within " << SPIN_LIMIT.count() << " s";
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

// The scan thread's link (13.3; D-335): no order eventfd, so an admit makes
// no call for the scan, which finds the order in the ring; the outcome's
// wake is as any link's.
TEST(OrderLink, APolledLinkHasNoOrderEventfd) {
    const Fd outcome_wake(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    ASSERT_TRUE(outcome_wake.valid());
    OrderLink link(2, 1);
    ASSERT_TRUE(link.open(outcome_wake.get(), OrderWake::POLLED).ok());
    EXPECT_EQ(link.order_wake(), -1);
    Order order{};
    order.slot = 3;
    ASSERT_TRUE(link.admit(order));
    Order taken{};
    ASSERT_TRUE(link.next_order(taken));
    EXPECT_EQ(taken.slot, 3U);
    EXPECT_FALSE(link.next_order(taken));
    EXPECT_FALSE(readable(outcome_wake.get()));
    EXPECT_TRUE(link.answer(Outcome{.slot = 3}));
    EXPECT_TRUE(readable(outcome_wake.get()));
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

TEST(OrderLink, TheWorkerPublishesTheTrackersEpochWithItsState) {
    // D-181, the committee's SHOULD 6 on PR 214: the epoch check 8 reads
    // is the one the engine compares at execution, not a count of the
    // publications. Two changes between two publications move it by two.
    OrderLink link(1, 2);
    FailureTracker failures(
        {FailureTracker::Device{.unit_id = 1, .rules = {}},
         FailureTracker::Device{.unit_id = 2, .rules = {}}});
    failures.connected(0);  // INITIALISING
    failures.lost();        // CONNECTING
    publish_devices(link, failures, 2);
    for (std::uint32_t device = 0; device < 2; ++device) {
        const DeviceView::Seen seen = link.device(device).seen();
        EXPECT_EQ(seen.state, DeviceStatus::CONNECTING);
        EXPECT_EQ(seen.epoch, failures.epoch(device));
        EXPECT_EQ(seen.epoch, 2U);
    }
    // At most `count`: a link of more devices than the channel keeps the
    // rest as they were.
    OrderLink wider(1, 3);
    publish_devices(wider, failures, 2);
    EXPECT_EQ(wider.device(2).epoch(), 0U);
}

TEST(OrderLink, AnOutcomeCarriesTheFirstAndTheLastSendsTimes) {
    // D-181, SHOULD 7 on PR 214: the first send's time for the write
    // limits, the last's for the freshness of the readback.
    const OrderEnd end{.ticket = 9,
                       .answer = Answer{.status = SCADA_RESULT_OK},
                       .first_sent_ns = 100,
                       .last_sent_ns = 250,
                       .sent = true};
    const Outcome outcome = outcome_of(end, 3, 4, 5);
    EXPECT_EQ(outcome.ticket, 9U);
    EXPECT_EQ(outcome.generation, 3U);
    EXPECT_EQ(outcome.slot, 4U);
    EXPECT_EQ(outcome.cell, 5U);
    EXPECT_EQ(outcome.status, SCADA_RESULT_OK);
    EXPECT_TRUE(outcome.sent);
    EXPECT_EQ(outcome.sent_ns, 100);
    EXPECT_EQ(outcome.last_sent_ns, 250);
    const Outcome refused =
        outcome_of(OrderEnd{.ticket = 2,
                            .answer = Answer{.status = SCADA_RESULT_REJECTED,
                                             .reason = Reason::BUSY,
                                             .raw = 7}},
                   0, 0, 0);
    EXPECT_FALSE(refused.sent);
    EXPECT_EQ(refused.reason, static_cast<std::uint16_t>(Reason::BUSY));
    EXPECT_EQ(refused.raw, 7U);
}

TEST(OrderLink, ARefusalPostsNothingForAnOrderTheStopClaimed) {
    // D-181, the committee's K1 on PR 214: a refusal claims first, so an
    // order the stop answered is never answered twice.
    OrderLink link(2, 1);
    ASSERT_TRUE(link.open(-1).ok());
    Order stopped{.ticket = 1};
    Order refused{.ticket = 2};
    ASSERT_TRUE(link.admit(stopped));
    ASSERT_TRUE(link.admit(refused));
    ASSERT_TRUE(link.stop_claim(stopped.cell, stopped.sequence));
    EXPECT_FALSE(link.refuse(stopped, Reason::NOT_SUPPORTED));
    EXPECT_TRUE(link.refuse(refused, Reason::NOT_SUPPORTED));
    Outcome outcome{};
    ASSERT_TRUE(link.take_outcome(outcome));
    EXPECT_EQ(outcome.ticket, 2U);
    EXPECT_FALSE(outcome.sent);
    EXPECT_EQ(outcome.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(outcome.reason,
              static_cast<std::uint16_t>(Reason::NOT_SUPPORTED));
    EXPECT_FALSE(link.take_outcome(outcome));
}

TEST(OrderLink, ARefusalCarriesTheStatusItIsGiven) {
    // A reload ends an order still in the worker's ring before it started
    // (the lead's B2; D-218): ABORTED NOT_STARTED, nothing sent.
    OrderLink link(2, 1);
    ASSERT_TRUE(link.open(-1).ok());
    Order ended{.ticket = 4};
    ASSERT_TRUE(link.admit(ended));
    EXPECT_TRUE(link.refuse(ended, SCADA_RESULT_ABORTED, Reason::NOT_STARTED));
    EXPECT_FALSE(link.refuse(ended, SCADA_RESULT_ABORTED, Reason::NOT_STARTED));
    Outcome outcome{};
    ASSERT_TRUE(link.take_outcome(outcome));
    EXPECT_EQ(outcome.ticket, 4U);
    EXPECT_FALSE(outcome.sent);
    EXPECT_EQ(outcome.status, SCADA_RESULT_ABORTED);
    EXPECT_EQ(outcome.reason, static_cast<std::uint16_t>(Reason::NOT_STARTED));
    EXPECT_FALSE(link.take_outcome(outcome));
}

TEST(OrderLink, AWakeWithoutAnOrderWakesTheWorkerOnce) {
    // A reload's hand-over wakes the worker with no order (D-218): the
    // order eventfd is readable, the take finds nothing and clears it.
    OrderLink link(2, 1);
    ASSERT_TRUE(link.open(-1).ok());
    EXPECT_FALSE(readable(link.order_wake()));
    link.wake_worker();
    EXPECT_TRUE(readable(link.order_wake()));
    Order taken{};
    EXPECT_FALSE(link.take_order(taken));
    EXPECT_FALSE(readable(link.order_wake()));
}

TEST(HeldOrders, AClaimTheStopWonSendsNothingAndPostsNothing) {
    // D-181, the committee's K8 on PR 214: the worker's claim at the first
    // byte of an order the stop claimed first fails, the order is dropped,
    // and its end posts nothing; another order is claimed and answered.
    OrderLink link(2, 1);
    ASSERT_TRUE(link.open(-1).ok());
    Order stopped{.ticket = 1};
    Order executed{.ticket = 2};
    ASSERT_TRUE(link.admit(stopped));
    ASSERT_TRUE(link.admit(executed));
    HeldOrders held;
    held.reserve(2);
    ASSERT_TRUE(held.hold(stopped));
    ASSERT_TRUE(held.hold(executed));
    ASSERT_TRUE(link.stop_claim(stopped.cell, stopped.sequence));
    EXPECT_FALSE(held.claim(link, 1));
    EXPECT_EQ(held.size(), 1U);
    EXPECT_FALSE(held.end(link, OrderEnd{.ticket = 1, .sent = true}));
    EXPECT_TRUE(held.claim(link, 2));
    EXPECT_TRUE(held.end(link, OrderEnd{.ticket = 2, .sent = true}));
    Outcome outcome{};
    ASSERT_TRUE(link.take_outcome(outcome));
    EXPECT_EQ(outcome.ticket, 2U);
    EXPECT_FALSE(link.take_outcome(outcome));  // nothing for the stopped one
    EXPECT_FALSE(held.claim(link, 3));         // not held: nothing is sent
    EXPECT_EQ(held.size(), 0U);
}

TEST(HeldOrders, AFullTableHoldsNoMore) {
    HeldOrders held;
    held.reserve(1);
    EXPECT_TRUE(held.hold(Order{.ticket = 1}));
    EXPECT_FALSE(held.hold(Order{.ticket = 2}));
    EXPECT_EQ(held.size(), 1U);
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
    explicit ClaimRace(int rounds)
        : rounds_(rounds), link_(1, 1), deadline_(spin_deadline()) {}

    // The worker: claims the order of each round once; returns early when
    // the other side gave up or the spin limit passed.
    void worker() {
        for (int seen = 1; seen <= rounds_; ++seen) {
            while (round_.load(std::memory_order_acquire) < seen) {
                if (given_up_.load(std::memory_order_acquire) ||
                    past(deadline_)) {
                    return;
                }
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
            if (past(deadline_)) {
                return false;
            }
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
    // The command thread's side stopped early: the worker returns.
    void give_up() noexcept {
        given_up_.store(true, std::memory_order_release);
    }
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
    std::chrono::steady_clock::time_point deadline_;
    std::atomic<bool> given_up_{false};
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
    if (!all) {
        race.give_up();
    }
    worker.join();
    ASSERT_TRUE(all);
    EXPECT_EQ(race.wins(), ROUNDS);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
