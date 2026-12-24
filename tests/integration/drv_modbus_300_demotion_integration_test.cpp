// Phase 2 acceptance, "a dead device is demoted and recovered at the
// configured times, and its tags show the configured quality" (reference
// 18.2; issue #108, slice 108-b; decision D-339), on the 300-device tree:
// during the run two live gateway units die through the simulator's control
// socket, unit 5 of gw04 silent and unit 5 of gw05 answered by its gateway
// with exception 0x0B 150 ms late, and later come back. Each step is timed
// against the formulas of `scada/test/demotion_bounds.h`, computed from the
// keys the tree gives them, which the engine's own tests check on its
// simulated clock (DemotionBounds.*). Lower bounds and the functional
// checks gate in every build; upper bounds outside the sanitizer builds,
// and are reported in them (the committee's ruling Q3 on #108). A root
// test, as the rate test beside it (D-338).

#include "drv_modbus_300_fixture.h"

#include "scada/tag/scada_tag.h"
#include "scada/test/demotion_bounds.h"
#include "scada/test/modbus_300_tree.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace scada::test::modbus_300 {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

// sys.dev.<device>.state (driver interface 3.5).
constexpr std::uint64_t RUNNING = 3;
constexpr std::uint64_t DEMOTED = 4;

// The upper bounds hold only outside the sanitizer builds (ruling Q3).
constexpr bool GATES_UPPER_BOUNDS = SCADA_300_SANITIZER_BUILD == 0;
// How often the test looks: the formulas' observation step. The times
// themselves are the driver's writes (`update_mono_ns`).
constexpr Duration OBSERVATION = milliseconds(10);
// How long the gateways may take to run every unit: a wait limit, not a
// bound.
constexpr seconds STEADY_LIMIT{120};
// The simulator stamps a request when its first byte arrives: two requests
// the driver sent some time apart can arrive a little closer, and a
// request a little after it was sent (the allowance of test 12, D-281).
constexpr Duration DELIVERY_JITTER = milliseconds(10);
// The probe rounds watched before the units come back: the back-off
// doubles from 2 s to its 8 s maximum over them.
constexpr std::size_t PROBES_WATCHED = 3;
// A point's `max_age` when it gives none: 3 times its poll group's period
// (configuration schemas 4.7).
constexpr std::int64_t DEFAULT_MAX_AGE_PERIODS = 3;

std::int64_t ns(Duration duration) {
    return duration.count();
}

double in_seconds(std::int64_t nanoseconds) {
    return std::chrono::duration<double>(Duration(nanoseconds)).count();
}

std::int64_t now_ns() {
    return std::chrono::duration_cast<Duration>(Clock::now().time_since_epoch())
        .count();
}

// A measured time and its bounds: the lower gates in every build, the
// upper outside the sanitizer builds; both printed.
::testing::AssertionResult within(const std::string& what, std::int64_t low_ns,
                                  std::int64_t value_ns, std::int64_t high_ns) {
    std::cout << what << ": " << in_seconds(value_ns) << " s, bounds ["
              << in_seconds(low_ns) << ", " << in_seconds(high_ns) << "] s"
              << (GATES_UPPER_BOUNDS ? "" : ", upper reported only (sanitizer)")
              << "\n";
    if (value_ns < low_ns || (GATES_UPPER_BOUNDS && value_ns > high_ns)) {
        return ::testing::AssertionFailure()
               << what << " at " << in_seconds(value_ns) << " s, outside ["
               << in_seconds(low_ns) << ", " << in_seconds(high_ns) << "]";
    }
    return ::testing::AssertionSuccess();
}

// STALE seen at `stale_ns`. The driver counts `max_age` from its last good
// read, which lies between the simulator's stamp of that read's request,
// `read_ns`, and the tag's last good write, `write_ns`: so STALE comes no
// earlier than `max_age` after `read_ns`, and no later than `stale_latest`
// after `write_ns`. Printed from `read_ns`.
::testing::AssertionResult stale_at(const std::string& what,
                                    std::int64_t stale_ns, std::int64_t read_ns,
                                    std::int64_t write_ns, Duration max_age,
                                    const FailureKeys& keys) {
    if (stale_ns < 0 || read_ns < 0 || write_ns < read_ns) {
        return ::testing::AssertionFailure()
               << what << ": never seen (STALE " << stale_ns
               << ", last good request " << read_ns << ", write " << write_ns
               << ")";
    }
    return within(
        what + " after the last good request", ns(max_age), stale_ns - read_ns,
        ns(stale_latest(keys, max_age, OBSERVATION)) + (write_ns - read_ns));
}

// The inverter reads its `normal` group from register 1 and its `slow`
// group from register 100 on (the tree's inverter template).
constexpr int INVERTER_SLOW_FIRST = 100;

// The simulator's stamp of the last `normal` request of `unit` of
// `gateway` in `out` before `before_ns`; -1 if none.
std::int64_t last_normal_request(std::string_view out,
                                 const std::string& gateway, std::size_t unit,
                                 std::int64_t before_ns) {
    std::int64_t last = -1;
    for (const Request& request : requests_in(out)) {
        if (request.listener == gateway &&
            request.unit == static_cast<int>(unit) &&
            request.address < INVERTER_SLOW_FIRST &&
            request.time_ns < before_ns) {
            last = request.time_ns;
        }
    }
    return last;
}

// A moment the test caused through the control socket: the clock just
// before the command and just after its `ok`. A lower bound is measured
// from the later, an upper from the earlier.
struct Moment {
    std::int64_t before = 0;
    std::int64_t after = 0;
};

// One dying unit: what the test watches and what it saw, as the driver's
// CLOCK_MONOTONIC write times; -1 for never.
struct Dying {
    FailureKeys keys;
    std::string gateway;
    std::string device;
    std::uint32_t state = 0;
    // The silent unit's point with the tree's `max_age`; on the other unit
    // the same point, with the default `max_age`.
    std::uint32_t stale_point = 0;
    std::uint32_t other_point = 0;  // a point with the default `max_age`
    Moment died;
    Moment revived;
    std::int64_t stale = -1;
    std::int64_t other_stale = -1;
    // The last GOOD write of each point without a flag.
    std::int64_t stale_point_good = -1;
    std::int64_t other_point_good = -1;
    std::int64_t comm_fail = -1;
    std::int64_t demoted = -1;
    std::int64_t good = -1;
};

// The first time `seen` holds: the write time of `value`.
void note(std::int64_t& first, bool seen, const scada_value& value) {
    if (first < 0 && seen) {
        first = value.update_mono_ns;
    }
}

// The sim's stamps of `unit` of `gateway` in `out`, after `from_ns`.
std::vector<std::int64_t> requests_of(std::string_view out,
                                      const std::string& gateway,
                                      std::size_t unit, std::int64_t from_ns) {
    std::vector<std::int64_t> times;
    for (const Request& request : requests_in(out)) {
        if (request.listener == gateway &&
            request.unit == static_cast<int>(unit) &&
            request.time_ns > from_ns) {
            times.push_back(request.time_ns);
        }
    }
    return times;
}

// `times` in rounds, one per probe due time: a request less than `backoff`
// after the one before belongs to its round (a windowed probe and the
// probe after it, D-140 J1).
std::vector<std::vector<std::int64_t>> rounds_of(
    const std::vector<std::int64_t>& times, Duration backoff) {
    std::vector<std::vector<std::int64_t>> rounds;
    for (const std::int64_t time : times) {
        if (rounds.empty() || time - rounds.back().back() >= ns(backoff)) {
            rounds.emplace_back();
        }
        rounds.back().push_back(time);
    }
    return rounds;
}

class Modbus300Demotion : public Modbus300 {
protected:
    void SetUp() override {
        Modbus300::SetUp();
        if (HasFatalFailure()) {
            return;
        }
        add_dying(FailureMode::SILENT, MODBUS_300_SILENT_DYING_GATEWAY);
        add_dying(FailureMode::TARGET_SILENT, MODBUS_300_LATE_DYING_GATEWAY);
    }

    // Waits until every unit of the dying units' gateways is RUNNING with
    // its first point GOOD; false if not within STEADY_LIMIT.
    bool wait_for_gateways() {
        const Clock::time_point end = Clock::now() + STEADY_LIMIT;
        while (Clock::now() < end) {
            drain();
            looked_again();
            if (gateways_good()) {
                return true;
            }
            std::this_thread::sleep_for(OBSERVATION);
        }
        return false;
    }

    // Both units die now, through the control socket.
    ::testing::AssertionResult kill() {
        for (Dying& unit : dying_) {
            const std::string where =
                unit.gateway + " " + std::to_string(MODBUS_300_DYING_UNIT);
            const std::string fault =
                unit.keys.mode == FailureMode::SILENT
                    ? "fault " + where + " silent"
                    : "fault " + where + " exception 11 late " +
                          std::to_string(
                              std::chrono::duration_cast<milliseconds>(
                                  unit.keys.answer)
                                  .count());
            unit.died.before = now_ns();
            const std::string reply = sim(fault);
            unit.died.after = now_ns();
            if (reply != "ok") {
                return ::testing::AssertionFailure() << fault << ": " << reply;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // Watches until both units are DEMOTED, or each one's latest bound has
    // passed.
    void watch_dying() {
        std::int64_t end = 0;
        for (const Dying& unit : dying_) {
            end =
                std::max(end, unit.died.before +
                                  ns(demotion_latest(unit.keys, OBSERVATION)) +
                                  ns(OBSERVATION));
        }
        watch_until(end, [this] {
            return std::all_of(
                dying_.begin(), dying_.end(),
                [](const Dying& unit) { return unit.demoted >= 0; });
        });
    }

    // For each unit: the verdict and the demotion within their bounds, from
    // the death; each point STALE at its own `max_age`; each 0x0B answer one
    // counted failure, never retried.
    void check_dying() const {
        for (const Dying& unit : dying_) {
            SCOPED_TRACE(unit.device);
            check_times(unit);
            check_stale(unit);
            if (unit.keys.mode == FailureMode::TARGET_SILENT) {
                EXPECT_EQ(requests_of(all_, unit.gateway, MODBUS_300_DYING_UNIT,
                                      unit.died.after)
                                  .size() -
                              probes_after(unit),
                          static_cast<std::size_t>(unit.keys.demote_after));
            }
        }
    }

    // Watches PROBES_WATCHED probe rounds of each unit and checks each:
    // at or after its due time, a back-off after the last failed request or
    // probe ended (the sim's stamps, less the delivery jitter), and within
    // the probe wait of it.
    void watch_probes() {
        std::int64_t end = 0;
        for (const Dying& unit : dying_) {
            std::int64_t last = unit.demoted;
            for (std::size_t index = 0; index < PROBES_WATCHED; ++index) {
                last += ns(probe_backoff(unit.keys,
                                         static_cast<std::int64_t>(index))) +
                        ns(probe_wait_latest(unit.keys)) +
                        ns(failed_probe(unit.keys)) + ns(DELIVERY_JITTER);
            }
            end = std::max(end, last);
        }
        watch_until(end, [this] {
            return std::all_of(dying_.begin(), dying_.end(),
                               [this](const Dying& unit) {
                                   return rounds(unit).size() >= PROBES_WATCHED;
                               });
        });
        for (const Dying& unit : dying_) {
            check_rounds(unit);
        }
    }

    // Both units come back; each is GOOD again within the recovery bound
    // of its next due probe, never before it.
    ::testing::AssertionResult revive() {
        for (Dying& unit : dying_) {
            const std::string clear = "clear " + unit.gateway + " " +
                                      std::to_string(MODBUS_300_DYING_UNIT);
            unit.revived.before = now_ns();
            const std::string reply = sim(clear);
            unit.revived.after = now_ns();
            if (reply != "ok") {
                return ::testing::AssertionFailure() << clear << ": " << reply;
            }
        }
        return ::testing::AssertionSuccess();
    }

    void watch_recovery() {
        std::int64_t end = 0;
        for (const Dying& unit : dying_) {
            end =
                std::max(end, std::max(next_due(unit), unit.revived.before) +
                                  ns(recovery_latest(unit.keys, OBSERVATION)) +
                                  ns(DELIVERY_JITTER));
        }
        watch_until(end, [this] {
            return std::all_of(
                dying_.begin(), dying_.end(),
                [](const Dying& unit) { return unit.good >= 0; });
        });
        for (const Dying& unit : dying_) {
            SCOPED_TRACE(unit.device);
            ASSERT_GE(unit.good, 0) << "not GOOD again";
            const std::int64_t due = next_due(unit);
            EXPECT_TRUE(within(unit.device + " recovery after the due probe",
                               -ns(DELIVERY_JITTER),
                               unit.good - std::max(due, unit.revived.after),
                               ns(recovery_latest(unit.keys, OBSERVATION)) +
                                   ns(DELIVERY_JITTER)));
            EXPECT_EQ(read(unit.state).value, RUNNING);
        }
    }

    // Test 35 on both gateways: their other 19 units never left RUNNING and
    // GOOD, and each kept the one connection it made.
    ::testing::AssertionResult neighbours_kept() {
        if (!neighbours_hurt_.empty()) {
            return ::testing::AssertionFailure()
                   << neighbours_hurt_.front() << " left RUNNING or GOOD";
        }
        for (const Dying& unit : dying_) {
            const std::uint64_t connects =
                read(handle("sys.drv." + unit.gateway + ".connects")).value;
            const std::size_t accepted =
                connection_lines(all_, "accepted", unit.gateway);
            const std::size_t closed =
                connection_lines(all_, "closed", unit.gateway);
            if (connects != 1 || accepted != 1 || closed != 0) {
                return ::testing::AssertionFailure()
                       << unit.gateway << ": connects " << connects
                       << ", accepted " << accepted << ", closed " << closed;
            }
        }
        return ::testing::AssertionSuccess();
    }

private:
    // The verdict (COMM_FAIL) and the demotion, the verdict first.
    static void check_times(const Dying& unit) {
        ASSERT_GE(unit.comm_fail, 0);
        ASSERT_GE(unit.demoted, 0);
        EXPECT_TRUE(after_death(unit, "verdict (COMM_FAIL)", unit.comm_fail,
                                verdict_earliest(unit.keys),
                                verdict_latest(unit.keys, OBSERVATION)));
        EXPECT_TRUE(after_death(unit, "demotion", unit.demoted,
                                demotion_earliest(unit.keys),
                                demotion_latest(unit.keys, OBSERVATION)));
        EXPECT_LE(unit.comm_fail, unit.demoted);
    }

    // `event_ns` within [low, high] of the unit's death: the lower bound
    // from the death's later moment, the upper from its earlier.
    static ::testing::AssertionResult after_death(const Dying& unit,
                                                  std::string_view what,
                                                  std::int64_t event_ns,
                                                  Duration low, Duration high) {
        const std::string name = unit.device + " " + std::string(what);
        const ::testing::AssertionResult lower =
            within(name, ns(low), event_ns - unit.died.after, ns(high));
        if (!lower) {
            return lower;
        }
        if (GATES_UPPER_BOUNDS && event_ns - unit.died.before > ns(high)) {
            return ::testing::AssertionFailure()
                   << name << " at " << in_seconds(event_ns - unit.died.before)
                   << " s from the death's first moment, above "
                   << in_seconds(ns(high));
        }
        return ::testing::AssertionSuccess();
    }

    // Each point STALE at its own `max_age` after its last good read: the
    // default's, 3 periods (CS 4.7), on every point but the silent unit's
    // one with the tree's; that one STALE before COMM_FAIL (ruling Q2). The
    // last good read's request is the last `normal` one the simulator saw
    // before the death's first moment: every one before it was answered.
    void check_stale(const Dying& unit) const {
        const Duration default_max_age =
            DEFAULT_MAX_AGE_PERIODS * unit.keys.period;
        const bool silent = unit.keys.mode == FailureMode::SILENT;
        const std::int64_t read = last_normal_request(
            all_, unit.gateway, MODBUS_300_DYING_UNIT, unit.died.before);
        EXPECT_TRUE(stale_at(unit.device + " q_ac STALE", unit.other_stale,
                             read, unit.other_point_good, default_max_age,
                             unit.keys));
        EXPECT_TRUE(stale_at(
            unit.device + " p_ac STALE", unit.stale, read,
            unit.stale_point_good,
            silent ? stale_max_age(unit.keys) : default_max_age, unit.keys));
        if (silent) {
            EXPECT_LT(unit.stale, unit.comm_fail);
        }
    }

    void add_dying(FailureMode mode, std::string_view gateway) {
        Dying unit;
        unit.keys = modbus_300_dying_keys(mode);
        unit.gateway = std::string(gateway);
        unit.device = device_name(unit.gateway, MODBUS_300_DYING_UNIT);
        dying_.push_back(std::move(unit));
    }

    // Resolves the tags once the driver runs (TD 11.4 looks again).
    void resolve() {
        if (resolved_) {
            return;
        }
        for (Dying& unit : dying_) {
            unit.state = handle("sys.dev." + unit.device + ".state");
            unit.stale_point =
                handle(unit.device + "." + std::string(MODBUS_300_STALE_POINT));
            unit.other_point = handle(unit.device + ".q_ac");
            for (std::size_t other = 1; other <= MODBUS_300_UNITS_PER_GATEWAY;
                 ++other) {
                if (other == MODBUS_300_DYING_UNIT) {
                    continue;
                }
                const std::string device = device_name(unit.gateway, other);
                neighbours_.push_back({device,
                                       handle("sys.dev." + device + ".state"),
                                       handle(device + ".p_ac")});
            }
        }
        resolved_ = true;
    }

    // The last write of each watched point that was GOOD with neither STALE
    // nor COMM_FAIL, until the units come back.
    void note_good(Dying& unit) {
        constexpr std::uint16_t BAD_FLAGS =
            SCADA_FLAG_STALE | SCADA_FLAG_COMM_FAIL;
        if (unit.revived.after != 0) {
            return;
        }
        const scada_value point = read(unit.stale_point);
        const scada_value other = read(unit.other_point);
        if (point.quality == SCADA_QUALITY_GOOD &&
            (point.quality_flags & BAD_FLAGS) == 0) {
            unit.stale_point_good = point.update_mono_ns;
        }
        if (other.quality == SCADA_QUALITY_GOOD &&
            (other.quality_flags & BAD_FLAGS) == 0) {
            unit.other_point_good = other.update_mono_ns;
        }
    }

    bool gateways_good() {
        resolve();
        for (Dying& unit : dying_) {
            note_good(unit);
        }
        const bool neighbours = std::all_of(
            neighbours_.begin(), neighbours_.end(), [this](const auto& each) {
                return read(each.state).value == RUNNING &&
                       read(each.point).quality == SCADA_QUALITY_GOOD;
            });
        return neighbours &&
               std::all_of(dying_.begin(), dying_.end(),
                           [this](const Dying& unit) {
                               return read(unit.state).value == RUNNING &&
                                      read(unit.stale_point).quality ==
                                          SCADA_QUALITY_GOOD;
                           });
    }

    // Looks every OBSERVATION until `done` or `end_ns`, noting what it sees.
    template <typename Done>
    void watch_until(std::int64_t end_ns, Done done) {
        while (now_ns() < end_ns && !done()) {
            look();
            std::this_thread::sleep_for(OBSERVATION);
        }
        look();
    }

    void look() {
        drain();
        looked_again();
        all_ = sim_process().out();
        for (Dying& unit : dying_) {
            const scada_value state = read(unit.state);
            const scada_value point = read(unit.stale_point);
            const scada_value other = read(unit.other_point);
            const bool comm_fail =
                (point.quality_flags & SCADA_FLAG_COMM_FAIL) != 0;
            note_good(unit);
            note(unit.stale, (point.quality_flags & SCADA_FLAG_STALE) != 0,
                 point);
            note(unit.other_stale,
                 (other.quality_flags & SCADA_FLAG_STALE) != 0, other);
            note(unit.comm_fail, comm_fail, point);
            note(unit.demoted, state.value == DEMOTED, state);
            if (unit.revived.after > 0) {
                note(unit.good,
                     point.quality == SCADA_QUALITY_GOOD && !comm_fail, point);
            }
        }
        for (const Neighbour& each : neighbours_) {
            if (read(each.state).value != RUNNING ||
                read(each.point).quality != SCADA_QUALITY_GOOD) {
                neighbours_hurt_.push_back(each.device);
            }
        }
    }

    // The probe rounds of `unit` after its demotion, before it came back.
    [[nodiscard]] std::vector<std::vector<std::int64_t>> rounds(
        const Dying& unit) const {
        std::vector<std::int64_t> times =
            requests_of(all_, unit.gateway, MODBUS_300_DYING_UNIT,
                        unit.demoted - ns(DELIVERY_JITTER));
        if (unit.revived.before > 0) {
            std::erase_if(times, [&](std::int64_t time) {
                return time > unit.revived.before;
            });
        }
        return rounds_of(times, unit.keys.backoff);
    }

    [[nodiscard]] std::size_t probes_after(const Dying& unit) const {
        std::size_t probes = 0;
        for (const auto& round : rounds(unit)) {
            probes += round.size();
        }
        return probes;
    }

    // Each round at or after its due time, less the delivery jitter, and
    // within the probe wait of it; the first due a back-off after the last
    // failed request ended, each next a back-off after the round's failed
    // probe.
    void check_rounds(const Dying& unit) const {
        SCOPED_TRACE(unit.device);
        const std::vector<std::vector<std::int64_t>> found = rounds(unit);
        ASSERT_GE(found.size(), PROBES_WATCHED);
        const std::vector<std::int64_t> before = requests_of(
            all_, unit.gateway, MODBUS_300_DYING_UNIT, unit.died.after);
        const auto failures =
            static_cast<std::ptrdiff_t>(before.size() - probes_after(unit));
        ASSERT_GT(failures, 0);
        std::int64_t due = before[static_cast<std::size_t>(failures - 1)] +
                           ns(failing_exchange(unit.keys)) +
                           ns(probe_backoff(unit.keys, 0));
        for (std::size_t index = 0; index < found.size(); ++index) {
            EXPECT_TRUE(
                within(unit.device + " probe " + std::to_string(index) +
                           " after its due time",
                       -ns(DELIVERY_JITTER), found[index].front() - due,
                       ns(probe_wait_latest(unit.keys)) + ns(DELIVERY_JITTER)));
            due = found[index].back() + ns(failed_probe(unit.keys)) +
                  ns(probe_backoff(unit.keys,
                                   static_cast<std::int64_t>(index) + 1));
        }
    }

    // The due time of the probe after the last round watched.
    [[nodiscard]] std::int64_t next_due(const Dying& unit) const {
        const std::vector<std::vector<std::int64_t>> found = rounds(unit);
        if (found.empty()) {
            return unit.demoted + ns(probe_backoff(unit.keys, 0));
        }
        return found.back().back() + ns(failed_probe(unit.keys)) +
               ns(probe_backoff(unit.keys,
                                static_cast<std::int64_t>(found.size())));
    }

    struct Neighbour {
        std::string device;
        std::uint32_t state = 0;
        std::uint32_t point = 0;
    };

    std::vector<Dying> dying_;
    std::vector<Neighbour> neighbours_;
    std::vector<std::string> neighbours_hurt_;
    std::string all_;
    bool resolved_ = false;
};

TEST_F(Modbus300Demotion,
       DyingUnitsAreDemotedAndRecoverAtTheirConfiguredTimes) {
    ASSERT_TRUE(start_system());
    ASSERT_TRUE(wait_for_gateways()) << "the gateways did not run every unit";
    ASSERT_TRUE(kill());
    watch_dying();
    // The probes are watched before the checks of the dying: a point's
    // default `max_age` may end after the demotion.
    watch_probes();
    check_dying();
    ASSERT_TRUE(revive());
    watch_recovery();
    EXPECT_TRUE(neighbours_kept());
}

}  // namespace
}  // namespace scada::test::modbus_300
