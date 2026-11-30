// The command thread's log of the selections nobody asked to end (driver
// interface contract 8.6, 11.3; the committee on slice 7, Q6; D-184),
// through a real Logger and LogQueue.

#include "../src/selection_log.h"

#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "sim_transport.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::detail {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the test data

constexpr std::int64_t SECOND = 1'000'000'000;
constexpr std::chrono::seconds WAIT{30};

// The records a sink received, as "MESSAGE|KEY=value|...".
class LinesSink final : public LogSink {
public:
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        std::string line(record.message);
        for (const LogField& field : record.fields) {
            line.append("|").append(field.key).append("=").append(field.value);
        }
        const std::scoped_lock lock(mutex_);
        lines_.push_back(std::move(line));
        return {};
    }
    [[nodiscard]] std::vector<std::string> snapshot() {
        const std::scoped_lock lock(mutex_);
        return lines_;
    }

private:
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

// Two outputs on one device: a.cmd and b.cmd.
CompiledConfig two_outputs() {
    CompiledDevice device;
    device.name = "d1";
    device.outputs.push_back(CompiledOutput{.name = "a.cmd"});
    device.outputs.push_back(CompiledOutput{.name = "b.cmd"});
    CompiledChannel channel;
    channel.name = "c";
    channel.devices.push_back(std::move(device));
    CompiledConfig config;
    config.channels.push_back(std::move(channel));
    return config;
}

class SelectionLogged : public ::testing::Test {
protected:
    void SetUp() override {
        auto sink = std::make_unique<LinesSink>();
        sink_ = sink.get();
        Result<Logger> made =
            Logger::create(std::move(sink), {.component = "unit-test"});
        ASSERT_TRUE(made.ok());
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue = logger_->make_queue(16);
        ASSERT_TRUE(queue.ok());
        log_ =
            std::make_unique<SelectionLogger>(config_, queue.value(), clock_);
    }
    std::vector<std::string> lines() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return sink_->snapshot();
    }
    const CompiledOutput& output(std::size_t index) {
        return config_.channels[0].devices[0].outputs[index];
    }
    SelectionLogger& log() { return *log_; }

private:
    CompiledConfig config_ = two_outputs();
    test::SimClock clock_;
    LinesSink* sink_ = nullptr;
    std::unique_ptr<Logger> logger_;
    std::unique_ptr<SelectionLogger> log_;
};

TEST_F(SelectionLogged, AnUnaskedEndIsOneInfoRecordWithoutTheUser) {
    log().selection_ended(1, output(1), SelectionEnd::TIMEOUT, SECOND);
    const std::vector<std::string> logged = lines();
    ASSERT_EQ(logged.size(), 1U);
    EXPECT_EQ(logged[0],
              "selection ended|MESSAGE_ID=driver-selection-ended|OUTPUT=b.cmd"
              "|REASON=timeout|COUNT=1");
    EXPECT_EQ(logged[0].find("USER"), std::string::npos);
}

TEST_F(SelectionLogged, ItsOperateAndItsCancelAreNotLogged) {
    log().selection_ended(0, output(0), SelectionEnd::OPERATE, SECOND);
    log().selection_ended(0, output(0), SelectionEnd::CANCEL, SECOND);
    EXPECT_TRUE(lines().empty());
}

TEST_F(SelectionLogged, EachCauseIsNamed) {
    for (const SelectionEnd why :
         {SelectionEnd::MODE_CHANGE, SelectionEnd::OWNER_DOWN,
          SelectionEnd::DEVICE_RESTART, SelectionEnd::RELOAD,
          SelectionEnd::ANSWER_LOST}) {
        log().selection_ended(0, output(0), why, SECOND);
    }
    const std::vector<std::string> logged = lines();
    ASSERT_EQ(logged.size(), 5U);
    EXPECT_NE(logged[0].find("|REASON=mode change|"), std::string::npos);
    EXPECT_NE(logged[1].find("|REASON=mode owner down|"), std::string::npos);
    EXPECT_NE(logged[2].find("|REASON=device restart|"), std::string::npos);
    EXPECT_NE(logged[3].find("|REASON=reload|"), std::string::npos);
    EXPECT_NE(logged[4].find("|REASON=answer lost|"), std::string::npos);
}

TEST_F(SelectionLogged, MoreInOnePeriodAreOneSummaryAtItsEnd) {
    // Rate-limited per output and cause (11.3): the first at once, the
    // next two counted, and their summary when the 10 s period ends.
    for (int end = 0; end < 3; ++end) {
        log().selection_ended(0, output(0), SelectionEnd::TIMEOUT,
                              SECOND + end);
    }
    log().selection_ended(1, output(1), SelectionEnd::TIMEOUT, SECOND);
    log().due(10 * SECOND);  // not yet
    EXPECT_EQ(lines().size(), 2U);
    log().due(11 * SECOND);
    const std::vector<std::string> logged = lines();
    ASSERT_EQ(logged.size(), 3U);
    EXPECT_EQ(logged[2],
              "selection ended|MESSAGE_ID=driver-selection-ended|OUTPUT=a.cmd"
              "|REASON=timeout|COUNT=2");
}

TEST_F(SelectionLogged, TheStopLogsWhatIsHeld) {
    log().selection_ended(0, output(0), SelectionEnd::RELOAD, SECOND);
    log().selection_ended(0, output(0), SelectionEnd::RELOAD, SECOND);
    log().flush();
    const std::vector<std::string> logged = lines();
    ASSERT_EQ(logged.size(), 2U);
    EXPECT_NE(logged[1].find("|COUNT=1"), std::string::npos);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
