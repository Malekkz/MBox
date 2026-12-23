// The framework's CW-606 and CW-608 (configuration schemas 10.6; driver
// interface contract 6.4, 7.1; D-122, D-341): what a poll group needs per
// period at the pacing and on the line, and the warning when that exceeds
// its period, at each threshold.

#include "pacing_warnings.h"

#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/timing.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::detail {
namespace {

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
constexpr std::int64_t MILLISECOND = 1'000'000;
constexpr std::int64_t SECOND = 1'000'000'000;

// The test protocol, whose every request encodes to `length` bytes and
// allows an answer of `answer` bytes, so that the line times are known.
class SizedProtocol final : public FrameProtocol {
public:
    SizedProtocol(std::size_t length, std::size_t answer)
        : length_(length), answer_(answer) {}

    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override {
        return inner_.configure(config, out, errors);
    }
    [[nodiscard]] DeviceCaps device_caps(
        const CompiledDevice& /*device*/) const noexcept override {
        return DeviceCaps{.max_read_units = 1,
                          .max_write_units = 1,
                          .max_frame_bytes = 256,
                          .max_decoded_text_bytes = 0};
    }
    [[nodiscard]] PointCaps point_caps(
        const CompiledPoint& point) const noexcept override {
        return inner_.point_caps(point);
    }
    [[nodiscard]] Status plan(const CompiledDevice& device,
                              const ReadRules& rules,
                              ReadPlan& out) const noexcept override {
        return inner_.plan(device, rules, out);
    }
    SCADA_RT [[nodiscard]] EncodeResult encode(
        const CompiledDevice& /*device*/, ChannelState& /*channel*/,
        const Request& /*request*/, Attempt& /*attempt*/,
        TxBuffer& out) const noexcept override {
        if (length_ > out.bytes.size()) {
            return {};
        }
        return EncodeResult{.kind = EncodeResult::Kind::OK,
                            .length = length_,
                            .expected_max = answer_};
    }
    SCADA_RT [[nodiscard]] FrameState frame_state(
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> received) const noexcept override {
        return inner_.frame_state(request, attempt, received);
    }
    SCADA_RT [[nodiscard]] DecodeResult decode(
        const CompiledDevice& device, DeviceState& state,
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> frame,
        SampleSink& out) const noexcept override {
        return inner_.decode(device, state, request, attempt, frame, out);
    }

private:
    test::TestProtocol inner_;
    std::size_t length_;
    std::size_t answer_;
};

// A device with `requests` planned requests in poll group 0 of `groups`.
CompiledDevice device_with(std::string name, std::size_t requests,
                           std::int64_t interval_ns = 0,
                           std::size_t groups = 1) {
    CompiledDevice device;
    device.name = std::move(name);
    device.pacing.min_request_interval_ns = interval_ns;
    device.plan.by_group.assign(groups, {});
    for (std::size_t index = 0; index < requests; ++index) {
        device.plan.requests.push_back(Request{});
        device.plan.by_group[0].push_back(static_cast<std::uint32_t>(index));
    }
    return device;
}

// A channel with one poll group of `period_ns`, paced at `interval_ns`.
CompiledChannel channel_with(std::int64_t period_ns,
                             std::int64_t interval_ns = 0) {
    CompiledChannel channel;
    channel.name = "c1";
    channel.pacing.min_request_interval_ns = interval_ns;
    channel.poll_groups.push_back(
        CompiledPollGroup{.name = "fast", .period_ns = period_ns});
    return channel;
}

// `channel` on a serial line at 10,000 bit/s in 8N1 (10 bits a
// character): a character takes exactly 1 ms, the 3.5-character silence
// 3.5 ms.
CompiledChannel& on_serial(CompiledChannel& channel) {
    channel.transport = TransportKind::SERIAL;
    channel.line = LineTiming{.bit_rate = 10'000, .bits_per_char = BITS_8N1};
    return channel;
}

// The warnings `channel` gives, each at a place of its own.
std::vector<conf::Diagnostic> warnings_of(const CompiledChannel& channel,
                                          const FrameProtocol& protocol) {
    std::vector<conf::Diagnostic> places(channel.poll_groups.size());
    for (std::size_t index = 0; index < places.size(); ++index) {
        places[index].location.file = "drivers/modbus/c1.yaml";
        places[index].location.line = static_cast<std::uint32_t>(index + 3);
        places[index].location.column = 5;
    }
    conf::Diagnostics out;
    warn_unservable_groups(channel, protocol, places, out);
    conf::Report report;
    out.move_into(report);
    EXPECT_EQ(report.error_count, 0U);
    return report.warnings;
}

// Function statics, so that a constructor that throws fails one test.
const SizedProtocol& tcp_sizes() {
    static const SizedProtocol SIZES{12, 9};
    return SIZES;
}

// 10 devices of one request each, a 1 s period, paced at `interval`.
CompiledChannel ten_devices_paced_at(std::int64_t interval) {
    CompiledChannel channel = channel_with(SECOND, interval);
    for (int index = 0; index < 10; ++index) {
        channel.devices.push_back(device_with("d" + std::to_string(index), 1));
    }
    return channel;
}

TEST(PacingNeed, AtTheChannelsIntervalTheGroupFits) {
    const CompiledChannel channel = ten_devices_paced_at(100 * MILLISECOND);
    EXPECT_EQ(group_needs(channel, tcp_sizes()).at(0).paced_ns, SECOND);
    EXPECT_TRUE(warnings_of(channel, tcp_sizes()).empty());
}

TEST(PacingNeed, OneNanosecondOverTheChannelsIntervalIsCw606) {
    const CompiledChannel channel = ten_devices_paced_at(100 * MILLISECOND + 1);
    EXPECT_EQ(group_needs(channel, tcp_sizes()).at(0).paced_ns, SECOND + 10);
    const std::vector<conf::Diagnostic> warnings =
        warnings_of(channel, tcp_sizes());
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_EQ(conf::code_text(warnings.front()), "CW-606");
    EXPECT_EQ(warnings.front().message,
              "channel c1: poll group fast needs about 1001ms per cycle at "
              "the configured pacing, its period is 1s");
    EXPECT_EQ(warnings.front().location.file, "drivers/modbus/c1.yaml");
    EXPECT_EQ(warnings.front().location.line, 3U);
}

TEST(PacingNeed, TheIssuesGatewayNeedsTwoSecondsForAOneSecondPeriod) {
    // #521: 20 units of one request each behind a channel paced at 100 ms.
    CompiledChannel channel = channel_with(SECOND, 100 * MILLISECOND);
    for (int index = 0; index < 20; ++index) {
        channel.devices.push_back(device_with("u" + std::to_string(index), 1));
    }
    const std::vector<conf::Diagnostic> warnings =
        warnings_of(channel, tcp_sizes());
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_NE(warnings.front().message.find("needs about 2s per cycle"),
              std::string::npos)
        << warnings.front().message;
}

TEST(PacingNeed, AUnitsOwnIntervalBindsAtItsThreshold) {
    // 4 requests to one device paced at 250 ms: 1 s, no warning.
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 4, 250 * MILLISECOND));
    EXPECT_EQ(group_needs(channel, tcp_sizes()).at(0).paced_ns, SECOND);
    EXPECT_TRUE(warnings_of(channel, tcp_sizes()).empty());

    channel.devices.front().pacing.min_request_interval_ns =
        250 * MILLISECOND + 1;
    EXPECT_EQ(group_needs(channel, tcp_sizes()).at(0).paced_ns, SECOND + 4);
    EXPECT_EQ(warnings_of(channel, tcp_sizes()).size(), 1U);
}

TEST(PacingNeed, DevicesOfOneUnitArePacedAsOneAtTheLargestInterval) {
    // Two devices sharing unit 1 (3.4): 2 + 3 requests at the larger 250 ms
    // is 1.25 s. Taken apart, the slower alone would be 750 ms.
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 2, 100 * MILLISECOND));
    channel.devices.push_back(device_with("d2", 3, 250 * MILLISECOND));
    channel.devices[0].unit = 1;
    channel.devices[1].unit = 1;
    EXPECT_EQ(group_needs(channel, tcp_sizes()).at(0).paced_ns,
              1'250 * MILLISECOND);
    EXPECT_EQ(warnings_of(channel, tcp_sizes()).size(), 1U);

    channel.devices[1].unit = CompiledDevice::OWN_UNIT;
    EXPECT_EQ(group_needs(channel, tcp_sizes()).at(0).paced_ns,
              750 * MILLISECOND);
    EXPECT_TRUE(warnings_of(channel, tcp_sizes()).empty());
}

TEST(PacingNeed, ADisabledDeviceOrChannelNeedsNothing) {
    CompiledChannel channel = channel_with(SECOND, 100 * MILLISECOND);
    for (int index = 0; index < 11; ++index) {
        channel.devices.push_back(device_with("d" + std::to_string(index), 1));
    }
    EXPECT_EQ(warnings_of(channel, tcp_sizes()).size(), 1U);
    channel.devices.back().enabled = false;
    EXPECT_TRUE(warnings_of(channel, tcp_sizes()).empty());
    channel.devices.back().enabled = true;
    channel.enabled = false;
    EXPECT_EQ(group_needs(channel, tcp_sizes()).at(0).paced_ns, 0);
    EXPECT_TRUE(warnings_of(channel, tcp_sizes()).empty());
}

TEST(PacingNeed, OnlyTheGroupsOwnRequestsCount) {
    // A request of another group is not counted: the figure is a lower
    // bound, as the message's "about" says.
    CompiledChannel channel = channel_with(SECOND, 100 * MILLISECOND);
    channel.poll_groups.push_back(
        CompiledPollGroup{.name = "slow", .period_ns = 10 * SECOND});
    CompiledDevice device = device_with("d1", 10, 0, 2);
    device.plan.requests.push_back(Request{});
    device.plan.by_group[1].push_back(10);
    channel.devices.push_back(std::move(device));
    const std::vector<GroupNeed> needs = group_needs(channel, tcp_sizes());
    EXPECT_EQ(needs.at(0).paced_ns, SECOND);
    EXPECT_EQ(needs.at(1).paced_ns, 100 * MILLISECOND);
    EXPECT_TRUE(warnings_of(channel, tcp_sizes()).empty());
}

// 9 bytes out and 9 back at 10,000 bit/s 8N1, with two silences of 3.5
// characters: 9 + 3.5 + 9 + 3.5 = 25 ms a request.
const SizedProtocol& serial_sizes() {
    static const SizedProtocol SIZES{9, 9};
    return SIZES;
}

TEST(LineNeed, FortyExchangesOfTwentyFiveMillisecondsFillOneSecond) {
    CompiledChannel channel = channel_with(SECOND);
    on_serial(channel);
    channel.devices.push_back(device_with("d1", 40));
    EXPECT_EQ(group_needs(channel, serial_sizes()).at(0).line_ns, SECOND);
    EXPECT_TRUE(warnings_of(channel, serial_sizes()).empty());

    channel.devices.front() = device_with("d1", 41);
    EXPECT_EQ(group_needs(channel, serial_sizes()).at(0).line_ns,
              SECOND + 25 * MILLISECOND);
    const std::vector<conf::Diagnostic> warnings =
        warnings_of(channel, serial_sizes());
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_EQ(conf::code_text(warnings.front()), "CW-608");
    EXPECT_EQ(warnings.front().message,
              "channel c1: poll group fast needs 1025ms on the line, its "
              "period is 1s");
}

TEST(LineNeed, TheSilencesCountAndTurnaroundOnceAnExchange) {
    // Without them, 40 requests would be 720 ms. A turnaround of 5 ms is
    // added to the gap before each next request: 40 x 30 ms is 1.2 s.
    CompiledChannel channel = channel_with(SECOND);
    on_serial(channel);
    channel.line.turnaround_ns = 5 * MILLISECOND;
    channel.devices.push_back(device_with("d1", 40));
    EXPECT_EQ(group_needs(channel, serial_sizes()).at(0).line_ns,
              1'200 * MILLISECOND);
    EXPECT_EQ(warnings_of(channel, serial_sizes()).size(), 1U);
}

TEST(LineNeed, PacingAloneIsCw606AndNotCw608) {
    // 26 requests of 25 ms on the line are 650 ms; paced at 40 ms they
    // need 1040 ms. The pacing is CW-606's, not the line's (D-341).
    CompiledChannel channel = channel_with(SECOND, 40 * MILLISECOND);
    on_serial(channel);
    channel.devices.push_back(device_with("d1", 26));
    const GroupNeed need = group_needs(channel, serial_sizes()).at(0);
    EXPECT_EQ(need.line_ns, 650 * MILLISECOND);
    EXPECT_EQ(need.paced_ns, 1040 * MILLISECOND);
    const std::vector<conf::Diagnostic> warnings =
        warnings_of(channel, serial_sizes());
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_EQ(conf::code_text(warnings.front()), "CW-606");
}

TEST(LineNeed, TheFramesAloneOverThePeriodAreCw608AndNotCw606) {
    // 200 bytes out and 200 back at 1 ms a character, with 7 ms of
    // silences: 407 ms an exchange, 3 of them 1221 ms. No pacing.
    const SizedProtocol long_frames{200, 200};
    CompiledChannel channel = channel_with(SECOND);
    on_serial(channel);
    channel.devices.push_back(device_with("d1", 3));
    const GroupNeed need = group_needs(channel, long_frames).at(0);
    EXPECT_EQ(need.line_ns, 1221 * MILLISECOND);
    EXPECT_EQ(need.paced_ns, 0);
    const std::vector<conf::Diagnostic> warnings =
        warnings_of(channel, long_frames);
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_EQ(conf::code_text(warnings.front()), "CW-608");
    EXPECT_EQ(warnings.front().message,
              "channel c1: poll group fast needs 1221ms on the line, its "
              "period is 1s");
}

TEST(LineNeed, AStreamHasNoLineTime) {
    // On `tcp` and `rtu_over_tcp` the line is not seen (CS 4.11).
    for (const TransportKind transport :
         {TransportKind::TCP, TransportKind::RTU_OVER_TCP}) {
        CompiledChannel channel = channel_with(SECOND);
        channel.transport = transport;
        channel.line =
            LineTiming{.bit_rate = 10'000, .bits_per_char = BITS_8N1};
        channel.devices.push_back(device_with("d1", 200));
        EXPECT_EQ(group_needs(channel, serial_sizes()).at(0).line_ns, 0);
        EXPECT_TRUE(warnings_of(channel, serial_sizes()).empty());
    }
}

TEST(LineNeed, ARequestThatDoesNotEncodeCountsNothing) {
    // A request longer than the device's largest frame is refused by the
    // encode, so it adds no line time.
    const SizedProtocol too_long{300, 9};
    CompiledChannel channel = channel_with(SECOND);
    on_serial(channel);
    channel.devices.push_back(device_with("d1", 200));
    EXPECT_EQ(group_needs(channel, too_long).at(0).line_ns, 0);
}

TEST(PacingWarnings, AGroupWithoutAPlaceIsSkipped) {
    CompiledChannel channel = channel_with(SECOND, 100 * MILLISECOND);
    for (int index = 0; index < 20; ++index) {
        channel.devices.push_back(device_with("u" + std::to_string(index), 1));
    }
    conf::Diagnostics out;
    warn_unservable_groups(channel, tcp_sizes(), {}, out);
    EXPECT_EQ(out.warning_count(), 0U);
}

TEST(PacingWarnings, ADurationIsRoundedUpToTheMillisecond) {
    EXPECT_EQ(warning_duration(0), "0s");
    EXPECT_EQ(warning_duration(1), "1ms");
    EXPECT_EQ(warning_duration(SECOND), "1s");
    EXPECT_EQ(warning_duration(SECOND + 1), "1001ms");
    EXPECT_EQ(warning_duration(1'500 * MILLISECOND), "1500ms");
    EXPECT_EQ(warning_duration(2 * SECOND), "2s");
}

TEST(PacingNeed, ANeedSaturatesInsteadOfOverflowing) {
    CompiledChannel channel =
        channel_with(SECOND, std::numeric_limits<std::int64_t>::max() / 2);
    channel.devices.push_back(device_with("d1", 3));
    EXPECT_EQ(group_needs(channel, tcp_sizes()).at(0).paced_ns,
              std::numeric_limits<std::int64_t>::max());
}
// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
