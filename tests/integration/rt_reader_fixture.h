#ifndef SCADA_TESTS_INTEGRATION_RT_READER_FIXTURE_H
#define SCADA_TESTS_INTEGRATION_RT_READER_FIXTURE_H

// What conformance test 26 and the sanitizer smoke test of its path share
// (D-333): the reference tag set with the reader process marked REALTIME,
// starting scada-tag-rt-reader, and reading its counts line and
// scada-tagd's log.

#include "tag_processes_fixture.h"
#include "tagd_fixture.h"

#include "scada/common/result.h"
#include "scada/sim/tag_set.h"
#include "scada/tag/tag_set.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal numbers are declared here, not in <csignal>
#include <unistd.h>

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::test::tagd {

inline constexpr std::size_t RT_READERS = 4;
inline constexpr const char* RT_PROCESS = "rtreader";

// The number after `key` in `text`, or nothing.
inline std::optional<std::uint64_t> number_after(std::string_view text,
                                                 std::string_view key) {
    const std::size_t position = text.find(key);
    if (position == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view rest = text.substr(position + key.size());
    std::uint64_t value = 0;
    const std::from_chars_result parsed =
        std::from_chars(rest.data(), rest.data() + rest.size(), value);
    return parsed.ec == std::errc{} ? std::optional(value) : std::nullopt;
}

// How often `text` holds `part`.
inline std::size_t occurrences(std::string_view text, std::string_view part) {
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string_view::npos;
         at = text.find(part, at + part.size())) {
        ++count;
    }
    return count;
}

// The counts line of scada-tag-rt-reader in `out`, with a space in front,
// so that every key can be looked for with the space before it.
inline std::string counts_line(const std::string& out) {
    const std::size_t line = out.rfind("\nreads=");
    return " " + (line == std::string::npos ? out : out.substr(line + 1));
}

// The number after ` <key>=` in `counts`, recorded as a property of the
// test; 0 with a failed expectation if it is missing.
inline std::uint64_t field(const std::string& counts, const std::string& key) {
    const std::optional<std::uint64_t> value =
        number_after(counts, " " + key + "=");
    EXPECT_TRUE(value.has_value()) << key << " in: " << counts;
    ::testing::Test::RecordProperty(key, std::to_string(value.value_or(0)));
    return value.value_or(0);
}

// The readers saw only whole writes of a running owner and ran as a
// REALTIME process with the default timeout.
inline void expect_reader_counts(const std::string& counts) {
    EXPECT_EQ(field(counts, "torn"), 0U);
    EXPECT_EQ(field(counts, "backwards"), 0U);
    EXPECT_EQ(field(counts, "errors"), 0U);
    // A read that gave OWNER_DOWN while the owner ran: a false trip.
    EXPECT_EQ(field(counts, "down"), 0U);
    static_cast<void>(field(counts, "overruns"));
    static_cast<void>(field(counts, "longest_cycle_us"));
    EXPECT_EQ(field(counts, "realtime"), 1U);
    EXPECT_EQ(field(counts, "timeout_ms"),
              scada::tag::DEFAULT_REALTIME_HEARTBEAT_TIMEOUT_MS);
}

// scada-tagd reported no process down, nor a heartbeat late enough for
// readers to have seen a process down. The clean stops at the end give
// REASON="not running".
inline void expect_no_trip_in(const std::string& log) {
    const std::size_t stale = occurrences(log, R"(REASON="heartbeat stale")");
    const std::size_t late = occurrences(log, "heartbeat late");
    ::testing::Test::RecordProperty("stale", std::to_string(stale));
    ::testing::Test::RecordProperty("late", std::to_string(late));
    EXPECT_EQ(stale, 0U) << log;
    EXPECT_EQ(late, 0U) << log;
}

// Releases `writer`, a simulator held with --hold, and waits up to `limit`
// for it to be done; then stops `readers` and waits for its exit.
inline void run_beside(ChildProcess& writer, ChildProcess& readers,
                       std::chrono::seconds limit) {
    EXPECT_TRUE(writer.send_signal(SIGUSR1));
    EXPECT_TRUE(writer.wait_for_output(
        [](std::string_view out) {
            return out.find("done ") != std::string_view::npos;
        },
        limit))
        << writer.out() << writer.err();
    EXPECT_TRUE(readers.send_signal(SIGTERM));
    EXPECT_EQ(readers.wait_for_exit(WAIT_LIMIT), 0) << readers.err();
}

// The reference load's processes with scada-tag-rt-reader beside them.
class RtReaderProcesses : public TagProcesses {
protected:
    // The reference load with the default heartbeat timeouts, and the
    // reader process RT_PROCESS marked REALTIME.
    void write_tag_set() const {
        scada::sim::TagSetOptions options;
        options.layout = load_layout();
        options.uid = ::geteuid();
        options.tagd_uid = ::geteuid();
        options.readers = {RT_PROCESS};
        std::string detail;
        scada::Result<scada::tag::TagSet> tag_set =
            scada::sim::make_tag_set(options, detail);
        if (!tag_set.ok()) {
            ADD_FAILURE() << "no tag set: " << detail;
            return;
        }
        scada::tag::TagSet set = std::move(tag_set).value();
        bool found = false;
        for (scada::tag::ProcessDefinition& process : set.processes) {
            if (process.name == RT_PROCESS) {
                process.realtime = true;
                process.heartbeat_timeout_ms =
                    scada::tag::DEFAULT_REALTIME_HEARTBEAT_TIMEOUT_MS;
                found = true;
            }
        }
        EXPECT_TRUE(found);
        const scada::Result<std::string> text =
            scada::sim::tag_set_json(set, detail);
        ASSERT_TRUE(text.ok()) << detail;
        std::ofstream file(tag_set_path());
        file << text.value();
    }

    // Starts scada-tag-rt-reader on the reference load, for at most
    // `limit`, with `load` after <phase>: none, or <cycle ms> <slice>
    // fifo|other.
    [[nodiscard]] std::optional<ChildProcess> start_rt_readers(
        std::chrono::seconds limit, const std::string& phase,
        const std::vector<std::string>& load = {}) const {
        const scada::sim::Layout layout = load_layout();
        std::vector<std::string> arguments = {base(),
                                              RT_PROCESS,
                                              layout.prefix,
                                              std::to_string(layout.owners),
                                              std::to_string(layout.tags),
                                              std::to_string(RT_READERS),
                                              std::to_string(limit.count()),
                                              phase};
        arguments.insert(arguments.end(), load.begin(), load.end());
        return start_helper("SCADA_TAG_RT_READER_COMMAND", arguments);
    }
};

}  // namespace scada::test::tagd

#endif  // SCADA_TESTS_INTEGRATION_RT_READER_FIXTURE_H
