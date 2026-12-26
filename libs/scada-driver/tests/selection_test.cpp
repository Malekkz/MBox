// The rules of gateway selections (driver interface contract 8.6; D-184),
// as tables of cases.

#include "scada/driver/selection.h"

#include "scada/driver/command_check.h"
#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace scada::driver {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the test data

constexpr std::int64_t NOW = 1'000'000'000'000;
constexpr std::int64_t SECOND = 1'000'000'000;
constexpr std::uint64_t MANUAL = 2;

// Selection 5 of the operator 1, for the value 2 (INT64).
Selection held() {
    return Selection{.used = true,
                     .request_id = 5,
                     .source = SCADA_SOURCE_OPERATOR,
                     .user_id = 1,
                     .value_type = SCADA_TYPE_INT64,
                     .value = 2,
                     .made_ns = NOW,
                     .until_ns = NOW + (30 * SECOND),
                     .mode_changes = 4,
                     .mode_value = MANUAL,
                     .epoch = 9};
}

scada_write_request request(std::uint8_t operation, std::uint64_t select_id,
                            std::uint64_t value = 2, std::uint32_t user = 1) {
    scada_write_request made{};
    made.request_id = 11;
    made.operation = operation;
    made.source = SCADA_SOURCE_OPERATOR;
    made.user_id = user;
    if (operation != SCADA_OP_CANCEL) {
        made.value_type = SCADA_TYPE_INT64;
        made.value = value;
    }
    made.select_request_id = select_id;
    return made;
}

Answer rejected(Reason reason) {
    return Answer{.status = SCADA_RESULT_REJECTED, .reason = reason};
}

struct RuleCase {
    std::string name;
    scada_write_request request;
    bool live;
    std::optional<Answer> answer;
    bool names;
};

TEST(SelectionRule, Check7Table) {
    scada_write_request auto_direct = request(SCADA_OP_DIRECT, 0);
    auto_direct.source = SCADA_SOURCE_AUTO;
    auto_direct.user_id = 0;
    scada_write_request remote_operate = request(SCADA_OP_OPERATE, 5);
    remote_operate.source = SCADA_SOURCE_REMOTE;
    scada_write_request float_operate = request(SCADA_OP_OPERATE, 5);
    float_operate.value_type = SCADA_TYPE_FLOAT64;  // same bits, other type
    const Answer nothing{.status = SCADA_RESULT_OK,
                         .reason = Reason::NOTHING_TO_CANCEL};
    const std::vector<RuleCase> cases{
        {"select, none live", request(SCADA_OP_SELECT, 0), false, std::nullopt,
         false},
        {"select, live (rule 1)", request(SCADA_OP_SELECT, 0), true,
         rejected(Reason::ALREADY_SELECTED), false},
        {"select, live, another user", request(SCADA_OP_SELECT, 0, 2, 7), true,
         rejected(Reason::ALREADY_SELECTED), false},
        {"operate, none live", request(SCADA_OP_OPERATE, 5), false,
         rejected(Reason::NOT_SELECTED), false},
        {"operate, names it", request(SCADA_OP_OPERATE, 5), true, std::nullopt,
         true},
        {"operate, another id", request(SCADA_OP_OPERATE, 6), true,
         rejected(Reason::NOT_SELECTED), false},
        {"operate, another value", request(SCADA_OP_OPERATE, 5, 1), true,
         rejected(Reason::SELECTION_MISMATCH), false},
        {"operate, another type (Q5)", float_operate, true,
         rejected(Reason::SELECTION_MISMATCH), false},
        {"operate, another user", request(SCADA_OP_OPERATE, 5, 2, 3), true,
         rejected(Reason::SELECTION_MISMATCH), false},
        {"operate, another source", remote_operate, true,
         rejected(Reason::SELECTION_MISMATCH), false},
        {"cancel, none live (rule 6)", request(SCADA_OP_CANCEL, 5), false,
         nothing, false},
        {"cancel, names it", request(SCADA_OP_CANCEL, 5), true,
         Answer{.status = SCADA_RESULT_OK}, true},
        {"cancel, another id", request(SCADA_OP_CANCEL, 6), true,
         rejected(Reason::NOT_SELECTED), false},
        {"cancel, another user", request(SCADA_OP_CANCEL, 5, 0, 3), true,
         rejected(Reason::SELECTION_MISMATCH), false},
        {"direct, none live", auto_direct, false, std::nullopt, false},
        {"direct, live (rule 4)", auto_direct, true, rejected(Reason::SELECTED),
         false},
        {"read now, live", request(SCADA_OP_READ_NOW, 0), true, std::nullopt,
         false},
    };
    for (const RuleCase& rule : cases) {
        const std::optional<Selection> selection =
            rule.live ? std::optional<Selection>(held()) : std::nullopt;
        const SelectionVerdict verdict =
            selection_rule(rule.request, selection);
        EXPECT_EQ(verdict.answer, rule.answer) << rule.name;
        EXPECT_EQ(verdict.names, rule.names) << rule.name;
    }
}

TagReading mode_reading(std::uint64_t value = MANUAL,
                        std::uint32_t changes = 4) {
    TagReading reading{.code = SCADA_OK};
    reading.value.type = SCADA_TYPE_INT64;
    reading.value.value = value;
    reading.value.quality = SCADA_QUALITY_GOOD;
    reading.value.change_count = changes;
    return reading;
}

struct LapseCase {
    std::string name;
    std::int64_t now_ns;
    TagReading mode;
    std::uint64_t epoch;
    SelectionEnd end;
};

TEST(SelectionLapse, Table) {
    TagReading local_time = mode_reading();
    local_time.value.quality_flags = SCADA_FLAG_LOCAL_TIME;
    TagReading time_uncertain = mode_reading();
    time_uncertain.value.quality_flags =
        SCADA_FLAG_LOCAL_TIME | SCADA_FLAG_TIME_UNCERTAIN;
    TagReading uncertain_and_stale = mode_reading();
    uncertain_and_stale.value.quality_flags =
        SCADA_FLAG_TIME_UNCERTAIN | SCADA_FLAG_STALE;
    TagReading owner_down = mode_reading();
    owner_down.value.quality = SCADA_QUALITY_BAD;
    owner_down.value.quality_flags = SCADA_FLAG_OWNER_DOWN;
    TagReading uncertain = mode_reading();
    uncertain.value.quality = SCADA_QUALITY_UNCERTAIN;
    TagReading flagged = mode_reading();
    flagged.value.quality_flags = SCADA_FLAG_STALE;
    TagReading unread = mode_reading();
    unread.code = SCADA_E_NOT_FOUND;
    TagReading other_type = mode_reading();
    other_type.value.type = SCADA_TYPE_UINT64;
    const std::int64_t until = held().until_ns;
    const std::vector<LapseCase> cases{
        {"holds", NOW, mode_reading(), 9, SelectionEnd::NONE},
        {"holds just before its timeout", until - 1, mode_reading(), 9,
         SelectionEnd::NONE},
        {"timeout", until, mode_reading(), 9, SelectionEnd::TIMEOUT},
        {"LOCAL_TIME is no flag of the value (#197)", NOW, local_time, 9,
         SelectionEnd::NONE},
        {"nor TIME_UNCERTAIN: no change of the mode (c59, D-362)", NOW,
         time_uncertain, 9, SelectionEnd::NONE},
        {"a flag of the value beside it", NOW, uncertain_and_stale, 9,
         SelectionEnd::MODE_CHANGE},
        {"the mode tag changed and back (Q4)", NOW, mode_reading(MANUAL, 6), 9,
         SelectionEnd::MODE_CHANGE},
        {"another mode", NOW, mode_reading(1), 9, SelectionEnd::MODE_CHANGE},
        {"owner down (Q4, Q6)", NOW, owner_down, 9, SelectionEnd::OWNER_DOWN},
        {"uncertain", NOW, uncertain, 9, SelectionEnd::MODE_CHANGE},
        {"a flag", NOW, flagged, 9, SelectionEnd::MODE_CHANGE},
        {"not read", NOW, unread, 9, SelectionEnd::MODE_CHANGE},
        {"another type", NOW, other_type, 9, SelectionEnd::MODE_CHANGE},
        {"the device's epoch moved (B1)", NOW, mode_reading(), 10,
         SelectionEnd::DEVICE_RESTART},
        {"the timeout first", until, owner_down, 10, SelectionEnd::TIMEOUT},
    };
    for (const LapseCase& lapsed : cases) {
        EXPECT_EQ(lapse(held(), lapsed.now_ns, lapsed.mode, lapsed.epoch),
                  lapsed.end)
            << lapsed.name;
    }
}

TEST(SelectionLive, OnlyAMadeSelectionBeforeItsTimeout) {
    EXPECT_TRUE(live(held(), NOW));
    EXPECT_TRUE(live(held(), held().until_ns - 1));
    EXPECT_FALSE(live(held(), held().until_ns));
    EXPECT_FALSE(live(Selection{}, NOW));
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
