// A worker's log of its devices' identity and restart events (driver
// interface contract 11.3; D-147, D-148): the records, their rate limit,
// the summaries and the stop's flush, through a real Logger and LogQueue.

#include "../src/event_log.h"

#include "channel_builder.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/exchange.h"
#include "scada/driver/identity_run.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {
namespace {

using test::make_channel;
using test::PointSpec;
using test::TestProtocol;

constexpr std::int64_t PERIOD = 10;
constexpr std::int64_t WALL = 1'000;

// The fields a record that waited gains (D-314): its latest event's wall
// time, and its first's when it stands for more than one; WALL is 1 µs.
std::string held(std::uint64_t count) {
    return count > 1 ? "|LAST_TIME_US=1|FIRST_TIME_US=1" : "|LAST_TIME_US=1";
}

// The same in a message, for a record whose fields are taken.
std::string held_message(std::uint64_t count) {
    return count > 1 ? " (first at 1 us, last at 1 us)" : " (last at 1 us)";
}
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
    // A budget of one record per period, the least a channel gets (D-314).
    static constexpr std::size_t ONE = 1;
    // No channel budget in the way, for the tests of the limit per kind and
    // key.
    static constexpr std::size_t NO_BOUND =
        std::numeric_limits<std::size_t>::max();
    bool start(std::size_t capacity = CAPACITY,
               std::size_t budget = PROCESS_RECORDS_PER_PERIOD) {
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
        log_ = std::make_unique<EventLog>(channel_, queue_, PERIOD, budget);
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
    // See its definition: a reload into a full queue.
    std::optional<EventLog> reload_into_full_queue();
    // Every exception slot of `device` answers `count` times at `now_ns`.
    void answer_every_slot(std::size_t device, std::uint64_t count,
                           std::int64_t now_ns);
    // Every kind of record but the text bound's (which has no COUNT), of
    // both devices and the channel, twice, at 0 and 1 (D-314).
    void every_kind_twice();
    // The COUNTs of the records logged at each `due` at the start of the
    // `periods` periods after the first, one list per period.
    std::vector<std::vector<std::uint64_t>> counts_per_period(
        std::int64_t periods);
    [[nodiscard]] const CompiledChannel& two_devices_channel() const {
        return channel_;
    }
    [[nodiscard]] const std::shared_ptr<LogQueue>& queue_ptr() const {
        return queue_;
    }
    // Another log of the same channel into the same queue (a reload's).
    std::unique_ptr<EventLog> another_log(std::size_t budget) {
        return std::make_unique<EventLog>(channel_, queue_, PERIOD, budget);
    }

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
                           "mismatch|CHANNEL=line1|DEVICE=d1|COUNT=5" +
                               held(5)}));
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

TEST_F(Logged, TheStopFoldsEveryHeldCountIntoOneRecord) {
    // D-314: at the stop, what is held goes as one `driver-held-at-stop`
    // record for the channel; nothing held any more after it.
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
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "device restart|MESSAGE_ID=driver-device-restart|"
                  "CHANNEL=line1|DEVICE=d2|COUNT=1",
                  "records held at the stop: device restart|"
                  "MESSAGE_ID=driver-held-at-stop|CHANNEL=line1|REASON=stop|"
                  "KINDS=1|DEVICES=1|RECORDS=1|COUNT=2|EXCEPTIONS=0"}));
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

// The restart counts of d1 and d2 in `lines`.
std::array<std::uint64_t, 2> restarts_of(
    const std::vector<std::string>& lines) {
    return {count_of(lines, "driver-device-restart", "d1"),
            count_of(lines, "driver-device-restart", "d2")};
}

TEST_F(Logged, AFullQueueKeepsTheRecordsWaiting) {
    // D-314: while the queue is full, the records wait in the limit,
    // counted, and none is dropped; they go when it has room.
    if (!start(1) || !hold()) {
        FAIL() << "no logger";
    }
    EventRecord restart;
    restart.count = 1;
    constexpr int ROUNDS = 5;
    for (int round = 0; round < ROUNDS; ++round) {
        log().add(0, DeviceEvent::RESTART, restart, round, WALL);
        log().add(1, DeviceEvent::RESTART, restart, round, WALL);
    }
    EXPECT_EQ(queue().dropped(), 0U);
    release();
    for (std::int64_t look = 0; look < 4; ++look) {
        (void)lines();
        log().due(PERIOD * (look + 1), WALL);
    }
    EXPECT_EQ(restarts_of(lines()),
              (std::array<std::uint64_t, 2>{ROUNDS, ROUNDS}));
    EXPECT_EQ(logger().dropped(), 0U);
}
// PR 182 M2: a record the full queue refused gives its count to the next
// summary, so that the counts add up to the events.
TEST_F(Logged, AFirstRecordTheFullQueueCannotTakeGoesLaterAsOne) {
    // D-314: a first record with no room in the queue waits as a first
    // record, its events joined, and goes at the next look with room: not
    // dropped, not a period later.
    if (!start(1) || !hold()) {
        FAIL() << "no logger";
    }
    EventRecord restart;
    restart.count = 1;
    log().add(0, DeviceEvent::RESTART, restart, 0, WALL);  // takes the room
    restart.count = 2;
    log().add(1, DeviceEvent::RESTART, restart, 0, WALL);  // waits
    log().add(1, DeviceEvent::RESTART, restart, 1, WALL);  // joins it
    EXPECT_EQ(queue().dropped(), 0U);
    release();
    EXPECT_EQ(count_of(lines(), "driver-device-restart", "d2"), 0U);
    log().due(2, WALL);
    const std::vector<std::string> got = lines();
    EXPECT_EQ(count_of(got, "driver-device-restart", "d1"), 1U);
    EXPECT_EQ(got.back(),
              "device restart|MESSAGE_ID=driver-device-restart|CHANNEL=line1|"
              "DEVICE=d2|COUNT=4" +
                  held(4));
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
    if (!hold()) {
        return false;
    }
    // d1's demotion fills the queue of 1.
    log().add(0, DeviceEvent::DEMOTED, restart, 2, WALL);
    return queue().full();
}

// The COUNT of the stop's `driver-held-at-stop` records in `lines`.
std::uint64_t held_at_stop(const std::vector<std::string>& lines) {
    std::uint64_t sum = 0;
    for (const std::string& line : lines) {
        const std::size_t count = line.find("|COUNT=");
        if (line.find("driver-held-at-stop") != std::string::npos &&
            count != std::string::npos) {
            sum += std::stoull(
                line.substr(count + std::string_view("|COUNT=").size()));
        }
    }
    return sum;
}

// The stop's flush logs while there is room and says when it must wait.
TEST_F(Logged, TheStopsFlushWaitsForRoom) {
    ASSERT_TRUE(held_with_one_each());
    // The stop's record waits for room, and nothing is dropped.
    const bool waits = !log().flush(WALL, false) && !log().flush(WALL, false) &&
                       queue().dropped() == 0;
    release();
    (void)lines();
    const bool done = log().flush(WALL, false);
    EXPECT_TRUE(waits);
    EXPECT_TRUE(done);
    const std::vector<std::string> got = lines();
    EXPECT_EQ(restarts_of(got), (std::array<std::uint64_t, 2>{1, 1}));
    EXPECT_EQ(held_at_stop(got), 2U);
}

// Out of time, the last flush drops what does not fit, and counts it.
TEST_F(Logged, TheLastFlushDropsWhatDoesNotFit) {
    ASSERT_TRUE(held_with_one_each());
    const bool done = log().flush(WALL, true);
    release();
    // Nothing held any more.
    const bool empty = log().flush(WALL, false);
    EXPECT_TRUE(done && empty);
    EXPECT_EQ(held_at_stop(lines()), 0U);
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
    EXPECT_EQ(held_at_stop(lines()), 0U);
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
    EXPECT_EQ(held_at_stop(lines()), 2U);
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

TEST_F(Logged, ASampleOfAnotherKindNamesItsPointKindAndRawType) {
    // DI 5.1, 11.3 (D-376): noted once per device, so no COUNT; the point,
    // the sample's kind and the point's raw type. Without details, the
    // record names the device only.
    ASSERT_TRUE(start());
    EventRecord kind;
    kind.count = 1;
    kind.check = 0;
    kind.reason = static_cast<std::uint8_t>(RawKind::SIGNED);
    kind.has_details = true;
    log().add(0, DeviceEvent::SAMPLE_KIND, kind, 0, WALL);
    kind.has_details = false;
    log().add(1, DeviceEvent::SAMPLE_KIND, kind, 0, WALL);
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  "sample of another kind than the raw type|MESSAGE_ID="
                  "driver-sample-kind|CHANNEL=line1|DEVICE=d1|POINT=d1.p0|"
                  "KIND=signed|RAW_TYPE=unsigned",
                  "sample of another kind than the raw type|MESSAGE_ID="
                  "driver-sample-kind|CHANNEL=line1|DEVICE=d2"}));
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
                  "CHANNEL=line1|DEVICE=d1|COUNT=1" +
                      held(1)}));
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
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  exception_line("d1", "04", 1), exception_line("d1", "06", 1),
                  exception_line("d2", "04", 1),
                  exception_line("d1", "04", 2) + held(2)}));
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
              (std::vector<std::string>{
                  exception_line("d1", "80", 1), exception_line("d1", "0B", 1),
                  exception_line("d1", "1234", 1) + held(1)}));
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

void Logged::answer_every_slot(std::size_t device, std::uint64_t count,
                               std::int64_t now_ns) {
    for (const std::uint16_t code : every_slots_code()) {
        log().add_exceptions(device, {.code = code, .count = count}, now_ns,
                             WALL);
    }
}

void Logged::every_kind_twice() {
    EventRecord one;
    one.count = 1;
    for (std::int64_t now_ns = 0; now_ns < 2; ++now_ns) {
        for (std::size_t device = 0; device < 2; ++device) {
            for (std::size_t kind = 0; kind < DEVICE_EVENTS; ++kind) {
                // The two kinds noted once per device, with no COUNT
                // (D-238, D-376), are left out.
                if (static_cast<DeviceEvent>(kind) !=
                        DeviceEvent::TEXT_OVER_BOUND &&
                    static_cast<DeviceEvent>(kind) !=
                        DeviceEvent::SAMPLE_KIND) {
                    log().add(device, static_cast<DeviceEvent>(kind), one,
                              now_ns, WALL);
                }
            }
            for (const std::uint16_t code : every_slots_code()) {
                log().add_exceptions(device, {.code = code, .count = 1}, now_ns,
                                     WALL);
            }
        }
        for (const ChannelEvent kind :
             {ChannelEvent::LOST, ChannelEvent::REFUSED,
              ChannelEvent::CLOSED}) {
            log().add_channel(kind, one, now_ns, WALL);
        }
    }
}

// The COUNT of a record line, 0 if it has none.
std::uint64_t count_in(const std::string& line) {
    const std::size_t count = line.find("|COUNT=");
    if (count == std::string::npos) {
        return 0;
    }
    return std::stoull(line.substr(count + std::string_view("|COUNT=").size()));
}

std::vector<std::vector<std::uint64_t>> Logged::counts_per_period(
    std::int64_t periods) {
    std::vector<std::vector<std::uint64_t>> out;
    std::size_t before = lines().size();
    for (std::int64_t period = 1; period <= periods; ++period) {
        log().due(period * PERIOD, WALL);
        const std::vector<std::string> got = lines();
        std::vector<std::uint64_t> counts;
        for (std::size_t at = before; at < got.size(); ++at) {
            counts.push_back(count_in(got[at]));
        }
        out.push_back(counts);
        before = got.size();
    }
    return out;
}

// The kinds and keys that the record lines of `got` stand for: MESSAGE_ID,
// DEVICE and CODE.
std::set<std::string> keys_of(const std::vector<std::string>& got) {
    std::set<std::string> keys;
    for (const std::string& line : got) {
        std::string key;
        for (const std::string_view field :
             {"|MESSAGE_ID=", "|DEVICE=", "|CODE="}) {
            const std::size_t place = line.find(field);
            if (place != std::string::npos) {
                key += line.substr(place, line.find('|', place + 1) - place);
            }
        }
        keys.insert(key);
    }
    return keys;
}

// The most records any of `counts`' periods logged.
std::size_t most_in_a_period(
    const std::vector<std::vector<std::uint64_t>>& counts) {
    std::size_t most = 0;
    for (const std::vector<std::uint64_t>& period : counts) {
        most = std::max(most, period.size());
    }
    return most;
}

// The events the record lines of `got` carry; 0 if one is a stop record.
std::uint64_t events_in(const std::vector<std::string>& got) {
    std::uint64_t events = 0;
    for (const std::string& line : got) {
        if (line.find("driver-held-at-stop") != std::string::npos) {
            return 0;
        }
        events += count_in(line);
    }
    return events;
}

TEST_F(Logged, TheChannelsBudgetBoundsEveryKindPerPeriod) {
    // D-314: every kind of both devices and of the channel, 47 kinds and
    // keys, twice in one period, at a budget of 3: at most 3 records go in
    // each period, every key reports, and the records carry every event,
    // none lost.
    constexpr std::size_t ROOM = 64;
    constexpr std::size_t BUDGET = 3;
    constexpr std::size_t KEYS = 2 * (DEVICE_EVENTS - 2 + EXCEPTION_SLOTS) + 3;
    constexpr std::int64_t PERIODS = 30;
    ASSERT_TRUE(start(ROOM, BUDGET));
    every_kind_twice();
    EXPECT_EQ(lines().size(), BUDGET);
    EXPECT_EQ(most_in_a_period(counts_per_period(PERIODS)), BUDGET);
    EXPECT_TRUE(log().flush(WALL, false));
    const std::vector<std::string> got = lines();
    EXPECT_EQ(keys_of(got).size(), KEYS);
    EXPECT_EQ(events_in(got), 2 * KEYS);  // and no stop record
}

TEST_F(Logged, AtABudgetOfOneTheClassesTakeTurnsWindowByWindow) {
    // D-314: with first records (COUNT 1) and summaries (COUNT 2) both
    // waiting, the windows go to the two classes in turn, so that neither
    // starves the other.
    constexpr std::size_t ROOM = 64;
    constexpr std::int64_t PERIODS = 24;
    ASSERT_TRUE(start(ROOM, NO_BOUND));
    answer_every_slot(1, 1, 0);
    answer_every_slot(1, 2, 1);
    log().set_budget(ONE);
    answer_every_slot(0, 1, 2);
    (void)lines();
    std::vector<std::uint64_t> order;
    for (const std::vector<std::uint64_t>& counts :
         counts_per_period(PERIODS)) {
        ASSERT_EQ(counts.size(), 1U);
        order.push_back(counts.front());
    }
    std::vector<std::uint64_t> expected;
    for (std::int64_t period = 0; period < PERIODS; ++period) {
        expected.push_back(period % 2 == 0 ? 2 : 1);
    }
    EXPECT_EQ(order, expected);
}

TEST_F(Logged, AtABudgetOfTwoEachClassHasHalf) {
    // D-314: at a budget of 2, each window gives one record to each class
    // while both wait.
    constexpr std::size_t ROOM = 64;
    constexpr std::size_t BUDGET = 2;
    constexpr std::int64_t PERIODS = 12;
    ASSERT_TRUE(start(ROOM, NO_BOUND));
    answer_every_slot(1, 1, 0);
    answer_every_slot(1, 2, 1);
    log().set_budget(BUDGET);
    answer_every_slot(0, 1, 2);
    (void)lines();
    for (std::vector<std::uint64_t> counts : counts_per_period(PERIODS)) {
        std::sort(counts.begin(), counts.end());
        EXPECT_EQ(counts, (std::vector<std::uint64_t>{1, 2}));
    }
}

TEST_F(Logged, AClassWithNothingWaitingLeavesItsShareToTheOther) {
    // D-314: only summaries wait: they take the whole budget, window after
    // window, the first records' share included.
    constexpr std::size_t ROOM = 64;
    constexpr std::size_t BUDGET = 4;
    ASSERT_TRUE(start(ROOM, NO_BOUND));
    answer_every_slot(1, 1, 0);
    answer_every_slot(1, 2, 1);
    log().set_budget(BUDGET);
    (void)lines();
    const std::vector<std::vector<std::uint64_t>> counts = counts_per_period(3);
    EXPECT_EQ(counts.at(0).size(), BUDGET);
    EXPECT_EQ(counts.at(1).size(), BUDGET);
    EXPECT_EQ(counts.at(2).size(), BUDGET);
}

TEST_F(Logged, OverTheBudgetNothingIsScanned) {
    // D-314: once a window's budget is spent, each look and each new event
    // costs one comparison: the limit is not scanned until the window ends.
    constexpr std::size_t ROOM = 64;
    constexpr std::int64_t LOOKS = 1000;
    constexpr std::int64_t SPREAD = 5;
    ASSERT_TRUE(start(ROOM, NO_BOUND));
    answer_every_slot(1, 1, 0);
    answer_every_slot(1, 2, 1);
    log().set_budget(ONE);
    answer_every_slot(0, 1, 2);
    log().due(PERIOD, WALL);  // the window's one record
    const std::uint64_t before = log().scans();
    for (std::int64_t look = 0; look < LOOKS; ++look) {
        const std::int64_t now = PERIOD + 1 + (look % SPREAD);
        log().due(now, WALL);
        log().add_exceptions(0, {.code = 1, .count = 1}, now, WALL);
    }
    EXPECT_EQ(log().scans(), before);
    log().due(2 * PERIOD, WALL);
    EXPECT_LE(log().scans(), before + 2);
}

TEST_F(Logged, AWaitingFirstRecordGivesItsLatestDetailsAndTimes) {
    // D-314: an identity mismatch that waits for the budget keeps the
    // latest details of the events that join it, and goes with
    // LAST_TIME_US as a field and the first time in its message, its
    // eight fields being taken.
    constexpr std::int64_t FIRST_AT = 5'000;
    constexpr std::int64_t LAST_AT = 9'000;
    ASSERT_TRUE(start(CAPACITY, ONE));
    EventRecord restart;
    restart.count = 1;
    log().add(1, DeviceEvent::RESTART, restart, 0, WALL);  // the window's one
    EventRecord first = mismatch(1, "8");
    first.time_ns = FIRST_AT;
    log().add(0, DeviceEvent::MISMATCH, first, 1, WALL);
    EventRecord latest = mismatch(1, "9");
    latest.time_ns = LAST_AT;
    log().add(0, DeviceEvent::MISMATCH, latest, 2, WALL);
    EXPECT_EQ(lines().size(), 1U);
    log().due(PERIOD, WALL);
    EXPECT_EQ(lines().back(),
              "identity mismatch (first at 5 us)|MESSAGE_ID=driver-identity-"
              "mismatch|CHANNEL=line1|DEVICE=d1|REASON=value|CHECK=0|VALUE=9|"
              "COUNT=2|LAST_TIME_US=9");
}

TEST_F(Logged, AWaitingRecordWithAFreeFieldGivesBothTimesAsFields) {
    // D-314: a record with fields free gives FIRST_TIME_US and
    // LAST_TIME_US as fields.
    constexpr std::int64_t FIRST_AT = 5'000;
    constexpr std::int64_t LAST_AT = 9'000;
    ASSERT_TRUE(start(CAPACITY, ONE));
    EventRecord one;
    one.count = 1;
    log().add(1, DeviceEvent::RESTART, one, 0, WALL);  // the window's one
    one.time_ns = FIRST_AT;
    log().add(0, DeviceEvent::DEMOTED, one, 1, WALL);
    one.time_ns = LAST_AT;
    log().add(0, DeviceEvent::DEMOTED, one, 2, WALL);
    log().due(PERIOD, WALL);
    EXPECT_EQ(lines().back(),
              "device demoted|MESSAGE_ID=driver-device-demoted|CHANNEL=line1|"
              "DEVICE=d1|COUNT=2|LAST_TIME_US=9|FIRST_TIME_US=5");
}

TEST_F(Logged, AReloadsLogGoesOnWithTheWindow) {
    // D-314: the log a reload swaps in takes the old one's window over: a
    // budget spent stays spent until the window ends, and a budget raised
    // lets the difference go at once.
    ASSERT_TRUE(start(CAPACITY, ONE));
    EventRecord one;
    one.count = 1;
    log().add(0, DeviceEvent::RESTART, one, 0, WALL);  // the window's one
    const std::unique_ptr<EventLog> next = another_log(ONE);
    next->carry_window(log());
    next->add(1, DeviceEvent::RESTART, one, 1, WALL);
    next->due(2, WALL);
    EXPECT_EQ(lines().size(), 1U);
    next->set_budget(2);
    next->due(3, WALL);
    EXPECT_EQ(count_of(lines(), "driver-device-restart", "d2"), 1U);
    next->add(1, DeviceEvent::DEMOTED, one, 4, WALL);
    constexpr std::int64_t LATER = 5;
    next->due(LATER, WALL);
    EXPECT_EQ(lines().size(), 2U);  // the raised budget spent too
    next->due(PERIOD, WALL);
    EXPECT_EQ(lines().size(), 3U);
}

TEST_F(Logged, AReloadsHandOverCarriesTheWindow) {
    // D-314: `swap_in_log`, a worker's hand-over of the log at a reload,
    // swaps the new log in with the old one's window: the window's spent
    // budget stays spent.
    ASSERT_TRUE(start(CAPACITY, ONE));
    EventRecord one;
    one.count = 1;
    std::optional<EventLog> current(std::in_place, two_devices_channel(),
                                    queue_ptr(), PERIOD, ONE);
    current->add(0, DeviceEvent::RESTART, one, 0, WALL);  // the window's one
    std::optional<EventLog> offered(std::in_place, two_devices_channel(),
                                    queue_ptr(), PERIOD, ONE);
    swap_in_log(current, offered, WALL);
    ASSERT_TRUE(current.has_value() && offered.has_value());
    current->add(1, DeviceEvent::RESTART, one, 1, WALL);
    current->due(2, WALL);
    EXPECT_EQ(lines().size(), 1U);
    current->due(PERIOD, WALL);
    EXPECT_EQ(lines().size(), 2U);
    std::optional<EventLog> none;
    swap_in_log(current, none, WALL);  // nothing offered: the log stays
    EXPECT_TRUE(current.has_value());
    EXPECT_FALSE(none.has_value());
}

TEST_F(Logged, AReloadFoldsWhatTheOldLogHoldsIntoOneRecord) {
    // D-314: at a live reload, the counts the old log still holds, a
    // summary and a waiting first record of two devices, go as one
    // `driver-held-at-stop` record with REASON reload, outside the budget,
    // their counts summed; nothing is lost with the old log.
    ASSERT_TRUE(start(CAPACITY, ONE));
    EventRecord one;
    one.count = 1;
    std::optional<EventLog> current(std::in_place, two_devices_channel(),
                                    queue_ptr(), PERIOD, ONE);
    current->add(0, DeviceEvent::RESTART, one, 0, WALL);  // the window's one
    one.count = 2;
    current->add(0, DeviceEvent::RESTART, one, 1, WALL);  // held, a summary
    one.count = 3;
    current->add(1, DeviceEvent::DEMOTED, one, 1, WALL);  // waits
    std::optional<EventLog> offered(std::in_place, two_devices_channel(),
                                    queue_ptr(), PERIOD, ONE);
    swap_in_log(current, offered, WALL);
    EXPECT_EQ(lines().back(),
              "records held at the reload: device restart, device demoted|"
              "MESSAGE_ID=driver-held-at-stop|CHANNEL=line1|REASON=reload|"
              "KINDS=2|DEVICES=2|RECORDS=2|COUNT=5|EXCEPTIONS=0");
    // Nothing left in the old log for its stop.
    ASSERT_TRUE(offered.has_value());
    const std::size_t before = lines().size();
    EXPECT_TRUE(offered->flush(WALL, false));
    EXPECT_EQ(lines().size(), before);
}

// A queue of 1; a log with d1's restart logged and a second one held; the
// Logger's thread held and the queue full; then a live reload: the new
// log, which keeps the old one's held count in its reload record. Empty if
// a step failed.
std::optional<EventLog> Logged::reload_into_full_queue() {
    if (!start(1, ONE)) {
        return std::nullopt;
    }
    EventRecord one;
    one.count = 1;
    std::optional<EventLog> current(std::in_place, two_devices_channel(),
                                    queue_ptr(), PERIOD, ONE);
    current->add(0, DeviceEvent::RESTART, one, 0, WALL);  // the window's one
    (void)lines();
    current->add(0, DeviceEvent::RESTART, one, 1, WALL);  // held, a summary
    if (!hold() || !queue().push(LogLevel::INFO, WALL, "filler") ||
        !queue().full()) {
        return std::nullopt;
    }
    std::optional<EventLog> offered(std::in_place, two_devices_channel(),
                                    queue_ptr(), PERIOD, ONE);
    swap_in_log(current, offered, WALL);
    return current;
}

TEST_F(Logged, AReloadsRecordWaitsForRoomInAFullQueue) {
    // D-314, the C++ review of PR 477: a reload with the queue full keeps
    // the old log's counts in the new log's record, which goes once there
    // is room, outside the budget; nothing is dropped.
    std::optional<EventLog> current = reload_into_full_queue();
    if (!current.has_value()) {
        FAIL() << "no reload into a full queue";
    }
    current->due(2, WALL);  // still no room: it waits
    const bool waited = queue().dropped() == 0;
    release();
    (void)lines();
    current->due(3, WALL);  // room: it goes, though the window is spent
    EXPECT_TRUE(waited);
    EXPECT_EQ(lines().back(),
              "records held at the reload: device restart|"
              "MESSAGE_ID=driver-held-at-stop|CHANNEL=line1|REASON=reload|"
              "KINDS=1|DEVICES=1|RECORDS=1|COUNT=1|EXCEPTIONS=0");
    EXPECT_EQ(queue().dropped(), 0U);
}

TEST_F(Logged, ASecondReloadAddsToTheRecordThatStillWaits) {
    // D-314, the C++ review of PR 477: a second reload while the first
    // reload's record still waits for room adds its counts to it; one
    // record goes, with both reloads' counts.
    std::optional<EventLog> current = reload_into_full_queue();
    if (!current.has_value()) {
        FAIL() << "no reload into a full queue";
    }
    EventRecord one;
    one.count = 1;
    current->add(1, DeviceEvent::DEMOTED, one, 2, WALL);  // waits: no room
    std::optional<EventLog> offered(std::in_place, two_devices_channel(),
                                    queue_ptr(), PERIOD, ONE);
    swap_in_log(current, offered, WALL);
    release();
    (void)lines();
    current->due(3, WALL);
    const std::vector<std::string> got = lines();
    std::size_t reloads = 0;
    for (const std::string& line : got) {
        reloads += line.find("REASON=reload") != std::string::npos ? 1U : 0U;
    }
    EXPECT_EQ(reloads, 1U);
    EXPECT_EQ(got.back(),
              "records held at the reload: device restart, device demoted|"
              "MESSAGE_ID=driver-held-at-stop|CHANNEL=line1|REASON=reload|"
              "KINDS=2|DEVICES=2|RECORDS=2|COUNT=2|EXCEPTIONS=0");
    EXPECT_EQ(queue().dropped(), 0U);
}

TEST_F(Logged, AStopAfterAReloadWaitsForTheReloadsRecordToo) {
    // D-314: a reload's record that still waits goes at the stop, before
    // the stop's own, and the stop waits for room for it.
    std::optional<EventLog> current = reload_into_full_queue();
    if (!current.has_value()) {
        FAIL() << "no reload into a full queue";
    }
    EventRecord one;
    one.count = 1;
    current->add(1, DeviceEvent::DEMOTED, one, 2, WALL);  // waits: no room
    const bool waits = !current->flush(WALL, false);
    release();
    (void)lines();
    const bool reload_first = !current->flush(WALL, false);  // a queue of 1
    (void)lines();
    const bool done = current->flush(WALL, false);
    const std::vector<std::string> got = lines();
    EXPECT_TRUE(waits && reload_first && done);
    ASSERT_GE(got.size(), 2U);
    EXPECT_NE(got[got.size() - 2].find("REASON=reload"), std::string::npos);
    EXPECT_NE(got.back().find("REASON=stop"), std::string::npos);
    EXPECT_EQ(held_at_stop(got), 2U);
    EXPECT_EQ(queue().dropped(), 0U);
}

TEST_F(Logged, TheStopsRecordCountsKindsDevicesRecordsAndExceptions) {
    // D-314: at the stop, the held summary, the waiting first records and
    // the exception answers of both devices and the channel go as one
    // record, its message naming the kinds in order.
    ASSERT_TRUE(start(CAPACITY, ONE));
    EventRecord one;
    one.count = 1;
    log().add(0, DeviceEvent::RESTART, one, 0, WALL);  // the window's one
    log().add(0, DeviceEvent::RESTART, one, 1, WALL);  // held, a summary
    log().add(1, DeviceEvent::DEMOTED, one, 1, WALL);  // waits
    log().add_exceptions(0, {.code = 4, .count = 3}, 1, WALL);
    constexpr std::uint16_t OTHER_CODE = 0x80;  // no slot of its own
    log().add_exceptions(1, {.code = OTHER_CODE, .count = 2}, 1, WALL);
    log().add_channel(ChannelEvent::LOST, one, 1, WALL);
    EXPECT_TRUE(log().flush(WALL, false));
    EXPECT_EQ(
        lines().back(),
        "records held at the stop: device restart, device demoted, "
        "connection lost, exception answered|MESSAGE_ID=driver-held-at-"
        "stop|CHANNEL=line1|REASON=stop|KINDS=4|DEVICES=2|RECORDS=5|COUNT=8|"
        "EXCEPTIONS=5");
}

TEST(EventLog, AChannelsBudgetIsItsShareOfTheProcesss) {
    // D-314: B = max(1, floor(750 / N)), N the process's channels.
    constexpr std::size_t DEFAULT_CHANNELS = 300;
    constexpr std::size_t MOST_CHANNELS = 1000;
    EXPECT_EQ(channel_record_budget(1), PROCESS_RECORDS_PER_PERIOD);
    EXPECT_EQ(channel_record_budget(0), PROCESS_RECORDS_PER_PERIOD);
    EXPECT_EQ(channel_record_budget(DEFAULT_CHANNELS), 2U);
    EXPECT_EQ(channel_record_budget(PROCESS_RECORDS_PER_PERIOD), 1U);
    EXPECT_EQ(channel_record_budget(MOST_CHANNELS), 1U);
    constexpr std::size_t RULED = 750;  // the owner's ruling on #475
    static_assert(PROCESS_RECORDS_PER_PERIOD == RULED);
}

// A protocol that names one address space, as Modbus names its tables
// (D-322): space 3 is "holding", every other none.
class NamingProtocol final : public FrameProtocol {
public:
    static constexpr std::uint32_t NAMED = 3;

    [[nodiscard]] std::string_view space_name(
        std::uint32_t space) const noexcept override {
        return space == NAMED ? "holding" : std::string_view{};
    }
    [[nodiscard]] Status configure(
        const DriverConfig& /*config*/, CompiledConfig& /*out*/,
        ConfigErrors& /*errors*/) const noexcept override {
        return {};
    }
    [[nodiscard]] DeviceCaps device_caps(
        const CompiledDevice& /*device*/) const noexcept override {
        return {};
    }
    [[nodiscard]] PointCaps point_caps(
        const CompiledPoint& /*point*/) const noexcept override {
        return {};
    }
    [[nodiscard]] Status plan(const CompiledDevice& /*device*/,
                              const ReadRules& /*rules*/,
                              ReadPlan& /*out*/) const noexcept override {
        return {};
    }
    SCADA_RT [[nodiscard]] EncodeResult encode(
        const CompiledDevice& /*device*/, ChannelState& /*channel*/,
        const Request& /*request*/, Attempt& /*attempt*/,
        TxBuffer& /*out*/) const noexcept override {
        return {};
    }
    SCADA_RT [[nodiscard]] FrameState frame_state(
        const Request& /*request*/, const Attempt& /*attempt*/,
        std::span<const std::byte> /*received*/) const noexcept override {
        return {};
    }
    SCADA_RT [[nodiscard]] DecodeResult decode(
        const CompiledDevice& /*device*/, DeviceState& /*state*/,
        const Request& /*request*/, const Attempt& /*attempt*/,
        std::span<const std::byte> /*frame*/,
        SampleSink& /*out*/) const noexcept override {
        return {};
    }
};

// A side-effect read of `space` 10 to 12 lost on device `device`.
constexpr std::uint64_t LOST_FIRST = 10;

EventRecord lost_read(std::uint32_t space, std::uint64_t first = LOST_FIRST) {
    EventRecord lost;
    lost.count = 1;
    lost.has_details = true;
    lost.lost = {.space = space, .first = first, .last = first + 2};
    return lost;
}

TEST(FrameProtocol, ASpaceIsUnnamedByDefault) {
    // D-322: a protocol that does not name its spaces, the test protocol
    // here, gives none; its records leave TABLE out.
    const TestProtocol protocol;
    EXPECT_EQ(protocol.space_name(0), "");
    EXPECT_EQ(protocol.space_name(NamingProtocol::NAMED), "");
}

TEST(SpaceNames, NamesWhatTheProtocolNamesAndNothingPastTheTable) {
    // D-322: read once from the protocol; a space it does not name, one past
    // the table, and every space of the default table have no name.
    const SpaceNames names{NamingProtocol{}};
    EXPECT_EQ(names.of(NamingProtocol::NAMED), "holding");
    EXPECT_EQ(names.of(0), "");
    EXPECT_EQ(names.of(SpaceNames::COUNT), "");
    EXPECT_EQ(SpaceNames{}.of(NamingProtocol::NAMED), "");
    EXPECT_EQ(SpaceNames{TestProtocol{}}.of(NamingProtocol::NAMED), "");
}

TEST_F(Logged, ASideEffectLossNamesItsTableWhenTheProtocolDoes) {
    // D-322: `driver-side-effect-lost` gives the lost read's table, as the
    // protocol names it, and its first and last address.
    ASSERT_TRUE(start());
    const SpaceNames names{NamingProtocol{}};
    EventLog named(two_devices_channel(), queue_ptr(), PERIOD,
                   PROCESS_RECORDS_PER_PERIOD, &names);
    named.add(0, DeviceEvent::SIDE_EFFECT_LOST,
              lost_read(NamingProtocol::NAMED), 0, WALL);
    EXPECT_EQ(lines().back(),
              "side-effect read lost|MESSAGE_ID=driver-side-effect-lost|"
              "CHANNEL=line1|DEVICE=d1|TABLE=holding|FIRST=10|LAST=12|COUNT=1");
}

TEST_F(Logged, ASideEffectLossOfAnUnnamedSpaceLeavesTableOut) {
    // D-322: without a name, no protocol at all, or a space past the names
    // read at set-up, TABLE is left out; FIRST and LAST stay.
    ASSERT_TRUE(start());
    log().add(1, DeviceEvent::SIDE_EFFECT_LOST,
              lost_read(NamingProtocol::NAMED), 0, WALL);
    const SpaceNames names{NamingProtocol{}};
    EventLog named(two_devices_channel(), queue_ptr(), PERIOD,
                   PROCESS_RECORDS_PER_PERIOD, &names);
    constexpr std::uint32_t FAR_SPACE = 1'000;
    named.add(0, DeviceEvent::SIDE_EFFECT_LOST, lost_read(FAR_SPACE), 0, WALL);
    const std::vector<std::string> got = lines();
    ASSERT_GE(got.size(), 2U);
    EXPECT_EQ(got[got.size() - 2],
              "side-effect read lost|MESSAGE_ID=driver-side-effect-lost|"
              "CHANNEL=line1|DEVICE=d2|FIRST=10|LAST=12|COUNT=1");
    EXPECT_EQ(got.back(),
              "side-effect read lost|MESSAGE_ID=driver-side-effect-lost|"
              "CHANNEL=line1|DEVICE=d1|FIRST=10|LAST=12|COUNT=1");
}

TEST_F(Logged, AWaitingSideEffectLossGivesTheLatestRangeAndItsTimes) {
    // D-322, D-314: a loss that waits for the budget joins the next ones;
    // it gives the latest range, COUNT, and its times. Eight fields with
    // LAST_TIME_US, so FIRST_TIME_US goes in the message (D-15).
    constexpr std::int64_t FIRST_AT = 5'000;
    constexpr std::int64_t LAST_AT = 9'000;
    constexpr std::uint64_t LATER_FIRST = 20;
    ASSERT_TRUE(start(CAPACITY, ONE));
    const SpaceNames names{NamingProtocol{}};
    EventLog named(two_devices_channel(), queue_ptr(), PERIOD, ONE, &names);
    EventRecord one;
    one.count = 1;
    named.add(1, DeviceEvent::RESTART, one, 0, WALL);  // the window's one
    EventRecord lost = lost_read(NamingProtocol::NAMED);
    lost.time_ns = FIRST_AT;
    named.add(0, DeviceEvent::SIDE_EFFECT_LOST, lost, 1, WALL);
    lost = lost_read(NamingProtocol::NAMED, LATER_FIRST);
    lost.time_ns = LAST_AT;
    named.add(0, DeviceEvent::SIDE_EFFECT_LOST, lost, 2, WALL);
    named.due(PERIOD, WALL);
    EXPECT_EQ(lines().back(),
              "side-effect read lost (first at 5 us)|"
              "MESSAGE_ID=driver-side-effect-lost|CHANNEL=line1|DEVICE=d1|"
              "TABLE=holding|FIRST=20|LAST=22|COUNT=2|LAST_TIME_US=9");
}

TEST(HeldKindsText, NamesThatDoNotFitAreCountedNeverCut) {
    // D-314: the stop record's message keeps whole names and counts the
    // rest. Seventeen kinds, with D-322's, fit 384 bytes; the eighteenth,
    // D-376's, does not: with every kind held, the last two names are
    // counted, 368 bytes at the stop and 370 at a reload, the room kept
    // for ", and <n> more" being n's two digits.
    constexpr std::size_t AT_STOP = 368;
    constexpr std::size_t AT_RELOAD = 370;
    std::vector<std::string_view> names;
    for (std::size_t kind = 0; kind <= DEVICE_EVENTS + CHANNEL_EVENTS; ++kind) {
        names.push_back(held_kind_name(kind));
    }
    std::array<char, LOG_MAX_MESSAGE_BYTES> whole{};
    const std::string_view all(whole.data(),
                               held_kinds_text("stop", names, whole));
    EXPECT_EQ(all.size(), AT_STOP);
    EXPECT_TRUE(
        all.ends_with("side-effect lost, wrong sample kind, connection "
                      "lost, connect failed, connection closed by the "
                      "driver, and 2 more"));
    EXPECT_EQ(held_kinds_text("reload", names, whole), AT_RELOAD);
    constexpr std::size_t SMALL = 100;
    std::array<char, SMALL> small{};
    EXPECT_EQ(
        std::string_view(small.data(), held_kinds_text("stop", names, small)),
        "records held at the stop: identity mismatch, identity matched, "
        "device restart, and 15 more");
}

TEST(HeldKindsText, TheCountAlwaysFitsWhenTheNamesDoNot) {
    // D-322: the room kept for ", and <n> more" is n's digits. Each name
    // that would leave less is counted instead, so the count is never cut,
    // whatever the room: here every size from the prefix's to 384.
    std::vector<std::string_view> names;
    for (std::size_t kind = 0; kind <= DEVICE_EVENTS + CHANNEL_EVENTS; ++kind) {
        names.push_back(held_kind_name(kind));
    }
    constexpr std::size_t FROM = 40;  // the prefix and a count
    std::array<char, LOG_MAX_MESSAGE_BYTES> buffer{};
    for (std::size_t size = FROM; size <= buffer.size(); ++size) {
        const std::string_view text(
            buffer.data(),
            held_kinds_text("reload", names,
                            std::span<char>(buffer.data(), size)));
        if (text.find(" more") != std::string_view::npos &&
            !text.ends_with(" more")) {
            ADD_FAILURE() << size << ": " << text;
        }
    }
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
        EXPECT_EQ(line.substr(0, exception_line("d1", "FFFF", 1).size()),
                  exception_line("d1", "FFFF", 1));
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
                  "CHANNEL=line1|COUNT=2" +
                      held(2)}));
}

// PR 188 review: a channel's record that the full queue refuses gives its
// count to the next summary, as a device's does.
TEST_F(Logged, AChannelRecordTheFullQueueCannotTakeWaitsWithItsDetails) {
    // D-314: a first record the full queue has no room for waits, never
    // dropped, and goes at the next look with room, its details kept and
    // its time added.
    ASSERT_TRUE(start(1));
    ASSERT_TRUE(hold());
    EventRecord lost;
    lost.count = 1;
    lost.has_details = true;
    log().add(0, DeviceEvent::RESTART, lost, 0, WALL);     // takes the room
    log().add_channel(ChannelEvent::LOST, lost, 0, WALL);  // waits
    release();
    EXPECT_EQ(queue().dropped(), 0U);
    (void)lines();  // room again
    log().due(1, WALL);
    const std::vector<std::string> got = lines();
    EXPECT_NE(std::find(got.begin(), got.end(),
                        "connection lost|MESSAGE_ID=driver-connection-lost|"
                        "CHANNEL=line1|REASON=peer|COUNT=1" +
                            held(1)),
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

// OPENED of a record that waited: its times in the message, its fields
// being taken (D-314).
std::string opened_held(std::uint64_t count) {
    return "serial port opened" + held_message(count) +
           "|MESSAGE_ID=driver-serial-rs485|CHANNEL=line1|PORT=/dev/ttyS1|";
}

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
    EXPECT_EQ(lines(),
              (std::vector<std::string>{
                  opened + "RS485=on|RTS_ON_SEND=0|RTS_AFTER_SEND=0|"
                           "DELAYS=before 2 ms, after 3 ms|COUNT=1",
                  opened_held(2) + "RS485=on|RTS_ON_SEND=0|RTS_AFTER_SEND=1|"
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
    const std::string fields =
        "|MESSAGE_ID=driver-serial-rs485|CHANNEL=line1|PORT=" +
        longest.substr(0, LOG_MAX_VALUE_BYTES) + "|RS485=off|COUNT=1";
    // The record of the first open, and the summary of the one held, with
    // its time after the path (D-314).
    EXPECT_EQ(lines(), (std::vector<std::string>{
                           "serial port opened: " + longest + fields,
                           "serial port opened: " + longest + held_message(1) +
                               fields}));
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
    EXPECT_EQ(got.back(), opened_held(1) + "RS485=off|COUNT=1");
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
