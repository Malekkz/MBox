// How dead devices share a line with live ones, with the default failure
// keys (CS 4.6: time-out 1 s, retries 2, demote_after 3, back-off 10 s to
// 300 s): the figures of decision D-138, in the contract's order of service
// (DI 6.2), and the known limits it leaves (serving answering devices first
// is #147).
// Driven on the simulated transport and an injected clock, so nothing
// sleeps; each case simulates up to 40 minutes. Only `ctest --preset perf`
// runs it.

#include "channel_builder.h"
#include "loopback.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iostream>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the line, the unit counts and the times are the test data

constexpr std::int64_t LATENCY = MILLISECOND;
constexpr std::int64_t MINUTE = 60 * SECOND;
constexpr std::uint32_t FAST = 0;    // the 200 ms group of the builder
constexpr std::uint32_t NORMAL = 1;  // the 1 s group of the builder
using Fault = SimBus::Fault;

// `units` units of one point each in the 1 s group, every fifth in
// `fifth_group`, on a serial line at `bit_rate`, with the default failure
// keys.
CompiledChannel line_of(std::uint8_t units, std::uint32_t bit_rate,
                        std::uint32_t fifth_group) {
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        specs.push_back(
            {.name = "d" + std::to_string(unit),
             .unit_id = unit,
             .points = adjacent(0, 1, unit % 5 == 0 ? fifth_group : NORMAL)});
    }
    CompiledChannel channel = make_channel(specs, ReadRules{.max_units = 64});
    channel.transport = TransportKind::SERIAL;
    channel.line.bit_rate = bit_rate;
    return channel;
}

// NOLINTBEGIN(misc-non-private-member-variables-in-classes): a test rig whose parts are its interface
struct Line {
    Line(CompiledChannel compiled, std::uint8_t units)
        : channel(std::move(compiled)),
          transport(bus, clock, LATENCY),
          engine(channel, protocol, transport, clock, tags) {
        for (std::uint8_t unit = 1; unit <= units; ++unit) {
            bus.map(unit, 0, 0, 0);
        }
    }

    CompiledChannel channel;
    SimBus bus;
    SimClock clock;
    SimTransport transport;
    RecordingTags tags;
    TestProtocol protocol;
    ChannelEngine engine;
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

struct Figures {
    std::int64_t all_demoted_ns = -1;   // every dead unit DEMOTED
    std::int64_t back_running_ns = -1;  // the returned unit RUNNING again
    std::int64_t start_gap_ns = 0;      // worst live gap, 10 s to 2 min
    std::int64_t death_gap_ns = 0;      // worst live gap, 2 min after a death
    std::int64_t live_gap_ns = 0;       // worst live gap after that
    std::int64_t demoted_gap_ns = 0;    // worst live gap once all are DEMOTED
    std::int64_t bad_ns = -1;  // death to COMM_FAIL, the slowest dead unit
    // Every dead unit's request failing or DEMOTED (D-283), and the worst
    // live gap from then until all are DEMOTED.
    std::int64_t all_failing_ns = -1;
    std::int64_t failing_gap_ns = 0;
    std::vector<double> dead_share;  // per minute: the line held by the dead
};

// The units that never answer, by unit id: every fifth.
std::vector<bool> every_fifth(std::uint8_t units) {
    std::vector<bool> dead(units + 1U, false);
    for (std::uint8_t unit = 5; unit <= units; unit += 5) {
        dead[unit] = true;
    }
    return dead;
}

// Whether every dead unit's request is failing (3b, D-283) or its device
// DEMOTED.
bool all_failing(const Line& line, const std::vector<bool>& dead) {
    for (std::size_t unit = 1; unit < dead.size(); ++unit) {
        const auto device = static_cast<std::uint32_t>(unit - 1);
        if (dead[unit] &&
            line.engine.failures().state(device) != DeviceStatus::DEMOTED &&
            !line.engine.scheduler().failing(device, 0)) {
            return false;
        }
    }
    return true;
}

// The dead units are all DEMOTED.
bool all_demoted(const Line& line, const std::vector<bool>& dead) {
    for (std::size_t unit = 1; unit < dead.size(); ++unit) {
        if (dead[unit] && line.engine.failures().state(
                              static_cast<std::uint32_t>(unit - 1)) !=
                              DeviceStatus::DEMOTED) {
            return false;
        }
    }
    return true;
}

// The dead units' points are all COMM_FAIL.
bool all_bad(const Line& line, const std::vector<bool>& dead) {
    for (std::size_t unit = 1; unit < dead.size(); ++unit) {
        if (dead[unit] &&
            !line.tags.has_flag(static_cast<std::uint32_t>(unit - 1), 0,
                                tag::QualityFlag::COMM_FAIL)) {
            return false;
        }
    }
    return true;
}

// When the units die, when one of them returns, when the run ends.
struct Times {
    std::int64_t death_ns = 0;  // 0: dead from the start
    std::int64_t back_ns = 30 * MINUTE;
    std::int64_t end_ns = 40 * MINUTE;
};

// Runs `line` with the `dead` units silent from `times.death_ns`; `back`
// answers again from `times.back_ns`. Fills the times of `out`.
void run(Line& line, const std::vector<bool>& dead, std::uint8_t back,
         const Times& times, Figures& out) {
    const auto die = [&] {
        for (std::size_t unit = 1; unit < dead.size(); ++unit) {
            if (dead[unit]) {
                line.bus.fault(static_cast<std::uint8_t>(unit), Fault::SILENT);
            }
        }
    };
    if (times.death_ns == 0) {
        die();
    }
    const std::int64_t back_ns = times.back_ns;
    // When the units died by the simulated clock: a step runs the exchange
    // it started to its end, past the loop's time (review P2).
    std::int64_t died_ns = 0;
    for (std::int64_t now = SECOND; now <= times.end_ns; now += SECOND) {
        if (now == back_ns) {
            line.bus.fault(back, Fault::NONE);
        }
        (void)run_engine(line.engine, line.clock, now);
        if (now == times.death_ns) {
            die();
            died_ns = line.clock.monotonic_ns();
        }
        if (out.bad_ns < 0 && now > times.death_ns && all_bad(line, dead)) {
            out.bad_ns = line.clock.monotonic_ns() - died_ns;
        }
        if (out.all_failing_ns < 0 && now > times.death_ns && now < back_ns &&
            all_failing(line, dead)) {
            out.all_failing_ns = line.clock.monotonic_ns();
        }
        if (out.all_demoted_ns < 0 && now < back_ns &&
            all_demoted(line, dead)) {
            out.all_demoted_ns = line.clock.monotonic_ns();
        }
        if (now > back_ns && out.back_running_ns < 0 &&
            line.engine.failures().state(back - 1U) == DeviceStatus::RUNNING) {
            out.back_running_ns = line.clock.monotonic_ns() - back_ns;
        }
    }
}

// The line time of the dead per minute, and the worst live gaps, from the
// bus's log: each request holds the line until the next one is sent.
void analyse(const Line& line, const std::vector<bool>& dead, std::uint8_t back,
             const Times& times, Figures& out) {
    const std::int64_t back_ns = times.back_ns;
    const std::int64_t end_ns = times.end_ns;
    const std::int64_t death_ns = times.death_ns;
    const std::vector<LoggedRequest>& log = line.bus.log();
    std::vector<std::int64_t> last(dead.size(), -1);
    out.dead_share.assign(static_cast<std::size_t>(end_ns / MINUTE), 0.0);
    for (std::size_t index = 0; index + 1 < log.size(); ++index) {
        const LoggedRequest& request = log[index];
        const auto minute = static_cast<std::size_t>(request.time_ns / MINUTE);
        if (dead[request.unit_id] && request.time_ns >= death_ns &&
            (request.unit_id != back || request.time_ns < back_ns) &&
            minute < out.dead_share.size()) {
            out.dead_share[minute] +=
                static_cast<double>(log[index + 1].time_ns - request.time_ns) /
                static_cast<double>(MINUTE);
        }
        if (dead[request.unit_id] && request.time_ns >= death_ns) {
            continue;
        }
        const std::int64_t previous = last[request.unit_id];
        last[request.unit_id] = request.time_ns;
        if (previous < 10 * SECOND) {
            continue;
        }
        // A gap belongs to the window its end falls in.
        const std::int64_t gap = request.time_ns - previous;
        if (out.all_failing_ns > 0 && previous >= out.all_failing_ns &&
            (out.all_demoted_ns < 0 || request.time_ns <= out.all_demoted_ns)) {
            out.failing_gap_ns = std::max(out.failing_gap_ns, gap);
        }
        if (out.all_demoted_ns > 0 && previous >= out.all_demoted_ns) {
            out.demoted_gap_ns = std::max(out.demoted_gap_ns, gap);
        }
        const std::int64_t settled =
            std::max(2 * MINUTE, death_ns + 2 * MINUTE);
        if (death_ns > 0 && request.time_ns >= death_ns &&
            previous < death_ns + 2 * MINUTE) {
            out.death_gap_ns = std::max(out.death_gap_ns, gap);
        } else if (previous < 2 * MINUTE) {
            out.start_gap_ns = std::max(out.start_gap_ns, gap);
        } else if (previous >= settled) {
            out.live_gap_ns = std::max(out.live_gap_ns, gap);
        }
    }
}

Figures measure(std::uint8_t units, std::uint32_t bit_rate,
                std::int64_t death_ns = 0, std::uint32_t dead_group = NORMAL) {
    Line line(line_of(units, bit_rate, dead_group), units);
    const std::vector<bool> dead = every_fifth(units);
    const Times times{.death_ns = death_ns};
    Figures out;
    run(line, dead, 5, times, out);
    analyse(line, dead, 5, times, out);
    return out;
}

double seconds(std::int64_t time_ns) {
    return static_cast<double>(time_ns) / 1e9;
}

void print(const char* name, const Figures& figures) {
    std::cout << std::format(
        "{}: all dead COMM_FAIL {:.0f} s after their death, DEMOTED at "
        "{:.0f} s; the returned unit RUNNING {:.0f} s after its return; worst "
        "live gap {:.3f} s from 10 s to 2 min, {:.3f} s in the 2 min after "
        "the death, {:.3f} s after, {:.3f} s once all are DEMOTED; every dead "
        "request failing at {:.0f} s, then a worst live gap of {:.3f} s\n",
        name, seconds(figures.bad_ns), seconds(figures.all_demoted_ns),
        seconds(figures.back_running_ns), seconds(figures.start_gap_ns),
        seconds(figures.death_gap_ns), seconds(figures.live_gap_ns),
        seconds(figures.demoted_gap_ns), seconds(figures.all_failing_ns),
        seconds(figures.failing_gap_ns));
    for (std::size_t minute = 0; minute < figures.dead_share.size();
         minute += 5) {
        std::cout << std::format(
            "  minute {}: the dead hold {:.0f} % of the "
            "line\n",
            minute, 100.0 * figures.dead_share[minute]);
    }
}

TEST(LinePerf, FiftyDeadAmongTwoHundredFiftyUnits) {
    // 250 units at 38,400 bit/s, every fifth dead; unit 5 returns at 30 min.
    // Answering requests first, failing ones in a share of 1/(1 + R) (DI
    // 6.2 step 3, D-283). Measured by the simulated clock: COMM_FAIL by
    // 55 s (J2); a worst live gap of 65.0 s until every dead request is
    // failing (at 168 s), 2.60 s after; all DEMOTED at 864 s, 2.03 s once
    // they are; the returned unit RUNNING 45 s after its return. In the
    // order before D-283: 102.8 s, DEMOTED at 467 s, returned in 111 s.
    // The return's time is the phase of the unit's probe cycle, set by its
    // demotion (D-283: 1 to 485 s over the 50 dead units); its bound pins
    // the schedule, so a change to probing or back-off shows here.
    const Figures figures = measure(250, 38'400);
    print("250 units, 50 dead", figures);
    EXPECT_GT(figures.bad_ns, 0);
    EXPECT_LE(figures.bad_ns, 60 * SECOND);
    EXPECT_LE(figures.start_gap_ns, 70 * SECOND);
    EXPECT_GT(figures.all_failing_ns, 0);
    EXPECT_LE(figures.all_failing_ns, 180 * SECOND);
    EXPECT_LE(figures.failing_gap_ns, 2800 * MILLISECOND);
    EXPECT_GT(figures.all_demoted_ns, 0);
    EXPECT_LE(figures.all_demoted_ns, 930 * SECOND);
    EXPECT_LE(figures.live_gap_ns, 52 * SECOND);
    EXPECT_LE(figures.demoted_gap_ns, 2 * SECOND + 100 * MILLISECOND);
    EXPECT_GE(figures.back_running_ns, 0);
    EXPECT_LE(figures.back_running_ns, 50 * SECOND);
}

TEST(LinePerf, FiftyOfTwoHundredFiftyUnitsDieTogether) {
    // J2, J4: the same line, all 250 answering until 2 min; then every
    // fifth dies. Each dead unit is COMM_FAIL one period after its own first
    // time-out (J2). Measured (D-283): COMM_FAIL by 55 s after the death; a
    // worst live gap of 1.0 s before it, 65.0 s after it until every dead
    // request is failing (at 288 s), 2.60 s then; all DEMOTED at 984 s,
    // 2.03 s once they are; the returned unit RUNNING 165 s after its return
    // (a sample of its probe phase, as above). Before D-283: 102.8 s,
    // DEMOTED at 587 s, returned in 231 s.
    const Figures figures = measure(250, 38'400, 2 * MINUTE);
    print("250 units, 50 die together at 2 min", figures);
    EXPECT_GT(figures.bad_ns, 0);
    EXPECT_LE(figures.bad_ns, 60 * SECOND);
    EXPECT_LE(figures.start_gap_ns, 1 * SECOND + 100 * MILLISECOND);
    EXPECT_LE(figures.death_gap_ns, 70 * SECOND);
    EXPECT_GT(figures.all_failing_ns, 0);
    EXPECT_LE(figures.all_failing_ns, 310 * SECOND);
    EXPECT_LE(figures.failing_gap_ns, 2800 * MILLISECOND);
    EXPECT_LE(figures.all_demoted_ns, 1060 * SECOND);
    EXPECT_GE(figures.back_running_ns, 0);
    EXPECT_LE(figures.back_running_ns, 180 * SECOND);
    EXPECT_LE(figures.live_gap_ns, 52 * SECOND);
    EXPECT_LE(figures.demoted_gap_ns, 2 * SECOND + 100 * MILLISECOND);
}

TEST(LinePerf, FiftyDeadOfAFasterGroupAmongTwoHundredFiftyUnits) {
    // The first case with the dead units in the 200 ms group, of a higher
    // priority than the live ones' 1 s group. A failing request goes by its
    // share, whatever its priority (D-283; PR 137's defect 3). Measured:
    // COMM_FAIL by 54 s, a worst live gap of 2.60 s, every dead request
    // failing at 167 s, all DEMOTED at 862 s, the returned unit RUNNING 43 s
    // after its return. Before D-283: DEMOTED at 463 s, returned in 107 s.
    const Figures figures = measure(250, 38'400, 0, FAST);
    print("250 units, 50 dead in the 200 ms group", figures);
    EXPECT_GT(figures.bad_ns, 0);
    EXPECT_LE(figures.bad_ns, 60 * SECOND);
    EXPECT_GT(figures.all_demoted_ns, 0);
    EXPECT_LE(figures.all_demoted_ns, 930 * SECOND);
    EXPECT_LE(figures.live_gap_ns, 2800 * MILLISECOND);
    EXPECT_LE(figures.demoted_gap_ns, 2 * SECOND + 100 * MILLISECOND);
    EXPECT_GE(figures.back_running_ns, 0);
    EXPECT_LE(figures.back_running_ns, 50 * SECOND);
}

TEST(LinePerf, FiveDeadAmongTwentyFiveUnits) {
    // A line with idle time: 25 units at 19,200 bit/s, every fifth dead;
    // unit 5 returns at 30 min. Probes go in the windows before the next
    // due poll, their time-out ended there (G7); a windowed probe that gets
    // no answer is no failure, so each back-off ends with a floor probe of
    // the whole 1 s, which holds one poll at most (J1). Measured (D-283): a
    // live gap of 7.24 s at the start, 1.08 s once every dead request is
    // failing (at 17 s), 1.81 s once all are DEMOTED (at 48 s); the returned
    // unit RUNNING 177 s after its return.
    const Figures figures = measure(25, 19'200);
    print("25 units, 5 dead", figures);
    EXPECT_LE(figures.start_gap_ns, 8 * SECOND);
    EXPECT_GT(figures.all_demoted_ns, 0);
    EXPECT_LE(figures.all_demoted_ns, 52 * SECOND);
    EXPECT_LE(figures.bad_ns, 10 * SECOND);
    EXPECT_LE(figures.live_gap_ns, 2 * SECOND + 50 * MILLISECOND);
    EXPECT_GE(figures.back_running_ns, 0);
    EXPECT_LE(figures.back_running_ns, 190 * SECOND);
}

TEST(LinePerf, FiftyDeadOnASaturatedLine) {
    // The first case at 19,200 bit/s, where the live units need more than
    // their 1 s period. Measured (D-283): COMM_FAIL by 55 s, a worst live
    // gap of 65.2 s until every dead request is failing (at 169 s), 2.62 s
    // after; all DEMOTED at 883 s, 2.03 s once they are; the returned unit
    // RUNNING 255 s after its return. Before D-283: 103.1 s, DEMOTED at
    // 469 s, returned in 112 s.
    const Figures figures = measure(250, 19'200);
    print("250 units at 19,200 bit/s, 50 dead", figures);
    EXPECT_GT(figures.bad_ns, 0);
    EXPECT_LE(figures.bad_ns, 60 * SECOND);
    EXPECT_GT(figures.all_demoted_ns, 0);
    EXPECT_LE(figures.all_demoted_ns, 950 * SECOND);
    EXPECT_LE(figures.start_gap_ns, 70 * SECOND);
    EXPECT_GT(figures.all_failing_ns, 0);
    EXPECT_LE(figures.all_failing_ns, 180 * SECOND);
    EXPECT_LE(figures.failing_gap_ns, 2800 * MILLISECOND);
    EXPECT_LE(figures.demoted_gap_ns, 2 * SECOND + 100 * MILLISECOND);
    EXPECT_GE(figures.back_running_ns, 0);
    EXPECT_LE(figures.back_running_ns, 275 * SECOND);
}

// What a block of a live unit sees: unit 1 answers its block at register 0
// and never its block at register 200, while every fifth other unit is
// dead (PR 137's defect 4, #147).
struct BlockFigures {
    std::int64_t live_block_gap_ns = 0;  // unit 1's live block, after 10 s
    std::int64_t demoted_gap_ns = 0;     // the same, once the dead are DEMOTED
    std::int64_t rested_ns = -1;         // the dead block at rest (G8)
    std::int64_t all_demoted_ns = -1;
};

BlockFigures dead_block(std::uint8_t units, std::uint32_t bit_rate) {
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        std::vector<PointSpec> points = adjacent(0, 1, NORMAL);
        if (unit == 1) {
            points.push_back(PointSpec{.first = 200, .group = NORMAL});
        }
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = points});
    }
    CompiledChannel channel = make_channel(specs, ReadRules{.max_units = 64});
    channel.transport = TransportKind::SERIAL;
    channel.line.bit_rate = bit_rate;
    Line line(std::move(channel), units);
    line.bus.map(1, 0, 200, 200);
    line.bus.silent_from(1, 200);
    const std::vector<bool> dead = every_fifth(units);
    for (std::uint8_t unit = 5; unit <= units; unit += 5) {
        line.bus.fault(unit, Fault::SILENT);
    }
    BlockFigures out;
    for (std::int64_t now = SECOND; now <= 20 * MINUTE; now += SECOND) {
        (void)run_engine(line.engine, line.clock, now);
        if (out.rested_ns < 0 && line.engine.counts().rests > 0) {
            out.rested_ns = line.clock.monotonic_ns();
        }
        if (out.all_demoted_ns < 0 && all_demoted(line, dead)) {
            out.all_demoted_ns = line.clock.monotonic_ns();
        }
    }
    std::int64_t last = -1;
    for (const LoggedRequest& request : line.bus.log()) {
        if (request.unit_id != 1 || request.first != 0) {
            continue;
        }
        if (last >= 10 * SECOND) {
            out.live_block_gap_ns =
                std::max(out.live_block_gap_ns, request.time_ns - last);
            if (out.all_demoted_ns > 0 && last >= out.all_demoted_ns) {
                out.demoted_gap_ns =
                    std::max(out.demoted_gap_ns, request.time_ns - last);
            }
        }
        last = request.time_ns;
    }
    std::cout << std::format(
        "{} units at {} bit/s, a dead block of a live unit and {} dead units: "
        "the live block's worst gap {:.2f} s, {:.2f} s once all are DEMOTED "
        "(at {:.0f} s); the dead block at rest at {:.0f} s\n",
        units, bit_rate, units / 5, seconds(out.live_block_gap_ns),
        seconds(out.demoted_gap_ns), seconds(out.all_demoted_ns),
        seconds(out.rested_ns));
    return out;
}

TEST(LinePerf, ADeadBlockOfALiveUnitAmongDeadUnits) {
    // PR 137's defect 4 under D-283: the dead block is passed over in its
    // cycle and waits in 3b, the live block goes on; the dead block rests
    // after `demote_after` failures (G8). Measured: the live block's worst
    // gap 7.24 s, 26.8 s and 65.0 s until the others are DEMOTED (at 58 s,
    // 235 s and 880 s), 2.11 s, 2.27 s and 2.60 s after; the dead block at
    // rest at 46 s, 155 s and 519 s. Before D-283: 18.6 s, 64.9 s and
    // 157.6 s.
    const BlockFigures small = dead_block(25, 19'200);
    EXPECT_LE(small.live_block_gap_ns, 8 * SECOND);
    EXPECT_LE(small.demoted_gap_ns, 2300 * MILLISECOND);
    EXPECT_GT(small.rested_ns, 0);
    EXPECT_LE(small.rested_ns, 50 * SECOND);
    EXPECT_GT(small.all_demoted_ns, 0);
    EXPECT_LE(small.all_demoted_ns, 62 * SECOND);
    const BlockFigures middle = dead_block(100, 38'400);
    EXPECT_LE(middle.live_block_gap_ns, 29 * SECOND);
    EXPECT_LE(middle.demoted_gap_ns, 2500 * MILLISECOND);
    EXPECT_GT(middle.rested_ns, 0);
    EXPECT_LE(middle.rested_ns, 170 * SECOND);
    EXPECT_GT(middle.all_demoted_ns, 0);
    EXPECT_LE(middle.all_demoted_ns, 255 * SECOND);
    const BlockFigures large = dead_block(250, 38'400);
    EXPECT_LE(large.live_block_gap_ns, 70 * SECOND);
    EXPECT_LE(large.demoted_gap_ns, 2800 * MILLISECOND);
    EXPECT_GT(large.rested_ns, 0);
    EXPECT_LE(large.rested_ns, 560 * SECOND);
    EXPECT_GT(large.all_demoted_ns, 0);
    EXPECT_LE(large.all_demoted_ns, 950 * SECOND);
}

// Live units with serial noise among the dead (#147, the committee's change
// 1): the longest COMM_FAIL of a noisy unit, sampled every 100 ms, and the
// worst gap of the quiet live units.
struct NoiseFigures {
    std::int64_t noisy_bad_ns = 0;
    std::int64_t live_gap_ns = 0;
};

NoiseFigures noisy_line(std::uint8_t noisy, std::uint32_t per_mille) {
    constexpr std::uint8_t UNITS = 250;
    constexpr std::int64_t STEP = 100 * MILLISECOND;
    Line line(line_of(UNITS, 38'400, NORMAL), UNITS);
    const std::vector<bool> dead = every_fifth(UNITS);
    std::vector<bool> lossy(UNITS + 1U, false);
    std::uint8_t made = 0;
    for (std::uint8_t unit = 1; unit <= UNITS && made < noisy; ++unit) {
        if (!dead[unit]) {
            lossy[unit] = true;
            line.bus.lossy(unit, per_mille);
            ++made;
        }
    }
    for (std::uint8_t unit = 5; unit <= UNITS; unit += 5) {
        line.bus.fault(unit, Fault::SILENT);
    }
    NoiseFigures out;
    std::vector<std::int64_t> bad_since(UNITS + 1U, -1);
    for (std::int64_t now = STEP; now <= 20 * MINUTE; now += STEP) {
        (void)run_engine(line.engine, line.clock, now);
        for (std::uint8_t unit = 1; unit <= UNITS; ++unit) {
            if (!lossy[unit]) {
                continue;
            }
            const bool bad =
                line.tags.has_flag(unit - 1U, 0, tag::QualityFlag::COMM_FAIL);
            if (bad && bad_since[unit] < 0) {
                bad_since[unit] = now;
            } else if (!bad && bad_since[unit] >= 0) {
                out.noisy_bad_ns =
                    std::max(out.noisy_bad_ns, now - bad_since[unit]);
                bad_since[unit] = -1;
            }
        }
    }
    std::vector<std::int64_t> last(UNITS + 1U, -1);
    for (const LoggedRequest& request : line.bus.log()) {
        const std::uint8_t unit = request.unit_id;
        if (dead[unit] || lossy[unit]) {
            continue;
        }
        if (last[unit] >= 10 * SECOND) {
            out.live_gap_ns =
                std::max(out.live_gap_ns, request.time_ns - last[unit]);
        }
        last[unit] = request.time_ns;
    }
    std::cout << std::format(
        "250 units, 50 dead, {} live units losing {} per mille of their "
        "reads: a noisy unit's longest COMM_FAIL {:.1f} s, the other live "
        "units' worst gap {:.2f} s\n",
        noisy, per_mille, seconds(out.noisy_bad_ns), seconds(out.live_gap_ns));
    return out;
}

TEST(LinePerf, NoisyLiveUnitsAmongFiftyDead) {
    // A lost read is retried within its request's turn; only when every
    // retry is lost does DI 7.4 count a failure and the point go COMM_FAIL
    // until the next answer, and the request is then failing: it waits its
    // turn in 3b (D-283). Measured over 20 min: 10 units losing 2 %, a
    // longest COMM_FAIL of 1.6 s (0.6 s before D-283; the other live units'
    // worst gap 65.0 s); one unit losing 20 %, 115.4 s (100.8 s before), a
    // round of 3b among 50 dead (DI 6.2 bounds it at about 250 s).
    const NoiseFigures some = noisy_line(10, 20);
    EXPECT_LE(some.noisy_bad_ns, 1750 * MILLISECOND);
    EXPECT_LE(some.live_gap_ns, 70 * SECOND);
    const NoiseFigures one = noisy_line(1, 200);
    EXPECT_LE(one.noisy_bad_ns, 125 * SECOND);
    EXPECT_LE(one.live_gap_ns, 72 * SECOND);
}

// Where orders end in the next case: when each first reached the wire.
class FirstSent final : public OrderHost {
public:
    explicit FirstSent(const ChannelEngine& engine) : engine_(&engine) {}
    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t device) const noexcept override {
        return engine_->failures().epoch(device);
    }
    SCADA_RT bool claim(std::uint64_t /*ticket*/) noexcept override {
        return true;
    }
    SCADA_RT bool auto_allowed(std::uint32_t /*device*/,
                               std::uint32_t /*output*/) noexcept override {
        return true;
    }
    SCADA_RT void ended(const OrderEnd& end) noexcept override {
        if (end.ticket < first_sent_.size() && end.sent) {
            first_sent_[end.ticket] = end.first_sent_ns;
        }
        if (end.answer.reason == Reason::BUSY) {
            ++busy_;
        }
        if (end.answer.status == SCADA_RESULT_EXPIRED ||
            end.answer.reason == Reason::EXPIRED_BEFORE_SEND) {
            ++expired_;
        }
    }
    // Room for tickets up to `count` - 1.
    void reserve(std::size_t count) { first_sent_.resize(count, -1); }
    // When order `ticket` first reached the wire; -1 never.
    [[nodiscard]] std::int64_t first_sent(std::size_t ticket) const {
        return first_sent_[ticket];
    }
    // The orders refused BUSY: the order queue was full (2.4).
    [[nodiscard]] std::size_t busy() const { return busy_; }
    // The orders that expired before they were sent (8.7).
    [[nodiscard]] std::size_t expired() const { return expired_; }

private:
    const ChannelEngine* engine_;
    std::vector<std::int64_t> first_sent_;  // by ticket
    std::size_t busy_ = 0;
    std::size_t expired_ = 0;
};

// The orders of the next case: one every 2 s to the next dead unit not yet
// DEMOTED and one to the next live unit, and when each was added.
class OrderLoad {
public:
    static constexpr std::uint8_t UNITS = 250;

    OrderLoad()
        : line_(line_of(UNITS, 38'400, NORMAL), UNITS),
          host_(line_.engine),
          dead_(every_fifth(UNITS)) {
        line_.engine.set_order_host(host_);
    }

    // Every fifth unit dies at 2 min; orders from 130 s to `end_ns`.
    void run(std::int64_t end_ns) {
        for (std::int64_t now = SECOND; now <= end_ns; now += SECOND) {
            (void)run_engine(line_.engine, line_.clock, now);
            if (now == 2 * MINUTE) {
                for (std::uint8_t unit = 5; unit <= UNITS; unit += 5) {
                    line_.bus.fault(unit, Fault::SILENT);
                }
            }
            if (now >= 130 * SECOND && now % (2 * SECOND) == 0) {
                order_dead();
                order_live();
            }
        }
    }

    struct Waits {
        std::int64_t to_dead_ns = 0;
        std::int64_t to_live_ns = 0;
        std::size_t sent_dead = 0;
        std::size_t busy = 0;     // refused: the order queue full
        std::size_t expired = 0;  // expired before they were sent
    };
    // The worst wait from an order to its first byte.
    [[nodiscard]] Waits waits() const {
        Waits out{.busy = host_.busy(), .expired = host_.expired()};
        for (std::size_t ticket = 1; ticket < added_.size(); ++ticket) {
            const std::int64_t sent = host_.first_sent(ticket);
            if (sent < 0) {
                continue;
            }
            const std::int64_t wait = sent - added_[ticket];
            if (to_dead_[ticket]) {
                out.to_dead_ns = std::max(out.to_dead_ns, wait);
                ++out.sent_dead;
            } else {
                out.to_live_ns = std::max(out.to_live_ns, wait);
            }
        }
        return out;
    }

private:
    void order(std::uint8_t unit, bool failing) {
        const std::uint64_t ticket = added_.size();
        added_.push_back(line_.clock.monotonic_ns());
        to_dead_.push_back(failing);
        host_.reserve(added_.size());
        line_.engine.add_order(
            EngineOrder{.ticket = ticket,
                        .expiry_ns = line_.clock.monotonic_ns() + MINUTE,
                        .epoch = host_.epoch(unit - 1U),
                        .device = unit - 1U,
                        .point = 0,
                        .read_now = true});
    }
    void order_dead() {
        for (std::uint8_t tries = 0; tries < UNITS / 5; ++tries) {
            const std::uint8_t unit = next_dead_;
            next_dead_ = next_dead_ + 5 > UNITS ? 5 : next_dead_ + 5;
            if (line_.engine.failures().state(unit - 1U) !=
                DeviceStatus::DEMOTED) {
                order(unit, true);
                return;
            }
        }
    }
    void order_live() {
        while (dead_[next_live_]) {
            next_live_ = next_live_ == UNITS ? 1 : next_live_ + 1;
        }
        order(next_live_, false);
        next_live_ = next_live_ == UNITS ? 1 : next_live_ + 1;
    }

    Line line_;
    FirstSent host_;
    std::vector<bool> dead_;
    std::vector<std::int64_t> added_{0};  // by ticket; 0 is none
    std::vector<bool> to_dead_{false};    // by ticket
    std::uint8_t next_dead_ = 5;
    std::uint8_t next_live_ = 1;
};

TEST(LinePerf, AnOrderToAFailingUnitOnABusyLine) {
    // The baseline of the order rule of #147: the first line with all 250
    // answering until 2 min, when every fifth dies; from 130 s to 600 s,
    // every 2 s an order to the next dead unit not yet DEMOTED (its failure
    // count above 0, its points COMM_FAIL) and one to a live unit. (A unit
    // dead from the start is still INITIALISING, which refuses an order
    // before it is sent.) An order is step 2 of DI 6.2, ahead of every
    // poll, so in the contract's order it waits only for the exchange on
    // the line, and to a dead unit it then holds the line one time-out.
    // READ_NOW stands for any order here: a write takes the same turn (6.2
    // step 2). Before D-283: the worst wait from the order to its first
    // byte 0.02 s to a failing unit (126 orders sent), 1.05 s to a live
    // one, behind an order to a failing unit and its time-out. With D-283
    // an order to a failing unit waits at the head of 3b, and as step 2
    // once it has waited R x 1 s + 1 s (DI 8.13.4): 5.19 s to a failing
    // unit (108 sent), 2.07 s to a live one; none refused BUSY. Held under
    // the share alone, orders arriving every 2 s outran it (59.9 s, and
    // held orders filled the queue: orders to live units refused BUSY).
    OrderLoad load;
    load.run(600 * SECOND);
    const OrderLoad::Waits waits = load.waits();
    std::cout << std::format(
        "250 units, 50 dead: an order waits at most {:.2f} s for the wire to "
        "a failing unit ({} sent), {:.2f} s to a live unit\n",
        seconds(waits.to_dead_ns), waits.sent_dead, seconds(waits.to_live_ns));
    EXPECT_GT(waits.sent_dead, 50U);
    EXPECT_EQ(waits.busy, 0U);
    EXPECT_EQ(waits.expired, 0U);
    EXPECT_LE(waits.to_dead_ns, 5500 * MILLISECOND);
    EXPECT_LE(waits.to_live_ns, 2200 * MILLISECOND);
}

// When `units` units on one `tcp` connection, each with one point in the
// 1 s group and the default failure keys, all fall silent at 80 s: the
// time from then to the connection lost by the run of time-outs (DI 7.3,
// R-15), by the simulated clock. With `dead_fifth`, every fifth unit never
// answers, so its requests are failing (6.2 step 3b, D-283) when the
// others fall silent. -1 when no loss comes within 30 min.
struct Silence {
    std::int64_t lost_ns = -1;  // the silence to the loss; -1 if none
    // The silence to COMM_FAIL of the units that answered until then:
    // the first, the median and the last of them; -1 if one never was.
    std::int64_t first_bad_ns = -1;
    std::int64_t median_bad_ns = -1;
    std::int64_t last_bad_ns = -1;
    std::int64_t attempt_ns = 0;  // the line time of one attempt, on average
};

// A line of `units` units with one point each in the 1 s group, on `tcp`,
// with every fifth silent from the start when `dead_fifth`.
std::unique_ptr<Line> tcp_line(std::uint8_t units, bool dead_fifth) {
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = adjacent(0, 1, NORMAL)});
    }
    CompiledChannel channel = make_channel(specs, ReadRules{.max_units = 64});
    channel.transport = TransportKind::TCP;
    auto line = std::make_unique<Line>(std::move(channel), units);
    for (std::uint8_t unit = 5; dead_fifth && unit <= units; unit += 5) {
        line->bus.fault(unit, Fault::SILENT);
    }
    return line;
}

// The first, median and last of `bad_ns` (by unit id: -1 for a unit that
// was COMM_FAIL already, 0 for one that never was), into `out`; all left
// at -1 if a unit never was COMM_FAIL.
void spread(const std::vector<std::int64_t>& bad_ns, Silence& out) {
    std::vector<std::int64_t> times;
    for (const std::int64_t time : bad_ns | std::views::drop(1)) {
        if (time == 0) {
            return;
        }
        if (time > 0) {
            times.push_back(time);
        }
    }
    std::ranges::sort(times);
    if (!times.empty()) {
        out.first_bad_ns = times.front();
        out.median_bad_ns = times[times.size() / 2];
        out.last_bad_ns = times.back();
    }
}

Silence silent_connection(std::uint8_t units, bool dead_fifth) {
    const std::unique_ptr<Line> owned = tcp_line(units, dead_fifth);
    Line& line = *owned;
    constexpr std::int64_t SILENCE = 80 * SECOND;
    (void)run_engine(line.engine, line.clock, SILENCE - SECOND);
    EXPECT_EQ(line.engine.counts().losses, 0U);
    const std::size_t sent_before = line.bus.log().size();
    // By unit id: -1 for a unit already COMM_FAIL at the silence (dead from
    // the start), else 0 until it is COMM_FAIL, then the time since.
    std::vector<std::int64_t> bad_ns(units + 1U, 0);
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        bad_ns[unit] =
            line.tags.has_flag(unit - 1U, 0, tag::QualityFlag::COMM_FAIL) ? -1
                                                                          : 0;
        line.bus.fault(unit, Fault::SILENT);
    }
    Silence out;
    for (std::int64_t now = SILENCE; now <= 30 * MINUTE && out.lost_ns < 0;
         now += SECOND) {
        (void)run_engine(line.engine, line.clock, now);
        const std::int64_t since = line.clock.monotonic_ns() - SILENCE;
        for (std::uint8_t unit = 1; unit <= units; ++unit) {
            if (bad_ns[unit] == 0 &&
                line.tags.has_flag(unit - 1U, 0, tag::QualityFlag::COMM_FAIL)) {
                bad_ns[unit] = since;
            }
        }
        if (line.engine.counts().losses > 0) {
            out.lost_ns = since;
        }
    }
    const auto sent =
        static_cast<std::int64_t>(line.bus.log().size() - sent_before);
    out.attempt_ns = sent == 0 ? 0 : out.lost_ns / sent;
    spread(bad_ns, out);
    return out;
}

// Prints the figures of `units` units, `what`.
void report(std::string_view what, const Silence& figures) {
    std::cout << std::format(
        "{} on one tcp connection, all silent: COMM_FAIL after {:.0f} s "
        "(first), {:.0f} s (median), {:.0f} s (last); the connection lost "
        "after {:.0f} s; {:.3f} s of line per attempt\n",
        what, seconds(figures.first_bad_ns), seconds(figures.median_bad_ns),
        seconds(figures.last_bad_ns), seconds(figures.lost_ns),
        seconds(figures.attempt_ns));
}

// COMM_FAIL in the first round: within the round of `asked` units and the
// 2 s of J2 (retries x timeout) for the last unit asked, and before half
// the time to the loss.
void expect_bad_in_the_first_round(std::int64_t asked, const Silence& figures) {
    EXPECT_GT(figures.last_bad_ns, 0) << asked;
    EXPECT_LE(figures.last_bad_ns, (asked + 3) * SECOND) << asked;
    EXPECT_LT(figures.last_bad_ns, figures.lost_ns / 2) << asked;
}

TEST(LinePerf, SilentUnitsOnOneConnectionLoseItAfterTheirRetries) {
    // #382 (DI 7.3, D-290): the run of time-outs (R-15) counts a request once
    // it has timed out after its retries, and a retry waits its turn behind the
    // other due polls (D-138, Q1). So the attempts to silent units go round the
    // line (1 + `retries`) times before the run spans every eligible unit: the
    // loss comes after about (1 + retries) x E x timeout, up to (1 + 1/R) times
    // that while failing requests share the line (6.2 step 3b). Measured with
    // the defaults (retries 2, timeout 1 s, R = 4): 162 s for 50 units, 324 s
    // for 100, 301 s for 100 with every fifth already dead (399 s before
    // D-283). The 8 % above 3 x E x 1 s is not the time-out's margin (an
    // attempt holds the line 0.997 s): it is attempts beyond the third,
    // 25 of 325 for 100 units, by units whose request has failed and that
    // take the failing share of 6.2 step 3b in the last round. The points
    // go COMM_FAIL in the first round (D-140, J2): the first after 3 s,
    // the last after 52 s and 102 s for 50 and 100 units. The bounds pin
    // today's rule: a loss after one round of attempts, or later than the
    // formula allows, fails here; and every unit is COMM_FAIL within
    // E x 1 s + 3 s of the silence, before half the time to the loss.
    constexpr std::int64_t ROUNDS = 3;  // 1 + retries
    const Silence fifty = silent_connection(50, false);
    const Silence hundred = silent_connection(100, false);
    const Silence mixed = silent_connection(100, true);
    report("50 units", fifty);
    report("100 units", hundred);
    report("100 units, 20 failing already,", mixed);
    expect_bad_in_the_first_round(50, fifty);
    expect_bad_in_the_first_round(100, hundred);
    expect_bad_in_the_first_round(100, mixed);
    EXPECT_GE(fifty.lost_ns, ROUNDS * 50 * SECOND);
    EXPECT_LE(fifty.lost_ns, ROUNDS * 50 * SECOND * 115 / 100);
    EXPECT_GE(hundred.lost_ns, ROUNDS * 100 * SECOND);
    EXPECT_LE(hundred.lost_ns, ROUNDS * 100 * SECOND * 115 / 100);
    // The 80 answering units go round three times; the 20 failing ones
    // add at most their share, 1/R of the line (6.2 step 3b).
    EXPECT_GE(mixed.lost_ns, ROUNDS * 80 * SECOND);
    EXPECT_LE(mixed.lost_ns, ROUNDS * 100 * SECOND * 125 / 100);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
