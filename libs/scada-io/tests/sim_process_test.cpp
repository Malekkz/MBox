// Two processes on one simulator state (driver interface contract 14; #107,
// D-307): the control tool `scada-io-sim`, run as its own process, creates
// the state and drives it, and the backend in this process, found through
// SCADA_IO_SIM_STATE, reads what the tool set and writes what the tool then
// reports. No sleeps: each run of the tool is waited for with a timeout.

#include "io_fixture.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/io/io_hal.h"
#include "scada/io/sim_state.h"
#include "scada/io/sim_tool.h"
#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using driver::HalChannelState;
using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;
using scada::test::ChildProcess;
using scada::test::TempDirectory;

constexpr std::chrono::milliseconds WAIT{10'000};
constexpr std::uint32_t LEVEL = 0;  // analog input
constexpr std::uint32_t LAMP = 2;   // output, `at_start: hold`

std::string tree() {
    return test::io_tree(
        "backend: simulator",
        "          - { name: level, address: { channel: level, profile: { "
        "type: ramp, max: 10, period: 1s } } }\n"
        "          - { name: button, address: { line: 1, direction: input, "
        "profile: { type: square, period: 1s } } }\n"
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 2, direction: output, at_start: hold } }\n"
        "          - { name: horn, access: rw, storage: volatile, address: "
        "{ line: 3, direction: output, at_start: safe } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"
        "  - { name: horn_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.horn, no_feedback: true }\n");
}

// The tool's command line from SCADA_IO_SIM_COMMAND (words split at `|`,
// an emulator first when cross-compiled), followed by `extra`.
std::vector<std::string> tool_command(
    std::initializer_list<std::string_view> extra) {
    std::vector<std::string> command;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const value = std::getenv("SCADA_IO_SIM_COMMAND");
    if (value == nullptr) {
        ADD_FAILURE() << "SCADA_IO_SIM_COMMAND is not set";
        return command;
    }
    std::string_view rest(value);
    while (!rest.empty()) {
        const std::size_t end = rest.find('|');
        command.emplace_back(rest.substr(0, end));
        rest = end == std::string_view::npos ? std::string_view{}
                                             : rest.substr(end + 1);
    }
    command.insert(command.end(), extra.begin(), extra.end());
    return command;
}

// The lines of `text`, without their line ends.
std::vector<std::string> lines_of(std::string_view text) {
    std::vector<std::string> lines;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        lines.emplace_back(text.substr(0, end));
        text = end == std::string_view::npos ? std::string_view{}
                                             : text.substr(end + 1);
    }
    return lines;
}

struct ToolRun {
    std::optional<int> status;
    std::string out;
    std::string err;
};

class IoSimProcess : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<TempDirectory> made =
            TempDirectory::create("scada-io-sim-process-");
        if (!made) {
            GTEST_FAIL() << "no temporary directory";
        }
        path_ = (made->path() / "state").string();
        temp_.emplace(std::move(*made));
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the test's one thread
        ASSERT_EQ(::setenv(IoHal::SIM_STATE_VARIABLE, path_.c_str(), 1), 0);
        compiled_ = test::compile_io(tree());
        ASSERT_TRUE(compiled_.status.ok()) << compiled_.errors;
    }

    void TearDown() override {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the test's one thread
        ::unsetenv(IoHal::SIM_STATE_VARIABLE);
    }

    // Runs the tool on the state with `words` and waits for it to exit.
    [[nodiscard]] ToolRun tool(std::initializer_list<std::string_view> words) {
        std::vector<std::string> command = tool_command({"--state", path_});
        command.insert(command.end(), words.begin(), words.end());
        std::optional<ChildProcess> child = ChildProcess::start(command);
        ToolRun run;
        if (!child) {
            ADD_FAILURE() << "scada-io-sim did not start";
            return run;
        }
        run.status = child->wait_for_exit(WAIT);
        run.out = child->out();
        run.err = child->err();
        return run;
    }

    void create() {
        const ToolRun made = tool({"create", "c1=level,1,2,3", "other=0"});
        ASSERT_EQ(made.status, sim::TOOL_OK) << made.err;
    }

    [[nodiscard]] const driver::CompiledChannel& channel() const {
        return compiled_.config.channels.at(0);
    }

    // A backend, as `scada-io` holds one, and its channel's state.
    struct Backend {
        std::unique_ptr<IoHal> hal;
        std::unique_ptr<HalChannelState> state;
    };

    [[nodiscard]] HalStatus open(Backend& backend,
                                 sim::SimWriter writer = sim::SimWriter::IO) {
        backend.hal = std::make_unique<IoHal>(clock_, nullptr, writer);
        return backend.hal->open_channel(channel(), driver::OpenKind::START,
                                         backend.state);
    }

    [[nodiscard]] double read_level(Backend& backend) {
        std::array<driver::DeliveredSample, 8> storage{};
        driver::SampleSink sink(storage);
        EXPECT_EQ(backend.hal->read_inputs(channel(), *backend.state, sink),
                  HalStatus::OK);
        for (const driver::DeliveredSample& sample : sink.samples()) {
            if (sample.point == LEVEL) {
                return sample.sample.raw.number_f;
            }
        }
        ADD_FAILURE() << "no sample of the level";
        return -1;
    }

    [[nodiscard]] HalWriteResult write_lamp(Backend& backend, bool value) {
        const std::array<HalWrite, 1> writes{
            HalWrite{.point = LAMP, .value = driver::raw_bool(value)}};
        std::array<HalWriteResult, 1> results{};
        EXPECT_EQ(backend.hal->write_outputs(channel(), *backend.state, writes,
                                             results),
                  HalStatus::OK);
        return results[0];
    }

private:
    std::optional<TempDirectory> temp_;
    std::string path_;
    test::IoCompiled compiled_;
    driver::SystemClock clock_;
};

TEST_F(IoSimProcess, TheToolsSettingsReachTheBackendInAnotherProcess) {
    create();
    Backend backend;
    ASSERT_EQ(open(backend), HalStatus::OK);

    ASSERT_EQ(tool({"set", "c1", "level", "7.5"}).status, sim::TOOL_OK);
    EXPECT_EQ(read_level(backend), 7.5);

    ASSERT_EQ(tool({"writes", "c1", "2", "refuse"}).status, sim::TOOL_OK);
    EXPECT_EQ(write_lamp(backend, true), HalWriteResult::REFUSED);
    ASSERT_EQ(tool({"writes", "c1", "2", "apply"}).status, sim::TOOL_OK);
    EXPECT_EQ(write_lamp(backend, true), HalWriteResult::OK);
}

TEST_F(IoSimProcess, TheToolPrintsTheLevelsTheBackendWrote) {
    create();
    Backend backend;
    ASSERT_EQ(open(backend), HalStatus::OK);
    EXPECT_EQ(write_lamp(backend, true), HalWriteResult::OK);
    EXPECT_EQ(write_lamp(backend, false), HalWriteResult::OK);

    const ToolRun levels = tool({"levels", "c1"});
    ASSERT_EQ(levels.status, sim::TOOL_OK) << levels.err;
    // The horn's safe state was placed at the open; the lamp holds.
    EXPECT_EQ(levels.out, "level unset\n1 unset\n2 0\n3 1\n");
}

TEST_F(IoSimProcess, TheToolReportsEachAttemptTheBackendMade) {
    create();
    Backend backend;
    ASSERT_EQ(open(backend), HalStatus::OK);
    EXPECT_EQ(write_lamp(backend, true), HalWriteResult::OK);
    ASSERT_EQ(tool({"writes", "c1", "2", "refuse"}).status, sim::TOOL_OK);
    EXPECT_EQ(write_lamp(backend, false), HalWriteResult::REFUSED);
    ASSERT_EQ(tool({"writes", "c1", "2", "apply"}).status, sim::TOOL_OK);
    EXPECT_EQ(write_lamp(backend, false), HalWriteResult::OK);

    const ToolRun report = tool({"report", "c1"});
    ASSERT_EQ(report.status, sim::TOOL_OK) << report.err;
    const std::vector<std::string> lines = lines_of(report.out);
    ASSERT_EQ(lines.size(), 5U) << report.out;
    // Each line ends with the attempt's time, which the test does not know.
    EXPECT_TRUE(lines[0].starts_with("0 safe 3 1 applied scada-io "))
        << lines[0];
    EXPECT_TRUE(lines[1].starts_with("1 write 2 1 applied scada-io "))
        << lines[1];
    EXPECT_TRUE(lines[2].starts_with("2 write 2 0 refused scada-io "))
        << lines[2];
    EXPECT_TRUE(lines[3].starts_with("3 write 2 0 applied scada-io "))
        << lines[3];
    EXPECT_EQ(lines[4], "dropped 0");
    EXPECT_EQ(tool({"report", "other"}).out, "dropped 0\n");
}

// The stop step's backend, after `scada-io`'s is gone: its attempts are
// told apart by the writer, which test 38 needs.
TEST_F(IoSimProcess, TheReportNamesTheStopStepsWrites) {
    create();
    {
        Backend first;
        ASSERT_EQ(open(first), HalStatus::OK);
    }
    Backend step;
    ASSERT_EQ(open(step, sim::SimWriter::SAFE), HalStatus::OK);
    const ToolRun report = tool({"report", "c1"});
    ASSERT_EQ(report.status, sim::TOOL_OK) << report.err;
    const std::vector<std::string> lines = lines_of(report.out);
    ASSERT_EQ(lines.size(), 3U) << report.out;
    EXPECT_TRUE(lines[0].starts_with("0 safe 3 1 applied scada-io "))
        << lines[0];
    EXPECT_TRUE(lines[1].starts_with("1 safe 3 1 applied scada-io-safe "))
        << lines[1];
}

TEST_F(IoSimProcess, AnOpenTheToolFailsAnswersAsTheToolSaid) {
    create();
    ASSERT_EQ(tool({"open", "c1", "absent"}).status, sim::TOOL_OK);
    {
        Backend backend;
        EXPECT_EQ(open(backend), HalStatus::ABSENT);
    }
    ASSERT_EQ(tool({"open", "c1", "ok"}).status, sim::TOOL_OK);
    Backend backend;
    EXPECT_EQ(open(backend), HalStatus::OK);
}

TEST_F(IoSimProcess, TheToolRefusesAStateItDidNotMake) {
    const ToolRun missing = tool({"levels", "c1"});
    EXPECT_EQ(missing.status, sim::TOOL_FAILED);
    create();
    const ToolRun again = tool({"create", "c1=a"});
    EXPECT_EQ(again.status, sim::TOOL_FAILED);
    EXPECT_NE(again.err.find("already there"), std::string::npos) << again.err;
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
