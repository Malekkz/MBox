// The demotion and recovery bounds of the 300-device test (issue #108,
// slice 108-b; D-339) on the channel engine's simulated clock: a gateway
// of 20 units at 100 ms pacing and a 1 s group, one unit dying in each of
// the two failure modes, timed against the formulas of
// `scada/test/demotion_bounds.h`. The process test on the 300-device tree
// gates on the same formulas (the committee's rulings on #108, "PR b
// starts with unit tests of each formula on ChannelEngine's simulated
// clock"). On this clock the run is exact, so both sides of each bound
// gate here.

#include "channel_builder.h"
#include "loopback.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/tag/types.h"
#include "scada/test/demotion_bounds.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace scada::driver::test {
namespace {

using scada::test::Duration;
using scada::test::FailureKeys;
using scada::test::FailureMode;
using std::chrono::milliseconds;
using std::chrono::seconds;
using Fault = SimBus::Fault;
using Flag = tag::QualityFlag;

constexpr std::uint8_t UNITS = 20;
// The dying unit; its device index is one less.
constexpr std::uint8_t DYING = 5;
constexpr std::uint32_t DYING_DEVICE = DYING - 1U;
constexpr std::uint32_t NORMAL = 1;  // the 1 s group of default_groups()
constexpr std::int64_t LATENCY = MILLISECOND;
constexpr std::uint64_t LARGE = 64;
// How often the test looks at the states and flags.
constexpr Duration OBSERVATION = milliseconds(10);
// The run before the unit dies, off the period's grid.
constexpr Duration WARM_UP = milliseconds(5'370);
// The probe rounds watched before the unit comes back: the back-off
// doubles from 2 s to its 8 s maximum over them.
constexpr std::int64_t PROBES_WATCHED = 3;

// The keys of the 300-device test's dying units (D-339).
constexpr Duration TIMEOUT = milliseconds(200);
constexpr Duration LATE_ANSWER = milliseconds(150);
constexpr Duration PERIOD = seconds(1);
constexpr Duration PACING = milliseconds(100);
constexpr Duration BACKOFF = seconds(2);
constexpr Duration BACKOFF_MAX = seconds(8);
constexpr std::int64_t RETRIES = 2;
constexpr std::int64_t DEMOTE_AFTER = 3;

FailureKeys keys_of(FailureMode mode) {
    return FailureKeys{.mode = mode,
                       .timeout = TIMEOUT,
                       .quiet = Duration::zero(),
                       .answer = LATE_ANSWER,
                       .period = PERIOD,
                       .pacing = PACING,
                       .backoff = BACKOFF,
                       .backoff_max = BACKOFF_MAX,
                       .retries = RETRIES,
                       .demote_after = DEMOTE_AFTER,
                       .requests_per_period = 1,
                       .units = UNITS,
                       .dead_on_channel = 1,
                       .identity = false};
}

std::int64_t ns(Duration duration) {
    return duration.count();
}

double in_seconds(std::int64_t nanoseconds) {
    return static_cast<double>(nanoseconds) / static_cast<double>(SECOND);
}

// A gateway of UNITS devices of one point each in the 1 s group, each with
// `keys`; the dying unit's point with `max_age` when it is given.
CompiledChannel gateway(const FailureKeys& keys,
                        std::optional<Duration> max_age) {
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= UNITS; ++unit) {
        specs.push_back(
            {.name = "u" + std::to_string(unit),
             .unit_id = unit,
             .points = adjacent(0, 1, NORMAL),
             .pacing = Pacing{.min_request_interval_ns = ns(keys.pacing),
                              .min_write_interval_ns = ns(keys.pacing)}});
    }
    CompiledChannel channel =
        make_channel(specs, ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    for (CompiledDevice& device : channel.devices) {
        device.failure = FailureRules{
            .timeout_ns = ns(keys.timeout),
            .write_timeout_ns = ns(keys.timeout),
            .retries = static_cast<std::uint8_t>(keys.retries),
            .demote_after = static_cast<std::uint8_t>(keys.demote_after),
            .backoff_ns = ns(keys.backoff),
            .backoff_max_ns = ns(keys.backoff_max)};
    }
    if (max_age.has_value()) {
        channel.devices[DYING_DEVICE].points[0].rules.max_age_ns = ns(*max_age);
    }
    return channel;
}

// When each step of the dying unit was first seen, from the moment it
// died; -1 for never.
struct Seen {
    std::int64_t stale = -1;
    std::int64_t comm_fail = -1;
    std::int64_t demoted = -1;
    std::int64_t good = -1;
    // A live unit seen in another state than RUNNING or with its point not
    // GOOD: test 35's condition on the gateway.
    bool neighbour_hurt = false;
};

void note(std::int64_t& first, bool now, std::int64_t since) {
    if (first < 0 && now) {
        first = since;
    }
}

// The send times of `unit`'s requests at or after `from_ns`.
std::vector<std::int64_t> sends_of(const SimBus& bus, std::uint8_t unit,
                                   std::int64_t from_ns) {
    std::vector<std::int64_t> out;
    for (const LoggedRequest& request : bus.log()) {
        if (request.unit_id == unit && request.time_ns >= from_ns) {
            out.push_back(request.time_ns);
        }
    }
    return out;
}

// The sends of `sends` in rounds, one per probe due time: a send less than
// `backoff` after the one before belongs to its round (a windowed probe
// and the probe after it, D-140 J1).
std::vector<std::vector<std::int64_t>> probe_rounds(
    const std::vector<std::int64_t>& sends, Duration backoff) {
    std::vector<std::vector<std::int64_t>> rounds;
    for (const std::int64_t sent : sends) {
        if (rounds.empty() || sent - rounds.back().back() >= ns(backoff)) {
            rounds.emplace_back();
        }
        rounds.back().push_back(sent);
    }
    return rounds;
}

// Whether `value` lies in [low, high], printed with its bounds.
::testing::AssertionResult within(const std::string& what, std::int64_t value,
                                  Duration low, Duration high) {
    std::cout << what << ": " << in_seconds(value) << " s, bounds ["
              << in_seconds(ns(low)) << ", " << in_seconds(ns(high)) << "] s\n";
    if (value < ns(low) || value > ns(high)) {
        return ::testing::AssertionFailure()
               << what << " at " << in_seconds(value) << " s, outside ["
               << in_seconds(ns(low)) << ", " << in_seconds(ns(high)) << "]";
    }
    return ::testing::AssertionSuccess();
}

// One gateway and its dying unit, through each step.
class DyingUnit {
public:
    explicit DyingUnit(FailureMode mode)
        : keys_(keys_of(mode)),
          max_age_(
              mode == FailureMode::SILENT
                  ? std::optional<Duration>(scada::test::stale_max_age(keys_))
                  : std::nullopt),
          channel_(gateway(keys_, max_age_)),
          transport_(bus_, clock_, LATENCY),
          engine_(channel_, protocol_, transport_, clock_, tags_) {
        for (std::uint8_t unit = 1; unit <= UNITS; ++unit) {
            bus_.map(unit, 0, 0, 0);
        }
    }

    // Runs the warm-up; every unit must be RUNNING after it.
    ::testing::AssertionResult warm_up() {
        if (!engine_.status().ok()) {
            return ::testing::AssertionFailure() << "the engine did not start";
        }
        (void)run_engine(engine_, clock_, ns(WARM_UP));
        for (std::uint32_t device = 0; device < UNITS; ++device) {
            if (engine_.failures().state(device) != DeviceStatus::RUNNING) {
                return ::testing::AssertionFailure()
                       << "device " << device << " is not RUNNING";
            }
        }
        return ::testing::AssertionSuccess();
    }

    // The unit dies now; watched until its demotion's latest bound.
    void dies() {
        died_ = clock_.monotonic_ns();
        if (keys_.mode == FailureMode::SILENT) {
            bus_.fault(DYING, Fault::SILENT);
        } else {
            transport_.latency(DYING, ns(keys_.answer));
            bus_.fault(DYING, Fault::TARGET_SILENT);
        }
        watch(died_ + ns(scada::test::demotion_latest(keys_, OBSERVATION)) +
              ns(OBSERVATION));
    }

    // The verdict, the demotion and, for a silent unit, STALE before them,
    // each within its bounds; a 0x0B answer never retried.
    void check_dying() const {
        EXPECT_TRUE(within("verdict (COMM_FAIL)", seen_.comm_fail,
                           scada::test::verdict_earliest(keys_),
                           scada::test::verdict_latest(keys_, OBSERVATION)));
        EXPECT_TRUE(within("demotion", seen_.demoted,
                           scada::test::demotion_earliest(keys_),
                           scada::test::demotion_latest(keys_, OBSERVATION)));
        EXPECT_LE(seen_.comm_fail, seen_.demoted);
        if (max_age_.has_value()) {
            check_stale(*max_age_);
            return;
        }
        EXPECT_EQ(seen_.stale, -1);
        // Each 0x0B answer is one counted failure, never retried.
        const std::vector<std::int64_t> sends = sends_of(bus_, DYING, died_);
        EXPECT_EQ(std::count_if(sends.begin(), sends.end(),
                                [&](std::int64_t sent) {
                                    return sent <= died_ + seen_.demoted;
                                }),
                  keys_.demote_after);
    }

    // The probe rounds after the demotion, each at or after its due time
    // and within the probe wait; the next due time a back-off after the
    // round's failed probe. Returns the next due time.
    std::int64_t check_probes() {
        const std::int64_t demoted_at = died_ + seen_.demoted;
        std::int64_t end = demoted_at;
        for (std::int64_t index = 0; index < PROBES_WATCHED; ++index) {
            end += ns(scada::test::probe_backoff(keys_, index)) +
                   ns(scada::test::probe_wait_latest(keys_)) +
                   ns(scada::test::failed_probe(keys_));
        }
        watch(end);
        const std::vector<std::vector<std::int64_t>> rounds =
            probe_rounds(sends_of(bus_, DYING, demoted_at), keys_.backoff);
        EXPECT_GE(rounds.size(), static_cast<std::size_t>(PROBES_WATCHED));
        std::int64_t due =
            demoted_at + ns(scada::test::probe_backoff(keys_, 0));
        for (std::size_t index = 0; index < rounds.size(); ++index) {
            EXPECT_TRUE(
                within("probe " + std::to_string(index) + " after its due time",
                       rounds[index].front() - due, Duration::zero(),
                       scada::test::probe_wait_latest(keys_)));
            EXPECT_LE(rounds[index].back() - due,
                      ns(scada::test::probe_wait_latest(keys_)));
            due = rounds[index].back() + ns(scada::test::failed_probe(keys_)) +
                  ns(scada::test::probe_backoff(
                      keys_, static_cast<std::int64_t>(index) + 1));
        }
        return due;
    }

    // The unit comes back: the next due probe answers, and its point is
    // GOOD within the recovery bound of that probe's due time, never
    // before it; the device RUNNING.
    void comes_back(std::int64_t due) {
        const std::int64_t revived = clock_.monotonic_ns();
        bus_.fault(DYING, Fault::NONE);
        transport_.latency(DYING, LATENCY);
        const std::int64_t from = std::max(due, revived);
        watch(from + ns(scada::test::recovery_latest(keys_, OBSERVATION)) +
              ns(OBSERVATION));
        ASSERT_GE(seen_.good, 0);
        EXPECT_TRUE(within("recovery after the due probe",
                           died_ + seen_.good - from, Duration::zero(),
                           scada::test::recovery_latest(keys_, OBSERVATION)));
        EXPECT_EQ(engine_.failures().state(DYING_DEVICE),
                  DeviceStatus::RUNNING);
    }

    // Test 35 on the gateway: the other units never left RUNNING and GOOD,
    // and the connection was never lost.
    void check_neighbours() const {
        EXPECT_FALSE(seen_.neighbour_hurt);
        EXPECT_EQ(engine_.counts().connects, 1U);
        EXPECT_EQ(engine_.counts().losses, 0U);
    }

private:
    // STALE at `max_age` after the last good read, before COMM_FAIL (the
    // committee's ruling Q2).
    void check_stale(Duration max_age) const {
        ASSERT_GE(seen_.stale, 0);
        std::int64_t last_good = 0;
        for (const LoggedRequest& request : bus_.log()) {
            if (request.unit_id == DYING && request.time_ns < died_) {
                last_good = request.time_ns + LATENCY;
            }
        }
        EXPECT_TRUE(within(
            "STALE after the last good read", died_ + seen_.stale - last_good,
            max_age, scada::test::stale_latest(keys_, max_age, OBSERVATION)));
        EXPECT_LT(seen_.stale, seen_.comm_fail);
    }

    // Runs until `end_ns`, looking every OBSERVATION. The engine runs on to
    // the time it waits for, which may lie past the look: a change is timed
    // by the clock.
    void watch(std::int64_t end_ns) {
        while (clock_.monotonic_ns() < end_ns) {
            (void)run_engine(engine_, clock_,
                             clock_.monotonic_ns() + ns(OBSERVATION));
            look(clock_.monotonic_ns() - died_);
        }
    }

    void look(std::int64_t since) {
        const bool comm_fail = tags_.has_flag(DYING_DEVICE, 0, Flag::COMM_FAIL);
        note(seen_.stale, tags_.has_flag(DYING_DEVICE, 0, Flag::STALE), since);
        note(seen_.comm_fail, comm_fail, since);
        note(seen_.demoted,
             engine_.failures().state(DYING_DEVICE) == DeviceStatus::DEMOTED,
             since);
        if (seen_.demoted >= 0) {
            note(seen_.good,
                 tags_.point(DYING_DEVICE, 0).quality == tag::Quality::GOOD &&
                     !comm_fail,
                 since);
        }
        for (std::uint32_t device = 0; device < UNITS; ++device) {
            seen_.neighbour_hurt =
                seen_.neighbour_hurt ||
                (device != DYING_DEVICE &&
                 (engine_.failures().state(device) != DeviceStatus::RUNNING ||
                  tags_.point(device, 0).quality != tag::Quality::GOOD));
        }
    }

    FailureKeys keys_;
    std::optional<Duration> max_age_;
    CompiledChannel channel_;
    SimBus bus_;
    SimClock clock_;
    SimTransport transport_;
    RecordingTags tags_;
    TestProtocol protocol_;
    ChannelEngine engine_;
    std::int64_t died_ = 0;
    Seen seen_;
};

// The unit dies in `mode` after the warm-up, is demoted, probed
// PROBES_WATCHED rounds, comes back, and recovers; each step is checked
// against its bounds.
void dies_and_recovers(FailureMode mode) {
    DyingUnit unit(mode);
    ASSERT_TRUE(unit.warm_up());
    unit.dies();
    unit.check_dying();
    const std::int64_t due = unit.check_probes();
    unit.comes_back(due);
    unit.check_neighbours();
}

TEST(DemotionBounds, ASilentUnitIsStaleThenBadThenDemotedAndRecoversInBounds) {
    dies_and_recovers(FailureMode::SILENT);
}

TEST(DemotionBounds, A0x0BUnitIsBadThenDemotedAndRecoversInBounds) {
    dies_and_recovers(FailureMode::TARGET_SILENT);
}

}  // namespace
}  // namespace scada::driver::test
