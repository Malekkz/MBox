// The state and diagnostics of the devices of a local channel (driver
// interface contract 3.5 and its local row, 0.36; 11.1; #518, D-344): a
// failed read_inputs of an open channel makes every device it serves
// DEMOTED at once; RECOVERY_CYCLES OK reads in a row make them RUNNING
// again; each change moves the device's epoch and reaches the order link's
// atomic and the tag in the order of D-344; the counters behind the system
// tags; and their writes by SystemTags::publish_local. On the test HAL.
// Review by a person: the state is what check 8 reads.

#include "scan_engine.h"

#include "channel_opener.h"
#include "command_link.h"
#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/realtime.h"
#include "scada/conf/defaults.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scan_hosts.h"
#include "scan_runner.h"
#include "sim_transport.h"
#include "system_tags.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include <sys/eventfd.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

using detail::CHANNEL_SIGNALS;
using detail::ChannelSignal;
using detail::DEVICE_SIGNALS;
using detail::DeviceSignal;
using detail::LocalChannel;
using detail::OrderLink;
using detail::RECOVERY_CYCLES;
using detail::ScanChannel;
using detail::ScanEngine;
using detail::SystemTagHandles;
using detail::SystemTags;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::int64_t MILLISECOND_NS = 1'000'000;
constexpr std::int64_t SECOND_NS = 1'000'000'000;

// d1: input `button` (line 3) and output `lamp` (line 5); d2: input
// `sensor` (line 7); d3, with `d3_keys`: input `probe` (line 8).
std::string three_devices(std::string_view d3_keys = {}) {
    std::string yaml =
        one_device(
            "          - { name: button, address: { line: 3, direction: "
            "input } }\n"
            "          - { name: lamp, access: rw, storage: volatile, "
            "address: { line: 5, direction: output, at_start: hold } }\n") +
        "      - name: d2\n"
        "        unit_id: 2\n"
        "        points:\n"
        "          - { name: sensor, address: { line: 7, direction: input "
        "} }\n"
        "      - name: d3\n"
        "        unit_id: 3\n";
    yaml += d3_keys;
    yaml +=
        "        points:\n"
        "          - { name: probe, address: { line: 8, direction: input } }\n"
        "outputs:\n"
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n";
    return yaml;
}

// The diagnostics of `engine`'s one channel; a test that has none is a
// broken fixture, and ends.
LocalChannel& local_of(ScanEngine& engine) {
    LocalChannel* const found = engine.local(0);
    if (found == nullptr) {
        std::abort();
    }
    return *found;
}

// A clock each scan moves by 10 ms, the default period.
class StepClock final : public Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return now_ns_;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return now_ns_ + SimClock::REALTIME_OFFSET_NS;
    }
    void advance(std::int64_t by_ns) noexcept { now_ns_ += by_ns; }

private:
    std::int64_t now_ns_ = SECOND_NS;
};

// Records each `sys.dev.<device>.state` write with the state the order
// link's atomic held at that moment, so that the order of the two is seen.
class StateOrderTags final : public TagSink {
public:
    struct Seen {
        std::uint32_t device = 0;
        DeviceStatus tag = DeviceStatus::DISABLED;
        DeviceStatus atomic = DeviceStatus::DISABLED;
    };

    explicit StateOrderTags(const OrderLink& link) : link_(&link) {}

    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const ProcessedSample& /*sample*/) noexcept override {}
    SCADA_RT void device_state(std::uint32_t device,
                               DeviceStatus state) noexcept override {
        seen_.push_back(Seen{.device = device,
                             .tag = state,
                             .atomic = link_->device(device).state()});
    }

    [[nodiscard]] const std::vector<Seen>& seen() const noexcept {
        return seen_;
    }
    void clear() noexcept { seen_.clear(); }

private:
    const OrderLink* link_;
    std::vector<Seen> seen_;
};

class ScanHealthTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(link_.open(wake_.get()).ok());
        compile(three_devices());
    }

    // The engine over `yaml`'s channel, open; a later call replaces it.
    void compile(const std::string& yaml) {
        engine_.reset();
        HalCompiled compiled = compile_with(hal_, yaml);
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .state = state_.get(),
                        .tags = &tags_,
                        .link = &link_,
                        .host = &test::no_control()}};
        auto made = ScanEngine::create(hal_, channels, clock_);
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    // `count` scans, 10 ms apart.
    void scan(std::uint32_t count = 1) {
        for (std::uint32_t done = 0; done < count; ++done) {
            clock_.advance(10 * MILLISECOND_NS);
            engine_->scan();
        }
    }

    // One scan whose read_inputs fails.
    void fail_one() {
        lines_.failing_reads = 1;
        scan();
    }

    [[nodiscard]] LocalChannel& local() { return local_of(*engine_); }
    [[nodiscard]] DeviceStatus state(std::uint32_t device) {
        return link_.device(device).state();
    }
    [[nodiscard]] StateOrderTags& tags() { return tags_; }
    [[nodiscard]] ScanEngine& engine() { return *engine_; }
    [[nodiscard]] OrderLink& link() { return link_; }
    [[nodiscard]] StepClock& clock() { return clock_; }
    [[nodiscard]] const CompiledChannel& channel() const {
        return config_.channels.at(0);
    }
    // The compiled channel, for a test that changes it after the build.
    [[nodiscard]] CompiledChannel& edit_channel() {
        return config_.channels.at(0);
    }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    StepClock clock_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    OrderLink link_{4, 3};
    StateOrderTags tags_{link_};
    std::unique_ptr<ScanEngine> engine_;
};

// Every device of `link` reads `state` with `epoch`.
::testing::AssertionResult all_read(const OrderLink& link, DeviceStatus state,
                                    std::uint64_t epoch) {
    for (std::uint32_t device = 0; device < link.devices(); ++device) {
        const detail::DeviceView::Seen seen = link.device(device).seen();
        if (seen.state != state || seen.epoch != epoch) {
            return ::testing::AssertionFailure()
                   << "device " << device << " reads state "
                   << static_cast<int>(seen.state) << " epoch " << seen.epoch;
        }
    }
    return ::testing::AssertionSuccess();
}

// Each write of `seen` is of `tag`, made while the atomic read `atomic`.
::testing::AssertionResult each_written(
    const std::vector<StateOrderTags::Seen>& seen, DeviceStatus tag,
    DeviceStatus atomic) {
    if (seen.size() != 3) {
        return ::testing::AssertionFailure() << seen.size() << " writes";
    }
    for (const StateOrderTags::Seen& each : seen) {
        if (each.tag != tag || each.atomic != atomic) {
            return ::testing::AssertionFailure()
                   << "device " << each.device << ": tag "
                   << static_cast<int>(each.tag) << " written while the "
                   << "atomic read " << static_cast<int>(each.atomic);
        }
    }
    return ::testing::AssertionSuccess();
}

// The counts of `device` after `reads` reads of which the last failed,
// the one before it at `last_ok_ns`.
::testing::AssertionResult counted(const detail::LocalDevice& device,
                                   std::uint64_t reads,
                                   std::int64_t last_ok_ns) {
    const DeviceCounts& counts = device.counts;
    const bool right =
        device.requests_per_scan == 1 && counts.requests == reads &&
        counts.errors == 1 &&
        counts.last_status == static_cast<std::int64_t>(HalStatus::FAILED) &&
        counts.last_ok_time_ns == last_ok_ns && counts.timeouts == 0 &&
        counts.exceptions == 0 && device.points_absent == 0;
    if (right) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "requests " << counts.requests << ", errors " << counts.errors
           << ", last_status " << counts.last_status << ", last_ok_time "
           << counts.last_ok_time_ns;
}

TEST_F(ScanHealthTest, AnOpenChannelPublishesItsDevicesRunningOnce) {
    // At the build: each device's state once, to the atomic and the tag.
    EXPECT_TRUE(each_written(tags().seen(), DeviceStatus::RUNNING,
                             DeviceStatus::CONNECTING));
    EXPECT_TRUE(all_read(link(), DeviceStatus::RUNNING, 1));
    EXPECT_EQ(local().link, ChannelLink::CONNECTED);
    EXPECT_EQ(local().connects, 1U);
    scan(5);
    EXPECT_EQ(tags().seen().size(), 3U);  // no change, no write
}

TEST_F(ScanHealthTest, EachReadIsCountedForEveryDeviceItReads) {
    scan(4);
    fail_one();
    // The 4th scan's receive time is the last OK one.
    const std::int64_t last_ok = clock().realtime_ns() - (10 * MILLISECOND_NS);
    EXPECT_TRUE(counted(local().devices.at(0), 5, last_ok));
    EXPECT_TRUE(counted(local().devices.at(1), 5, last_ok));
    EXPECT_TRUE(counted(local().devices.at(2), 5, last_ok));
    // Five reads in the first second: none in a complete second yet.
    EXPECT_EQ(local().requests.per_second(clock().monotonic_ns()), 0.0);
    clock().advance(SECOND_NS);
    EXPECT_GT(local().requests.per_second(clock().monotonic_ns()), 0.0);
}

TEST_F(ScanHealthTest, AFailedReadDemotesEveryDeviceAtOnce) {
    const std::uint64_t before = link().device(0).epoch();
    fail_one();
    EXPECT_TRUE(all_read(link(), DeviceStatus::DEMOTED, before + 1));
    // Each device's own demotion, for its record (D-344).
    EXPECT_TRUE(engine().demotions(0, 0).demoted);
    EXPECT_EQ(engine().demotions(0, 0).count, 1U);
    EXPECT_EQ(engine().demotions(0, 2).count, 1U);
}

// The atomic check 8 reads goes first when a device gets worse, the tag
// first when it is RUNNING again (D-344): no reader sees it usable before
// it is.
TEST_F(ScanHealthTest, TheAtomicLeadsDownAndTheTagLeadsUp) {
    tags().clear();
    fail_one();
    EXPECT_TRUE(each_written(tags().seen(), DeviceStatus::DEMOTED,
                             DeviceStatus::DEMOTED));
    tags().clear();
    scan(RECOVERY_CYCLES);
    EXPECT_TRUE(each_written(tags().seen(), DeviceStatus::RUNNING,
                             DeviceStatus::DEMOTED));
    EXPECT_TRUE(all_read(link(), DeviceStatus::RUNNING, 3));
}

TEST_F(ScanHealthTest, TheDevicesReturnAfterTenOkReadsInARow) {
    fail_one();
    scan(RECOVERY_CYCLES - 1);
    EXPECT_EQ(state(0), DeviceStatus::DEMOTED);
    EXPECT_TRUE(engine().demotions(0, 0).demoted);
    scan();
    EXPECT_EQ(state(0), DeviceStatus::RUNNING);
    EXPECT_FALSE(engine().demotions(0, 0).demoted);
    // DEMOTED, then RUNNING: the epoch moved twice.
    EXPECT_EQ(link().device(0).epoch(), 3U);
}

TEST_F(ScanHealthTest, AFailedReadStartsTheCountAgain) {
    fail_one();
    scan(RECOVERY_CYCLES - 1);
    fail_one();
    scan(RECOVERY_CYCLES - 1);
    EXPECT_EQ(state(0), DeviceStatus::DEMOTED);
    scan();
    EXPECT_EQ(state(0), DeviceStatus::RUNNING);
    // One episode: the second failure came while DEMOTED.
    EXPECT_EQ(engine().demotions(0, 0).count, 1U);
}

// Calls that fail and answer by turns at the scan's rate make one change
// to DEMOTED and none back: order acceptance does not toggle (D-344).
TEST_F(ScanHealthTest, AlternatingCallsChangeTheStateOnce) {
    tags().clear();
    for (int round = 0; round < 500; ++round) {
        fail_one();
        scan();
    }
    EXPECT_EQ(tags().seen().size(), 3U);
    EXPECT_EQ(state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(engine().demotions(0, 0).count, 1U);
    EXPECT_EQ(link().device(0).epoch(), 2U);
}

// At most one change a cycle, and an episode per return: 11 cycles is the
// shortest episode.
TEST_F(ScanHealthTest, EachEpisodeTakesAtLeastElevenCycles) {
    for (int round = 0; round < 20; ++round) {
        fail_one();
        scan(RECOVERY_CYCLES);
    }
    EXPECT_EQ(engine().demotions(0, 0).count, 20U);
    EXPECT_EQ(state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(link().device(0).epoch(), 41U);
}

// `period.<group>` counts every completed read_inputs, OK or failed (the
// committee's ruling on #518, (2)): a failing scan still keeps time.
TEST_F(ScanHealthTest, ThePeriodCountsFailedReadsToo) {
    for (int cycle = 0; cycle < 11; ++cycle) {
        fail_one();
    }
    EXPECT_EQ(local().periods.achieved_ns(), 10 * MILLISECOND_NS);
}

// A disabled device is neither read nor counted, and stays DISABLED
// through its channel's failures (3.5; #517).
TEST_F(ScanHealthTest, ADisabledDeviceStaysDisabledAndUncounted) {
    compile(three_devices("        enabled: false\n"));
    ASSERT_FALSE(HasFatalFailure());
    scan(3);
    fail_one();
    EXPECT_EQ(state(2), DeviceStatus::DISABLED);
    EXPECT_EQ(state(0), DeviceStatus::DEMOTED);
    const detail::LocalDevice& disabled = local().devices.at(2);
    EXPECT_EQ(disabled.requests_per_scan, 0U);
    EXPECT_EQ(disabled.counts.requests, 0U);
    EXPECT_EQ(disabled.counts.errors, 0U);
    EXPECT_EQ(local().devices.at(0).counts.requests, 4U);
    EXPECT_EQ(engine().demotions(0, 2).count, 0U);
}

// A channel not opened yet: its devices CONNECTING, the channel
// DISCONNECTED; ABSENT counts every point the scan serves; the take-over
// makes them RUNNING and counts one connect.
TEST(ScanHealthOpen, AnAbsentChannelCountsItsPointsUntilTheTakeOver) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, three_devices());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
              HalStatus::OK);
    const StepClock clock;
    RecordingTags tags;
    detail::ChannelSlot slot;
    slot.failed(detail::OpenStatus::ABSENT);
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .slot = &slot,
                    .tags = &tags,
                    .host = &test::no_control()}};
    auto made = ScanEngine::create(hal, channels, clock);
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    engine->scan();
    LocalChannel& local = local_of(*engine);
    EXPECT_EQ(local.link, ChannelLink::DISCONNECTED);
    EXPECT_EQ(local.connects, 0U);
    EXPECT_EQ(local.devices.at(0).state, DeviceStatus::CONNECTING);
    EXPECT_EQ(local.devices.at(0).points_absent, 2U);  // button and lamp
    EXPECT_EQ(local.devices.at(1).points_absent, 1U);
    slot.hand_over(state.get());
    engine->scan();
    EXPECT_EQ(local.link, ChannelLink::CONNECTED);
    EXPECT_EQ(local.connects, 1U);
    EXPECT_EQ(local.devices.at(0).state, DeviceStatus::RUNNING);
    EXPECT_EQ(local.devices.at(0).points_absent, 0U);
    EXPECT_EQ(local.devices.at(0).counts.requests, 1U);
}

// --- The records of demotions (D-344, D-148) -----------------------------

// The records of a device that flaps every 110 ms (one failed read, then
// the 10 OK reads of its return, at a 10 ms scan) for `flapping_ns`,
// looked at every 100 ms (a heartbeat), then looked at once more
// `after_ns` later.
std::vector<detail::DemotionLog::Record> flap(std::int64_t flapping_ns,
                                              std::int64_t after_ns,
                                              std::uint64_t& demotions) {
    detail::DemotionLog log(2);
    std::vector<detail::DemotionLog::Record> records;
    constexpr std::int64_t HEARTBEAT_NS = 100 * MILLISECOND_NS;
    constexpr std::int64_t EPISODE_NS = 110 * MILLISECOND_NS;
    std::int64_t now = SECOND_NS;
    const std::int64_t start = now;
    for (; now - start < flapping_ns; now += HEARTBEAT_NS) {
        const std::int64_t into = now - start;
        // Demoted for the first 100 ms of each episode.
        const detail::Demotions read{
            .demoted = (into % EPISODE_NS) < HEARTBEAT_NS,
            .count = static_cast<std::uint64_t>(into / EPISODE_NS) + 1};
        log.look(0, read, now, records);
        log.look(1, detail::Demotions{}, now, records);  // a quiet device
        demotions = read.count;
    }
    const detail::Demotions last{.demoted = false, .count = demotions};
    log.look(0, last, now + after_ns, records);
    return records;
}

// How many records of `demoted`'s kind, and their EPISODES added.
std::pair<std::size_t, std::uint64_t> of_kind(
    const std::vector<detail::DemotionLog::Record>& records, bool demoted) {
    std::size_t count = 0;
    std::uint64_t episodes = 0;
    for (const detail::DemotionLog::Record& record : records) {
        if (record.demoted == demoted && record.key == 0) {
            ++count;
            episodes += record.episodes;
        }
    }
    return {count, episodes};
}

// A device that flaps for 60 s writes the first record of each kind at once
// and then at most one summary per 10 s: at most 1 + 6 of each. The quiet
// device writes none.
TEST(DemotionLog, AFlappingDeviceWritesAtMostOneRecordPer10s) {
    std::uint64_t demotions = 0;
    const auto records = flap(60 * SECOND_NS, 0, demotions);
    EXPECT_GT(demotions, 500U);
    EXPECT_LE(of_kind(records, true).first, 7U);
    EXPECT_LE(of_kind(records, false).first, 7U);
    EXPECT_GE(of_kind(records, true).first, 6U);
    for (const detail::DemotionLog::Record& record : records) {
        EXPECT_EQ(record.key, 0U);
    }
}

// Once the period after the last episode has passed, the summaries carry
// what was held: the EPISODES of each kind add up to the demotions and the
// returns.
TEST(DemotionLog, TheEpisodesAddUpToTheEvents) {
    std::uint64_t demotions = 0;
    const auto records = flap(60 * SECOND_NS, 20 * SECOND_NS, demotions);
    EXPECT_EQ(of_kind(records, true).second, demotions);
    EXPECT_EQ(of_kind(records, false).second, demotions);
}

// A record the log could not take is held again for the next summary.
TEST(DemotionLog, ARecordGivenBackIsInTheNextSummary) {
    detail::DemotionLog log(1);
    std::vector<detail::DemotionLog::Record> records;
    log.look(0, detail::Demotions{.demoted = true, .count = 1}, SECOND_NS,
             records);
    ASSERT_EQ(records.size(), 1U);
    log.give_back(records[0]);
    records.clear();
    log.due(12 * SECOND_NS, records);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_TRUE(records[0].demoted);
    EXPECT_EQ(records[0].episodes, 1U);
}

// --- StallLog (107-f1b; D-359) ---------------------------------------------

// A chronically slow helper, one stall every 2.02 s for 60 s: the first
// record at once, then at most one summary per 10 s, so at most 1 + 6; and
// once the period after the last stall has passed, the EPISODES add up to
// the stalls. A quiet channel writes none.
TEST(StallLog, AChronicallySlowHelperWritesBoundedRecords) {
    detail::StallLog log(2);
    std::vector<detail::StallLog::Record> records;
    constexpr std::int64_t EVERY_NS = 2'020'000'000;
    std::uint64_t stalls = 0;
    std::int64_t now = SECOND_NS;
    for (; now < 61 * SECOND_NS; now += EVERY_NS) {
        ++stalls;
        log.look(0, stalls, now, records);
        log.look(1, 0, now, records);
    }
    EXPECT_GE(stalls, 29U);
    EXPECT_LE(records.size(), 7U);
    EXPECT_GE(records.size(), 6U);
    log.look(0, stalls, now + (20 * SECOND_NS), records);
    std::uint64_t episodes = 0;
    for (const detail::StallLog::Record& record : records) {
        EXPECT_EQ(record.channel, 0U);
        episodes += record.episodes;
    }
    EXPECT_EQ(episodes, stalls);
}

// A record the log could not take is held again for the next summary.
TEST(StallLog, ARecordGivenBackIsInTheNextSummary) {
    detail::StallLog log(1);
    std::vector<detail::StallLog::Record> records;
    log.look(0, 1, SECOND_NS, records);
    ASSERT_EQ(records.size(), 1U);
    log.give_back(records[0]);
    records.clear();
    log.look(0, 1, 12 * SECOND_NS, records);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].episodes, 1U);
}

// --- SystemTags::publish_local -------------------------------------------

struct Recorded {
    std::uint32_t slot = 0;
    std::uint64_t bits = 0;
};

std::vector<Recorded>& recorded() {
    static std::vector<Recorded> writes;
    return writes;
}

int record(scada_ctx* /*ctx*/, std::uint32_t handle, const scada_value* value) {
    recorded().push_back(Recorded{.slot = handle, .bits = value->value});
    return SCADA_OK;
}

// The poll groups of every compiled channel: the defaults (CS 4.6).
std::size_t groups() {
    return conf::defaults::POLL_GROUPS.size();
}

std::uint32_t device_slot(DeviceSignal signal, std::size_t device) {
    return static_cast<std::uint32_t>(CHANNEL_SIGNALS + groups() +
                                      (device * DEVICE_SIGNALS) +
                                      static_cast<std::size_t>(signal));
}

std::uint32_t period_slot(std::size_t group) {
    return static_cast<std::uint32_t>(CHANNEL_SIGNALS + group);
}

std::uint32_t channel_slot(ChannelSignal signal) {
    return static_cast<std::uint32_t>(signal);
}

// How many writes of `slot`, and the last one's bits.
std::size_t writes_of(std::uint32_t slot) {
    std::size_t count = 0;
    for (const Recorded& write : recorded()) {
        count += write.slot == slot ? 1 : 0;
    }
    return count;
}
std::uint64_t last_of(std::uint32_t slot) {
    std::uint64_t bits = ~std::uint64_t{0};
    for (const Recorded& write : recorded()) {
        if (write.slot == slot) {
            bits = write.bits;
        }
    }
    return bits;
}

// Every slot of `channel` with its index as its handle, recorded.
SystemTagHandles recorded_handles(const CompiledChannel& channel) {
    SystemTagHandles handles;
    handles.groups = channel.poll_groups.size();
    handles.devices = channel.devices.size();
    handles.identity_texts.resize(handles.devices);
    handles.write = &record;
    const std::size_t slots =
        CHANNEL_SIGNALS + handles.groups + (handles.devices * DEVICE_SIGNALS);
    for (std::size_t slot = 0; slot < slots; ++slot) {
        handles.slots.push_back(
            detail::SystemSlot{.handle = static_cast<std::uint32_t>(slot),
                               .type = SCADA_TYPE_UINT64});
    }
    return handles;
}

// Device `device`'s signals at the start: RUNNING, read once a scan, no
// pacing, and no identity tag written.
::testing::AssertionResult started(std::size_t device) {
    const bool right =
        last_of(device_slot(DeviceSignal::STATE, device)) ==
            static_cast<std::uint64_t>(DeviceStatus::RUNNING) &&
        last_of(device_slot(DeviceSignal::REQUESTS_PER_SCAN, device)) == 1 &&
        last_of(device_slot(DeviceSignal::PACING_LIMITED, device)) == 0 &&
        writes_of(device_slot(DeviceSignal::IDENTITY, device)) == 0 &&
        writes_of(device_slot(DeviceSignal::IDENTITY_OK, device)) == 0;
    if (right) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << "device " << device;
}

// Every `period.<group>` was last written `period_ms`.
::testing::AssertionResult periods_read(double period_ms) {
    for (std::size_t group = 0; group < groups(); ++group) {
        if (last_of(period_slot(group)) !=
            std::bit_cast<std::uint64_t>(period_ms)) {
            return ::testing::AssertionFailure()
                   << "group " << group << " reads "
                   << std::bit_cast<double>(last_of(period_slot(group)));
        }
    }
    return ::testing::AssertionSuccess();
}

// No signal of device `device` was written.
::testing::AssertionResult nothing_written(std::size_t device) {
    for (std::size_t signal = 0; signal < DEVICE_SIGNALS; ++signal) {
        if (writes_of(device_slot(static_cast<DeviceSignal>(signal), device)) !=
            0) {
            return ::testing::AssertionFailure() << "signal " << signal;
        }
    }
    return ::testing::AssertionSuccess();
}

class PublishLocalTest : public ScanHealthTest {
protected:
    void SetUp() override {
        ScanHealthTest::SetUp();
        rebuild();
    }

    // The tags of the channel compiled last, none written yet.
    void rebuild() {
        recorded().clear();
        system_ =
            std::make_unique<SystemTags>(nullptr, recorded_handles(channel()));
    }

    bool publish(bool all = false, bool counters_now = false) {
        return system_->publish_local(
            local(), channel(), clock().monotonic_ns(), all, counters_now);
    }

    // `count` scans, each followed by its publish, as the scan thread
    // does.
    void cycle(int count = 1) {
        for (int done = 0; done < count; ++done) {
            scan();
            (void)publish();
        }
    }

    [[nodiscard]] SystemTags& system() { return *system_; }

private:
    std::unique_ptr<SystemTags> system_;
};

// 9.1: every signal of a local channel with its value at the start, GOOD.
// The identity tags are not written: no local device has `identify`.
TEST_F(PublishLocalTest, EverySignalIsWrittenAtTheStart) {
    EXPECT_TRUE(publish(true));
    EXPECT_EQ(last_of(channel_slot(ChannelSignal::STATE)),
              static_cast<std::uint64_t>(ChannelLink::CONNECTED));
    EXPECT_EQ(last_of(channel_slot(ChannelSignal::CONNECTS)), 1U);
    EXPECT_EQ(last_of(channel_slot(ChannelSignal::REFUSED_CONNECTS)), 0U);
    EXPECT_EQ(last_of(channel_slot(ChannelSignal::SECURED)), 0U);
    EXPECT_EQ(last_of(channel_slot(ChannelSignal::REQUESTS_PER_S)),
              std::bit_cast<std::uint64_t>(0.0));
    EXPECT_TRUE(started(0));
    EXPECT_TRUE(started(1));
    EXPECT_TRUE(started(2));
    EXPECT_TRUE(periods_read(0.0));
    // 5 of the channel, one per group, 15 of each device.
    EXPECT_EQ(recorded().size(),
              CHANNEL_SIGNALS + groups() + (3 * (DEVICE_SIGNALS - 2)));
}

// 11.1: counters, times and averages at most once every 10 s (D-389);
// between, a cycle writes nothing that did not change state.
TEST_F(PublishLocalTest, TheCountersAreWrittenAtMostOnceEvery10s) {
    ASSERT_TRUE(publish(true));
    const std::uint32_t requests = device_slot(DeviceSignal::REQUESTS, 0);
    recorded().clear();
    cycle(999);
    EXPECT_TRUE(recorded().empty());
    cycle();  // 1000 cycles of 10 ms: the period has passed
    EXPECT_EQ(writes_of(requests), 1U);
    EXPECT_EQ(last_of(requests), 1000U);
    EXPECT_EQ(writes_of(device_slot(DeviceSignal::LAST_OK_TIME, 0)), 1U);
    EXPECT_EQ(writes_of(device_slot(DeviceSignal::RESPONSE_MS, 0)), 0U)
        << "the step clock makes every call 0 ms long, as at the start";
    EXPECT_EQ(writes_of(device_slot(DeviceSignal::ERRORS, 0)), 0U);
    // Each group's period is the scan's: 10 ms.
    EXPECT_TRUE(periods_read(10.0));
}

// `counters_now` (the stop's flush) writes what changed at once.
TEST_F(PublishLocalTest, TheStopWritesTheCountersTheyHeldBack) {
    ASSERT_TRUE(publish(true));
    recorded().clear();
    cycle();
    fail_one();
    EXPECT_TRUE(publish(false, true));
    EXPECT_EQ(last_of(device_slot(DeviceSignal::REQUESTS, 1)), 2U);
    EXPECT_EQ(last_of(device_slot(DeviceSignal::ERRORS, 1)), 1U);
    EXPECT_EQ(last_of(device_slot(DeviceSignal::LAST_STATUS, 1)),
              static_cast<std::uint64_t>(HalStatus::FAILED));
}

// `last_status` goes with the states, in the cycle that changed it, not
// with the counters (D-389).
TEST_F(PublishLocalTest, LastStatusIsWrittenInTheCycleThatChangedIt) {
    ASSERT_TRUE(publish(true));
    recorded().clear();
    cycle();
    fail_one();
    (void)publish();
    EXPECT_EQ(writes_of(device_slot(DeviceSignal::LAST_STATUS, 1)), 1U);
    EXPECT_EQ(last_of(device_slot(DeviceSignal::LAST_STATUS, 1)),
              static_cast<std::uint64_t>(HalStatus::FAILED));
    EXPECT_EQ(writes_of(device_slot(DeviceSignal::ERRORS, 1)), 0U);
    EXPECT_EQ(writes_of(device_slot(DeviceSignal::REQUESTS, 1)), 0U);
}

// A device's state is written by the engine at its change
// (SystemTags::device_state), not by publish_local, which writes it only
// with `all`.
TEST_F(PublishLocalTest, TheStateIsTheEnginesToWriteAtItsChange) {
    ASSERT_TRUE(publish(true));
    recorded().clear();
    fail_one();
    (void)publish();
    EXPECT_EQ(writes_of(device_slot(DeviceSignal::STATE, 0)), 0U);
    EXPECT_TRUE(system().device_state(0, DeviceStatus::DEMOTED));
    EXPECT_FALSE(system().device_state(0, DeviceStatus::DEMOTED));
    EXPECT_EQ(last_of(device_slot(DeviceSignal::STATE, 0)),
              static_cast<std::uint64_t>(DeviceStatus::DEMOTED));
}

// What the configuration disables is publish_idle's (#517): publish_local
// writes nothing of a disabled channel, and nothing of a disabled device.
TEST_F(PublishLocalTest, WhatIsDisabledIsLeftToPublishIdle) {
    compile(three_devices("        enabled: false\n"));
    ASSERT_FALSE(HasFatalFailure());
    rebuild();
    EXPECT_TRUE(publish(true));
    EXPECT_TRUE(nothing_written(2));
    edit_channel().enabled = false;
    recorded().clear();
    EXPECT_FALSE(publish(true, true));
    EXPECT_TRUE(recorded().empty());
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
