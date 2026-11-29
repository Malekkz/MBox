// Unit tests for the writer of the tag-set file (D-164): every field, each
// list in name order whatever the order of the tag set, a round trip
// through the parser with the same `config_hash`, and the size limit.

#include "scada/tag/tag_set_json.h"

#include "tag_set_json_internal.h"
#include "tag_set_samples.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/tag_set.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

using namespace scada::tag;
using scada::Result;
using scada::StatusCode;

// samples::sample() as the writer writes it: every field, in name order.
constexpr std::string_view SAMPLE_WRITTEN = R"json({"format": 1,
 "heartbeat_check_ms": 250,
 "processes": [
  {"name": "control", "uid": 992, "heartbeat_timeout_ms": 500, "realtime": true},
  {"name": "io", "uid": 991, "heartbeat_timeout_ms": 500, "realtime": true},
  {"name": "journal", "uid": 993, "heartbeat_timeout_ms": 3000, "realtime": false}],
 "owners": [
  {"name": "control.fast", "process": "control", "change_ring_capacity": 65536},
  {"name": "control.slow", "process": "control", "change_ring_capacity": 65536},
  {"name": "io", "process": "io", "change_ring_capacity": 1024}],
 "queues": [
  {"name": "cmd.io.control.fast", "producer": "control", "consumer": "io", "capacity": 1024},
  {"name": "events.control.fast", "producer": "control", "consumer": "journal", "capacity": 4096},
  {"name": "result.io.control.fast", "producer": "io", "consumer": "control", "capacity": 1024}],
 "tags": [
  {"name": "plant.pump1.label", "owner": "control.slow", "type": "string", "retain": false, "writable_by_command": false, "retain_now": false},
  {"name": "plant.pump1.mode", "owner": "control.slow", "type": "int64", "retain": true, "writable_by_command": false, "retain_now": true},
  {"name": "plant.pump1.running", "owner": "io", "type": "bool", "retain": false, "writable_by_command": false, "retain_now": false},
  {"name": "plant.pump1.speed", "owner": "io", "type": "float64", "retain": false, "writable_by_command": true, "retain_now": false},
  {"name": "plant.pump1.starts", "owner": "control.fast", "type": "uint64", "retain": true, "writable_by_command": false, "retain_now": false}]}
)json";

std::string written(const TagSet& tag_set) {
    std::string detail;
    const Result<std::string> text = write_tag_set_json(tag_set, detail);
    EXPECT_TRUE(text.ok()) << detail;
    return text.ok() ? text.value() : std::string();
}

TEST(TagSetJsonWriter, WritesEveryFieldInNameOrder) {
    EXPECT_EQ(written(samples::sample()), SAMPLE_WRITTEN);
}

// The order of the entries of a tag set has no effect on the text.
TEST(TagSetJsonWriter, TheOrderOfTheEntriesDoesNotMatter) {
    TagSet reversed = samples::sample();
    std::ranges::reverse(reversed.processes);
    std::ranges::reverse(reversed.owners);
    std::ranges::reverse(reversed.queues);
    std::ranges::reverse(reversed.tags);
    EXPECT_EQ(written(reversed), SAMPLE_WRITTEN);
}

// What the writer writes, the parser reads back to a tag set of the same
// hash and the same entries in name order.
TEST(TagSetJsonWriter, ARoundTripKeepsTheHash) {
    const TagSet original = samples::sample();
    std::string detail;
    const Result<std::string> text = write_tag_set_json(original, detail);
    ASSERT_TRUE(text.ok()) << detail;
    const Result<TagSet> parsed = parse_tag_set_json(text.value(), detail);
    ASSERT_TRUE(parsed.ok()) << detail;
    const Result<ConfigHash> before = config_hash(original, detail);
    const Result<ConfigHash> after = config_hash(parsed.value(), detail);
    ASSERT_TRUE(before.ok());
    ASSERT_TRUE(after.ok());
    EXPECT_EQ(before.value(), after.value());
    EXPECT_EQ(written(parsed.value()), text.value());
}

// A tag set with no queue and no tag writes empty lists, which parse.
TEST(TagSetJsonWriter, EmptyLists) {
    const std::string text = written(samples::one_owner());
    EXPECT_NE(text.find(R"("queues": [])"), std::string::npos) << text;
    EXPECT_NE(text.find(R"("tags": [])"), std::string::npos) << text;
    std::string detail;
    EXPECT_TRUE(parse_tag_set_json(text, detail).ok()) << detail;
}

// A tag set that `validate` refuses is not written.
TEST(TagSetJsonWriter, AnInvalidTagSetIsNotWritten) {
    TagSet broken = samples::sample();
    broken.tags.front().owner = "nobody";
    std::string detail;
    const Result<std::string> text = write_tag_set_json(broken, detail);
    ASSERT_FALSE(text.ok());
    EXPECT_FALSE(detail.empty());
}

// The size the writer counts is the size it writes; a document over the
// limit is refused, one at the limit written.
TEST(TagSetJsonWriter, TheSizeLimit) {
    const TagSet tag_set = samples::sample();
    const std::uint64_t size = tag_set_json_size(tag_set);
    EXPECT_EQ(size, SAMPLE_WRITTEN.size());
    std::string detail;
    const Result<std::string> at_limit =
        write_tag_set_json_limited(tag_set, size, detail);
    EXPECT_TRUE(at_limit.ok()) << detail;
    const Result<std::string> over =
        write_tag_set_json_limited(tag_set, size - 1, detail);
    ASSERT_FALSE(over.ok());
    EXPECT_EQ(over.status().code(), StatusCode::OUT_OF_RANGE);
    EXPECT_EQ(detail, "the document would be " + std::to_string(size) +
                          " bytes, the limit is " + std::to_string(size - 1));
}

}  // namespace
