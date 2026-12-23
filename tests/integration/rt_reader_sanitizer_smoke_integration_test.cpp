// A memory-safety smoke test of conformance test 26's path, registered only
// in a sanitizer build (D-333). It is not conformance test 26 and measures
// nothing: conformance 26 is a timing test, which a sanitizer build cannot
// meet, and runs only in builds without one.
//
// The same processes as conformance 26: scada-tagd, scada-sim writing the
// reference tag set (50,000 tags, 10 owners), and scada-tag-rt-reader
// attached as a process the tag set marks REALTIME with the default timeout
// of 500 ms, its 4 readers sweeping the owners' 1 ms tick. About a quarter
// of conformance 26's load: the owners write 12,500 updates per second, and
// each reader reads 2,500 tags every 20 ms (500,000 reads per second in
// all, against 2,000,000). Every thread runs under SCHED_OTHER, so the test
// needs no root and the readers have no real-time CPU limit to reach.
//
// It checks only that every process ends cleanly, that no sanitizer
// reported anything, that nothing tripped (no process down or late, no
// read of OWNER_DOWN) and that every read was whole: no torn, backwards or
// failed read. No rate, count of SCADA_E_BUSY or timing is checked.

#include "rt_reader_fixture.h"
#include "tag_processes_fixture.h"
#include "tagd_fixture.h"

#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

namespace {

using namespace scada::test::tagd;
using scada::test::ChildProcess;

// A quarter of the reference rate of 50,000 updates per second.
constexpr std::uint64_t SMOKE_RATE = 12'500;
// Every tag written 3 times: 12 s at SMOKE_RATE.
constexpr std::uint64_t SMOKE_ROUNDS = 3;
constexpr std::uint64_t SMOKE_SECONDS = 12;
// Each reader's cycle and the tags it reads in one: 4 x 2,500 reads every
// 20 ms, a quarter of conformance 26's 4 x 5,000 every 10 ms.
constexpr const char* SMOKE_CYCLE_MS = "20";
constexpr const char* SMOKE_SLICE = "2500";

// Nothing in `err`, the standard error of `process`, is a sanitizer's
// report.
void expect_no_report(const std::string& process, std::string_view err) {
    EXPECT_EQ(occurrences(err, "Sanitizer"), 0U) << process << ": " << err;
    EXPECT_EQ(occurrences(err, "runtime error:"), 0U) << process << ": " << err;
}

// The readers' counts, in `reader_out`, show only whole reads, nothing in
// scada-tagd's log `tagd_err` tripped, and no process's standard error
// holds a sanitizer's report.
void expect_clean_run(const std::string& reader_out,
                      const std::string& tagd_err, const std::string& sim_err,
                      const std::string& reader_err) {
    const std::string counts = counts_line(reader_out);
    std::cout << counts;
    expect_reader_counts(counts);
    EXPECT_GT(field(counts, "reads"), 0U) << counts;
    static_cast<void>(field(counts, "busy"));
    expect_no_trip_in(tagd_err);
    expect_no_report("scada-tagd", tagd_err);
    expect_no_report("scada-sim", sim_err);
    expect_no_report("scada-tag-rt-reader", reader_err);
}

class RtReaderSanitizerSmoke : public RtReaderProcesses {};

TEST_F(RtReaderSanitizerSmoke, ReadersBesideTheOwnersRunCleanAtAQuarterLoad) {
    // In range: a few dozen seconds.
    const std::chrono::seconds limit(
        static_cast<std::int64_t>(SMOKE_SECONDS * 4) + WAIT_LIMIT.count());

    write_tag_set();
    std::optional<RunningTagd> tagd = ready_tagd();
    if (!tagd.has_value()) {
        return;
    }
    std::optional<ChildProcess> writer = start_sim(
        load_layout(), {"--hold", "--rate", std::to_string(SMOKE_RATE),
                        "--rounds", std::to_string(SMOKE_ROUNDS)});
    if (!writer.has_value() || !prints(*writer, "ready\n")) {
        return;
    }
    std::optional<ChildProcess> readers = start_rt_readers(
        limit, "sweep", {SMOKE_CYCLE_MS, SMOKE_SLICE, "other"});
    if (!readers.has_value() || !prints(*readers, "running\n")) {
        return;
    }
    run_beside(*writer, *readers, limit);
    EXPECT_TRUE(stops_cleanly(*writer));
    stop(*tagd);
    expect_clean_run(readers->out(), tagd->child.err(), writer->err(),
                     readers->err());
}

}  // namespace
