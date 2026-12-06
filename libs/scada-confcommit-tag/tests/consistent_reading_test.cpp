// The reader's side of #289 (decision D-232) with scripted reads: a torn
// pass is read again, a pass that stays torn is "not yet", and only two
// equal non-zero ids with equal change counts give a report.

#include "consistent_reading.h"

#include "scada/confcommit/observe.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace scada::confcommit {
namespace {

constexpr std::uint64_t OLD_ID = 0x1111;
constexpr std::uint64_t NEW_ID = 0x2222;
constexpr std::int64_t OLD_STATE = STATE_APPLIED;
constexpr std::int64_t NEW_STATE = STATE_REFUSED;
// Change counts of the id's record, in the order the writer makes them.
constexpr std::uint32_t OLD_COUNT = 3;
constexpr std::uint32_t ZERO_COUNT = 4;
constexpr std::uint32_t NEW_COUNT = 5;
constexpr std::uint32_t BACK_COUNT = 7;

// Reads that return what the script says, in order.
struct Script {
    std::vector<IdRead> ids;
    std::vector<std::optional<std::int64_t>> states;
    std::size_t id_reads = 0;
    std::size_t state_reads = 0;
};

[[nodiscard]] ProcessReading read(Script& script,
                                  int attempts = READING_ATTEMPTS) {
    return consistent_reading(
        [&script] { return script.ids.at(script.id_reads++); },
        [&script] { return script.states.at(script.state_reads++); }, attempts);
}

TEST(ConsistentReading, TwoEqualIdsGiveTheReport) {
    Script script{.ids = {{NEW_ID, NEW_COUNT}, {NEW_ID, NEW_COUNT}},
                  .states = {NEW_STATE}};
    const ProcessReading reading = read(script);
    EXPECT_EQ(reading.config_id, NEW_ID);
    EXPECT_EQ(reading.config_state, NEW_STATE);
    EXPECT_EQ(script.id_reads, 2U);
}

// The writer between the reads (old id, the new state, then 0): torn, read
// again, and the second pass gives the new report.
TEST(ConsistentReading, ATornPassIsReadAgain) {
    Script script{.ids = {{OLD_ID, OLD_COUNT},
                          {0, ZERO_COUNT},
                          {NEW_ID, NEW_COUNT},
                          {NEW_ID, NEW_COUNT}},
                  .states = {NEW_STATE, NEW_STATE}};
    const ProcessReading reading = read(script);
    EXPECT_EQ(reading.config_id, NEW_ID);
    EXPECT_EQ(reading.config_state, NEW_STATE);
    EXPECT_EQ(script.id_reads, 4U);
}

// Torn at every pass: "not yet", never a guess, after READING_ATTEMPTS.
TEST(ConsistentReading, StillTornIsNotYet) {
    Script script;
    for (int pass = 0; pass < READING_ATTEMPTS; ++pass) {
        const auto count = static_cast<std::uint32_t>(pass * 2);
        script.ids.push_back({OLD_ID, count});
        script.ids.push_back({NEW_ID, count + 1});
        script.states.emplace_back(NEW_STATE);
    }
    const ProcessReading reading = read(script);
    EXPECT_FALSE(reading.config_id.has_value());
    EXPECT_FALSE(reading.config_state.has_value());
    EXPECT_EQ(script.id_reads, std::size_t{READING_ATTEMPTS} * 2);
}

// The id moved away and back between the reads: the same value, another
// change count. Torn.
TEST(ConsistentReading, AnIdThatCameBackIsTorn) {
    Script script{.ids = {{OLD_ID, OLD_COUNT}, {OLD_ID, BACK_COUNT}},
                  .states = {NEW_STATE}};
    const ProcessReading reading = read(script, 1);
    EXPECT_FALSE(reading.config_id.has_value());
    EXPECT_FALSE(reading.config_state.has_value());
}

// An id read once and not the other time (0, or no value) is torn.
TEST(ConsistentReading, AnIdOnlyOnceIsTorn) {
    for (const IdRead missing :
         {IdRead{0, ZERO_COUNT}, IdRead{std::nullopt, 0}}) {
        Script before{.ids = {{OLD_ID, OLD_COUNT}, missing},
                      .states = {NEW_STATE}};
        EXPECT_FALSE(read(before, 1).config_state.has_value());
        Script after{.ids = {missing, {NEW_ID, NEW_COUNT}},
                     .states = {NEW_STATE}};
        EXPECT_FALSE(read(after, 1).config_state.has_value());
    }
}

// No id at either read: the state belongs to no configuration. It is kept
// for the report and never taken for an id's.
TEST(ConsistentReading, NoIdKeepsTheStateAlone) {
    Script script{.ids = {{0, ZERO_COUNT}, {std::nullopt, 0}},
                  .states = {NEW_STATE}};
    const ProcessReading reading = read(script);
    EXPECT_FALSE(reading.config_id.has_value());
    EXPECT_EQ(reading.config_state, NEW_STATE);
    EXPECT_EQ(script.id_reads, 2U);
}

// The old pair read whole before the writer started is the old report.
TEST(ConsistentReading, TheOldPairReadWholeIsTheOldReport) {
    Script script{.ids = {{OLD_ID, OLD_COUNT}, {OLD_ID, OLD_COUNT}},
                  .states = {OLD_STATE}};
    const ProcessReading reading = read(script);
    EXPECT_EQ(reading.config_id, OLD_ID);
    EXPECT_EQ(reading.config_state, OLD_STATE);
}

}  // namespace
}  // namespace scada::confcommit
