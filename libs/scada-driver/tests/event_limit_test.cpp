// The limit of a worker's device and channel records (driver interface
// contract 11.3; D-148, D-314).

#include "../src/event_limit.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace scada::driver::detail {
namespace {

constexpr std::int64_t PERIOD = 10;
constexpr std::size_t KINDS = 5;
constexpr std::size_t KEYS = 4;
// Kind 3 is keyless, as a channel's kinds are: its one entry has key KEYS.
constexpr std::size_t KEYLESS = 3;

using Admit = EventLimit::Admit;

std::vector<HeldEvents> firsts(EventLimit& limit) {
    std::vector<HeldEvents> out;
    HeldEvents held;
    while (limit.take_first(held)) {
        out.push_back(held);
    }
    return out;
}

TEST(EventLimit, AFirstRecordWaitsAndLaterEventsJoinIt) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    EXPECT_EQ(limit.admit(1, 2, 0, 100, 1), Admit::FIRST);
    EXPECT_TRUE(limit.first_waits());
    EXPECT_EQ(limit.admit(1, 2, 1, 150, 2), Admit::JOINED);
    EXPECT_EQ(firsts(limit), (std::vector<HeldEvents>{{.kind = 1,
                                                       .key = 2,
                                                       .count = 3,
                                                       .first_wall_ns = 100,
                                                       .last_wall_ns = 150,
                                                       .first = true}}));
    EXPECT_FALSE(limit.first_waits());
}

TEST(EventLimit, FirstRecordsGoOldestFirstAndAPutBackOneLeads) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    EXPECT_EQ(limit.admit(2, 3, 0, 1, 1), Admit::FIRST);
    EXPECT_EQ(limit.admit(0, 0, 1, 2, 1), Admit::FIRST);
    EXPECT_EQ(limit.admit(1, 1, 2, 3, 1), Admit::FIRST);
    HeldEvents held;
    ASSERT_TRUE(limit.take_first(held));
    EXPECT_EQ(held.kind, 2U);
    limit.put_back(held);  // a full queue
    const std::vector<HeldEvents> order = firsts(limit);
    ASSERT_EQ(order.size(), 3U);
    EXPECT_EQ(order[0].kind, 2U);
    EXPECT_EQ(order[1].kind, 0U);
    EXPECT_EQ(order[2].kind, 1U);
}

TEST(EventLimit, EventsAfterTheFirstRecordWentMakeASummaryAfterThePeriod) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    EXPECT_EQ(limit.admit(1, 2, 0, 100, 1), Admit::FIRST);
    (void)firsts(limit);
    EXPECT_EQ(limit.admit(1, 2, 3, 300, 1), Admit::HELD);
    EXPECT_EQ(limit.admit(1, 2, 4, 400, 2), Admit::HELD);
    HeldEvents held;
    EXPECT_FALSE(limit.summary_may_be_due(PERIOD - 1));
    EXPECT_FALSE(limit.take_summary(PERIOD - 1, held));
    ASSERT_TRUE(limit.take_summary(PERIOD, held));
    EXPECT_EQ(held, (HeldEvents{.kind = 1,
                                .key = 2,
                                .count = 3,
                                .first_wall_ns = 300,
                                .last_wall_ns = 400,
                                .first = false}));
    EXPECT_FALSE(limit.take_summary(PERIOD, held));
}

TEST(EventLimit, TheSummaryWhosePeriodEndedFirstGoesFirst) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    EXPECT_EQ(limit.admit(2, 3, 0, 0, 1), Admit::FIRST);
    EXPECT_EQ(limit.admit(0, 0, 5, 0, 1), Admit::FIRST);
    (void)firsts(limit);
    EXPECT_EQ(limit.admit(0, 0, 6, 0, 1), Admit::HELD);
    EXPECT_EQ(limit.admit(2, 3, 6, 0, 1), Admit::HELD);
    HeldEvents held;
    ASSERT_TRUE(limit.take_summary(2 * PERIOD, held));
    EXPECT_EQ(held.kind, 2U);  // its period ended at 10, the other's at 15
    ASSERT_TRUE(limit.take_summary(2 * PERIOD, held));
    EXPECT_EQ(held.kind, 0U);
}

TEST(EventLimit, APutBackSummaryWaitsForItsNewPeriod) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    EXPECT_EQ(limit.admit(1, 1, 0, 0, 1), Admit::FIRST);
    (void)firsts(limit);
    EXPECT_EQ(limit.admit(1, 1, 1, 7, 3), Admit::HELD);
    HeldEvents held;
    ASSERT_TRUE(limit.take_summary(PERIOD, held));
    limit.put_back(held);
    EXPECT_FALSE(limit.take_summary(PERIOD, held));
    ASSERT_TRUE(limit.take_summary(2 * PERIOD, held));
    EXPECT_EQ(held.count, 3U);
    EXPECT_EQ(held.first_wall_ns, 7);
}

// A limit with a first record taken, one waiting and a summary held: 6
// events in all.
void hold_six(EventLimit& limit) {
    EXPECT_EQ(limit.admit(0, 1, 0, 0, 1), Admit::FIRST);
    EXPECT_EQ(limit.admit(KEYLESS, KEYS, 0, 0, 4), Admit::FIRST);
    HeldEvents held;
    ASSERT_TRUE(limit.take_first(held));
    EXPECT_EQ(limit.admit(0, 1, 1, 0, 2), Admit::HELD);
}

// Every held count `next_held` gives, added up.
std::uint64_t take_all(EventLimit& limit) {
    std::uint64_t total = 0;
    HeldEvents held;
    while (limit.next_held(held)) {
        total += held.count;
    }
    return total;
}

TEST(EventLimit, TheStopTakesEveryHeldCountFirstRecordsIncluded) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    hold_six(limit);
    EXPECT_EQ(take_all(limit), 6U);
    EXPECT_FALSE(limit.holds());
    EXPECT_FALSE(limit.first_waits());
}

TEST(EventLimit, AfterTheStopTheQueuesPlacesAreFreeAgain) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    hold_six(limit);
    (void)take_all(limit);
    EXPECT_EQ(limit.admit(1, 0, 2 * PERIOD, 0, 1), Admit::FIRST);
    EXPECT_EQ(firsts(limit).size(), 1U);
}

TEST(EventLimit, AnIndexOutOfRangeIsNotTaken) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    EXPECT_EQ(limit.admit(KINDS, 0, 0, 0, 1), Admit::OUT);
    EXPECT_EQ(limit.admit(0, KEYS + 1, 0, 0, 1), Admit::OUT);
    // A keyed kind has no entry of no key, and a keyless kind none of a
    // key (D-314).
    EXPECT_EQ(limit.admit(0, KEYS, 0, 0, 1), Admit::OUT);
    EXPECT_EQ(limit.admit(KEYLESS, 0, 0, 0, 1), Admit::OUT);
    EXPECT_FALSE(limit.holds());
}

TEST(EventLimit, EveryKindAndKeyHasAnEntryOfItsOwn) {
    // Keyed kinds before and after the keyless one, each key: every first
    // record comes back with its own kind and key, in the order admitted.
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    std::vector<HeldEvents> admitted;
    for (std::size_t kind = 0; kind < KINDS; ++kind) {
        const std::size_t keys = kind == KEYLESS ? 1 : KEYS;
        for (std::size_t index = 0; index < keys; ++index) {
            const std::size_t key = kind == KEYLESS ? KEYS : index;
            EXPECT_EQ(limit.admit(kind, key, 0, 0, 1), Admit::FIRST);
            admitted.push_back({.kind = kind,
                                .key = key,
                                .count = 1,
                                .first_wall_ns = 0,
                                .last_wall_ns = 0,
                                .first = true});
        }
    }
    EXPECT_EQ(firsts(limit), admitted);
}

TEST(EventLimit, AChannelWithNoDevicesHasItsKeylessEntriesOnly) {
    EventLimit limit(KINDS, 0, PERIOD, KEYLESS, 1);
    EXPECT_EQ(limit.admit(0, 0, 0, 0, 1), Admit::OUT);
    EXPECT_EQ(limit.admit(KEYLESS, 0, 0, 0, 1), Admit::FIRST);
    EXPECT_EQ(firsts(limit).size(), 1U);
}

TEST(EventLimit, OnlyASummaryLookScansTheEntries) {
    EventLimit limit(KINDS, KEYS, PERIOD, KEYLESS, 1);
    EXPECT_EQ(limit.admit(0, 0, 0, 0, 1), Admit::FIRST);
    (void)firsts(limit);
    EXPECT_EQ(limit.admit(0, 0, 1, 0, 1), Admit::HELD);
    HeldEvents held;
    EXPECT_FALSE(limit.take_summary(PERIOD - 1, held));
    EXPECT_EQ(limit.scans(), 0U);
    EXPECT_TRUE(limit.take_summary(PERIOD, held));
    EXPECT_EQ(limit.scans(), 1U);
}

}  // namespace
}  // namespace scada::driver::detail
