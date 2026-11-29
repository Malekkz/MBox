// The largest tag-set file (decision D-164, the review of #212): a tag set
// at every count limit of tag database contract 14, with every name at its
// longest and every number and flag at its longest text, is written by the
// public `write_tag_set_json` and parsed back by `parse_tag_set_json`,
// under MAX_TAG_SET_JSON_BYTES. Its size, the bound of every valid tag set,
// is reported. A file of some 300 MB takes seconds, so it is a performance
// test, run by `ctest --preset perf`.

#include "scada/common/result.h"
#include "scada/tag/handle.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

namespace {

using namespace scada::tag;
using Clock = std::chrono::steady_clock;

// `number` in decimal, padded with leading characters `fill` to `length`.
std::string padded(std::size_t number, std::size_t length, char fill) {
    const std::string digits = std::to_string(number);
    return std::string(length - digits.size(), fill) + digits;
}

// The process `index`: 31 bytes, the longest name.
std::string process_name(std::size_t index) {
    return "p" + padded(index, MAX_SHORT_NAME_LENGTH - 1, 'x');
}

// The largest text of a valid tag set. Each owner is named as its process
// (the owner `<process>`), so both names have 31 bytes; each queue is an
// event queue between two processes; tags spread evenly over the owners.
TagSet largest_text() {
    constexpr std::uint32_t LONGEST_NUMBER =
        std::numeric_limits<std::uint32_t>::max();
    TagSet tag_set;
    tag_set.heartbeat_check_ms = LONGEST_NUMBER;
    for (std::size_t i = 0; i < MAX_PROCESSES; ++i) {
        tag_set.processes.push_back({.name = process_name(i),
                                     .uid = MAX_UID,
                                     .heartbeat_timeout_ms = LONGEST_NUMBER,
                                     .realtime = false});
    }
    for (std::size_t i = 0; i < MAX_OWNERS; ++i) {
        tag_set.owners.push_back(
            {.name = process_name(i),
             .process = process_name(i),
             .change_ring_capacity = MAX_CHANGE_RING_CAPACITY});
    }
    const std::string events = "events.";
    for (std::size_t i = 0; i < MAX_QUEUES; ++i) {
        tag_set.queues.push_back(
            {.name =
                 events + padded(i, MAX_SHORT_NAME_LENGTH - events.size(), 'q'),
             .producer = process_name(0),
             .consumer = process_name(1),
             .capacity = MAX_QUEUE_CAPACITY});
    }
    tag_set.tags.reserve(MAX_TAGS);
    for (std::size_t i = 0; i < MAX_TAGS; ++i) {
        tag_set.tags.push_back({.name = padded(i, MAX_TAG_NAME_LENGTH, 't'),
                                .owner = process_name(i % MAX_OWNERS),
                                .type = TagType::FLOAT64,
                                .retain = false,
                                .writable_by_command = false,
                                .retain_now = false});
    }
    return tag_set;
}

// Milliseconds of `duration`, as text.
std::string milliseconds(Clock::duration duration) {
    return std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(duration)
            .count());
}

// True if `text` parses back to a tag set with the hash of `tag_set`.
::testing::AssertionResult reads_back(const std::string& text,
                                      const TagSet& tag_set) {
    std::string detail;
    const scada::Result<TagSet> parsed = parse_tag_set_json(text, detail);
    if (!parsed.ok()) {
        return ::testing::AssertionFailure() << "not parsed: " << detail;
    }
    const scada::Result<ConfigHash> before = config_hash(tag_set, detail);
    const scada::Result<ConfigHash> after = config_hash(parsed.value(), detail);
    if (!before.ok() || !after.ok()) {
        return ::testing::AssertionFailure() << "no hash: " << detail;
    }
    if (before.value() != after.value()) {
        return ::testing::AssertionFailure() << "another hash";
    }
    return ::testing::AssertionSuccess();
}

TEST(TagSetJsonPerf, TheLargestDocumentIsWrittenAndRead) {
    const TagSet tag_set = largest_text();
    std::string detail;
    ASSERT_TRUE(validate(tag_set, detail).ok()) << detail;

    // The bound D-164 derives: 274 bytes a tag, 126 an owner, 165 a queue,
    // 121 a process, and 106 of the document's own keys. A change of the
    // format changes it, and then the limit must be checked again.
    constexpr std::uint64_t LARGEST = 274'928'748;
    const std::uint64_t size = tag_set_json_size(tag_set);
    RecordProperty("bytes", std::to_string(size));
    EXPECT_EQ(size, LARGEST);
    EXPECT_LE(size, MAX_TAG_SET_JSON_BYTES);

    const Clock::time_point begin = Clock::now();
    const scada::Result<std::string> text = write_tag_set_json(tag_set, detail);
    const Clock::time_point written = Clock::now();
    ASSERT_TRUE(text.ok()) << detail;
    EXPECT_EQ(text.value().size(), size);
    EXPECT_TRUE(reads_back(text.value(), tag_set));
    RecordProperty("write_ms", milliseconds(written - begin));
    RecordProperty("read_and_hash_ms", milliseconds(Clock::now() - written));
}

}  // namespace
