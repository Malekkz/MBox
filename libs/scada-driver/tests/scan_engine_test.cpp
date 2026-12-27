// The scan of local I/O (driver interface contract 13.1, 13.5; #287,
// D-252): read_inputs each cycle, each sample to its tag, a failed read
// COMM_FAIL, staleness, on the test HAL.

#include "scan_engine.h"
#include "scan_hosts.h"

#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/transport.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "system_tags.h"
#include "test_hal.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace scada::driver::test {
namespace {

using detail::SampleKindFault;
using detail::ScanChannel;
using detail::ScanCounts;
using detail::ScanEngine;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::int64_t SECOND_NS = 1'000'000'000;

// Two devices on one channel: d1 has input `button` (line 3) and output
// `lamp` (line 5); d2 has input `sensor` (line 7). Each input has a
// `max_age` of 1 s.
std::string two_devices() {
    return one_device(
               "          - { name: button, max_age: 1s, address: { line: 3, "
               "direction: input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n") +
           "      - name: d2\n"
           "        unit_id: 2\n"
           "        points:\n"
           "          - { name: sensor, max_age: 1s, address: { line: 7, "
           "direction: input } }\n"
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true }\n";
}

// A clock a HAL call can move, to make a call slow.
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

class ScanEngineTest : public ::testing::Test {
protected:
    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, two_devices());
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .state = state_.get(),
                        .tags = &tags_,
                        .host = &test::no_control()}};
        auto made = ScanEngine::create(hal_, channels, clock_);
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    [[nodiscard]] TestLines& lines() { return lines_; }
    [[nodiscard]] StepClock& clock() { return clock_; }
    [[nodiscard]] RecordingTags& tags() { return tags_; }
    [[nodiscard]] ScanEngine& engine() { return *engine_; }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    StepClock clock_;
    RecordingTags tags_;
    std::unique_ptr<ScanEngine> engine_;
};

TEST_F(ScanEngineTest, EachInputIsWrittenToItsOwnDeviceAndPoint) {
    lines().lines[3].level = false;
    lines().lines[7].level = true;
    engine().scan();
    const RecordingTags::Written button = tags().point(0, 0);
    const RecordingTags::Written sensor = tags().point(1, 0);
    EXPECT_EQ(button.writes, 1);
    EXPECT_EQ(button.quality, tag::Quality::GOOD);
    EXPECT_EQ(button.value, 0);
    EXPECT_EQ(sensor.writes, 1);
    EXPECT_EQ(sensor.quality, tag::Quality::GOOD);
    EXPECT_EQ(sensor.value, 1);
    // The output's point is not read: a local output is never refreshed
    // (13.2).
    EXPECT_EQ(tags().point(0, 1).writes, 0);
    // One delivery of the read per channel and scan; the first scan also
    // writes the output's `<output>.failsafe` (0, NONE) in one of its own
    // (D-272), and later scans do not repeat it.
    ASSERT_EQ(tags().deliveries().size(), 2U);
    EXPECT_EQ(tags().fail_safe(0, 0), 0);
    EXPECT_EQ(tags().fail_safe_writes().size(), 1U);
    EXPECT_FALSE(tags().nested());
    EXPECT_EQ(engine().counts(0).reads, 1U);
    EXPECT_EQ(engine().counts(0).stray_samples, 0U);
    engine().scan();
    EXPECT_EQ(tags().deliveries().size(), 3U);
    EXPECT_EQ(tags().fail_safe_writes().size(), 1U);
}

TEST_F(ScanEngineTest, AFailedReadIsCommFailOnEveryInput) {
    engine().scan();
    lines().failing_reads = 1;
    engine().scan();
    EXPECT_EQ(tags().point(0, 0).quality, tag::Quality::BAD);
    EXPECT_TRUE(tags().has_flag(0, 0, tag::QualityFlag::COMM_FAIL));
    EXPECT_TRUE(tags().has_flag(1, 0, tag::QualityFlag::COMM_FAIL));
    EXPECT_EQ(tags().point(0, 1).writes, 0);
    EXPECT_EQ(engine().counts(0).read_failures, 1U);
    // The next read is good again.
    engine().scan();
    EXPECT_EQ(tags().point(1, 0).quality, tag::Quality::GOOD);
    EXPECT_FALSE(tags().has_flag(1, 0, tag::QualityFlag::COMM_FAIL));
}

TEST_F(ScanEngineTest, AnInputNotConfirmedWithinMaxAgeGoesStale) {
    engine().scan();
    ASSERT_FALSE(tags().has_flag(0, 0, tag::QualityFlag::STALE));
    // Every read fails from now on; 1 s later the last values are stale.
    lines().failing_reads = 1'000;
    clock().advance(2 * SECOND_NS);
    engine().scan();
    EXPECT_TRUE(tags().has_flag(0, 0, tag::QualityFlag::STALE));
    EXPECT_TRUE(tags().has_flag(1, 0, tag::QualityFlag::STALE));
}

// A backend that leaves an input out of an OK read must not hold its last
// value GOOD: the input is COMM_FAIL for that scan, and counted (D-252).
TEST_F(ScanEngineTest, AnInputAnOkReadLeftOutIsCommFail) {
    engine().scan();
    ASSERT_EQ(tags().point(1, 0).quality, tag::Quality::GOOD);
    // Index 2 within the channel: d2's `sensor`.
    lines().omitted_point = 2;
    engine().scan();
    EXPECT_EQ(tags().point(1, 0).quality, tag::Quality::BAD);
    EXPECT_TRUE(tags().has_flag(1, 0, tag::QualityFlag::COMM_FAIL));
    EXPECT_EQ(tags().point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(tags().point(0, 1).writes, 0);
    EXPECT_EQ(engine().counts(0).missing_samples, 1U);
    EXPECT_EQ(engine().counts(0).read_failures, 0U);
    lines().omitted_point.reset();
    engine().scan();
    EXPECT_EQ(tags().point(1, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(engine().counts(0).missing_samples, 1U);
}

// A sample naming an output's point, or past the channel's points, is
// stray: counted, never written.
TEST_F(ScanEngineTest, ASampleNamingAnOutputOrNoPointIsStray) {
    // Index 1 is d1's output `lamp`; index 9 names no point.
    lines().extra_samples = {1, 9};
    engine().scan();
    EXPECT_EQ(tags().point(0, 1).writes, 0);
    EXPECT_EQ(engine().counts(0).stray_samples, 2U);
    EXPECT_EQ(tags().point(0, 0).writes, 1);
    EXPECT_EQ(tags().point(1, 0).writes, 1);
}

// The buffer holds one sample per point of the largest channel (3 here):
// a sample beyond it is dropped by the sink and counted stray.
TEST_F(ScanEngineTest, SamplesBeyondTheBufferAreCountedStray) {
    // Two inputs' own samples, then two more: one fits, one is dropped.
    lines().extra_samples = {1, 1};
    engine().scan();
    EXPECT_EQ(engine().counts(0).stray_samples, 2U);
    EXPECT_EQ(tags().point(0, 1).writes, 0);
    EXPECT_EQ(engine().counts(0).missing_samples, 0U);
}

// A sample of another kind than its point's raw type is a protocol fault:
// BAD with OUT_OF_RANGE, counted in the device's `invalid`, and the
// device's first one kept for the main thread's one record (D-376).
TEST_F(ScanEngineTest, ASampleOfAnotherKindIsBadCountedAndKeptOnce) {
    // Index 2 within the channel: d2's `sensor`, point 0 of device 1.
    lines().wrong_kind_point = 2;
    lines().lines[7].level = true;
    engine().scan();
    EXPECT_EQ(tags().point(1, 0).quality, tag::Quality::BAD);
    EXPECT_TRUE(tags().has_flag(1, 0, tag::QualityFlag::OUT_OF_RANGE));
    EXPECT_EQ(tags().point(0, 0).quality, tag::Quality::GOOD);
    const detail::LocalChannel* const local = engine().local(0);
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(local->devices.at(1).counts.invalid, 1U);
    EXPECT_EQ(local->devices.at(0).counts.invalid, 0U);
    EXPECT_FALSE(engine().sample_kind(0, 0).has_value());
    // None reads as a point no device has, so that it fails the checks.
    constexpr SampleKindFault NONE{.point = 99, .kind = RawKind::BOOL};
    const SampleKindFault first = engine().sample_kind(0, 1).value_or(NONE);
    EXPECT_EQ(first.point, 0U);
    EXPECT_EQ(first.kind, RawKind::UNSIGNED);
    // A second mismatch, of another kind: counted, and the first one kept,
    // its point and kind (the record names the first, D-376).
    lines().wrong_kind = RawKind::SIGNED;
    engine().scan();
    EXPECT_EQ(local->devices.at(1).counts.invalid, 2U);
    const SampleKindFault kept = engine().sample_kind(0, 1).value_or(NONE);
    EXPECT_EQ(kept.point, 0U);
    EXPECT_EQ(kept.kind, RawKind::UNSIGNED);
    // The sample of the raw type again: GOOD, and nothing counted.
    lines().wrong_kind_point.reset();
    engine().scan();
    EXPECT_EQ(tags().point(1, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(local->devices.at(1).counts.invalid, 2U);
}

TEST_F(ScanEngineTest, ACallOverOneMillisecondIsCountedSlow) {
    engine().scan();
    EXPECT_EQ(engine().counts(0).slow_calls, 0U);
    lines().before_read = [this] { clock().advance(2'000'000); };
    engine().scan();
    EXPECT_EQ(engine().counts(0).slow_calls, 1U);
}

// A null state is a channel whose open failed (D-265); a channel without
// its sink cannot be served.
TEST(ScanEngineCreate, AChannelWithoutItsSinkIsRefused) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, two_devices());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const StepClock clock;
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .state = nullptr,
                    .tags = nullptr}};
    const auto made = ScanEngine::create(hal, channels, clock);
    EXPECT_EQ(made.status().code(), StatusCode::INVALID_ARGUMENT);
    // A sink but no host: refused too (D-272).
    RecordingTags tags;
    const std::array<ScanChannel, 1> hostless{
        ScanChannel{.compiled = &compiled.config.channels.at(0),
                    .state = nullptr,
                    .tags = &tags}};
    EXPECT_EQ(ScanEngine::create(hal, hostless, clock).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

TEST(ScanEngineCreate, CountsOfAnUnknownChannelAreZero) {
    TestLines lines;
    const TestHal hal(lines);
    const StepClock clock;
    auto made = ScanEngine::create(hal, {}, clock);
    ASSERT_TRUE(made.ok());
    const ScanCounts counts = made.value()->counts(3);
    EXPECT_EQ(counts.reads, 0U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
