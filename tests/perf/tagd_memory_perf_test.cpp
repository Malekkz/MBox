// The steady-state memory of scada-tagd on the largest tag set it can start
// (issue #213, decision D-172). scada-tagd releases the tag-set file's text
// once it has parsed it, and the parsed set once the host has started; the
// loop keeps only the host. Before #213 both stayed for the whole run.
//
// The tag set is the one of tag_set_json_perf_test.cpp (every count limit
// of tag database contract 14, every name at its longest), except that
// process 0 is `tagd`, rings have the smallest capacity the validator takes
// and queues the default one, so that the generation fits in the memory of
// a test machine. The file is some 275 MB, a few bytes under the bound of
// D-164.
//
// The gate is the private memory (RssAnon) of scada-tagd once its loop runs:
// below 300 MiB. With the release flags it is about 190 MiB with #213 and
// about 520 MiB without. The shared memory of the generation is not part of
// it. The bound assumes the project's standard C library allocator (D-172).

#include "tag_processes_fixture.h"
#include "tagd_fixture.h"

#include "scada/common/result.h"
#include "scada/tag/handle.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace {

using namespace scada::tag;
using scada::test::tagd::feeds_watchdog;
using scada::test::tagd::RunningTagd;
using scada::test::tagd::start_tagd;
using scada::test::tagd::stop;
using scada::test::tagd::TagProcesses;
using Clock = std::chrono::steady_clock;

// The gate (D-172).
constexpr std::uint64_t LIMIT_ANON_KB = 300ULL * 1024;
// The start on the largest tag set takes about 10 s on x86-64; the wait
// for readiness only matters when something is broken.
constexpr std::chrono::seconds READY_LIMIT{180};
// The watchdog interval while the memory is read: feeds come every half of
// it, so a few feeds show the loop runs.
constexpr std::chrono::milliseconds WATCHDOG{400};
constexpr int FEEDS = 3;
// Rings: the smallest power of two of at least twice the 978 tags of the
// largest owner.
constexpr std::uint32_t RING = 2048;
constexpr std::uint32_t TIMEOUT_MS = 60'000;

// `number` in decimal, padded with leading characters `fill` to `length`.
std::string padded(std::size_t number, std::size_t length, char fill) {
    const std::string digits = std::to_string(number);
    return std::string(length - digits.size(), fill) + digits;
}

// Process `index`: `tagd` for 0, else a name of 31 bytes.
std::string process_name(std::size_t index) {
    if (index == 0) {
        return "tagd";
    }
    return "p" + padded(index, MAX_SHORT_NAME_LENGTH - 1, 'x');
}

// The largest tag set scada-tagd can start, with `tagd` as user `uid`.
TagSet largest_startable(std::uint32_t uid) {
    TagSet tag_set;
    for (std::size_t i = 0; i < MAX_PROCESSES; ++i) {
        tag_set.processes.push_back({.name = process_name(i),
                                     .uid = i == 0 ? uid : MAX_UID,
                                     .heartbeat_timeout_ms = TIMEOUT_MS,
                                     .realtime = false});
    }
    // Owner i is the only owner of process i + 1.
    for (std::size_t i = 0; i < MAX_OWNERS; ++i) {
        tag_set.owners.push_back({.name = process_name(i + 1),
                                  .process = process_name(i + 1),
                                  .change_ring_capacity = RING});
    }
    const std::string events = "events.";
    for (std::size_t i = 0; i < MAX_QUEUES; ++i) {
        tag_set.queues.push_back(
            {.name =
                 events + padded(i, MAX_SHORT_NAME_LENGTH - events.size(), 'q'),
             .producer = process_name(1),
             .consumer = process_name(2),
             .capacity = DEFAULT_QUEUE_CAPACITY});
    }
    tag_set.tags.reserve(MAX_TAGS);
    for (std::size_t i = 0; i < MAX_TAGS; ++i) {
        tag_set.tags.push_back({.name = padded(i, MAX_TAG_NAME_LENGTH, 't'),
                                .owner = process_name(1 + (i % MAX_OWNERS)),
                                .type = TagType::FLOAT64,
                                .retain = false,
                                .writable_by_command = false,
                                .retain_now = false});
    }
    return tag_set;
}

// Writes the largest startable tag set to `path` and returns its size in
// bytes; nothing, with a failed expectation, if it cannot. The set and its
// text are released on return, so that this process holds neither while
// scada-tagd runs.
std::optional<std::uint64_t> write_largest(const std::string& path) {
    const TagSet tag_set = largest_startable(::geteuid());
    std::string detail;
    if (!validate(tag_set, detail).ok()) {
        ADD_FAILURE() << "not valid: " << detail;
        return std::nullopt;
    }
    const scada::Result<std::string> text = write_tag_set_json(tag_set, detail);
    if (!text.ok()) {
        ADD_FAILURE() << "not written: " << detail;
        return std::nullopt;
    }
    std::ofstream file(path, std::ios::binary);
    file << text.value();
    file.close();
    if (!file) {
        ADD_FAILURE() << "cannot write " << path;
        return std::nullopt;
    }
    return text.value().size();
}

// One field of /proc/<pid>/status, in kB; nothing, with a failed
// expectation, if it is missing, so that a missing figure cannot pass as 0.
std::optional<std::uint64_t> status_kb(int pid, std::string_view key) {
    const std::string path = "/proc/" + std::to_string(pid) + "/status";
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line)) {
        if (line.starts_with(key)) {
            std::istringstream fields(line.substr(key.size()));
            std::uint64_t value_kb = 0;
            if (fields >> value_kb) {
                return value_kb;
            }
        }
    }
    ADD_FAILURE() << "no " << key << " in " << path;
    return std::nullopt;
}

// Waits up to READY_LIMIT for READY=1. Only watchdog and status messages
// may come before it.
::testing::AssertionResult becomes_ready(RunningTagd& tagd) {
    const Clock::time_point deadline = Clock::now() + READY_LIMIT;
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
        const std::optional<std::string> message = tagd.listener.receive(left);
        if (!message.has_value()) {
            return ::testing::AssertionFailure()
                   << "not ready within the limit:\n"
                   << tagd.child.err();
        }
        if (*message == "READY=1") {
            return ::testing::AssertionSuccess();
        }
        if (*message != "WATCHDOG=1" && !message->starts_with("STATUS=")) {
            return ::testing::AssertionFailure()
                   << "got '" << *message << "' before READY=1";
        }
    }
}

std::string milliseconds(Clock::duration duration) {
    return std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(duration)
            .count());
}

class TagdMemoryPerf : public TagProcesses {};

TEST_F(TagdMemoryPerf, TheLoopHoldsNeitherTheTextNorTheTagSet) {
    const std::optional<std::uint64_t> bytes = write_largest(tag_set_path());
    if (!bytes.has_value()) {
        FAIL() << "no tag-set file";
    }
    RecordProperty("bytes", std::to_string(*bytes));

    const Clock::time_point begin = Clock::now();
    std::optional<RunningTagd> tagd =
        start_tagd(tag_set_path(), base(), WATCHDOG);
    if (!tagd.has_value()) {
        FAIL() << "no tagd";
    }
    ASSERT_TRUE(becomes_ready(*tagd));
    const Clock::time_point ready = Clock::now();
    // The loop has run: the memory read next is that of the steady state.
    ASSERT_TRUE(feeds_watchdog(*tagd, FEEDS));

    const int pid = tagd->child.pid();
    const std::optional<std::uint64_t> anon = status_kb(pid, "RssAnon:");
    const std::optional<std::uint64_t> rss = status_kb(pid, "VmRSS:");
    const std::optional<std::uint64_t> shmem = status_kb(pid, "RssShmem:");
    const std::optional<std::uint64_t> peak = status_kb(pid, "VmHWM:");
    if (!anon.has_value() || !rss.has_value() || !shmem.has_value() ||
        !peak.has_value()) {
        FAIL() << "a figure is missing";
    }
    const std::string start_ms = milliseconds(ready - begin);
    std::cout << "tagd memory, largest tag set: bytes=" << *bytes
              << " start_ms=" << start_ms << " anon_kb=" << *anon
              << " rss_kb=" << *rss << " shmem_kb=" << *shmem
              << " hwm_kb=" << *peak << "\n";
    RecordProperty("start_ms", start_ms);
    RecordProperty("anon_kb", std::to_string(*anon));
    RecordProperty("rss_kb", std::to_string(*rss));
    RecordProperty("hwm_kb", std::to_string(*peak));
    EXPECT_LT(*anon, LIMIT_ANON_KB) << "kB of private memory";
    stop(*tagd);
}

}  // namespace
