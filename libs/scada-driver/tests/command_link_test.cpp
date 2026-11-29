// The orders to a worker and its outcomes back (driver interface contract
// 2.4; decision D-151): the single-producer, single-consumer ring, check 10
// on the link, the wakes and the device views.

#include "../src/command_link.h"
#include "../src/spsc_ring.h"

#include "scada/driver/failure.h"

#include <gtest/gtest.h>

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
    const Order order{};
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

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
