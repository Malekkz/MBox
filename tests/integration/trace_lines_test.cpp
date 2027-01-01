// scada-trace-lines on a program that touches no GPIO line: how it ends with
// the program, and the program with it (#107 slice 107-g3d-2, D-411). Native
// builds without a sanitizer only, as every tracer's.

#include "scada/test/child_process.h"

#include <gtest/gtest.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGKILL is POSIX's, declared here

#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::test {
namespace {

constexpr std::chrono::seconds WAIT{30};

// The tracer, started on the tracer's probe with `arguments`.
std::optional<ChildProcess> trace_probe(
    const std::vector<std::string>& arguments) {
    // NOLINTBEGIN(concurrency-mt-unsafe): no thread runs
    const char* const tracer = std::getenv("SCADA_TRACE_LINES");
    const char* const probe = std::getenv("SCADA_THREAD_TRACE_PROBE");
    // NOLINTEND(concurrency-mt-unsafe)
    if (tracer == nullptr || probe == nullptr) {
        return std::nullopt;
    }
    std::vector<std::string> command{tracer, probe};
    command.insert(command.end(), arguments.begin(), arguments.end());
    return ChildProcess::start(command);
}

TEST(TraceLines, ItExitsWithTheProgramsCode) {
    std::optional<ChildProcess> tracer = trace_probe({});
    if (!tracer.has_value()) {
        FAIL() << "the tracer did not start";
    }
    EXPECT_EQ(tracer->wait_for_exit(WAIT), 7) << tracer->err();
    EXPECT_EQ(tracer->out(), "");
}

TEST(TraceLines, AProgramKilledIsNoErrorOfTheTracer) {
    std::optional<ChildProcess> tracer = trace_probe({"--killed"});
    if (!tracer.has_value()) {
        FAIL() << "the tracer did not start";
    }
    EXPECT_EQ(tracer->wait_for_exit(WAIT), 128 + SIGKILL) << tracer->err();
    EXPECT_EQ(tracer->err(), "");
}

// The program does not outlive its tracer, with a line in its hands: its
// standard output is the tracer's, so it ends only when both are gone.
TEST(TraceLines, TheProgramIsKilledWithTheTracer) {
    std::optional<ChildProcess> tracer = trace_probe({"--waits"});
    if (!tracer.has_value()) {
        FAIL() << "the tracer did not start";
    }
    ASSERT_TRUE(tracer->wait_for_output(
        [](std::string_view out) { return out == "waiting\n"; }, WAIT))
        << tracer->err();
    ASSERT_TRUE(tracer->send_signal(SIGKILL));
    EXPECT_EQ(tracer->wait_for_signal_exit(WAIT), SIGKILL)
        << "the program outlived its tracer";
}

}  // namespace
}  // namespace scada::test
