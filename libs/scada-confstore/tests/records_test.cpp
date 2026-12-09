// meta.json, apply.json and history (configuration schemas 13.2, 13.4,
// 13.6; decision D-194).

#include "scada/confstore/records.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confstore {
namespace {

constexpr std::string_view ID_TEXT =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view HASH_TEXT =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

constexpr VersionNumber VERSION_THREE = 3;
constexpr VersionNumber VERSION_FOUR = 4;
constexpr VersionNumber VERSION_FIVE = 5;
constexpr std::uint32_t OPERATOR_UID = 1000;
constexpr std::int64_t COMMIT_MS = 1'764'460'800'000;
constexpr std::int64_t FINISH_MS = 1'764'460'806'250;
constexpr std::int64_t ENTRY_MS = 1'764'460'900'000;
constexpr std::int64_t RESULT_MS = 1'764'460'900'410;
constexpr std::uint64_t DRIVER_MS = 5900;
constexpr std::uint64_t TAGD_MS = 1200;
constexpr std::uint64_t IO_MS = 310;
constexpr std::uint8_t WAITING = 3;
constexpr std::uint8_t TOO_HIGH_STATE = 4;
constexpr std::size_t FIRST_DRIVER = 10'000;
constexpr std::size_t ZEROS = 16;
constexpr std::size_t LONGEST_PROCESS_NAME = 14;

Meta sample_meta() {
    Meta meta;
    meta.version = VERSION_THREE;
    meta.parent = 2;
    meta.author = {0, "root"};
    meta.time_ms = COMMIT_MS;
    meta.comment = "new meter on line 2 \xc3\xa9";
    meta.config_id = std::string(ID_TEXT);
    meta.config_hash = std::string(HASH_TEXT);
    meta.expanded_format = "1";
    meta.checked = {{"iec104", "build-7f3a"}, {"modbus", "build-12c0"}};
    return meta;
}

ApplyRecord sample_apply() {
    ApplyRecord record;
    record.version = VERSION_THREE;
    record.previous = 2;
    record.kind = ApplyKind::RESTART;
    record.not_installed = {"api", "audit", "hist"};
    record.state = ApplyState::LATE;
    record.started_ms = COMMIT_MS;
    record.finished_ms = FINISH_MS;
    record.after_restart = true;
    record.reports = {{"drv-modbus", DRIVER_MS, 1},
                      {"io", std::nullopt, WAITING},
                      {"tagd", TAGD_MS, std::nullopt}};
    return record;
}

StartedEntry sample_started() {
    StartedEntry entry;
    entry.version = VERSION_FOUR;
    entry.parent = VERSION_THREE;
    entry.author = {OPERATOR_UID, "op.one"};
    entry.time_ms = ENTRY_MS;
    entry.comment = "roll back the meter";
    entry.kind = ApplyKind::RELOAD;
    entry.not_installed = {"hist"};
    entry.warnings = {"CW-721 at devices/meter.yaml:4:3: hold written"};
    entry.origin = Origin::ROLLBACK;
    entry.rollback_of = 2;
    return entry;
}

ResultEntry sample_result() {
    ResultEntry entry;
    entry.version = VERSION_FOUR;
    entry.time_ms = RESULT_MS;
    entry.result = ApplyState::APPLIED;
    entry.reports = {{"io", IO_MS, 1}};
    entry.last_good = VERSION_THREE;
    return entry;
}

// `text` with its first `from` replaced by `into`; the test fails if `from`
// is not there.
std::string replaced(std::string text, std::string_view from,
                     std::string_view into) {
    const std::size_t found = text.find(from);
    EXPECT_NE(found, std::string::npos) << from;
    if (found != std::string::npos) {
        text.replace(found, from.size(), into);
    }
    return text;
}

std::string text_of(const Result<std::string>& text) {
    EXPECT_TRUE(text.ok());
    return text.ok() ? text.value() : std::string();
}

std::string meta_text() {
    return text_of(write_meta(sample_meta()));
}
std::string apply_text() {
    return text_of(write_apply_record(sample_apply()));
}
std::string started_text() {
    return text_of(write_history_entry(sample_started()));
}
std::string result_text() {
    return text_of(write_history_entry(sample_result()));
}

StatusCode meta_code(std::string_view text) {
    return read_meta(text).status().code();
}
StatusCode apply_code(std::string_view text) {
    return read_apply_record(text).status().code();
}
StatusCode history_code(std::string_view text) {
    return read_history(text).status().code();
}

using Edit = std::pair<std::string_view, std::string_view>;

// --- meta.json --------------------------------------------------------------

TEST(MetaFile, TheFormIsPinned) {
    EXPECT_EQ(meta_text(), R"({
"format":"scada-conf-meta",
"format_version":"1",
"version":"3",
"parent":"2",
"author_uid":"0",
"author_name":"root",
"time_ms":"1764460800000",
"comment":"new meter on line 2 )"
                           "\xc3\xa9"
                           R"(",
"config_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
"config_hash":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
"expanded_format":"1",
"checked":{
"iec104":"build-7f3a",
"modbus":"build-12c0"
}
}
)");
}

TEST(MetaFile, ReadsBackEqual) {
    const Result<Meta> meta = read_meta(meta_text());
    ASSERT_TRUE(meta.ok());
    EXPECT_EQ(meta.value(), sample_meta());

    Meta first = sample_meta();
    first.version = 1;
    first.parent.reset();
    first.checked.clear();
    first.comment.clear();
    const Result<std::string> text = write_meta(first);
    ASSERT_TRUE(text.ok());
    const Result<Meta> again = read_meta(text.value());
    ASSERT_TRUE(again.ok());
    EXPECT_EQ(again.value(), first);
}

// `validator` (D-271): its own record, format 1, so that `meta.json` stays
// format 1. It reads back what was written; another kind, a missing field
// or a value that is no decimal is refused.
TEST(ValidatorFile, TheFormIsPinnedAndReadsBack) {
    const ValidatorIdentity identity{.device = 2049,
                                     .inode = 131074,
                                     .size = 46231464,
                                     .mtime_ns = 1765267860123456789};
    const std::string text = text_of(write_validator(identity));
    EXPECT_EQ(text, R"({
"format":"scada-conf-validator",
"format_version":"1",
"device":"2049",
"inode":"131074",
"size":"46231464",
"mtime_ns":"1765267860123456789"
}
)");
    const Result<ValidatorIdentity> again = read_validator(text);
    ASSERT_TRUE(again.ok());
    EXPECT_EQ(again.value(), identity);

    EXPECT_EQ(read_validator(
                  replaced(text, "scada-conf-validator", "scada-conf-meta"))
                  .status()
                  .code(),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(read_validator(replaced(text, R"("inode")", R"("node")"))
                  .status()
                  .code(),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(
        read_validator(replaced(text, R"("2049")", R"("-1")")).status().code(),
        StatusCode::DATA_CORRUPT);
    EXPECT_EQ(read_validator(std::string(MAX_VALIDATOR_BYTES + 1, ' '))
                  .status()
                  .code(),
              StatusCode::OUT_OF_RANGE);
}

void expect_meta_refused(const std::function<void(Meta&)>& change,
                         std::size_t index) {
    Meta meta = sample_meta();
    change(meta);
    EXPECT_EQ(write_meta(meta).status().code(), StatusCode::INVALID_ARGUMENT)
        << "change " << index;
}

TEST(MetaFile, TheWriterRefusesWhatTheReaderWould) {
    const std::vector<std::function<void(Meta&)>> changes = {
        [](Meta& meta) { meta.version = 0; },
        [](Meta& meta) { meta.version = MAX_VERSION + 1; },
        [](Meta& meta) { meta.parent = VERSION_THREE; },
        [](Meta& meta) { meta.parent = 0; },
        [](Meta& meta) { meta.author.uid = MAX_UID + 1; },
        [](Meta& meta) { meta.author.name.clear(); },
        [](Meta& meta) { meta.author.name = "-root"; },
        [](Meta& meta) { meta.author.name = "a b"; },
        [](Meta& meta) {
            meta.author.name = std::string(MAX_USER_NAME_BYTES + 1, 'a');
        },
        [](Meta& meta) { meta.time_ms = -1; },
        [](Meta& meta) { meta.time_ms = MAX_TIME_MS + 1; },
        [](Meta& meta) { meta.comment = "two\nlines"; },
        [](Meta& meta) { meta.comment = "c1 \xc2\x85"; },
        [](Meta& meta) { meta.comment = "\xff"; },
        [](Meta& meta) {
            meta.comment = std::string(MAX_COMMENT_BYTES + 1, 'c');
        },
        [](Meta& meta) { meta.config_id.pop_back(); },
        [](Meta& meta) { meta.config_hash.back() = 'A'; },
        [](Meta& meta) { meta.config_id.back() = 'g'; },
        [](Meta& meta) { meta.comment = "del \x7f"; },
        [](Meta& meta) { meta.comment = "c1 \xc2\x9f"; },
        [](Meta& meta) { meta.expanded_format = "0"; },
        [](Meta& meta) { meta.expanded_format = "01"; },
        [](Meta& meta) { meta.checked[0].protocol = "IEC"; },
        [](Meta& meta) { meta.checked[0].build.clear(); },
        [](Meta& meta) { meta.checked[0].build = "a b"; },
        [](Meta& meta) {
            meta.checked[0].build = std::string(MAX_BUILD_BYTES + 1, 'b');
        },
        [](Meta& meta) { std::swap(meta.checked[0], meta.checked[1]); },
        [](Meta& meta) { meta.checked[1].protocol = "iec104"; },
        [](Meta& meta) { meta.checked.assign(MAX_PROTOCOLS + 1, {"p", "b"}); },
    };
    for (std::size_t i = 0; i < changes.size(); ++i) {
        expect_meta_refused(changes[i], i);
    }
}

TEST(MetaFile, EveryFieldAtItsBound) {
    Meta longest = sample_meta();
    longest.version = MAX_VERSION;
    longest.author = {MAX_UID, std::string(MAX_USER_NAME_BYTES, 'a')};
    longest.time_ms = MAX_TIME_MS;
    longest.comment = std::string(MAX_COMMENT_BYTES, '"');
    longest.checked = {{"abcdefghij", std::string(MAX_BUILD_BYTES, 'b')}};
    const Result<std::string> text = write_meta(longest);
    ASSERT_TRUE(text.ok());
    const Result<Meta> again = read_meta(text.value());
    ASSERT_TRUE(again.ok());
    EXPECT_EQ(again.value(), longest);
}

TEST(MetaFile, EveryPrefixIsRefused) {
    const std::string text = meta_text();
    for (std::size_t size = 0; size + 1 < text.size(); ++size) {
        EXPECT_EQ(meta_code(std::string_view(text).substr(0, size)),
                  StatusCode::DATA_CORRUPT)
            << size;
    }
}

TEST(MetaFile, TheReaderRefusesEachField) {
    const std::string text = meta_text();
    for (const auto& [from, into] : std::vector<Edit>{
             {R"("version":"3")", R"("version":"03")"},
             {R"("version":"3")", R"("version":"0")"},
             {R"("parent":"2")", R"("parent":"3")"},
             {R"("parent":"2")", R"("parent":"x")"},
             {R"("author_uid":"0")", R"("author_uid":"4294967295")"},
             {R"("author_uid":"0")", R"("author_uid":"-0")"},
             {R"("author_name":"root")", R"("author_name":"")"},
             {R"("time_ms":"1764460800000")", R"("time_ms":"-1")"},
             {R"("time_ms":"1764460800000")", R"("time_ms":"253402300800000")"},
             {"line 2", R"(line\n2)"},
             {R"("expanded_format":"1")", R"("expanded_format":null)"},
             {R"("build-7f3a")", "null"},
             {R"("iec104")", R"("zz")"},
             {R"("config_id":"a)", R"("config_id":"A)"},
             {R"("format":"scada-conf-meta")",
              R"("format":"scada-conf-apply")"},
             {R"("comment")", R"("Comment")"},
             {R"("checked":{)", R"("checked":[)"},
         }) {
        EXPECT_EQ(meta_code(replaced(text, from, into)),
                  StatusCode::DATA_CORRUPT)
            << into;
    }
}

TEST(MetaFile, FieldsInAnotherOrderOrUnknownAreRefused) {
    const std::string text = meta_text();
    EXPECT_EQ(meta_code(replaced(text, "\"version\":\"3\",\n\"parent\":\"2\"",
                                 "\"parent\":\"2\",\n\"version\":\"3\"")),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(meta_code(replaced(text, R"("checked")",
                                 "\"extra\":\"x\",\n\"checked\"")),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(meta_code(replaced(text, "\n}\n}\n", "\n},\n\"extra\":\"x\"}\n")),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(meta_code(text + "{}"), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(meta_code("[]"), StatusCode::DATA_CORRUPT);
}

TEST(MetaFile, AnotherFormatVersionIsUnsupported) {
    EXPECT_EQ(meta_code(replaced(meta_text(), R"("format_version":"1")",
                                 R"("format_version":"2")")),
              StatusCode::UNSUPPORTED);
}

TEST(MetaFile, ALargerFileIsRefusedBeforeItIsRead) {
    const std::string text = meta_text();
    std::string padded = text + std::string(MAX_META_BYTES - text.size(), ' ');
    EXPECT_TRUE(read_meta(padded).ok());
    padded.push_back(' ');
    EXPECT_EQ(meta_code(padded), StatusCode::OUT_OF_RANGE);
}

// --- apply.json -------------------------------------------------------------

TEST(ApplyFile, TheFormIsPinned) {
    EXPECT_EQ(apply_text(), R"({
"format":"scada-conf-apply",
"format_version":"1",
"version":"3",
"previous":"2",
"kind":"restart",
"not_installed":["api","audit","hist"],
"state":"late",
"started_ms":"1764460800000",
"finished_ms":"1764460806250",
"revert_to":null,
"after_restart":"yes",
"reports":{
"drv-modbus":{"elapsed_ms":"5900","config_state":"1"},
"io":{"elapsed_ms":null,"config_state":"3"},
"tagd":{"elapsed_ms":"1200","config_state":null}
}
}
)");
}

void expect_state_round_trip(ApplyState state) {
    ApplyRecord record = sample_apply();
    record.state = state;
    if (!is_result(state)) {
        record.finished_ms.reset();
    }
    if (state == ApplyState::REVERTING || state == ApplyState::FAILED) {
        record.revert_to = 2;
    }
    const Result<std::string> text = write_apply_record(record);
    ASSERT_TRUE(text.ok()) << to_text(state);
    const Result<ApplyRecord> again = read_apply_record(text.value());
    ASSERT_TRUE(again.ok()) << to_text(state);
    EXPECT_EQ(again.value(), record) << to_text(state);
}

TEST(ApplyFile, EachStateReadsBackEqual) {
    for (const ApplyState state :
         {ApplyState::STARTED, ApplyState::REVERTING, ApplyState::APPLIED,
          ApplyState::LATE, ApplyState::FAILED, ApplyState::NOT_APPLIED,
          ApplyState::INCOMPLETE}) {
        expect_state_round_trip(state);
    }
    ApplyRecord first;
    first.version = 1;
    const Result<std::string> text = write_apply_record(first);
    ASSERT_TRUE(text.ok());
    const Result<ApplyRecord> again = read_apply_record(text.value());
    ASSERT_TRUE(again.ok());
    EXPECT_EQ(again.value(), first);
}

void expect_apply_refused(const std::function<void(ApplyRecord&)>& change,
                          std::size_t index) {
    ApplyRecord record = sample_apply();
    change(record);
    EXPECT_EQ(write_apply_record(record).status().code(),
              StatusCode::INVALID_ARGUMENT)
        << "change " << index;
}

TEST(ApplyFile, TheStateDecidesTheFieldsBesideIt) {
    const std::vector<std::function<void(ApplyRecord&)>> changes = {
        [](ApplyRecord& record) { record.finished_ms.reset(); },
        [](ApplyRecord& record) { record.state = ApplyState::STARTED; },
        [](ApplyRecord& record) {
            record.state = ApplyState::REVERTING;
            record.finished_ms.reset();
        },
        [](ApplyRecord& record) { record.revert_to = 2; },
        [](ApplyRecord& record) { record.finished_ms = record.started_ms - 1; },
        [](ApplyRecord& record) { record.previous = VERSION_THREE; },
        [](ApplyRecord& record) {
            record.state = ApplyState::FAILED;
            record.revert_to = VERSION_THREE;
        },
        [](ApplyRecord& record) {
            // A switch back goes to `previous` and nowhere else.
            record.previous = VERSION_FOUR + 1;
            record.state = ApplyState::REVERTING;
            record.finished_ms.reset();
            record.revert_to = 2;
        },
        [](ApplyRecord& record) {
            record.state = ApplyState::FAILED;
            record.revert_to = 1;
        },
        [](ApplyRecord& record) { record.not_installed = {"drv-io"}; },
        [](ApplyRecord& record) { record.not_installed = {"hist", "api"}; },
        [](ApplyRecord& record) { record.not_installed = {"api", "api"}; },
        [](ApplyRecord& record) { record.not_installed = {"drv-"}; },
        [](ApplyRecord& record) {
            std::swap(record.reports[0], record.reports[1]);
        },
        [](ApplyRecord& record) {
            record.reports[0].config_state = TOO_HIGH_STATE;
        },
        [](ApplyRecord& record) {
            record.reports[0].elapsed_ms = MAX_ELAPSED_MS + 1;
        },
        [](ApplyRecord& record) { record.reports[0].process = "x"; },
    };
    for (std::size_t i = 0; i < changes.size(); ++i) {
        expect_apply_refused(changes[i], i);
    }
}

TEST(ApplyFile, TheReaderRefusesEachField) {
    const std::string text = apply_text();
    for (const auto& [from, into] : std::vector<Edit>{
             {R"("kind":"restart")", R"("kind":"Restart")"},
             {R"("state":"late")", R"("state":"done")"},
             {R"("state":"late")", R"("state":"started")"},
             {R"("finished_ms":"1764460806250")", R"("finished_ms":null)"},
             {R"("revert_to":null)", R"("revert_to":"2")"},
             {R"("after_restart":"yes")", R"("after_restart":"true")"},
             {R"("api","audit")", R"("audit","api")"},
             {R"("api",)", R"("api","api",)"},
             {R"("config_state":"3")", R"("config_state":"4")"},
             {R"("elapsed_ms":"5900")", R"("elapsed_ms":"86400001")"},
             {R"("io":{)", R"("drv-a":{)"},
             {R"("io":{)", R"("io":{"x":null,)"},
             {R"("not_installed":[)", R"("not_installed":[null,)"},
         }) {
        EXPECT_EQ(apply_code(replaced(text, from, into)),
                  StatusCode::DATA_CORRUPT)
            << into;
    }
}

TEST(ApplyFile, EveryPrefixIsRefused) {
    const std::string text = apply_text();
    for (std::size_t size = 0; size + 1 < text.size(); ++size) {
        EXPECT_EQ(apply_code(std::string_view(text).substr(0, size)),
                  StatusCode::DATA_CORRUPT)
            << size;
    }
}

TEST(ApplyFile, TheBoundAndTheFormatVersion) {
    EXPECT_EQ(apply_code(std::string(MAX_APPLY_BYTES + 1, ' ')),
              StatusCode::OUT_OF_RANGE);
    EXPECT_EQ(apply_code(replaced(apply_text(), R"("format_version":"1")",
                                  R"("format_version":"10")")),
              StatusCode::UNSUPPORTED);
}

// --- the switch back at boot (configuration schemas 0.16; D-215) ----------

constexpr std::string_view BOOT_ID = "0f8fad5b-d9cb-469f-a165-70867728950e";
constexpr std::int64_t BOOT_MS = 1'764'470'000'000;

ApplyRecord boot_apply(ApplyState state) {
    ApplyRecord record = sample_apply();
    record.state = state;
    record.reports.clear();
    // Back to the newest applied or late version, not `previous`.
    record.revert_to = 1;
    record.boot_id = std::string(BOOT_ID);
    if (state == ApplyState::SWITCHED_BACK) {
        record.finished_ms = BOOT_MS;
    } else {
        record.finished_ms.reset();
    }
    return record;
}

SwitchBackEntry sample_switch_back() {
    return SwitchBackEntry{
        .refused = VERSION_THREE,
        .target = 1,
        .time_ms = BOOT_MS,
        .boot_id = std::string(BOOT_ID),
        .reason = "scada-tagd refused the tag set at boot",
    };
}

TEST(ApplyFile, ABootSwitchIsWrittenInVersionTwo) {
    EXPECT_EQ(
        text_of(write_apply_record(boot_apply(ApplyState::REVERTING_AT_BOOT))),
        R"({
"format":"scada-conf-apply",
"format_version":"2",
"version":"3",
"previous":"2",
"kind":"restart",
"not_installed":["api","audit","hist"],
"state":"reverting_at_boot",
"started_ms":"1764460800000",
"finished_ms":null,
"revert_to":"1",
"boot_id":"0f8fad5b-d9cb-469f-a165-70867728950e",
"after_restart":"yes",
"reports":{}
}
)");
    for (const ApplyState state :
         {ApplyState::REVERTING_AT_BOOT, ApplyState::SWITCHED_BACK}) {
        const ApplyRecord record = boot_apply(state);
        const Result<ApplyRecord> again =
            read_apply_record(text_of(write_apply_record(record)));
        ASSERT_TRUE(again.ok()) << to_text(state);
        EXPECT_EQ(again.value(), record) << to_text(state);
    }
}

// `text` is a record of version 1, with no field version 1 lacks.
void expect_version_one(const std::string& text, std::string_view what) {
    EXPECT_NE(text.find(R"("format_version":"1")"), std::string::npos) << what;
    EXPECT_EQ(text.find("boot_id"), std::string::npos) << what;
}

// Every state version 1 had is still written in version 1, byte for byte as
// before 0.16, so a build from before it reads a store that never had a
// switch back at boot (the lead's ruling B2).
TEST(ApplyFile, EveryOtherStateStaysVersionOne) {
    for (const ApplyState state :
         {ApplyState::STARTED, ApplyState::REVERTING, ApplyState::APPLIED,
          ApplyState::LATE, ApplyState::FAILED, ApplyState::NOT_APPLIED,
          ApplyState::INCOMPLETE}) {
        ApplyRecord record = sample_apply();
        record.state = state;
        if (!is_result(state)) {
            record.finished_ms.reset();
        }
        if (state == ApplyState::REVERTING) {
            record.revert_to = 2;
        }
        expect_version_one(text_of(write_apply_record(record)), to_text(state));
    }
    expect_version_one(meta_text(), "meta");
    expect_version_one(started_text(), "started");
    expect_version_one(result_text(), "result");
}

TEST(ApplyFile, ABootSwitchNeedsItsFields) {
    const std::vector<std::function<void(ApplyRecord&)>> changes = {
        [](ApplyRecord& record) { record.boot_id.reset(); },
        [](ApplyRecord& record) {
            record.boot_id = "0F8FAD5B-D9CB-469F-A165-70867728950E";
        },
        [](ApplyRecord& record) {
            record.boot_id = std::string(BOOT_ID) + "0";
        },
        [](ApplyRecord& record) {
            record.boot_id = "0f8fad5bd9cb-469f-a165-70867728950e-";
        },
        [](ApplyRecord& record) { record.revert_to.reset(); },
        [](ApplyRecord& record) { record.revert_to = VERSION_THREE; },
        [](ApplyRecord& record) { record.finished_ms = BOOT_MS; },
    };
    for (std::size_t i = 0; i < changes.size(); ++i) {
        ApplyRecord record = boot_apply(ApplyState::REVERTING_AT_BOOT);
        changes[i](record);
        EXPECT_EQ(write_apply_record(record).status().code(),
                  StatusCode::INVALID_ARGUMENT)
            << "change " << i;
    }
    ApplyRecord done = boot_apply(ApplyState::SWITCHED_BACK);
    done.finished_ms.reset();
    EXPECT_EQ(write_apply_record(done).status().code(),
              StatusCode::INVALID_ARGUMENT);
    // A state of version 1 never carries a boot id.
    ApplyRecord late = sample_apply();
    late.boot_id = std::string(BOOT_ID);
    EXPECT_EQ(write_apply_record(late).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

// Version 2 exactly for the states version 1 lacks: neither form of the
// other is read.
TEST(ApplyFile, VersionTwoOnlyForABootSwitch) {
    const std::string boot =
        text_of(write_apply_record(boot_apply(ApplyState::SWITCHED_BACK)));
    EXPECT_EQ(apply_code(replaced(boot, R"("format_version":"2")",
                                  R"("format_version":"1")")),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(apply_code(replaced(apply_text(), R"("format_version":"1")",
                                  R"("format_version":"2")")),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(apply_code(replaced(boot, R"("format_version":"2")",
                                  R"("format_version":"3")")),
              StatusCode::UNSUPPORTED);
    EXPECT_EQ(apply_code(replaced(boot, R"("boot_id":"0f8fad5b)",
                                  R"("boot_id":"Xf8fad5b)")),
              StatusCode::DATA_CORRUPT);
    // meta.json has no version 2.
    EXPECT_EQ(meta_code(replaced(meta_text(), R"("format_version":"1")",
                                 R"("format_version":"2")")),
              StatusCode::UNSUPPORTED);
}

TEST(HistoryFile, ASwitchBackEntryIsWrittenInVersionTwo) {
    const std::string line = text_of(write_history_entry(sample_switch_back()));
    EXPECT_EQ(line, R"({"format":"scada-conf-history","format_version":"2",)"
                    R"("entry":"switch_back","refused":"3","target":"1",)"
                    R"("time_ms":"1764470000000",)"
                    R"("boot_id":"0f8fad5b-d9cb-469f-a165-70867728950e",)"
                    R"("reason":"scada-tagd refused the tag set at boot"})"
                    "\n");
    const Result<History> history =
        read_history(started_text() + line + result_text());
    ASSERT_TRUE(history.ok());
    ASSERT_EQ(history.value().entries.size(), 3U);
    EXPECT_EQ(std::get<SwitchBackEntry>(history.value().entries[1]),
              sample_switch_back());
}

TEST(HistoryFile, ASwitchBackEntryNeedsItsFieldsAndVersion) {
    const std::string line = text_of(write_history_entry(sample_switch_back()));
    for (const auto& change :
         std::vector<std::function<void(SwitchBackEntry&)>>{
             [](SwitchBackEntry& entry) { entry.target = entry.refused; },
             [](SwitchBackEntry& entry) { entry.boot_id = "x"; },
             [](SwitchBackEntry& entry) { entry.reason = "a\nb"; },
             [](SwitchBackEntry& entry) { entry.refused = 0; },
         }) {
        SwitchBackEntry entry = sample_switch_back();
        change(entry);
        EXPECT_EQ(write_history_entry(entry).status().code(),
                  StatusCode::INVALID_ARGUMENT);
    }
    // Version 2 exactly for the switch back entry.
    EXPECT_EQ(read_history(replaced(line, R"("format_version":"2")",
                                    R"("format_version":"1")"))
                  .status()
                  .code(),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(read_history(replaced(started_text(), R"("format_version":"1")",
                                    R"("format_version":"2")"))
                  .status()
                  .code(),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(read_history(replaced(line, R"("format_version":"2")",
                                    R"("format_version":"3")"))
                  .status()
                  .code(),
              StatusCode::UNSUPPORTED);
}

TEST(ApplyState, TheKindsOfState) {
    EXPECT_FALSE(is_result(ApplyState::REVERTING_AT_BOOT));
    EXPECT_FALSE(is_result(ApplyState::SWITCHED_BACK));
    EXPECT_TRUE(is_final(ApplyState::SWITCHED_BACK));
    EXPECT_FALSE(is_final(ApplyState::REVERTING_AT_BOOT));
    EXPECT_FALSE(is_final(ApplyState::REVERTING));
    EXPECT_TRUE(is_final(ApplyState::INCOMPLETE));
    EXPECT_TRUE(is_boot_switch(ApplyState::REVERTING_AT_BOOT));
    EXPECT_FALSE(is_boot_switch(ApplyState::REVERTING));
    EXPECT_EQ(to_text(ApplyState::SWITCHED_BACK), "switched_back");
}

// --- history ----------------------------------------------------------------

TEST(HistoryFile, EachEntryIsOneLine) {
    const std::string started = started_text();
    ASSERT_FALSE(started.empty());
    EXPECT_EQ(started.find('\n'), started.size() - 1);
    EXPECT_EQ(
        started,
        R"({"format":"scada-conf-history","format_version":"1",)"
        R"("entry":"started","version":"4","parent":"3",)"
        R"("author_uid":"1000","author_name":"op.one",)"
        R"("time_ms":"1764460900000","comment":"roll back the meter",)"
        R"("kind":"reload","not_installed":["hist"],)"
        R"("warnings":["CW-721 at devices/meter.yaml:4:3: hold written"],)"
        R"("warnings_omitted":"0",)"
        R"("origin":"rollback","rollback_of":"2"})"
        "\n");
    EXPECT_EQ(result_text(),
              R"({"format":"scada-conf-history","format_version":"1",)"
              R"("entry":"result","version":"4","time_ms":"1764460900410",)"
              R"("result":"applied","after_restart":"no",)"
              R"("reports":{"io":{"elapsed_ms":"310","config_state":"1"}},)"
              R"("switched_back_to":null,"last_good":"3"})"
              "\n");
}

TEST(HistoryFile, EntriesReadBackEqual) {
    ResultEntry refused = sample_result();
    refused.version = VERSION_FIVE;
    refused.result = ApplyState::FAILED;
    refused.switched_back_to = VERSION_FOUR;
    refused.after_restart = true;
    const Result<std::string> text = write_history_entry(refused);
    ASSERT_TRUE(text.ok());
    const std::string whole = started_text() + result_text() + text.value();
    const Result<History> history = read_history(whole);
    ASSERT_TRUE(history.ok());
    ASSERT_EQ(history.value().entries.size(), 3U);
    EXPECT_EQ(history.value().entries[0], HistoryEntry(sample_started()));
    EXPECT_EQ(history.value().entries[1], HistoryEntry(sample_result()));
    EXPECT_EQ(history.value().entries[2], HistoryEntry(refused));
    EXPECT_FALSE(history.value().torn_tail);
    EXPECT_EQ(history.value().complete_bytes, whole.size());

    const Result<History> empty = read_history("");
    ASSERT_TRUE(empty.ok());
    EXPECT_TRUE(empty.value().entries.empty());
    EXPECT_EQ(empty.value().complete_bytes, 0U);
}

void expect_torn(const std::string& line, std::size_t cut) {
    const Result<History> history = read_history(line + line.substr(0, cut));
    ASSERT_TRUE(history.ok()) << cut;
    EXPECT_EQ(history.value().entries.size(), 1U) << cut;
    EXPECT_EQ(history.value().complete_bytes, line.size()) << cut;
    EXPECT_EQ(history.value().torn_tail, cut > 0) << cut;
}

TEST(HistoryFile, ATornTailIsReportedAndNotRead) {
    const std::string line = started_text();
    for (std::size_t cut = 0; cut + 1 < line.size(); ++cut) {
        expect_torn(line, cut);
    }
    // The zeros a power cut can leave past the last write.
    const Result<History> zeros = read_history(line + std::string(ZEROS, '\0'));
    ASSERT_TRUE(zeros.ok());
    EXPECT_TRUE(zeros.value().torn_tail);
    EXPECT_EQ(zeros.value().complete_bytes, line.size());
}

TEST(ApplyFile, TheReaderRefusesASwitchBackToAnotherVersion) {
    ApplyRecord record = sample_apply();
    record.state = ApplyState::REVERTING;
    record.finished_ms.reset();
    record.revert_to = 2;
    const std::string text = text_of(write_apply_record(record));
    EXPECT_TRUE(read_apply_record(text).ok());
    // The probe of the review: previous 4, revert_to 2.
    EXPECT_EQ(
        apply_code(replaced(text, R"("previous":"2")", R"("previous":"4")")),
        StatusCode::DATA_CORRUPT);
}

TEST(HistoryFile, ALastLineOfZerosIsATornTail) {
    // A last block that a power cut left as zeros, ended by the line feed
    // of a later write.
    const std::string line = started_text();
    std::string zeros(ZEROS, '\0');
    zeros.push_back('\n');
    const Result<History> history = read_history(line + zeros);
    ASSERT_TRUE(history.ok());
    EXPECT_EQ(history.value().entries.size(), 1U);
    EXPECT_TRUE(history.value().torn_tail);
    EXPECT_EQ(history.value().complete_bytes, line.size());
    // The same line anywhere else is damage, not a cut append.
    HistoryError error;
    EXPECT_EQ(read_history(line + zeros + line, &error).status().code(),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(error.offset, line.size());
    EXPECT_EQ(error.line, 2U);
}

TEST(HistoryFile, ARefusedLineIsLocated) {
    const std::string line = started_text();
    const std::string result = result_text();
    HistoryError error;
    EXPECT_EQ(
        read_history(line + result + "{}\n" + line, &error).status().code(),
        StatusCode::DATA_CORRUPT);
    EXPECT_EQ(error.offset, line.size() + result.size());
    EXPECT_EQ(error.line, 3U);
}

TEST(HistoryFile, ABadCompleteLineRefusesTheFile) {
    const std::string line = started_text();
    EXPECT_EQ(history_code(line + "{}\n" + line), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(history_code("\n" + line), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(history_code(line.substr(0, line.size() - 2) + "\n"),
              StatusCode::DATA_CORRUPT);
    for (const auto& [from, into] : std::vector<Edit>{
             {R"("origin":"rollback")", R"("origin":"commit")"},
             {R"("origin":"rollback")", R"("origin":"switch back")"},
             {R"("entry":"started")", R"("entry":"result")"},
             {R"("entry":"started")", R"("entry":"other")"},
             {R"("parent":"3")", R"("parent":"4")"},
             {R"("rollback_of":"2")", R"("rollback_of":"4")"},
             {R"("warnings_omitted":"0")", R"("warnings_omitted":"-1")"},
             {R"("warnings_omitted":"0")",
              R"("warnings_omitted":"1000000001")"},
         }) {
        EXPECT_EQ(history_code(replaced(line, from, into)),
                  StatusCode::DATA_CORRUPT)
            << into;
    }
}

// Version 2 is the switch back entry's alone (0.16): a `started` line in it
// is outside the format; a version no build writes is another.
TEST(HistoryFile, AnotherFormatVersion) {
    const std::string line = started_text();
    EXPECT_EQ(history_code(replaced(line, R"("format_version":"1")",
                                    R"("format_version":"2")")),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(history_code(replaced(line, R"("format_version":"1")",
                                    R"("format_version":"3")")),
              StatusCode::UNSUPPORTED);
}

TEST(HistoryFile, AResultIsAResult) {
    const std::string line = result_text();
    for (const auto& [from, into] : std::vector<Edit>{
             {R"("result":"applied")", R"("result":"started")"},
             {R"("result":"applied")", R"("result":"reverting")"},
             {R"("switched_back_to":null)", R"("switched_back_to":"3")"},
             {R"("entry":"result")", R"("entry":"started")"},
             {R"("entry":"result")", R"("entry":"other")"},
             {R"("last_good":"3")", R"("last_good":"5")"},
         }) {
        EXPECT_EQ(history_code(replaced(line, from, into)),
                  StatusCode::DATA_CORRUPT)
            << into;
    }
    ResultEntry back = sample_result();
    back.result = ApplyState::FAILED;
    back.switched_back_to = VERSION_FOUR;
    EXPECT_EQ(write_history_entry(back).status().code(),
              StatusCode::INVALID_ARGUMENT);
    back.switched_back_to = VERSION_THREE;
    EXPECT_TRUE(write_history_entry(back).ok());
}

TEST(HistoryFile, TheBoundOfTheFile) {
    EXPECT_EQ(history_code(std::string(MAX_HISTORY_BYTES + 1, '\n')),
              StatusCode::OUT_OF_RANGE);
}

TEST(HistoryFile, TheBoundsOfTheWarnings) {
    StartedEntry entry = sample_started();
    entry.warnings.assign(MAX_WARNINGS, std::string(MAX_WARNING_BYTES, 'w'));
    EXPECT_TRUE(write_history_entry(entry).ok());
    entry.warnings.emplace_back("one more");
    EXPECT_EQ(write_history_entry(entry).status().code(),
              StatusCode::INVALID_ARGUMENT);
    entry.warnings.pop_back();
    entry.warnings.back().push_back('w');
    EXPECT_EQ(write_history_entry(entry).status().code(),
              StatusCode::INVALID_ARGUMENT);
    entry.warnings.back().clear();
    EXPECT_EQ(write_history_entry(entry).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

// The largest name a process can have: `drv-` and 10 bytes of protocol.
std::string longest_process(std::size_t index) {
    std::string name = "drv-p" + std::to_string(FIRST_DRIVER + index);
    name.resize(LONGEST_PROCESS_NAME, 'x');
    return name;
}

void expect_fits_a_line(const HistoryEntry& entry) {
    const Result<std::string> text = write_history_entry(entry);
    ASSERT_TRUE(text.ok());
    EXPECT_LE(text.value().size(), MAX_HISTORY_ENTRY_BYTES);
    const Result<History> history = read_history(text.value());
    ASSERT_TRUE(history.ok());
    ASSERT_EQ(history.value().entries.size(), 1U);
    EXPECT_EQ(history.value().entries[0], entry);
}

TEST(HistoryFile, TheLargestEntriesFitALine) {
    // Every list at its bound, with text that escapes to twice its size:
    // each entry still fits MAX_HISTORY_ENTRY_BYTES, so the writer never
    // writes a line the reader refuses.
    StartedEntry started = sample_started();
    started.warnings.assign(MAX_WARNINGS, std::string(MAX_WARNING_BYTES, '"'));
    started.comment = std::string(MAX_COMMENT_BYTES, '\\');
    started.author = {MAX_UID, std::string(MAX_USER_NAME_BYTES, 'a')};
    started.not_installed.clear();
    ResultEntry result = sample_result();
    result.reports.clear();
    for (std::size_t i = 0; i < MAX_RECORD_PROCESSES; ++i) {
        started.not_installed.push_back(longest_process(i));
        result.reports.push_back({longest_process(i), MAX_ELAPSED_MS, WAITING});
    }
    expect_fits_a_line(HistoryEntry(started));
    expect_fits_a_line(HistoryEntry(result));
}

void expect_origin_round_trip(Origin origin) {
    StartedEntry entry = sample_started();
    entry.origin = origin;
    EXPECT_EQ(write_history_entry(entry).status().code(),
              StatusCode::INVALID_ARGUMENT)
        << to_text(origin);
    entry.rollback_of.reset();
    const Result<std::string> text = write_history_entry(entry);
    ASSERT_TRUE(text.ok()) << to_text(origin);
    const Result<History> history = read_history(text.value());
    ASSERT_TRUE(history.ok()) << to_text(origin);
    ASSERT_EQ(history.value().entries.size(), 1U);
    EXPECT_EQ(history.value().entries[0], HistoryEntry(entry));
}

TEST(HistoryFile, TheOriginDecidesRollbackOf) {
    for (const Origin origin :
         {Origin::COMMIT, Origin::UID, Origin::FORMAT, Origin::INITIAL}) {
        expect_origin_round_trip(origin);
    }
    StartedEntry rollback = sample_started();
    rollback.rollback_of.reset();
    EXPECT_EQ(write_history_entry(rollback).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

// --- set_warnings ---------------------------------------------------------

TEST(Warnings, TooManyAreCountedNotRefused) {
    std::vector<std::string> many(MAX_WARNINGS + 2, "CW-721 hold written");
    StartedEntry entry = sample_started();
    ASSERT_TRUE(set_warnings(entry, many).ok());
    EXPECT_EQ(entry.warnings.size(), MAX_WARNINGS);
    EXPECT_EQ(entry.warnings_omitted, 2U);
    EXPECT_TRUE(write_history_entry(entry).ok());
    entry.warnings_omitted = MAX_WARNINGS_OMITTED + 1;
    EXPECT_EQ(write_history_entry(entry).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

TEST(Warnings, EachIsCutOnACharacter) {
    // 511 bytes and a two-byte character: the cut at 512 bytes would split
    // it, so the warning ends before it.
    const std::string long_one =
        std::string(MAX_WARNING_BYTES - 1, 'w') + "\xc3\xa9" + "tail";
    StartedEntry entry = sample_started();
    ASSERT_TRUE(set_warnings(entry, std::vector<std::string>{long_one}).ok());
    ASSERT_EQ(entry.warnings.size(), 1U);
    EXPECT_EQ(entry.warnings[0], std::string(MAX_WARNING_BYTES - 1, 'w'));
    EXPECT_TRUE(write_history_entry(entry).ok());
}

TEST(Warnings, TheLastC1ControlAndTheFirstByteTooManyAreFitted) {
    // U+009F, the last C1 control (bytes C2 9F), and a warning of exactly
    // one byte over the bound: either, written as is, would make the writer
    // refuse the entry, and so the commit.
    const std::string last_c1 = std::string("x\xc2\x9f") + 'y';
    const std::string one_over(MAX_WARNING_BYTES + 1, 'w');
    StartedEntry entry = sample_started();
    ASSERT_TRUE(
        set_warnings(entry, std::vector<std::string>{last_c1, one_over}).ok());
    const std::vector<std::string> expected = {
        "x?y", std::string(MAX_WARNING_BYTES, 'w')};
    EXPECT_EQ(entry.warnings, expected);
    EXPECT_TRUE(write_history_entry(entry).ok());
}

TEST(Warnings, TextOutsideFreeTextIsReplaced) {
    // A C1 control: U+0085, the bytes C2 85, between two letters.
    const std::string c1_control = std::string("d\xc2\x85") + 'e';
    const std::vector<std::string> odd = {"a\nb", "c\x7f", c1_control, "",
                                          "bad \xff utf-8 \xc3\xa9"};
    StartedEntry entry = sample_started();
    ASSERT_TRUE(set_warnings(entry, odd).ok());
    const std::vector<std::string> expected = {"a?b", "c?", "d?e", "(empty)",
                                               "bad ? utf-8 ??"};
    EXPECT_EQ(entry.warnings, expected);
    EXPECT_EQ(entry.warnings_omitted, 0U);
    EXPECT_TRUE(write_history_entry(entry).ok());
}

}  // namespace
}  // namespace scada::confstore
