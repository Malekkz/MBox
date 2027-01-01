// The system tags of a channel and its devices on the fake clock (driver
// interface contract 11.1, conformance test 34; decision D-146; PR 159
// review M1 to M3, S1): states at once, counters, times and averages at
// most once a second and only when they changed, their last values at the
// stop, and the states the stop leaves.

#include "../src/system_tags.h"

#include "channel_builder.h"
#include "loopback.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/identity.h"
#include "scada/driver/plan.h"
#include "scada/tag/scada_tag.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

using detail::CHANNEL_SIGNALS;
using detail::ChannelSignal;
using detail::ConfigState;
using detail::DEVICE_SIGNALS;
using detail::DeviceSignal;
using detail::ProcessSignal;
using detail::ProcessTags;
using detail::SystemTagHandles;
using detail::SystemTags;
using Fault = SimBus::Fault;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the times and counts are the test data

constexpr std::int64_t LATENCY = MILLISECOND;
// 11.1: at most once every 10 s (D-389); not PERIOD_NS, so that a shorter
// period fails the tests.
constexpr std::int64_t PERIOD = 10 * SECOND;

// One write a SystemTags made: the slot (its handle is its index) and the
// value's bits, at the fake clock's time.
struct Recorded {
    std::uint32_t slot = 0;
    std::uint64_t bits = 0;
    std::int64_t at_ns = 0;
};

// What the recording write saw; a test resets it. The write function is a
// plain function pointer, so it reaches its record through this.
struct Recorder {
    std::vector<Recorded> writes;
    std::int64_t now_ns = 0;
    std::uint32_t refuse = SCADA_INVALID_HANDLE;  // a handle it refuses
    // The STRING writes: the slot and the text.
    std::vector<std::pair<std::uint32_t, std::string>> texts;
};

Recorder& recorder() {
    static Recorder instance;
    return instance;
}

int record(scada_ctx* /*ctx*/, std::uint32_t handle, const scada_value* value) {
    Recorder& seen = recorder();
    if (handle == seen.refuse) {
        return SCADA_E_NOT_OWNER;
    }
    seen.writes.push_back(
        {.slot = handle, .bits = value->value, .at_ns = seen.now_ns});
    return SCADA_OK;
}

int record_text(scada_ctx* /*ctx*/, std::uint32_t handle, const char* text,
                std::size_t length, std::uint8_t /*quality*/,
                std::uint16_t /*flags*/, std::int64_t /*source_time_ns*/) {
    recorder().texts.emplace_back(handle, std::string(text, length));
    return SCADA_OK;
}

std::uint32_t device_slot(std::size_t groups, DeviceSignal signal,
                          std::size_t device = 0) {
    return static_cast<std::uint32_t>(CHANNEL_SIGNALS + groups +
                                      (device * DEVICE_SIGNALS) +
                                      static_cast<std::size_t>(signal));
}

// The writes of `slot`, in order.
std::vector<Recorded> writes_of(std::uint32_t slot) {
    std::vector<Recorded> out;
    for (const Recorded& write : recorder().writes) {
        if (write.slot == slot) {
            out.push_back(write);
        }
    }
    return out;
}

// A channel of `devices` devices in the fast group (200 ms), the last one
// disabled when `disabled_last`, its system tags recorded; the engine runs
// on the fake clock and the tags are published after each step, as the
// worker does.
// NOLINTBEGIN(misc-non-private-member-variables-in-classes): a test rig whose parts are its interface
struct Rig {
    explicit Rig(std::uint8_t devices = 1, bool disabled_last = false)
        : Rig(make(devices, disabled_last), devices) {}

    // `compiled`, its devices on units 1 to `units`.
    Rig(CompiledChannel compiled, std::uint8_t units)
        : channel(std::move(compiled)),
          transport(bus, clock, LATENCY),
          engine(channel, protocol, transport, clock, sink),
          system(nullptr, handles(channel)) {
        for (std::uint8_t unit = 1; unit <= units; ++unit) {
            bus.map(unit, 0, 0, 9);
        }
        recorder() = Recorder{};
    }

    static CompiledChannel make(std::uint8_t devices, bool disabled_last) {
        std::vector<DeviceSpec> specs;
        for (std::uint8_t unit = 1; unit <= devices; ++unit) {
            specs.push_back({.name = "d" + std::to_string(unit),
                             .unit_id = unit,
                             .points = adjacent(0, 1, 0)});
        }
        CompiledChannel out = make_channel(specs, ReadRules{.max_units = 4});
        out.transport = TransportKind::TCP;
        if (disabled_last) {
            out.devices.back().enabled = false;
        }
        return out;
    }

    static SystemTagHandles handles(const CompiledChannel& compiled) {
        SystemTagHandles out;
        out.write = &record;
        out.write_text = &record_text;
        out.groups = compiled.poll_groups.size();
        out.devices = compiled.devices.size();
        out.identity_texts.resize(out.devices);
        const std::size_t slots =
            CHANNEL_SIGNALS + out.groups + (out.devices * DEVICE_SIGNALS);
        for (std::size_t slot = 0; slot < slots; ++slot) {
            out.slots.push_back({.handle = static_cast<std::uint32_t>(slot),
                                 .type = SCADA_TYPE_UINT64});
        }
        return out;
    }

    void publish(bool all) {
        recorder().now_ns = clock.monotonic_ns();
        (void)system.publish(engine, channel, clock.monotonic_ns(), all);
    }

    // Steps until `end_ns`, publishing after each step.
    void run_until(std::int64_t end_ns) {
        while (clock.monotonic_ns() <= end_ns) {
            const std::int64_t next = engine.step();
            publish(false);
            clock.advance_to(std::min(next, end_ns + 1));
        }
    }

    [[nodiscard]] std::uint32_t slot(DeviceSignal signal,
                                     std::size_t device = 0) const {
        return device_slot(channel.poll_groups.size(), signal, device);
    }

    CompiledChannel channel;
    SimBus bus;
    SimClock clock;
    SimTransport transport;
    RecordingTags sink;
    TestProtocol protocol;
    ChannelEngine engine;
    SystemTags system;
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

// One device whose point 0 (register 0, which the bus holds at 0) its
// identity check reads, equal to `expected`.
CompiledChannel identified(std::int64_t expected) {
    CompiledChannel channel = Rig::make(1, false);
    CompiledDevice& device = channel.devices[0];
    IdentityCheck check;
    check.point = 0;
    check.kind = IdentityCheck::Kind::EQUALS;
    check.values = {
        ExpectedValue{.type = device.points[0].rules.tag_type, .i = expected}};
    device.identify = {check};
    device.plan = ReadPlan{};
    device.plan.by_group.resize(channel.poll_groups.size());
    EXPECT_TRUE(TestProtocol{}
                    .plan(device, ReadRules{.max_units = 4}, device.plan)
                    .ok());
    return channel;
}

TEST(SystemTags, TheIdentityTagsAreWrittenOnceThereIsAVerdict) {
    // D-147: no write before the verdict, then `identity_ok` and the text.
    Rig rig(identified(0), 1);
    rig.publish(true);
    EXPECT_TRUE(writes_of(rig.slot(DeviceSignal::IDENTITY_OK)).empty());
    EXPECT_TRUE(recorder().texts.empty());
    rig.run_until(SECOND);
    const std::vector<Recorded> matched =
        writes_of(rig.slot(DeviceSignal::IDENTITY_OK));
    ASSERT_EQ(matched.size(), 1U);
    EXPECT_EQ(matched.front().bits, 1U);
    ASSERT_EQ(recorder().texts.size(), 1U);
    EXPECT_EQ(
        recorder().texts.front(),
        std::make_pair(rig.slot(DeviceSignal::IDENTITY), std::string("0")));
    // Unchanged: not written again; with `all`, written again.
    rig.run_until(3 * SECOND);
    EXPECT_EQ(recorder().texts.size(), 1U);
    rig.publish(true);
    EXPECT_EQ(recorder().texts.size(), 2U);
}

TEST(SystemTags, AMismatchWritesIdentityOkFalse) {
    Rig rig(identified(5), 1);
    rig.run_until(SECOND);
    const std::vector<Recorded> matched =
        writes_of(rig.slot(DeviceSignal::IDENTITY_OK));
    ASSERT_EQ(matched.size(), 1U);
    EXPECT_EQ(matched.front().bits, 0U);
}

TEST(SystemTags, RestartsAreACounter) {
    // A device without checks: `restarts` 0, written with the counters.
    Rig rig;
    rig.publish(true);
    const std::vector<Recorded> restarts =
        writes_of(rig.slot(DeviceSignal::RESTARTS));
    ASSERT_EQ(restarts.size(), 1U);
    EXPECT_EQ(restarts.front().bits, 0U);
}

TEST(SystemTags, TheIdentityTextIsWrittenAgainWhenItChanges) {
    // A mismatch shows "0"; the device fixed, the re-check's match shows
    // "5" (PR 177 S2). Each text once: compared byte by byte (S3).
    Rig rig(identified(5), 1);
    rig.run_until(SECOND);
    ASSERT_EQ(recorder().texts.size(), 1U);
    EXPECT_EQ(recorder().texts.back().second, "0");
    rig.bus.set(1, 0, 0, 5);
    rig.run_until(30 * SECOND);
    ASSERT_EQ(recorder().texts.size(), 2U);
    EXPECT_EQ(
        recorder().texts.back(),
        std::make_pair(rig.slot(DeviceSignal::IDENTITY), std::string("5")));
}

// Runs `rig` until `until`; the identity texts written so far, in order.
std::vector<std::string> texts_until(Rig& rig, std::int64_t until) {
    rig.run_until(until);
    std::vector<std::string> texts;
    for (const auto& [slot, text] : recorder().texts) {
        if (slot == rig.slot(DeviceSignal::IDENTITY)) {
            texts.push_back(text);
        }
    }
    return texts;
}

TEST(SystemTags, EveryByteAndTheLengthOfTheTextAreCompared) {
    // Mismatches all: "10", then "12" (same length, same first byte), then
    // "1" (a prefix): each is written (PR 177 delta, item 3).
    Rig rig(identified(5), 1);
    rig.bus.set(1, 0, 0, 10);
    EXPECT_EQ(texts_until(rig, SECOND), std::vector<std::string>{"10"});
    rig.bus.set(1, 0, 0, 12);
    EXPECT_EQ(texts_until(rig, 30 * SECOND),
              (std::vector<std::string>{"10", "12"}));
    rig.bus.set(1, 0, 0, 1);
    EXPECT_EQ(texts_until(rig, 60 * SECOND),
              (std::vector<std::string>{"10", "12", "1"}));
}

TEST(SystemTags, RestartsCarryTheirCount) {
    // `decreases` on point 0: 5, then 3, is one restart (PR 177 S2).
    CompiledChannel channel = Rig::make(1, false);
    channel.devices[0].restart_indication = {
        RestartRule{.point = 0, .kind = RestartRule::Kind::DECREASES}};
    Rig rig(std::move(channel), 1);
    rig.bus.set(1, 0, 0, 5);
    rig.run_until(SECOND);
    rig.bus.set(1, 0, 0, 3);
    rig.run_until(PERIOD + SECOND);
    const std::vector<Recorded> restarts =
        writes_of(rig.slot(DeviceSignal::RESTARTS));
    ASSERT_FALSE(restarts.empty());
    EXPECT_EQ(restarts.back().bits, 1U);
}

TEST(SystemTags, ACounterIsWrittenAtMostOncePerPeriod) {
    Rig rig;
    rig.publish(true);
    rig.run_until(5 * PERIOD);
    const std::vector<Recorded> requests =
        writes_of(rig.slot(DeviceSignal::REQUESTS));
    // Five requests a second: written at 0 (9.1), then once a period.
    ASSERT_GE(requests.size(), 5U);
    for (std::size_t index = 1; index < requests.size(); ++index) {
        EXPECT_GE(requests[index].at_ns - requests[index - 1].at_ns, PERIOD)
            << index;
        EXPECT_NE(requests[index].bits, requests[index - 1].bits) << index;
    }
}

TEST(SystemTags, AStateIsWrittenInTheStepThatChangedIt) {
    Rig rig;
    rig.publish(true);
    rig.run_until(2 * SECOND);
    const std::vector<Recorded> states =
        writes_of(rig.slot(DeviceSignal::STATE));
    // CONNECTING at 0, INITIALISING at the connect, RUNNING at the first
    // answer: all inside the first counter period.
    ASSERT_GE(states.size(), 2U);
    EXPECT_EQ(std::bit_cast<std::int64_t>(states.back().bits),
              static_cast<std::int64_t>(DeviceStatus::RUNNING));
    EXPECT_LT(states.back().at_ns, PERIOD / 10);
}

// The writes of `signal` of device 0 after `fault` from 1 s to 2 s, all
// before the counters fall due again (D-389).
std::vector<Recorded> written_after(Fault fault, DeviceSignal signal,
                                    DeviceSignal held) {
    Rig rig;
    rig.publish(true);
    rig.run_until(SECOND);
    recorder().writes.clear();
    const std::int64_t due = rig.system.next_due_ns();
    rig.bus.fault(1, fault);
    rig.run_until(2 * SECOND);
    EXPECT_LT(rig.clock.monotonic_ns(), due);
    // The counter that moved with it waits for the period.
    EXPECT_TRUE(writes_of(rig.slot(held)).empty());
    return writes_of(rig.slot(signal));
}

TEST(SystemTags, LastStatusIsWrittenInTheStepThatChangedIt) {
    // D-389: it goes with the states, not with the counters. A busy
    // answer sets it, and counts a refusal, which waits.
    const std::vector<Recorded> status = written_after(
        Fault::BUSY, DeviceSignal::LAST_STATUS, DeviceSignal::REFUSALS);
    ASSERT_EQ(status.size(), 1U);
    EXPECT_EQ(std::bit_cast<std::int64_t>(status.front().bits),
              static_cast<std::int64_t>(BUSY_CODE));
}

TEST(SystemTags, PointsAbsentIsWrittenInTheStepThatChangedIt) {
    // D-389: a quality state, written as it changes; the requests wait.
    const std::vector<Recorded> absent = written_after(
        Fault::ABSENT, DeviceSignal::POINTS_ABSENT, DeviceSignal::REQUESTS);
    ASSERT_EQ(absent.size(), 1U);
    EXPECT_GT(absent.front().bits, 0U);
}

TEST(SystemTags, TheCountersAndLastOkTimeWaitTenSeconds) {
    // D-389: nothing of a counter, `last_ok_time` or an average before
    // the period, and all of them at it.
    Rig rig;
    rig.publish(true);
    recorder().writes.clear();
    rig.run_until(PERIOD - MILLISECOND);
    for (const DeviceSignal signal :
         {DeviceSignal::REQUESTS, DeviceSignal::LAST_OK_TIME,
          DeviceSignal::RESPONSE_MS}) {
        EXPECT_TRUE(writes_of(rig.slot(signal)).empty())
            << static_cast<int>(signal);
    }
    rig.run_until(PERIOD);
    EXPECT_EQ(writes_of(rig.slot(DeviceSignal::REQUESTS)).size(), 1U);
    EXPECT_EQ(writes_of(rig.slot(DeviceSignal::LAST_OK_TIME)).size(), 1U);
}

TEST(SystemTags, AnUnchangedValueIsNotWrittenAgain) {
    Rig rig;
    rig.run_until(PERIOD);  // its last step writes the counters
    recorder().writes.clear();
    // No step: no device count, time or state changed. Only the channel's
    // rate and achieved periods, which move with the time alone, may be
    // written.
    rig.clock.advance_to(rig.system.next_due_ns());
    rig.publish(false);
    const std::size_t first_device =
        CHANNEL_SIGNALS + rig.channel.poll_groups.size();
    for (const Recorded& write : recorder().writes) {
        EXPECT_LT(write.slot, first_device) << "slot " << write.slot;
    }
    recorder().writes.clear();
    rig.publish(false);  // the same instant: nothing at all
    EXPECT_TRUE(recorder().writes.empty());
}

TEST(SystemTags, TheCountersAreDueOnePeriodAfterTheirWrite) {
    Rig rig;
    rig.clock.advance_to(SECOND / 3);
    rig.publish(true);
    EXPECT_EQ(rig.system.next_due_ns(), (SECOND / 3) + PERIOD);
    rig.clock.advance_to((SECOND / 3) + (PERIOD / 2));
    rig.publish(false);  // not due: the due time stays
    EXPECT_EQ(rig.system.next_due_ns(), (SECOND / 3) + PERIOD);
}

TEST(SystemTags, TheStopWritesTheValuesThePeriodHeldBack) {
    // M1: a stop between two counter writes.
    Rig rig;
    rig.publish(true);
    rig.run_until(PERIOD + (PERIOD / 2));
    const std::uint32_t slot = rig.slot(DeviceSignal::REQUESTS);
    const std::vector<Recorded> before = writes_of(slot);
    ASSERT_FALSE(before.empty());
    const std::uint64_t sent = rig.engine.device_counts(0).requests;
    ASSERT_GT(sent, before.back().bits);  // held back by the period
    recorder().writes.clear();
    recorder().now_ns = rig.clock.monotonic_ns();
    EXPECT_TRUE(
        rig.system.flush(rig.engine, rig.channel, rig.clock.monotonic_ns()));
    const std::vector<Recorded> after = writes_of(slot);
    ASSERT_EQ(after.size(), 1U);
    EXPECT_EQ(after.front().bits, sent);
    // No state: the engine still says CONNECTED. `last_status` and
    // `points_absent` are not held back, and did not change (D-389).
    EXPECT_TRUE(writes_of(rig.slot(DeviceSignal::STATE)).empty());
    EXPECT_TRUE(
        writes_of(static_cast<std::uint32_t>(ChannelSignal::STATE)).empty());
}

TEST(SystemTags, TheStopWritesALastStatusNoPublishSaw) {
    // D-389: `flush` writes `last_status` and `points_absent` too, which a
    // step after the last publish may have changed.
    Rig rig;
    rig.publish(true);
    rig.run_until(SECOND);
    rig.bus.fault(1, Fault::BUSY);
    while (rig.engine.device_counts(0).refusals == 0) {
        rig.clock.advance_to(rig.engine.step());
    }
    recorder().writes.clear();
    recorder().now_ns = rig.clock.monotonic_ns();
    EXPECT_TRUE(
        rig.system.flush(rig.engine, rig.channel, rig.clock.monotonic_ns()));
    const std::vector<Recorded> status =
        writes_of(rig.slot(DeviceSignal::LAST_STATUS));
    ASSERT_EQ(status.size(), 1U);
    EXPECT_EQ(std::bit_cast<std::int64_t>(status.front().bits),
              static_cast<std::int64_t>(BUSY_CODE));
}

TEST(SystemTags, TheStopLeavesEveryStateNotConnected) {
    // M3: the channel DISCONNECTED, an enabled device CONNECTING, a disabled
    // one DISABLED, no pacing limit.
    Rig rig(2, true);
    rig.publish(true);
    rig.run_until(SECOND);
    recorder().writes.clear();
    EXPECT_TRUE(rig.system.stopped(rig.channel));
    const auto last = [](std::uint32_t slot) {
        const std::vector<Recorded> written = writes_of(slot);
        return written.empty()
                   ? -1
                   : std::bit_cast<std::int64_t>(written.back().bits);
    };
    EXPECT_EQ(last(static_cast<std::uint32_t>(ChannelSignal::STATE)),
              static_cast<std::int64_t>(ChannelLink::DISCONNECTED));
    EXPECT_EQ(last(rig.slot(DeviceSignal::STATE, 0)),
              static_cast<std::int64_t>(DeviceStatus::CONNECTING));
    // The disabled device was DISABLED already: not written again.
    EXPECT_EQ(last(rig.slot(DeviceSignal::STATE, 1)), -1);
}

// One device of seven requests in the fast group (200 ms), at most one
// request every 33.3 ms: a cycle takes 233.3 ms, so the group is pacing
// limited and its achieved period is no whole tenth of a ms (6.4).
CompiledChannel paced_channel() {
    CompiledChannel out = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 7, 0)}},
        ReadRules{.max_units = 1},
        Pacing{.min_request_interval_ns = SECOND / 30});
    out.transport = TransportKind::TCP;
    return out;
}

// The double of the slot's last write; NaN if none.
double last_double(std::uint32_t slot) {
    const std::vector<Recorded> written = writes_of(slot);
    return written.empty() ? std::numeric_limits<double>::quiet_NaN()
                           : std::bit_cast<double>(written.back().bits);
}

TEST(SystemTags, ThePeriodIsWrittenInTenthsAndTheStopEndsAPacingLimit) {
    Rig rig(paced_channel(), 1);
    rig.publish(true);
    rig.run_until(PERIOD + SECOND);
    const std::int64_t now = rig.clock.monotonic_ns();
    ASSERT_TRUE(rig.engine.scheduler().pacing_limited(0, now));
    const std::uint32_t limited = rig.slot(DeviceSignal::PACING_LIMITED);
    ASSERT_FALSE(writes_of(limited).empty());
    EXPECT_EQ(writes_of(limited).back().bits, 1U);
    // The achieved period is no whole tenth; what was written is one.
    const double raw =
        static_cast<double>(rig.engine.scheduler().achieved_period_ns(0, now)) /
        1e6;
    ASSERT_NE(raw * 10.0, std::round(raw * 10.0)) << raw;
    const double period =
        last_double(static_cast<std::uint32_t>(CHANNEL_SIGNALS));
    EXPECT_GT(period, 200.0);
    EXPECT_EQ(period, std::round(period * 10.0) / 10.0) << period;
    // M3: the stop writes `pacing_limited` false.
    recorder().writes.clear();
    EXPECT_TRUE(rig.system.stopped(rig.channel));
    ASSERT_FALSE(writes_of(limited).empty());
    EXPECT_EQ(writes_of(limited).back().bits, 0U);
}

TEST(SystemTags, ATenthIsTheDoubleNearestIt) {
    // round(x * 10) / 10 rounds once: seven tenths is 0.7, not
    // 0.7000000000000001 as round(x / 0.1) * 0.1 gives (the delta check).
    EXPECT_EQ(std::bit_cast<std::uint64_t>(detail::rounded_ms(0.7)),
              std::bit_cast<std::uint64_t>(0.7));
    for (int tenths = 0; tenths <= 100'000; ++tenths) {
        const double exact = static_cast<double>(tenths) / 10.0;
        ASSERT_EQ(
            std::bit_cast<std::uint64_t>(detail::rounded_ms(exact + 0.02)),
            std::bit_cast<std::uint64_t>(exact))
            << tenths;
    }
}

TEST(SystemTags, ARefusedWriteIsCountedAndTriedAgain) {
    // A refused write is counted (the worker stores the count and the main
    // thread logs it, review M4) and not taken as written: the next publish
    // that is due writes it again.
    Rig rig;
    const std::uint32_t slot = rig.slot(DeviceSignal::REQUESTS_PER_SCAN);
    recorder().refuse = slot;
    rig.publish(true);
    EXPECT_EQ(rig.system.refused(), 1U);
    EXPECT_TRUE(writes_of(slot).empty());
    recorder().refuse = SCADA_INVALID_HANDLE;
    rig.clock.advance_to(rig.system.next_due_ns());
    rig.publish(false);
    ASSERT_EQ(writes_of(slot).size(), 1U);
    EXPECT_EQ(rig.system.refused(), 1U);
}

TEST(SystemTags, AnAverageIsRoundedToATenthOfAMillisecond) {
    EXPECT_DOUBLE_EQ(detail::rounded_ms(1.04), 1.0);
    EXPECT_DOUBLE_EQ(detail::rounded_ms(1.06), 1.1);
    EXPECT_DOUBLE_EQ(detail::rounded_ms(0.0), 0.0);
    // Two averages that differ below the resolution are one value.
    EXPECT_EQ(std::bit_cast<std::uint64_t>(detail::rounded_ms(2.01)),
              std::bit_cast<std::uint64_t>(detail::rounded_ms(1.99)));
}

// Process tags whose handles are their slots, recorded.
ProcessTags recorded_process_tags() {
    recorder() = Recorder{};
    ProcessTags::Slots slots{};
    for (std::size_t signal = 0; signal < slots.size(); ++signal) {
        slots.at(signal) = {.handle = static_cast<std::uint32_t>(signal),
                            .type = SCADA_TYPE_UINT64};
    }
    return {nullptr, slots, &record};
}

constexpr auto CONFIG_STATE =
    static_cast<std::uint32_t>(ProcessSignal::CONFIG_STATE);

TEST(ProcessTags, ARefusedWriteIsCounted) {
    ProcessTags tags = recorded_process_tags();
    recorder().refuse = static_cast<std::uint32_t>(ProcessSignal::CONFIG_ID);
    (void)tags.publish_start();
    EXPECT_EQ(tags.refused(), 1U);
    recorder().refuse = CONFIG_STATE;
    EXPECT_FALSE(tags.applied());
    EXPECT_EQ(tags.refused(), 2U);
}

// --- #289 (D-234): config_id and config_state, read whole ------------------

using Pair = std::pair<std::uint64_t, std::uint64_t>;  // (config_id, state)
constexpr auto CONFIG_ID = static_cast<std::uint32_t>(ProcessSignal::CONFIG_ID);
constexpr std::uint64_t ID_ONE = 0x1111;
constexpr std::uint64_t ID_TWO = 0x2222;
constexpr auto LOADING = static_cast<std::uint64_t>(ConfigState::LOADING);
constexpr auto APPLIED = static_cast<std::uint64_t>(ConfigState::APPLIED);
constexpr auto REFUSED = static_cast<std::uint64_t>(ConfigState::REFUSED);
constexpr auto OLD = static_cast<std::uint64_t>(ConfigState::OLD);

// The pair a reader finds after each prefix of `writes` from `from` on,
// starting from `start`.
std::vector<Pair> pairs_after_each_write(const std::vector<Recorded>& writes,
                                         std::size_t from, Pair start) {
    std::vector<Pair> after{start};
    for (std::size_t each = from; each < writes.size(); ++each) {
        Pair next = after.back();
        if (writes[each].slot == CONFIG_ID) {
            next.first = writes[each].bits;
        } else if (writes[each].slot == CONFIG_STATE) {
            next.second = writes[each].bits;
        }
        after.push_back(next);
    }
    return after;
}

// The pair a reader may count is the one before or the one after.
bool whole(Pair pair, Pair start, Pair end) {
    return pair == start || pair == end;
}

// #102's reader (TagReportSource::read): the id after the first `id_at`
// writes, the state after `state_at`, the id again after `again_at`, in that
// order; counted only when both ids are equal and not 0. Success when no
// counted pair is mixed.
::testing::AssertionResult three_read_reader_counts_only_whole(
    const std::vector<Pair>& after, Pair start, Pair end) {
    for (std::size_t id_at = 0; id_at < after.size(); ++id_at) {
        for (std::size_t state_at = id_at; state_at < after.size();
             ++state_at) {
            for (std::size_t again_at = state_at; again_at < after.size();
                 ++again_at) {
                const std::uint64_t first = after[id_at].first;
                const bool counted =
                    first != 0 && first == after[again_at].first;
                if (counted &&
                    !whole({first, after[state_at].second}, start, end)) {
                    return ::testing::AssertionFailure()
                           << "counted id " << first << " with state "
                           << after[state_at].second << " (reads after "
                           << id_at << ", " << state_at << ", " << again_at
                           << " writes)";
                }
            }
        }
    }
    return ::testing::AssertionSuccess();
}

// A reader of one pass (the id, then the state), counting any id not 0:
// true when it can count a mixed pair.
bool single_pass_reader_counts_a_mix(const std::vector<Pair>& after, Pair start,
                                     Pair end) {
    for (std::size_t id_at = 0; id_at < after.size(); ++id_at) {
        for (std::size_t state_at = id_at; state_at < after.size();
             ++state_at) {
            const Pair read{after[id_at].first, after[state_at].second};
            if (read.first != 0 && !whole(read, start, end)) {
                return true;
            }
        }
    }
    return false;
}

// The pairs a reader finds while `change` runs on `tags`, whose tags hold
// `start` before it.
template <class Change>
std::vector<Pair> pairs_during(ProcessTags& tags, Pair start,
                               const Change& change) {
    const std::size_t before = recorder().writes.size();
    change(tags);
    return pairs_after_each_write(recorder().writes, before, start);
}

// Process tags holding `pair`, written as the driver writes it.
ProcessTags tags_holding(Pair pair) {
    ProcessTags tags = recorded_process_tags();
    (void)tags.publish_start();
    (void)tags.configuration(pair.first, static_cast<ConfigState>(pair.second));
    return tags;
}

TEST(ProcessTags, NoReaderCountsAMixedPairInAnyChange) {
    // Every change the driver makes to the pair: a first load, a refused
    // new configuration, a reload, a switch back or recovery to the
    // former id, a state alone, a refusal without an id, and the start
    // after a previous life. A reader that takes id, state, id never
    // counts a mixed pair, whatever the interleaving.
    struct Change {
        const char* name;
        Pair start;
        Pair end;
    };
    const std::vector<Change> changes{
        {"first load", {0, LOADING}, {ID_ONE, APPLIED}},
        {"refused new id", {ID_ONE, APPLIED}, {ID_TWO, REFUSED}},
        {"reload", {ID_ONE, APPLIED}, {ID_TWO, APPLIED}},
        {"switch back", {ID_TWO, REFUSED}, {ID_ONE, APPLIED}},
        {"state alone", {ID_ONE, APPLIED}, {ID_ONE, OLD}},
        {"refused without an id", {ID_ONE, APPLIED}, {0, REFUSED}},
    };
    for (const Change& change : changes) {
        ProcessTags tags = tags_holding(change.start);
        const std::vector<Pair> after =
            pairs_during(tags, change.start, [&change](ProcessTags& each) {
                (void)each.configuration(
                    change.end.first,
                    static_cast<ConfigState>(change.end.second));
            });
        EXPECT_EQ(after.back(), change.end) << change.name;
        EXPECT_TRUE(three_read_reader_counts_only_whole(after, change.start,
                                                        change.end))
            << change.name;
    }
    // The start: the previous life's pair in the tags, LOADING and 0 after.
    ProcessTags fresh = recorded_process_tags();
    const Pair previous{ID_ONE, APPLIED};
    const std::vector<Pair> started = pairs_during(
        fresh, previous, [](ProcessTags& each) { (void)each.publish_start(); });
    EXPECT_EQ(started.back(), std::make_pair(std::uint64_t{0}, LOADING));
    EXPECT_TRUE(
        three_read_reader_counts_only_whole(started, previous, started.back()));
}

TEST(ProcessTags, TheOldOrdersLetAReaderCountAMixedPair) {
    // Why the protocol is what it is (D-234), on a refused new id:
    // (ID_ONE, APPLIED) to (ID_TWO, REFUSED).
    const Pair start{ID_ONE, APPLIED};
    const Pair end{ID_TWO, REFUSED};
    const auto replay = [start](const std::vector<Recorded>& writes) {
        return pairs_after_each_write(writes, 0, start);
    };
    // The code before #289: the id, then the state. A single pass counts
    // the new id with APPLIED: a refused configuration read as applied.
    const std::vector<Pair> id_first =
        replay({{.slot = CONFIG_ID, .bits = ID_TWO},
                {.slot = CONFIG_STATE, .bits = REFUSED}});
    EXPECT_TRUE(single_pass_reader_counts_a_mix(id_first, start, end));
    // The state first: a single pass counts the old id with REFUSED, and
    // so does id, state, id, both reads before the id moves.
    const std::vector<Pair> state_first =
        replay({{.slot = CONFIG_STATE, .bits = REFUSED},
                {.slot = CONFIG_ID, .bits = ID_TWO}});
    EXPECT_TRUE(single_pass_reader_counts_a_mix(state_first, start, end));
    EXPECT_FALSE(three_read_reader_counts_only_whole(state_first, start, end));
    // The protocol: 0, the state, the new id. id, state, id counts no mix.
    const std::vector<Pair> protocol =
        replay({{.slot = CONFIG_ID, .bits = 0},
                {.slot = CONFIG_STATE, .bits = REFUSED},
                {.slot = CONFIG_ID, .bits = ID_TWO}});
    EXPECT_TRUE(three_read_reader_counts_only_whole(protocol, start, end));
}

TEST(ProcessTags, AFailedStepEndsTheChangeWithNoMixedPair) {
    // The state's write refused: the id stays 0, never the new id over the
    // old state. The 0's write refused: nothing more, the old pair whole.
    {
        ProcessTags tags = tags_holding({ID_ONE, APPLIED});
        recorder().refuse = CONFIG_STATE;
        const std::vector<Pair> after =
            pairs_during(tags, {ID_ONE, APPLIED}, [](ProcessTags& each) {
                (void)each.configuration(ID_TWO, ConfigState::REFUSED);
            });
        EXPECT_EQ(after.back(), std::make_pair(std::uint64_t{0}, APPLIED));
        EXPECT_EQ(tags.refused(), 1U);
    }
    {
        ProcessTags tags = tags_holding({ID_ONE, APPLIED});
        recorder().refuse = CONFIG_ID;
        const std::vector<Pair> after =
            pairs_during(tags, {ID_ONE, APPLIED}, [](ProcessTags& each) {
                (void)each.configuration(ID_TWO, ConfigState::REFUSED);
            });
        EXPECT_EQ(after.back(), std::make_pair(ID_ONE, APPLIED));
        EXPECT_EQ(after.size(), 1U);  // nothing written
    }
}

TEST(ProcessTags, AStartWhoseZeroIsRefusedWritesNothingMore) {
    // The start, its 0 refused: nothing more, above all no LOADING
    // under the previous life's id, which a reader would count.
    ProcessTags fresh = recorded_process_tags();
    recorder().refuse = CONFIG_ID;
    const Pair previous{ID_ONE, APPLIED};
    const std::vector<Pair> after = pairs_during(
        fresh, previous, [](ProcessTags& each) { (void)each.publish_start(); });
    EXPECT_EQ(after.back(), previous);
    EXPECT_EQ(after.size(), 1U);  // nothing written
    EXPECT_EQ(fresh.refused(), 1U);
}

// What a reader sees of the tags: the pair and how often `config_id`
// changed (the tag's `change_count`, TD 6.2), which a write of the value
// it already holds does not move.
struct Seen {
    Pair pair;
    std::uint32_t id_changes;
};

std::vector<Seen> seen_after_each_write(const std::vector<Recorded>& writes,
                                        std::size_t from, Pair start) {
    std::vector<Seen> after{{.pair = start, .id_changes = 0}};
    for (std::size_t each = from; each < writes.size(); ++each) {
        Seen next = after.back();
        if (writes[each].slot == CONFIG_ID) {
            if (writes[each].bits != next.pair.first) {
                ++next.id_changes;
            }
            next.pair.first = writes[each].bits;
        } else if (writes[each].slot == CONFIG_STATE) {
            next.pair.second = writes[each].bits;
        }
        after.push_back(next);
    }
    return after;
}

// #102's reader with the id's `change_count`: id, state, id again, counted
// only when both ids are equal, not 0, and the id did not change between
// them (without it, false). The pairs in `whole` are the ones a reader may
// count. Success when no counted pair is outside them.
::testing::AssertionResult reader_counts_only(const std::vector<Seen>& after,
                                              const std::vector<Pair>& whole,
                                              bool with_changes) {
    for (std::size_t id_at = 0; id_at < after.size(); ++id_at) {
        for (std::size_t state_at = id_at; state_at < after.size();
             ++state_at) {
            for (std::size_t again_at = state_at; again_at < after.size();
                 ++again_at) {
                const Seen& first = after[id_at];
                const Seen& again = after[again_at];
                const bool counted =
                    first.pair.first != 0 &&
                    first.pair.first == again.pair.first &&
                    (!with_changes || first.id_changes == again.id_changes);
                const Pair read{first.pair.first, after[state_at].pair.second};
                if (counted && std::find(whole.begin(), whole.end(), read) ==
                                   whole.end()) {
                    return ::testing::AssertionFailure()
                           << "counted id " << read.first << " with state "
                           << read.second << " (reads after " << id_at << ", "
                           << state_at << ", " << again_at << " writes)";
                }
            }
        }
    }
    return ::testing::AssertionSuccess();
}

TEST(ProcessTags, TwoChangesInARowCountNoMixedPair) {
    // ID_ONE applied, ID_TWO refused, back to ID_ONE applied: the id goes
    // ID_ONE, 0, ID_TWO, 0, ID_ONE. A reader whose first id read is before
    // the first change and whose second is after the second finds ID_ONE
    // both times, with REFUSED (ID_TWO's state) read in between.
    const Pair start{ID_ONE, APPLIED};
    const Pair middle{ID_TWO, REFUSED};
    const Pair end{ID_ONE, APPLIED};
    ProcessTags tags = tags_holding(start);
    const std::size_t before = recorder().writes.size();
    (void)tags.configuration(middle.first,
                             static_cast<ConfigState>(middle.second));
    (void)tags.configuration(end.first, static_cast<ConfigState>(end.second));
    const std::vector<Seen> after =
        seen_after_each_write(recorder().writes, before, start);
    EXPECT_EQ(after.back().pair, end);
    EXPECT_EQ(after.back().id_changes, 4U);
    // With `change_count`, as #102's reader has it: no mixed pair.
    EXPECT_TRUE(reader_counts_only(after, {start, middle, end}, true));
    // Without it, the equal ids hide the two changes: (ID_ONE, REFUSED).
    EXPECT_FALSE(reader_counts_only(after, {start, middle, end}, false));
}

TEST(ProcessTags, TheStopWritesLoadingAgain) {
    // M3: the tags left after the stop do not say "applied".
    ProcessTags tags = recorded_process_tags();
    (void)tags.publish_start();
    EXPECT_TRUE(tags.applied());
    EXPECT_TRUE(tags.stopped());
    const std::vector<Recorded> written = writes_of(CONFIG_STATE);
    ASSERT_EQ(written.size(), 3U);  // LOADING, APPLIED, LOADING
    EXPECT_EQ(written.back().bits, 0U);
    EXPECT_FALSE(tags.stopped());  // LOADING already
}

TEST(ProcessTags, LogDroppedIsWrittenWhenItChanges) {
    // 5b-3 (D-148): the records lost on the way to the journal.
    constexpr auto LOG_DROPPED =
        static_cast<std::uint32_t>(ProcessSignal::LOG_DROPPED);
    ProcessTags tags = recorded_process_tags();
    (void)tags.publish_start();
    EXPECT_FALSE(tags.log_dropped(0));  // 0 since the start
    EXPECT_TRUE(tags.log_dropped(3));
    EXPECT_FALSE(tags.log_dropped(3));
    EXPECT_TRUE(tags.log_dropped(4));
    const std::vector<Recorded> written = writes_of(LOG_DROPPED);
    ASSERT_EQ(written.size(), 3U);  // 0 at the start, 3, 4
    EXPECT_EQ(written.back().bits, 4U);
}

TEST(ProcessTags, RegionsRefusedIsWrittenWhenItChanges) {
    // D-271: the regions of other processes this one cannot map, which read
    // as a process that is down. It rises and falls with the latest looks.
    constexpr auto REGIONS_REFUSED =
        static_cast<std::uint32_t>(ProcessSignal::REGIONS_REFUSED);
    ProcessTags tags = recorded_process_tags();
    (void)tags.publish_start();
    EXPECT_FALSE(tags.regions_refused(0));  // 0 since the start
    EXPECT_TRUE(tags.regions_refused(2));
    EXPECT_FALSE(tags.regions_refused(2));
    EXPECT_TRUE(tags.regions_refused(0));  // mapped again
    const std::vector<Recorded> written = writes_of(REGIONS_REFUSED);
    ASSERT_EQ(written.size(), 3U);  // 0 at the start, 2, 0
    EXPECT_EQ(written[1].bits, 2U);
    EXPECT_EQ(written.back().bits, 0U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
