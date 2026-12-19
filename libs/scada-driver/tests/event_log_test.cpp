// A worker's log of its devices' identity and restart events (driver
// interface contract 11.3; D-147, D-148): the records, their rate limit,
// the summaries and the stop's flush, through a real Logger and LogQueue.

#include "../src/event_log.h"

#include "channel_builder.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/identity_run.h"
#include "scada/driver/plan.h"
#include "scada/driver/transport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {
namespace {

using test::make_channel;
using test::PointSpec;

constexpr std::int64_t PERIOD = 10;
constexpr std::int64_t WALL = 1'000;
constexpr std::chrono::seconds WAIT{30};

// The records a sink received, as "MESSAGE|KEY=value|...". A stalled sink
// holds the Logger's thread in its write, so that a test fills a queue.
class Lines {
public:
    void add(std::string line) {
        std::unique_lock lock(mutex_);
        ++entered_;
        changed_.notify_all();
        changed_.wait(lock, [this] { return !stalled_; });
        lines_.push_back(std::move(line));
    }
    [[nodiscard]] std::vector<std::string> snapshot() {
        const std::scoped_lock lock(mutex_);
        return lines_;
    }
    void set_stalled(bool stalled) {
        const std::scoped_lock lock(mutex_);
        stalled_ = stalled;
        changed_.notify_all();
    }
    // True once `count` writes have begun, within WAIT.
    bool wait_for_entered(std::size_t count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, WAIT, [&] { return entered_ >= count; });
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stalled_ = false;
    std::size_t entered_ = 0;
    std::vector<std::string> lines_;
};

class LinesSink final : public LogSink {
public:
    explicit LinesSink(Lines& lines) : lines_(lines) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        std::string line(record.message);
        for (const LogField& field : record.fields) {
            line.append("|").append(field.key).append("=").append(field.value);
        }
        lines_.add(std::move(line));
        return {};
    }

private:
    Lines& lines_;
};

// The sum of the COUNTs of the records of `message_id` of device `device`.
std::uint64_t count_of(const std::vector<std::string>& lines,
                       std::string_view message_id, std::string_view device) {
    const std::string record = "|MESSAGE_ID=" + std::string(message_id) + "|";
    const std::string name = "|DEVICE=" + std::string(device) + "|";
    std::uint64_t sum = 0;
    for (const std::string& line : lines) {
        const std::size_t count = line.find("|COUNT=");
        if (line.find(record) != std::string::npos &&
            line.find(name) != std::string::npos &&
            count != std::string::npos) {
            sum += std::stoull(
                line.substr(count + std::string_view("|COUNT=").size()));
        }
    }
    return sum;
}

// Two devices, d1 and d2, on channel line1.
CompiledChannel two_devices() {
    return make_channel({{.name = "d1",
                          .unit_id = 1,
                          .points = {PointSpec{.first = 0, .group = 0}}},
                         {.name = "d2",
                          .unit_id = 2,
                          .points = {PointSpec{.first = 0, .group = 0}}}},
                        ReadRules{.max_units = 4});
}

EventRecord mismatch(std::uint64_t count, std::string_view value) {
    EventRecord record;
    record.count = count;
    record.reason = static_cast<std::uint8_t>(MismatchReason::VALUE);
    record.check = 0;
    record.length = value.size();
    std::copy(value.begin(), value.end(), record.text.begin());
    record.has_details = true;
    return record;
}

// A logger with a capture sink and one worker queue of `capacity`.
class Logged : public ::testing::Test {
protected:
    static constexpr std::size_t CAPACITY = 16;
    // No channel bound on `driver-device-exception`, for the tests of its
    // limit per device and code (D-306).
    static constexpr std::size_t NO_BOUND =
        std::numeric_limits<std::size_t>::max();
    bool start(std::size_t capacity = CAPACITY,
               std::size_t exception_records = EXCEPTION_RECORDS_PER_PERIOD) {
        Result<Logger> made = Logger::create(
            std::make_unique<LinesSink>(lines_), {.component = "unit-test"});
        if (!made.ok()) {
            return false;
        }
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue = logger_->make_queue(capacity);
        if (!queue.ok()) {
            return false;
        }
        queue_ = queue.value();
        log_ = std::make_unique<EventLog>(channel_, queue_, PERIOD,
                                          exception_records);
        return true;
    }
    std::vector<std::string> lines() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return lines_.snapshot();
    }
    EventLog& log() { return *log_; }
    Logger& logger() { return *logger_; }
    LogQueue& queue() { return *queue_; }
    // Holds the Logger's thread in the sink's write of a record of its own,
    // so that nothing leaves the queue until `release`.
    bool hold() {
        lines_.set_stalled(true);
        logger_->log(LogLevel::INFO, "held");
        return lines_.wait_for_entered(1);
    }
    void release() { lines_.set_stalled(false); }
    // A queue of 1; one restart logged and one held for each device; the
    // Logger's thread held in the sink. False if any step failed.
    bool held_with_one_each();
    // Every exception slot of `device` answers twice, at 0 and 1 (D-306).
    void answer_every_slot_twice(std::size_t device);
    // The most records logged in one of the `periods` periods after the
    // first, with `due` called at the start of each.
    std::size_t most_in_a_period(std::int64_t periods);

private:
    CompiledChannel channel_ = two_devices();
    Lines lines_;
    std::unique_ptr<Logger> logger_;
    std::shared_ptr<LogQueue> queue_;
    std::unique_ptr<EventLog> log_;
};

constexpr std::string_view FIRST_MISMATCH =
    "identity mismatch|MESSAGE_ID=driver-identity-mismatch|CHANNEL=line1|"
    "DEVICE=d1|REASON=value|CHECK=0|VALUE=8|COUNT=1";

TEST_F(Logged, TheFirstGoesAtOnceWithItsDetails) {
    if (!start()) {
        FAIL() << "no logger";
    }
    log().add(0, DeviceEvent::MISMATCH, mismatch(1, "8"), 0, WALL);
    EXPECT_EQ(lines(), std::vector<std::string>{std::string(FIRST_MISMATCH)});
}

TEST_F(Logged, LaterOnesAreSummedAfterThePeriodWithoutDetails) {
    if (!start()) {
        FAIL() << "no logger";
    }
    log().add(0, DeviceEvent::MISMATCH, mismatch(1, "8"), 0, WALL);
    log().add(0, DeviceEvent::MISMATCH, mismatch(2, "9"), 1, WALL);
    log().add(0, DeviceEvent::MISMATCH, mismatch(3, "9"), 2, WALL);
    log().due(PERIOD - 1, WALL);
    EXPECT_EQ(lines().size(), 1U);
    log().due(PERIOD, WALL);
    EXPECT_EQ(lines(), (std::vector<std::string>{
                           std::string(FIRST_MISMATCH),
                           "identity mismatch|MESSAGE_ID=driver-identity-"
                           "mismatch|CHANNEL=line1|DEVICE=d1|COUNT=5"}));
}

TEST_F(Logged, EachDeviceAndKindIsLimitedApart) {
    if (!start()) {
        FAIL() << "no logger";
    }
    EventRecord restart;
    restart.count = 1;
    restart.has_details = true;
    log().add(0, DeviceEvent::MISMATCH, mismatch(1, "8"), 0, WALL);
    log().add(1, DeviceEvent::MISMATCH, mismatch(1, "8"), 0, WALL);
    log().add(0, DeviceEvent::RESTART, restart, 0, WALL);
    const EventRecord matched = mismatch(1, "7");
    log().add(0, DeviceEvent::MATCH, matched, 0, WALL);
    const std::vector<std::string> got = lines();
    ASSERT_EQ(got.size(), 4U);
    EXPECT_NE(got[1].find("DEVICE=d2"), std::string::npos);
    EXPECT_EQ(got[2],
              "device restart|MESSAGE_ID=driver-device-restart|CHANNEL=line1|"
              "DEVICE=d1|COUNT=1");
    EXPECT_EQ(got[3],
              "identity matched|MESSAGE_ID=driver-identity-matched|CHANNEL="
              "line1|DEVICE=d1|IDENTITY=7|COUNT=1");
}

TEST_F(Logged, TheStopFlushesEveryHeldCount) {
    if (!start()) {
        FAIL() << "no logger";
    }
    EventRecord restart;
    restart.count = 1;
    log().add(1, DeviceEvent::RESTART, restart, 0, WALL);
    restart.count = 2;
    log().add(1, DeviceEvent::RESTART, restart, 1, WALL);
    EXPECT_TRUE(log().flush(WALL, false));
    EXPECT_TRUE(log().flush(WALL, false));  // nothing held any more
    EXPECT_EQ(lines(), (std::vector<std::string>{
                           "device restart|MESSAGE_ID=driver-device-restart|"
                           "CHANNEL=line1|DEVICE=d2|COUNT=1",
                           "device restart|MESSAGE_ID=driver-device-restart|"
                           "CHANNEL=line1|DEVICE=d2|COUNT=2"}));
}

TEST_F(Logged, NoDetailsLeaveReasonCheckAndValueOut) {
    if (!start()) {
        FAIL() << "no logger";
    }
    EventRecord bare;
    bare.count = 1;
    log().add(0, DeviceEvent::MISMATCH, bare, 0, WALL);
    EXPECT_EQ(lines(), (std::vector<std::string>{
                           "identity mismatch|MESSAGE_ID=driver-identity-"
                           "mismatch|CHANNEL=line1|DEVICE=d1|COUNT=1"}));
}

TEST_F(Logged, AFullQueueDropsAndCounts) {
    // A queue of 1 record whose worker logs 3 devices' worth at once: the
    // drops are counted in the Logger's `dropped`, which `log_dropped`
    // shows (D-148).
    if (!start(1)) {
        FAIL() << "no logger";
    }
    EventRecord restart;
    restart.count = 1;
    constexpr int ROUNDS = 50;
    for (int round = 0; round < ROUNDS; ++round) {
        log().add(0, DeviceEvent::RESTART, restart, round * PERIOD, WALL);
        log().add(1, DeviceEvent::RESTART, restart, round * PERIOD, WALL);
    }
    (void)lines();
    EXPECT_GT(logger().dropped(), 0U);
}

// PR 182 M2: a record the full queue refused gives its count to the next
// summary, so that the counts add up to the events.
TEST_F(Logged, ARefusedRecordsCountGoesInTheNextSummary) {
    if (!start(1) || !hold()) {
        FAIL() << "no logger";
    }
    EventRecord restart;
    restart.count = 1;
    log().add(0, DeviceEvent::RESTART, restart, 0, WALL);  // takes the room
    restart.count = 2;
    log().add(1, DeviceEvent::RESTART, restart, 0, WALL);  // refused
    EXPECT_EQ(queue().dropped(), 1U);
    release();
    EXPECT_EQ(count_of(lines(), "driver-device-restart", "d2"), 0U);
    log().due(PERIOD - 1, WALL);
    EXPECT_EQ(count_of(lines(), "driver-device-restart", "d2"), 0U);
    log().due(PERIOD, WALL);
    const std::vector<std::string> got = lines();
    EXPECT_EQ(count_of(got, "driver-device-restart", "d1"), 1U);
    EXPECT_EQ(count_of(got, "driver-device-restart", "d2"), 2U);
}

// A summary due while the queue is full stays due, and goes at the next
// call with room: not a period later, and not dropped.
TEST_F(Logged, ADueSummaryWaitsForRoom) {
    if (!start(1)) {
        FAIL() << "no logger";
    }
    EventRecord restart;
    restart.count = 1;
    log().add(0, DeviceEvent::RESTART, restart, 0, WALL);
    log().add(0, DeviceEvent::RESTART, restart, 1, WALL);  // held
    (void)lines();
    if (!hold()) {
        FAIL() << "the sink was not entered";
    }
    log().add(1, DeviceEvent::RESTART, restart, PERIOD, WALL);  // the room
    log().due(PERIOD, WALL);  // d1's summary stays due
    EXPECT_EQ(queue().dropped(), 0U);
    release();
    EXPECT_EQ(count_of(lines(), "driver-device-restart", "d1"), 1U);
    log().due(PERIOD + 1, WALL);
    EXPECT_EQ(count_of(lines(), "driver-device-restart", "d1"), 2U);
}

bool Logged::held_with_one_each() {
    if (!start(1)) {
        return false;
    }
    EventRecord restart;
    restart.count = 1;
    for (std::size_t device = 0; device < 2; ++device) {
        log().add(device, DeviceEvent::RESTART, restart, 0, WALL);
        (void)lines();
        log().add(device, DeviceEvent::RESTART, restart, 1, WALL);
    }
    return hold();
}

// The restart counts of d1 and d2 in `lines`.
std::array<std::uint64_t, 2> restarts_of(
    const std::vector<std::string>& lines) {
    return {count_of(lines, "driver-device-restart", "d1"),
            count_of(lines, "driver-device-restart", "d2")};
}

// The stop's flush logs while there is room and says when it must wait.
TEST_F(Logged, TheStopsFlushWaitsForRoom) {
    ASSERT_TRUE(held_with_one_each());
    // One goes in, one waits, and nothing is dropped.
    const bool waits = !log().flush(WALL, false) && !log().flush(WALL, false) &&
                       queue().dropped() == 0;
    release();
    (void)lines();
    const bool done = log().flush(WALL, false);
    EXPECT_TRUE(waits);
    EXPECT_TRUE(done);
    EXPECT_EQ(restarts_of(lines()), (std::array<std::uint64_t, 2>{2, 2}));
}

// Out of time, the last flush drops what does not fit, and counts it.
TEST_F(Logged, TheLastFlushDropsWhatDoesNotFit) {
    ASSERT_TRUE(held_with_one_each());
    const bool done = log().flush(WALL, true);
    release();
    // Nothing held any more.
    const bool empty = log().flush(WALL, false);
    EXPECT_TRUE(done && empty);
    EXPECT_EQ(restarts_of(lines()), (std::array<std::uint64_t, 2>{2, 1}));
    EXPECT_EQ(queue().dropped(), 1U);
    EXPECT_EQ(logger().dropped(), 1U);
}

// PR 182 delta, item 2: a stop that runs out of time drops what is still
// held, so that the held counts reach `log_dropped` as drops.
TEST_F(Logged, AStopOutOfTimeDropsAndCountsWhatIsLeft) {
    ASSERT_TRUE(held_with_one_each());
    int waits = 0;
    flush_at_stop(log(), WALL, 3, [&waits] { ++waits; });
    const std::uint64_t dropped = queue().dropped();
    release();
    EXPECT_EQ(waits, 3);
    EXPECT_EQ(dropped, 1U);
    EXPECT_EQ(restarts_of(lines()), (std::array<std::uint64_t, 2>{2, 1}));
    EXPECT_EQ(logger().dropped(), 1U);
}

// A wait that makes room lets every held count go, and nothing is dropped.
TEST_F(Logged, AStopWhoseWaitMakesRoomLosesNothing) {
    ASSERT_TRUE(held_with_one_each());
    int waits = 0;
    flush_at_stop(log(), WALL, 3, [&] {
        ++waits;
        release();
        (void)lines();
    });
    EXPECT_EQ(waits, 1);
    EXPECT_EQ(restarts_of(lines()), (std::array<std::uint64_t, 2>{2, 2}));
    EXPECT_EQ(logger().dropped(), 0U);
}

// D-149: the records of demotion, recovery, absent points and the
// connection, with their fields.
TEST_F(Logged, TheDeviceRecordsOfTheFailureRules) {
    ASSERT_TRUE(start());
    EventRecord one;
    one.count = 1;
    log().add(0, DeviceEvent::DEMOTED, one, 0, WALL);
    log().add(1, DeviceEvent::RECOVERED, one, 0, WALL);
    constexpr std::uint32_t POINTS = 7;
    EventRecord absent;
    absent.count = 1;
    absent.check = POINTS;
    absent.has_details = true;
    log().add(0, DeviceEvent::POINT_ABSENT, absent, 0, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "device demoted|MESSAGE_ID=driver-device-demoted|CHANNEL="
                  "line1|DEVICE=d1|COUNT=1",
                  "device recovered|MESSAGE_ID=driver-device-recovered|"
                  "CHANNEL=line1|DEVICE=d2|COUNT=1",
                  "points absent|MESSAGE_ID=driver-point-absent|CHANNEL=line1|"
                  "DEVICE=d1|POINTS=7|COUNT=1"}));
}

TEST_F(Logged, TheDeviceRecordsOfARefusalOfService) {
    // DI 11.3 (0.19, D-278): entering REFUSING and leaving it.
    ASSERT_TRUE(start());
    EventRecord one;
    one.count = 1;
    log().add(0, DeviceEvent::REFUSING, one, 0, WALL);
    log().add(1, DeviceEvent::SERVING, one, 0, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "device refusing service|MESSAGE_ID=driver-device-refusing|"
                  "CHANNEL=line1|DEVICE=d1|COUNT=1",
                  "device serving again|MESSAGE_ID=driver-device-serving|"
                  "CHANNEL=line1|DEVICE=d2|COUNT=1"}));
}

TEST_F(Logged, AWriteEchoMismatchNamesWhatWasSentAndEchoed) {
    // DI 11.3 (0.20, D-285): the last mismatch's fields and the count; a
    // summary without details gives the count only.
    constexpr std::uint32_t SENT_ADDRESS = 100;
    constexpr std::uint32_t ECHOED_ADDRESS = 101;
    constexpr std::uint32_t VALUE = 5;
    ASSERT_TRUE(start());
    EventRecord mismatch;
    mismatch.count = 2;
    mismatch.has_details = true;
    mismatch.echo = WriteEcho{.sent_address = SENT_ADDRESS,
                              .sent_value = VALUE,
                              .sent_quantity = 1,
                              .echo_address = ECHOED_ADDRESS,
                              .echo_value = VALUE,
                              .echo_quantity = 1};
    log().add(0, DeviceEvent::ECHO_MISMATCH, mismatch, 0, WALL);
    EventRecord summary;
    summary.count = 3;
    log().add(1, DeviceEvent::ECHO_MISMATCH, summary, 0, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "write echo mismatch|MESSAGE_ID=driver-write-echo-mismatch|"
                  "CHANNEL=line1|DEVICE=d1|SENT=address 100 value 5 "
                  "quantity 1|ECHO=address 101 value 5 quantity 1|COUNT=2",
                  "write echo mismatch|MESSAGE_ID=driver-write-echo-mismatch|"
                  "CHANNEL=line1|DEVICE=d2|COUNT=3"}));
}

TEST_F(Logged, AStaleFrameNamesTheExpectedAndTheReceivedUnit) {
    // DI 11.3 (0.26, D-288): the last dropped frame's units and the
    // count; without a received unit (a TCP answer of an older
    // transaction) RECEIVED_UNIT is left out. (The summary, without
    // details, is StaleFramesAreLimitedPerDevice's.)
    constexpr std::uint32_t EXPECTED = 1;
    constexpr std::uint32_t RECEIVED = 2;
    constexpr std::uint64_t TWICE = 2;
    ASSERT_TRUE(start());
    EventRecord other_unit;
    other_unit.count = TWICE;
    other_unit.has_details = true;
    other_unit.expected_unit = EXPECTED;
    other_unit.received_unit = RECEIVED;
    log().add(0, DeviceEvent::STALE_FRAME, other_unit, 0, WALL);
    EventRecord older;
    older.count = 1;
    older.has_details = true;
    older.expected_unit = EXPECTED;
    log().add(1, DeviceEvent::STALE_FRAME, older, 0, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "stale frame dropped|MESSAGE_ID=driver-stale-frame|"
                  "CHANNEL=line1|DEVICE=d1|EXPECTED_UNIT=1|RECEIVED_UNIT=2|"
                  "COUNT=2",
                  "stale frame dropped|MESSAGE_ID=driver-stale-frame|"
                  "CHANNEL=line1|DEVICE=d2|EXPECTED_UNIT=1|COUNT=1"}));
}

TEST_F(Logged, StaleFramesAreLimitedPerDevice) {
    // The per-device limit of 11.3 (D-148): a second record of d1 in the
    // period is held and summed into a summary at its end, while d2's
    // first one goes at once.
    ASSERT_TRUE(start());
    EventRecord stale;
    stale.count = 1;
    stale.has_details = true;
    stale.expected_unit = 1;
    stale.received_unit = 2;
    log().add(0, DeviceEvent::STALE_FRAME, stale, 0, WALL);
    log().add(0, DeviceEvent::STALE_FRAME, stale, 1, WALL);
    log().add(1, DeviceEvent::STALE_FRAME, stale, 2, WALL);
    log().due(PERIOD - 1, WALL);
    EXPECT_EQ(lines().size(), 2U);
    log().due(PERIOD, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "stale frame dropped|MESSAGE_ID=driver-stale-frame|"
                  "CHANNEL=line1|DEVICE=d1|EXPECTED_UNIT=1|RECEIVED_UNIT=2|"
                  "COUNT=1",
                  "stale frame dropped|MESSAGE_ID=driver-stale-frame|"
                  "CHANNEL=line1|DEVICE=d2|EXPECTED_UNIT=1|RECEIVED_UNIT=2|"
                  "COUNT=1",
                  "stale frame dropped|MESSAGE_ID=driver-stale-frame|"
                  "CHANNEL=line1|DEVICE=d1|COUNT=1"}));
}

// `driver-device-exception` of DEVICE, CODE and COUNT on line1 (DI 0.28).
std::string exception_line(std::string_view device, std::string_view code,
                           std::uint64_t count) {
    return "exception answered|MESSAGE_ID=driver-device-exception|"
           "CHANNEL=line1|DEVICE=" +
           std::string(device) + "|CODE=" + std::string(code) +
           "|COUNT=" + std::to_string(count);
}

TEST_F(Logged, AnExceptionAnswerIsLoggedWithItsCodeAtOnce) {
    // DI 11.3 (0.28, D-306): the first answers of a code go at once, with
    // the code in two upper-case hex digits and the answers taken together.
    constexpr std::uint16_t SERVER_FAILURE = 0x04;
    constexpr std::uint16_t NO_PATH = 0x0A;
    constexpr std::uint64_t THRICE = 3;
    ASSERT_TRUE(start(CAPACITY, NO_BOUND));
    log().add_exceptions(0, {.code = SERVER_FAILURE, .count = THRICE}, 0, WALL);
    log().add_exceptions(1, {.code = NO_PATH, .count = 1}, 0, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{exception_line("d1", "04", THRICE),
                                        exception_line("d2", "0A", 1)}));
}

TEST_F(Logged, ExceptionsAreLimitedPerDeviceAndCode) {
    // The limit of 11.3 per device and code (D-306): d1's second 04 in the
    // period is held for the summary at its end, which names the code too;
    // d1's 06 and d2's 04, another key each, go at once.
    constexpr std::uint16_t SERVER_FAILURE = 0x04;
    constexpr std::uint16_t BUSY = 0x06;
    ASSERT_TRUE(start(CAPACITY, NO_BOUND));
    log().add_exceptions(0, {.code = SERVER_FAILURE, .count = 1}, 0, WALL);
    log().add_exceptions(0, {.code = SERVER_FAILURE, .count = 2}, 1, WALL);
    log().add_exceptions(0, {.code = BUSY, .count = 1}, 2, WALL);
    log().add_exceptions(1, {.code = SERVER_FAILURE, .count = 1}, 3, WALL);
    log().due(PERIOD - 1, WALL);
    EXPECT_EQ(lines().size(), 3U);
    log().due(PERIOD, WALL);
    EXPECT_EQ(
        lines(),
        (std::vector<std::string>{
            exception_line("d1", "04", 1), exception_line("d1", "06", 1),
            exception_line("d2", "04", 1), exception_line("d1", "04", 2)}));
}

TEST_F(Logged, CodesOutsideOneToElevenShareALimitNamingTheLatest) {
    // A code outside 01 to 0B has the device's one shared limit (D-306):
    // its record names it, and the summary the latest such code; a code
    // above FF has four digits.
    constexpr std::uint16_t FIRST = 0x80;
    constexpr std::uint16_t LATEST = 0x1234;
    constexpr std::uint16_t LISTED = 0x0B;
    ASSERT_TRUE(start(CAPACITY, NO_BOUND));
    log().add_exceptions(0, {.code = FIRST, .count = 1}, 0, WALL);
    log().add_exceptions(0, {.code = LATEST, .count = 1}, 1, WALL);
    log().add_exceptions(0, {.code = LISTED, .count = 1}, 2, WALL);
    log().due(PERIOD, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{exception_line("d1", "80", 1),
                                        exception_line("d1", "0B", 1),
                                        exception_line("d1", "1234", 1)}));
}

// The exception slots of `device`: codes 01 to 0B and one other (D-306).
std::vector<std::uint16_t> every_slots_code() {
    constexpr std::uint16_t OTHER = 0x80;
    std::vector<std::uint16_t> codes{OTHER};
    for (std::uint16_t code = 1; code < EXCEPTION_SLOTS; ++code) {
        codes.push_back(code);
    }
    return codes;
}

// The CODE of `code` in a record.
std::string code_text(std::uint16_t code) {
    constexpr std::string_view HEX = "0123456789ABCDEF";
    constexpr unsigned NIBBLE = 0xF;
    constexpr unsigned BITS = 4;
    return {HEX.at((code >> BITS) & NIBBLE), HEX.at(code & NIBBLE)};
}

// True if a line of `got` is `driver-device-exception` of `device`, `code`.
bool names(const std::vector<std::string>& got, std::string_view device,
           std::uint16_t code) {
    const std::string key =
        "|DEVICE=" + std::string(device) + "|CODE=" + code_text(code) + "|";
    return std::any_of(got.begin(), got.end(), [&](const std::string& line) {
        return line.find("driver-device-exception") != std::string::npos &&
               line.find(key) != std::string::npos;
    });
}

// The codes of `codes` that no `driver-device-exception` line of `got`
// names for `device`.
std::vector<std::uint16_t> unnamed(const std::vector<std::string>& got,
                                   std::string_view device,
                                   const std::vector<std::uint16_t>& codes) {
    std::vector<std::uint16_t> out;
    std::copy_if(codes.begin(), codes.end(), std::back_inserter(out),
                 [&](std::uint16_t code) { return !names(got, device, code); });
    return out;
}

void Logged::answer_every_slot_twice(std::size_t device) {
    for (std::int64_t at = 0; at < 2; ++at) {
        for (const std::uint16_t code : every_slots_code()) {
            log().add_exceptions(device, {.code = code, .count = 1}, at, WALL);
        }
    }
}

std::size_t Logged::most_in_a_period(std::int64_t periods) {
    std::size_t most = 0;
    std::size_t before = lines().size();
    for (std::int64_t period = 1; period <= periods; ++period) {
        log().due(period * PERIOD, WALL);
        const std::size_t now = lines().size();
        most = std::max(most, now - before);
        before = now;
    }
    return most;
}

TEST_F(Logged, TheChannelBoundsItsExceptionRecordsPerPeriod) {
    // The channel's bound (11.3, D-306): every code of both devices answers
    // twice in one period; at most EXCEPTION_RECORDS_PER_PERIOD records go
    // in it and in each later period, every slot reports, and the summaries
    // of the periods that follow carry every answer, none lost.
    constexpr std::size_t ROOM = 64;
    constexpr std::int64_t PERIODS = 30;
    ASSERT_TRUE(start(ROOM));
    const std::vector<std::uint16_t> codes = every_slots_code();
    answer_every_slot_twice(0);
    answer_every_slot_twice(1);
    EXPECT_EQ(lines().size(), EXCEPTION_RECORDS_PER_PERIOD);
    EXPECT_EQ(most_in_a_period(PERIODS), EXCEPTION_RECORDS_PER_PERIOD);
    EXPECT_TRUE(log().flush(WALL, false));
    const std::vector<std::string> got = lines();
    // One line per key, the summary of both answers, but for the first key:
    // its record and then the summary of its second answer.
    EXPECT_EQ(got.size(), 2 * codes.size() + 1);
    EXPECT_TRUE(unnamed(got, "d1", codes).empty());
    EXPECT_TRUE(unnamed(got, "d2", codes).empty());
    EXPECT_EQ(count_of(got, "driver-device-exception", "d1"), 2 * codes.size());
    EXPECT_EQ(count_of(got, "driver-device-exception", "d2"), 2 * codes.size());
}

TEST_F(Logged, AnExceptionEveryPeriodKeepsNoOtherSummaryOut) {
    // D-306: d1 answers a code of the shared slot, the first of the order,
    // once at the start of every period, its limit idle each time; the
    // summaries of d2's codes, held by the bound, still go, the oldest
    // first, and d1's new answer waits for the room behind them.
    constexpr std::uint16_t OTHER = 0x80;
    constexpr std::int64_t PERIODS = 30;
    ASSERT_TRUE(start());
    answer_every_slot_twice(1);
    for (std::int64_t period = 1; period <= PERIODS; ++period) {
        log().add_exceptions(0, {.code = OTHER, .count = 1}, period * PERIOD,
                             WALL);
        log().due(period * PERIOD, WALL);
    }
    EXPECT_EQ(unnamed(lines(), "d2", every_slots_code()),
              std::vector<std::uint16_t>{});
}

TEST_F(Logged, HeldExceptionsGoAsOneRecordPerChannelAtTheStop) {
    // D-306: at the stop, the channel's held exception summaries, 24 slots
    // of two devices here, go as one record with their answers summed, so
    // that a stop of many channels cannot pass journald's limit. Every code
    // of both devices answered twice; one record went at once.
    constexpr std::size_t ROOM = 64;
    ASSERT_TRUE(start(ROOM));
    answer_every_slot_twice(0);
    answer_every_slot_twice(1);
    const std::size_t before = lines().size();
    ASSERT_EQ(before, EXCEPTION_RECORDS_PER_PERIOD);
    EXPECT_TRUE(log().flush(WALL, false));
    const std::vector<std::string> got = lines();
    // Two answers of each code of two devices.
    const std::size_t answers = every_slots_code().size() * 2 * 2;
    EXPECT_EQ(std::vector<std::string>(got.begin() + 1, got.end()),
              std::vector<std::string>{
                  "exceptions answered, held at the stop|"
                  "MESSAGE_ID=driver-device-exception|CHANNEL=line1|"
                  "DEVICES=2|CODES=12|COUNT=" +
                  std::to_string(answers - 1)});
}

TEST_F(Logged, TheStopsExceptionRecordWaitsForRoom) {
    // D-306: the stop's one exception record that a full queue refuses
    // waits for room, its sum kept, and nothing is dropped.
    constexpr std::uint16_t SERVER_FAILURE = 0x04;
    constexpr std::uint16_t BUSY = 0x06;
    ASSERT_TRUE(start(1));
    log().add_exceptions(0, {.code = SERVER_FAILURE, .count = 1}, 0, WALL);
    (void)lines();
    log().add_exceptions(0, {.code = SERVER_FAILURE, .count = 2}, 1, WALL);
    log().add_exceptions(1, {.code = BUSY, .count = 3}, 1, WALL);
    ASSERT_TRUE(hold());
    EventRecord restart;
    restart.count = 1;
    log().add(0, DeviceEvent::RESTART, restart, 1, WALL);  // fills the queue
    const bool waits = !log().flush(WALL, false) && !log().flush(WALL, false) &&
                       queue().dropped() == 0;
    release();
    (void)lines();
    const bool done = log().flush(WALL, false);
    EXPECT_TRUE(waits);
    EXPECT_TRUE(done);
    const std::vector<std::string> got = lines();
    ASSERT_FALSE(got.empty());
    EXPECT_EQ(got.back(),
              "exceptions answered, held at the stop|"
              "MESSAGE_ID=driver-device-exception|CHANNEL=line1|"
              "DEVICES=2|CODES=2|COUNT=5");
}

TEST_F(Logged, TheExceptionRecordFitsTheFieldLimit) {
    // D-15: MESSAGE_ID, CHANNEL, DEVICE, CODE and COUNT, five of
    // LOG_MAX_FIELDS, the record and its summary alike, nothing dropped.
    constexpr std::uint16_t CODE = 0xFFFF;
    ASSERT_TRUE(start());
    log().add_exceptions(0, {.code = CODE, .count = 1}, 0, WALL);
    log().add_exceptions(0, {.code = CODE, .count = 1}, 1, WALL);
    log().due(PERIOD, WALL);
    const std::vector<std::string> got = lines();
    ASSERT_EQ(got.size(), 2U);
    for (const std::string& line : got) {
        EXPECT_LE(
            static_cast<std::size_t>(std::count(line.begin(), line.end(), '|')),
            LOG_MAX_FIELDS)
            << line;
        EXPECT_EQ(line, exception_line("d1", "FFFF", 1));
    }
}

TEST(EventLog, EachCodeHasItsExceptionSlot) {
    // Codes 01 to 0B each their own; every other code, slot 0 (D-306).
    EXPECT_EQ(exception_slot(0x01), 1U);
    EXPECT_EQ(exception_slot(0x04), 4U);
    EXPECT_EQ(exception_slot(0x0B), 11U);
    EXPECT_EQ(exception_slot(0x0C), 0U);
    EXPECT_EQ(exception_slot(0xFF), 0U);
}

TEST_F(Logged, TheChannelRecordsOfTheConnection) {
    ASSERT_TRUE(start());
    EventRecord lost;
    lost.count = 1;
    lost.has_details = true;
    lost.reason = static_cast<std::uint8_t>(CloseReason::TIMEOUTS);
    log().add_channel(ChannelEvent::LOST, lost, 0, WALL);
    EventRecord refused;
    refused.count = 2;
    refused.has_details = true;
    refused.reason = static_cast<std::uint8_t>(CloseReason::TIMED_OUT);
    log().add_channel(ChannelEvent::REFUSED, refused, 0, WALL);
    EventRecord closed = lost;
    closed.reason = static_cast<std::uint8_t>(CloseReason::BROKEN);
    log().add_channel(ChannelEvent::CLOSED, closed, 0, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "connection lost|MESSAGE_ID=driver-connection-lost|CHANNEL="
                  "line1|REASON=time-outs|COUNT=1",
                  "connect failed|MESSAGE_ID=driver-connection-refused|"
                  "CHANNEL=line1|REASON=timed out|COUNT=2",
                  "connection closed by the driver|MESSAGE_ID=driver-"
                  "connection-closed|CHANNEL=line1|REASON=broken answer|"
                  "COUNT=1"}));
}

// A channel's records are limited per kind for the channel: the first at
// once, the rest in one summary after the period, without the reason.
TEST_F(Logged, AChannelsRecordsAreLimitedPerKind) {
    ASSERT_TRUE(start());
    EventRecord refused;
    refused.count = 1;
    refused.has_details = true;
    refused.reason = static_cast<std::uint8_t>(CloseReason::REFUSED);
    log().add_channel(ChannelEvent::REFUSED, refused, 0, WALL);
    log().add_channel(ChannelEvent::REFUSED, refused, 1, WALL);
    log().add_channel(ChannelEvent::REFUSED, refused, 2, WALL);
    EventRecord lost = refused;
    lost.reason = static_cast<std::uint8_t>(CloseReason::PEER);
    log().add_channel(ChannelEvent::LOST, lost, 1, WALL);  // its own kind
    log().due(PERIOD, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "connect failed|MESSAGE_ID=driver-connection-refused|"
                  "CHANNEL=line1|REASON=refused|COUNT=1",
                  "connection lost|MESSAGE_ID=driver-connection-lost|CHANNEL="
                  "line1|REASON=peer|COUNT=1",
                  "connect failed|MESSAGE_ID=driver-connection-refused|"
                  "CHANNEL=line1|COUNT=2"}));
}

// PR 188 review: a channel's record that the full queue refuses gives its
// count to the next summary, as a device's does.
TEST_F(Logged, ARefusedChannelRecordsCountGoesInTheNextSummary) {
    ASSERT_TRUE(start(1));
    ASSERT_TRUE(hold());
    EventRecord lost;
    lost.count = 1;
    lost.has_details = true;
    log().add(0, DeviceEvent::RESTART, lost, 0, WALL);     // takes the room
    log().add_channel(ChannelEvent::LOST, lost, 0, WALL);  // refused
    release();
    EXPECT_EQ(queue().dropped(), 1U);
    (void)lines();  // room again
    log().due(PERIOD, WALL);
    const std::vector<std::string> got = lines();
    EXPECT_NE(std::find(got.begin(), got.end(),
                        "connection lost|MESSAGE_ID=driver-connection-lost|"
                        "CHANNEL=line1|COUNT=1"),
              got.end());
}

// A serial port's open, with `rs485` read at it (DI 11.3, 0.27).
EventRecord serial_open(const Rs485& rs485) {
    EventRecord record;
    record.count = 1;
    record.has_details = true;
    record.rs485 = rs485;
    return record;
}

// The port of the serial records below.
constexpr std::string_view PORT = "/dev/ttyS1";

constexpr std::string_view OPENED =
    "serial port opened|MESSAGE_ID=driver-serial-rs485|CHANNEL=line1|"
    "PORT=/dev/ttyS1|";

// The fields of each state of RS-485 mode, through the mapping of a
// TIOCGRS485 request (the seam a pseudo-terminal cannot report through):
// on with RTS's levels and the delays, off, not supported with the errno's
// text, a request that failed otherwise with its errno named (EIO) or,
// one the table does not name, as "errno <n>", and a transport that read
// nothing. Each open in a period of its own, so that each is a record.
TEST_F(Logged, ASerialOpenGivesItsRs485SettingsInEachState) {
    ASSERT_TRUE(start());
    constexpr std::uint32_t RTS_ON_SEND = 1U << 1U;
    constexpr std::uint32_t ENABLED = 1U << 0U;
    constexpr int UNNAMED = 999;  // no errno the table names
    const std::vector<Rs485> opens{
        rs485_of(true, 0, ENABLED | RTS_ON_SEND, 2, 3),
        rs485_of(true, 0, 0, 0, 0),
        rs485_of(false, ENOTTY, 0, 0, 0),
        rs485_of(false, EIO, 0, 0, 0),
        rs485_of(false, UNNAMED, 0, 0, 0),
        Rs485{}};
    // Each open in a period of its own, two periods apart.
    std::int64_t now = 0;
    for (const Rs485& rs485 : opens) {
        log().add_channel(ChannelEvent::SERIAL_OPENED, serial_open(rs485), now,
                          WALL, PORT);
        now += 2 * PERIOD;
    }
    const std::string opened(OPENED);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  opened + "RS485=on|RTS_ON_SEND=1|RTS_AFTER_SEND=0|"
                           "DELAYS=before 2 ms, after 3 ms|COUNT=1",
                  opened + "RS485=off|COUNT=1",
                  opened + "RS485=not supported|ERRNO=ENOTTY: inappropriate "
                           "ioctl for device|COUNT=1",
                  opened + "RS485=unknown|ERRNO=EIO: input/output error|"
                           "COUNT=1",
                  opened + "RS485=unknown|ERRNO=errno 999|COUNT=1",
                  opened + "RS485=not read|COUNT=1"}));
}

// Under the rate limit, the one record whose summary carries fields: a
// quick reopen, twice, gives at the period's end a summary of COUNT 2
// with the latest open's settings, so that a changed setting shows within
// the period.
TEST_F(Logged, QuickReopensGiveASummaryWithTheLatestOpensSettings) {
    ASSERT_TRUE(start());
    const Rs485 first{
        .state = Rs485::State::ON, .delay_before_ms = 2, .delay_after_ms = 3};
    const Rs485 latest{.state = Rs485::State::ON,
                       .rts_after_send = true,
                       .delay_before_ms = 5,
                       .delay_after_ms = 6};
    log().add_channel(ChannelEvent::SERIAL_OPENED, serial_open(first), 0, WALL,
                      PORT);
    log().add_channel(ChannelEvent::SERIAL_OPENED,
                      serial_open(Rs485{.state = Rs485::State::OFF}), 1, WALL,
                      PORT);
    log().add_channel(ChannelEvent::SERIAL_OPENED, serial_open(latest), 2, WALL,
                      PORT);
    log().due(PERIOD, WALL);
    const std::string opened(OPENED);
    EXPECT_EQ(lines(), (std::vector<std::string>{
                           opened + "RS485=on|RTS_ON_SEND=0|RTS_AFTER_SEND=0|"
                                    "DELAYS=before 2 ms, after 3 ms|COUNT=1",
                           opened + "RS485=on|RTS_ON_SEND=0|RTS_AFTER_SEND=1|"
                                    "DELAYS=before 5 ms, after 6 ms|COUNT=2"}));
}

// `line` (the message, then one `|KEY=value` per field) has exactly
// LOG_MAX_FIELDS fields, the delays at their largest, and COUNT last:
// nothing was dropped.
::testing::AssertionResult fills_the_field_limit(const std::string& line) {
    const auto fields =
        static_cast<std::size_t>(std::count(line.begin(), line.end(), '|'));
    if (fields != LOG_MAX_FIELDS ||
        line.find("|DELAYS=before 4294967295 ms, after 4294967295 ms|") ==
            std::string::npos ||
        line.rfind("|COUNT=") == std::string::npos) {
        return ::testing::AssertionFailure() << fields << " fields: " << line;
    }
    return ::testing::AssertionSuccess();
}

// The record with RS-485 on, and its summary, are the longest: each fits
// LOG_MAX_FIELDS with nothing dropped, COUNT last, the delays at their
// largest (the lead's correction on #106, D-15).
TEST_F(Logged, TheLongestSerialRecordAndItsSummaryFitTheFieldLimit) {
    ASSERT_TRUE(start());
    constexpr std::uint32_t LARGEST = 4'294'967'295U;
    const Rs485 rs485_on{.state = Rs485::State::ON,
                         .rts_on_send = true,
                         .rts_after_send = true,
                         .delay_before_ms = LARGEST,
                         .delay_after_ms = LARGEST};
    log().add_channel(ChannelEvent::SERIAL_OPENED, serial_open(rs485_on), 0,
                      WALL, PORT);
    log().add_channel(ChannelEvent::SERIAL_OPENED, serial_open(rs485_on), 1,
                      WALL, PORT);
    log().due(PERIOD, WALL);
    const std::vector<std::string> got = lines();
    ASSERT_EQ(got.size(), 2U);
    EXPECT_TRUE(fills_the_field_limit(got.front()));
    EXPECT_TRUE(fills_the_field_limit(got.back()));
}

// A port's path of SERIAL_PATH_MAX_BYTES is longer than a field: PORT is
// cut to LOG_MAX_VALUE_BYTES, and the message names it whole (D-207 S1);
// the record and its summary alike. A path that fits a field is not in the
// message (above).
TEST_F(Logged, ALongPortPathIsNamedWholeInTheMessage) {
    ASSERT_TRUE(start());
    const std::string longest =
        "/dev/" + std::string(SERIAL_PATH_MAX_BYTES - 5, 'p');
    ASSERT_EQ(longest.size(), SERIAL_PATH_MAX_BYTES);
    const Rs485 rs485_off{.state = Rs485::State::OFF};
    log().add_channel(ChannelEvent::SERIAL_OPENED, serial_open(rs485_off), 0,
                      WALL, longest);
    log().add_channel(ChannelEvent::SERIAL_OPENED, serial_open(rs485_off), 1,
                      WALL, longest);
    log().due(PERIOD, WALL);
    const std::string expected =
        "serial port opened: " + longest +
        "|MESSAGE_ID=driver-serial-rs485|CHANNEL=line1|PORT=" +
        longest.substr(0, LOG_MAX_VALUE_BYTES) + "|RS485=off|COUNT=";
    // The record of the first open, and the summary of the one held.
    EXPECT_EQ(lines(),
              (std::vector<std::string>{expected + "1", expected + "1"}));
}

TEST(EventLog, TheLikelyErrnosOfARs485RequestAreNamed) {
    EXPECT_EQ(rs485_errno_name(ENODEV), "ENODEV: no such device");
    EXPECT_EQ(rs485_errno_name(EACCES), "EACCES: permission denied");
    EXPECT_EQ(rs485_errno_name(0), "");
}

// A setting changed by the next open (a replugged adapter, RS-485 now
// off) shows in the next summary.
TEST_F(Logged, AChangedSettingShowsInTheNextSummary) {
    ASSERT_TRUE(start());
    log().add_channel(ChannelEvent::SERIAL_OPENED,
                      serial_open(Rs485{.state = Rs485::State::ON}), 0, WALL,
                      PORT);
    log().add_channel(ChannelEvent::SERIAL_OPENED,
                      serial_open(Rs485{.state = Rs485::State::OFF}), 1, WALL,
                      PORT);
    log().due(PERIOD, WALL);
    const std::vector<std::string> got = lines();
    ASSERT_EQ(got.size(), 2U);
    EXPECT_EQ(got.back(), std::string(OPENED) + "RS485=off|COUNT=1");
}

TEST(EventLog, EveryCloseReasonHasItsText) {
    EXPECT_EQ(close_reason_text(CloseReason::PEER), "peer");
    EXPECT_EQ(close_reason_text(CloseReason::TIMEOUTS), "time-outs");
    EXPECT_EQ(close_reason_text(CloseReason::NOT_RESUMED), "not resumed");
    EXPECT_EQ(close_reason_text(CloseReason::PARTIAL), "partial frame");
    EXPECT_EQ(close_reason_text(CloseReason::WRITE_TIMEOUT), "write time-out");
    EXPECT_EQ(close_reason_text(CloseReason::BROKEN), "broken answer");
    EXPECT_EQ(close_reason_text(CloseReason::SIDE_EFFECT), "side-effect read");
    EXPECT_EQ(close_reason_text(CloseReason::REFUSED), "refused");
    EXPECT_EQ(close_reason_text(CloseReason::TIMED_OUT), "timed out");
    EXPECT_EQ(close_reason_text(CloseReason::UNREACHABLE), "unreachable");
    EXPECT_EQ(close_reason_text(CloseReason::OPEN_FAILED), "open failed");
    EXPECT_EQ(close_reason_text(CloseReason::RECONFIGURED), "reconfigured");
    EXPECT_EQ(close_reason_text(CloseReason::NO_ACCESS),
              "no access (install option SCADA_SERIAL_GROUP)");
}

TEST(EventLog, AnEventOfNoDeviceOrNoQueueIsIgnored) {
    const CompiledChannel channel = two_devices();
    EventLog without(channel, nullptr, PERIOD);
    without.add(0, DeviceEvent::MISMATCH, mismatch(1, "8"), 0, WALL);
    EXPECT_TRUE(without.flush(WALL, false));
    EXPECT_EQ(reason_text(static_cast<std::uint8_t>(MismatchReason::ABSENT)),
              "absent");
    EXPECT_EQ(
        reason_text(static_cast<std::uint8_t>(MismatchReason::UNREADABLE)),
        "unreadable");
    EXPECT_EQ(reason_text(99), "unknown");
}

}  // namespace
}  // namespace scada::driver::detail
