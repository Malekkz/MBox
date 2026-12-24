// The command thread's side of a reload (driver interface contract 12;
// decision D-217; review by a person): a core built for the new
// configuration takes the running core's orders in flight, selections,
// rate references, write limiters, held results and counts, by name. An
// order checked under the old configuration whose output ends, or whose
// device starts again, is answered ABORTED NOT_STARTED and never sent (the
// lead's B2); R-23 ends the AUTO selections the new authority entry
// refuses.

#include "../src/command_core.h"
#include "../src/command_link.h"
#include "../src/command_thread.h"
#include "../src/fail_safe_budget.h"
#include "hold_fail_safe.h"
#include "sim_transport.h"

#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include "scada/driver/carry.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <sys/types.h>
#include <unistd.h>

namespace scada::driver::detail {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

constexpr std::int64_t NOW = 1'000'000'000'000;
constexpr std::int64_t SECOND = 1'000'000'000;
constexpr std::int64_t WALL = 1'700'000'000'000'000'000;
constexpr std::uint32_t PUMP_SPEED = 100;
constexpr std::uint32_t PUMP_LEVEL = 101;
constexpr std::uint32_t FAN_SPEED = 102;
constexpr std::uint64_t OLD_EPOCH = 1;
constexpr std::uint64_t NEW_EPOCH = 2;
constexpr std::int64_t MODE_AUTO = 1;
constexpr std::int64_t MODE_MANUAL = 2;

TagReading good_int(std::int64_t value) {
    TagReading reading{.code = SCADA_OK};
    reading.value.type = SCADA_TYPE_INT64;
    reading.value.value = std::bit_cast<std::uint64_t>(value);
    reading.value.quality = SCADA_QUALITY_GOOD;
    return reading;
}

TagReading good_float(double value) {
    TagReading reading{.code = SCADA_OK};
    reading.value.type = SCADA_TYPE_FLOAT64;
    reading.value.value = std::bit_cast<std::uint64_t>(value);
    reading.value.quality = SCADA_QUALITY_GOOD;
    return reading;
}

TagReading good_bool(bool value) {
    TagReading reading{.code = SCADA_OK};
    reading.value.type = SCADA_TYPE_BOOL;
    reading.value.value = value ? 1 : 0;
    reading.value.quality = SCADA_QUALITY_GOOD;
    return reading;
}

class Reads final : public CommandReads {
public:
    TagReading mode_reading = good_int(MODE_MANUAL);
    TagReading panel_reading{};   // not found: blocks AUTO where it counts
    TagReading target_reading{};  // not found: no first write for a rate

    TagReading mode(const CompiledOutput& /*output*/) noexcept override {
        return mode_reading;
    }
    TagReading panel(const CompiledOutput& /*output*/) noexcept override {
        return panel_reading;
    }
    TagReading target(const CompiledOutput& /*output*/) noexcept override {
        return target_reading;
    }
};

class Results final : public ResultPort {
public:
    std::vector<scada_write_result> posted;
    std::vector<int> codes;  // answered in turn, then OK

    int post(std::size_t /*source*/,
             const scada_write_result& result) noexcept override {
        int code = SCADA_OK;
        if (!codes.empty()) {
            code = codes.front();
            codes.erase(codes.begin());
        }
        if (code == SCADA_OK) {
            posted.push_back(result);
        }
        return code;
    }
};

class Ended final : public SelectionLog {
public:
    std::vector<std::pair<std::size_t, SelectionEnd>> ends;

    void selection_ended(std::size_t output, const CompiledOutput& /*compiled*/,
                         SelectionEnd why,
                         std::int64_t /*now_ns*/) noexcept override {
        ends.emplace_back(output, why);
    }
};

// A device `name`: a FLOAT64 setpoint `speed` (raw int16, gain 0.1) with
// the output `<name>.speed_cmd`, and a read-only `level`, both polled.
CompiledDevice make_device(const std::string& name, WriteLimits limits) {
    CompiledDevice device;
    device.name = name;
    CompiledPoint speed;
    speed.name = "speed";
    speed.access = Access::RW;
    speed.poll_group = 0;
    speed.rules.tag_type = tag::TagType::FLOAT64;
    speed.rules.raw_kind = RawKind::SIGNED;
    speed.rules.scale = ScaleRule{.gain = 0.1};
    speed.write_limits = limits;
    CompiledPoint level;
    level.name = "level";
    level.access = Access::RO;
    level.poll_group = 0;
    device.points.push_back(std::move(speed));
    device.points.push_back(std::move(level));
    device.plan.requests = {Request{.points = {0}},
                            Request{.first = 1, .points = {1}}};
    device.plan.by_group = {{0, 1}};
    device.outputs.push_back(
        CompiledOutput{.name = name + ".speed_cmd",
                       .point = 0,
                       .kind = OutputKind::SETPOINT,
                       .model = ControlModel::SBO,
                       .limits = OutputLimits{.min = float64_value(0.0),
                                              .max = float64_value(100.0)},
                       .raw_width = 16,
                       .fail_safe = test::HOLD_FAIL_SAFE});
    device.outputs[0].select_timeout_ns = 30 * SECOND;
    return device;
}

// One channel of 4 orders, the devices `pump` and `fan`, in that order or
// swapped.
CompiledConfig make_config(bool swapped = false, WriteLimits limits = {}) {
    CompiledChannel channel;
    channel.name = "c";
    channel.max_pending_writes = 4;
    channel.poll_groups.push_back(
        CompiledPollGroup{.name = "fast", .period_ns = SECOND});
    channel.devices.push_back(make_device(swapped ? "fan" : "pump", limits));
    channel.devices.push_back(make_device(swapped ? "pump" : "fan", limits));
    CompiledConfig config;
    config.channels.push_back(std::move(channel));
    return config;
}

std::uint32_t device_named(const CompiledChannel& channel,
                           const std::string& name) {
    for (std::uint32_t index = 0; index < channel.devices.size(); ++index) {
        if (channel.devices[index].name == name) {
            return index;
        }
    }
    return NOT_CARRIED;
}

// What a plan would say of each object, by name.
struct Rows {
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    std::set<std::string> ends{};       // outputs
    std::set<std::string> authority{};  // outputs
    std::set<std::string> reset{};      // devices
    // NOLINTEND(readability-redundant-member-init)
};

// The carry of the one channel by name, as `command_carry` builds it.
CommandCarry carry_of(const CompiledConfig& old, const CompiledConfig& now,
                      const Rows& rows) {
    CommandCarry carry;
    const CompiledChannel& before = old.channels[0];
    const CompiledChannel& after = now.channels[0];
    carry.devices.resize(1);
    for (const CompiledDevice& device : before.devices) {
        const std::uint32_t into = device_named(after, device.name);
        CommandDeviceMove move{.channel = 0,
                               .device = into,
                               .reset = rows.reset.contains(device.name)};
        const CompiledDevice& found = after.devices[into];
        for (const CompiledPoint& point : device.points) {
            std::uint32_t place = NOT_CARRIED;
            for (std::uint32_t index = 0; index < found.points.size();
                 ++index) {
                if (found.points[index].name == point.name) {
                    place = index;
                }
            }
            move.point_to.push_back(place);
        }
        for (const CompiledOutput& output : device.outputs) {
            CommandOutputMove out{.channel = 0, .device = into, .output = 0};
            for (std::uint32_t index = 0; index < found.outputs.size();
                 ++index) {
                if (found.outputs[index].name == output.name) {
                    out.output = index;
                }
            }
            out.ends = rows.ends.contains(output.name) ||
                       rows.reset.contains(device.name);
            out.authority = rows.authority.contains(output.name);
            move.outputs.push_back(out);
        }
        carry.devices[0].push_back(std::move(move));
    }
    return carry;
}

void add_targets(CommandCore& core, const CompiledConfig& config) {
    const CompiledChannel& channel = config.channels[0];
    const std::uint32_t pump = device_named(channel, "pump");
    const std::uint32_t fan = device_named(channel, "fan");
    core.add_target(PUMP_SPEED, TargetRef{.device = pump, .output = 0});
    core.add_target(PUMP_LEVEL,
                    TargetRef{.device = pump, .point = 1, .output = NO_OUTPUT});
    core.add_target(FAN_SPEED, TargetRef{.device = fan, .output = 0});
}

struct Rig {
    explicit Rig(WriteLimits limits = {}, bool is_direct = false)
        : old_config(is_direct ? direct(make_config(false, limits))
                               : make_config(false, limits)),
          link(4, 2),
          old_core(old_config, std::span<OrderLink* const>(links), reads,
                   results) {
        EXPECT_TRUE(link.open(-1).ok());
        link.device(0).publish(DeviceStatus::RUNNING);
        link.device(1).publish(DeviceStatus::RUNNING);
        add_targets(old_core, old_config);
        old_core.set_selection_log(&ended);
        old_core.set_config_epoch(OLD_EPOCH);
    }

    // The reload to `next`, with what the plan says in `rows`, at `at_ns`.
    CommandCore& reload(CompiledConfig next, const Rows& rows = {},
                        std::int64_t at_ns = NOW + SECOND) {
        new_config = std::move(next);
        now_core.emplace(new_config, std::span<OrderLink* const>(links), reads,
                         results);
        add_targets(*now_core, new_config);
        now_core->set_selection_log(&ended);
        now_core->set_config_epoch(NEW_EPOCH);
        CommandCarry carry = carry_of(old_config, new_config, rows);
        if (edit_carry) {
            edit_carry(carry);
        }
        now_core->take_over(old_core, carry, at_ns, WALL);
        return *now_core;
    }

    // `operation` on `handle` with `value`, request `id`, naming `names`.
    static scada_write_request request(
        std::uint32_t handle, std::uint8_t operation, double value,
        std::uint64_t request_id, std::uint64_t names = 0,
        std::uint8_t source = SCADA_SOURCE_OPERATOR, std::int64_t at_ns = NOW) {
        scada_write_request made{};
        made.request_id = request_id;
        made.select_request_id = names;
        made.target_handle = handle;
        made.operation = operation;
        made.source = source;
        made.user_id = source == SCADA_SOURCE_OPERATOR ? 1 : 0;
        if (operation != SCADA_OP_CANCEL && operation != SCADA_OP_READ_NOW) {
            made.value_type = SCADA_TYPE_FLOAT64;
            made.value = std::bit_cast<std::uint64_t>(value);
        }
        made.expiry_mono_ns = at_ns + (10 * SECOND);
        return made;
    }

    // The outputs made `direct`, so that a DIRECT is an order.
    static CompiledConfig direct(CompiledConfig config) {
        for (CompiledDevice& device : config.channels[0].devices) {
            device.outputs[0].model = ControlModel::DIRECT;
        }
        return config;
    }

    // The worker takes the next order; with `claim`, its first byte.
    bool take(Order& order, bool claim = false) {
        if (!link.take_order(order)) {
            return false;
        }
        return !claim || link.claim(order.cell, order.sequence);
    }
    bool answer(const Order& order, bool sent, std::uint8_t status) {
        return link.answer(Outcome{.ticket = order.ticket,
                                   .generation = order.generation,
                                   .slot = order.slot,
                                   .cell = order.cell,
                                   .status = status,
                                   .sent = sent,
                                   .sent_ns = NOW,
                                   .last_sent_ns = NOW});
    }

    // The last answer posted; none is a test failure, not an abort.
    [[nodiscard]] const scada_write_result& last() const {
        static const scada_write_result NONE{};
        if (results.posted.empty()) {
            ADD_FAILURE() << "no answer was posted";
            return NONE;
        }
        return results.posted.back();
    }

    CompiledConfig old_config;
    CompiledConfig new_config;
    // Changes the carry before the take-over: a plan `command_carry`
    // would refuse.
    std::function<void(CommandCarry&)> edit_carry;
    OrderLink link;
    std::array<OrderLink*, 1> links{&link};
    Reads reads;
    Results results;
    Ended ended;
    CommandCore old_core;
    std::optional<CommandCore> now_core;
};

std::int32_t code_of(Reason reason) {
    return protocol_error(reason);
}

// The result came, OK.
bool is_ok(const std::optional<scada_write_result>& result) {
    return result.has_value() && result->status == SCADA_RESULT_OK;
}

// --- Selections ----------------------------------------------------------

TEST(CommandCarry, AKeptSelectionSurvivesAndItsOperatePasses) {
    Rig rig;
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 5),
                      NOW, WALL);
    ASSERT_EQ(rig.last().status, SCADA_RESULT_OK);
    CommandCore& core = rig.reload(make_config(true));
    EXPECT_TRUE(rig.ended.ends.empty());
    EXPECT_EQ(core.selections_made(), 1U);
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_OPERATE, 12.5, 6, 5,
                           SCADA_SOURCE_OPERATOR, NOW + (2 * SECOND)),
              NOW + (2 * SECOND), WALL);
    Order order{};
    ASSERT_TRUE(rig.take(order));
    // The pump is the second device of the new channel.
    EXPECT_EQ(order.device, 1U);
    EXPECT_EQ(core.selections_ended(SelectionEnd::OPERATE), 1U);
    EXPECT_EQ(core.selections_ended(SelectionEnd::RELOAD), 0U);
}

TEST(CommandCarry, AnEndedOutputsSelectionEndsAsAReload) {
    Rig rig;
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 5),
                      NOW, WALL);
    rig.old_core.take(0, Rig::request(FAN_SPEED, SCADA_OP_SELECT, 20.0, 7), NOW,
                      WALL);
    CommandCore& core =
        rig.reload(make_config(true), Rows{.ends = {"pump.speed_cmd"}});
    // Logged under the pump's output, the second of the new configuration.
    ASSERT_EQ(rig.ended.ends.size(), 1U);
    EXPECT_EQ(rig.ended.ends[0],
              std::make_pair(std::size_t{1}, SelectionEnd::RELOAD));
    EXPECT_EQ(core.selections_ended(SelectionEnd::RELOAD), 1U);
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_OPERATE, 12.5, 6, 5,
                           SCADA_SOURCE_OPERATOR, NOW + (2 * SECOND)),
              NOW + (2 * SECOND), WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::NOT_SELECTED));
    // The fan's stays.
    core.take(0,
              Rig::request(FAN_SPEED, SCADA_OP_OPERATE, 20.0, 8, 7,
                           SCADA_SOURCE_OPERATOR, NOW + (2 * SECOND)),
              NOW + (2 * SECOND), WALL);
    EXPECT_EQ(core.in_flight(), 1U);
}

TEST(CommandCarry, ADeviceResetEndsItsSelections) {
    Rig rig;
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 5),
                      NOW, WALL);
    const CommandCore& core =
        rig.reload(make_config(), Rows{.reset = {"pump"}});
    EXPECT_EQ(core.selections_ended(SelectionEnd::RELOAD), 1U);
}

// --- R-23 ----------------------------------------------------------------

// An AUTO selection of the pump's speed, in mode AUTO, then the reload to a
// configuration whose pump output's area blocks AUTO in local.
struct AutoRig : Rig {
    AutoRig() {
        reads.mode_reading = good_int(MODE_AUTO);
        old_core.take(
            0,
            request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 5, 0, SCADA_SOURCE_AUTO),
            NOW, WALL);
        EXPECT_EQ(last().status, SCADA_RESULT_OK);
    }
    static CompiledConfig blocking() {
        CompiledConfig config = make_config();
        CompiledOutput& output = config.channels[0].devices[0].outputs[0];
        output.local_blocks_auto = true;
        output.panel_input = "area.panel";
        output.panel_active = true;
        return config;
    }
};

TEST(CommandCarryAuthority, AnAutoSelectionTheNewEntryRefusesEnds) {
    AutoRig rig;  // the new panel input not found yet: fails closed
    const CommandCore& core =
        rig.reload(AutoRig::blocking(), Rows{.authority = {"pump.speed_cmd"}});
    ASSERT_EQ(rig.ended.ends.size(), 1U);
    EXPECT_EQ(rig.ended.ends[0].second, SelectionEnd::RELOAD);
    EXPECT_EQ(core.selections_ended(SelectionEnd::RELOAD), 1U);
}

TEST(CommandCarryAuthority, AnAutoSelectionTheNewEntryAllowsStays) {
    AutoRig rig;
    rig.reads.panel_reading = good_bool(false);  // remote, not `active`
    CommandCore& core =
        rig.reload(AutoRig::blocking(), Rows{.authority = {"pump.speed_cmd"}});
    EXPECT_TRUE(rig.ended.ends.empty());
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_OPERATE, 12.5, 6, 5,
                           SCADA_SOURCE_AUTO, NOW + (2 * SECOND)),
              NOW + (2 * SECOND), WALL);
    EXPECT_EQ(core.in_flight(), 1U);
}

TEST(CommandCarryAuthority, AnOperatorSelectionStaysWhateverThePanel) {
    Rig rig;
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 5),
                      NOW, WALL);
    rig.reload(AutoRig::blocking(), Rows{.authority = {"pump.speed_cmd"}});
    EXPECT_TRUE(rig.ended.ends.empty());
}

TEST(CommandCarryAuthority, WithoutTheAuthorityRowNothingIsChecked) {
    // The plan says the entry is unchanged: the take-over reads no panel.
    AutoRig rig;
    rig.reload(AutoRig::blocking());
    EXPECT_TRUE(rig.ended.ends.empty());
}

// --- Orders in flight (B2) -----------------------------------------------

TEST(CommandCarry, AQueuedOrderOfAnEndedOutputIsAbortedAndNeverSent) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    ASSERT_EQ(rig.old_core.in_flight(), 1U);
    CommandCore& core =
        rig.reload(Rig::direct(make_config(false, {.max_per_day = 1})),
                   Rows{.ends = {"pump.speed_cmd"}});
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.last().request_id, 5U);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_ABORTED);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::NOT_STARTED));
    EXPECT_EQ(core.in_flight(), 0U);
    // The worker finds it and may not send it.
    Order order{};
    ASSERT_TRUE(rig.link.take_order(order));
    EXPECT_FALSE(rig.link.claim(order.cell, order.sequence));
    // Its reservation was given back: the day's one write is still there.
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 13.0, 6, 0,
                           SCADA_SOURCE_OPERATOR, NOW + (2 * SECOND)),
              NOW + (2 * SECOND), WALL);
    EXPECT_EQ(core.in_flight(), 1U);
}

TEST(CommandCarry, AQueuedReadNowOfADeviceResetIsAborted) {
    Rig rig;
    rig.old_core.take(0, Rig::request(PUMP_LEVEL, SCADA_OP_READ_NOW, 0, 5), NOW,
                      WALL);
    ASSERT_EQ(rig.old_core.in_flight(), 1U);
    const CommandCore& core =
        rig.reload(make_config(), Rows{.reset = {"pump"}});
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_ABORTED);
    EXPECT_EQ(core.in_flight(), 0U);
}

TEST(CommandCarry, AQueuedReadNowOfAKeptDeviceFollowsItsPoint) {
    Rig rig;
    rig.old_core.take(0, Rig::request(PUMP_LEVEL, SCADA_OP_READ_NOW, 0, 5), NOW,
                      WALL);
    CommandCore& core = rig.reload(make_config(true));
    EXPECT_TRUE(rig.results.posted.empty());
    EXPECT_EQ(core.in_flight(), 1U);
    Order order{};
    ASSERT_TRUE(rig.take(order, true));
    ASSERT_TRUE(rig.answer(order, true, SCADA_RESULT_OK));
    core.collect(NOW + SECOND, WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
}

TEST(CommandCarry, AnOrderAWorkerClaimedIsAnsweredWithItsOutcome) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.take(order, true));  // its first byte is on its way
    CommandCore& core =
        rig.reload(Rig::direct(make_config(false, {.max_per_day = 1})),
                   Rows{.ends = {"pump.speed_cmd"}});
    EXPECT_TRUE(rig.results.posted.empty());
    EXPECT_EQ(core.in_flight(), 1U);
    ASSERT_TRUE(rig.answer(order, true, SCADA_RESULT_OK));
    core.collect(NOW + SECOND, WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
    // Counted in the new limiter: the day's one write is used.
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 13.0, 6, 0,
                           SCADA_SOURCE_OPERATOR, NOW + (2 * SECOND)),
              NOW + (2 * SECOND), WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::RATE_LIMITED));
}

TEST(CommandCarry, AClaimedOrderWithNoPlaceIsCountedUnanswered) {
    Rig rig({}, true);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.take(order, true));
    // A carry without the pump, which `command_carry` refuses: the order's
    // outcome cannot be matched, as at the end of the stop (9.3).
    rig.edit_carry = [](CommandCarry& carry) {
        CommandDeviceMove& pump = carry.devices[0][0];
        pump.channel = NOT_CARRIED;
        for (CommandOutputMove& output : pump.outputs) {
            output.channel = NOT_CARRIED;
        }
    };
    CommandCore& core = rig.reload(Rig::direct(make_config()));
    EXPECT_EQ(core.unanswered(), 1U);
    EXPECT_EQ(core.in_flight(), 0U);
    EXPECT_TRUE(rig.results.posted.empty());
    // A later reload keeps the count: the old core's is not 0 here.
    CommandCore third(rig.old_config, std::span<OrderLink* const>(rig.links),
                      rig.reads, rig.results);
    add_targets(third, rig.old_config);
    third.take_over(core, carry_of(rig.new_config, rig.old_config, {}),
                    NOW + (2 * SECOND), WALL);
    EXPECT_EQ(third.unanswered(), 1U);
}

TEST(CommandCarry, AKeptOrderFollowsItsOutputsName) {
    Rig rig({}, true);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    // The pump moves to the second place; its output is sbo now (a test of
    // the indexes: a real plan would end it).
    CommandCore& core = rig.reload(make_config(true));
    EXPECT_TRUE(rig.results.posted.empty());
    // The pump's write is in flight, at its new place: its SELECT is BUSY,
    // the fan's is not.
    const std::int64_t later = NOW + (2 * SECOND);
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 6, 0,
                           SCADA_SOURCE_OPERATOR, later),
              later, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::BUSY));
    core.take(0,
              Rig::request(FAN_SPEED, SCADA_OP_SELECT, 20.0, 7, 0,
                           SCADA_SOURCE_OPERATOR, later),
              later, WALL);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
    Order order{};
    ASSERT_TRUE(rig.take(order, true));
    ASSERT_TRUE(rig.answer(order, true, SCADA_RESULT_OK));
    core.collect(later, WALL);
    EXPECT_EQ(rig.last().request_id, 5U);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 8, 0,
                           SCADA_SOURCE_OPERATOR, later),
              later, WALL);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
}

TEST(CommandCarry, OrdersCarryTheirConfigurationsEpoch) {
    Rig rig({}, true);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.take(order));
    EXPECT_EQ(order.config_epoch, OLD_EPOCH);
    CommandCore& core = rig.reload(Rig::direct(make_config()));
    core.take(0, Rig::request(FAN_SPEED, SCADA_OP_DIRECT, 20.0, 6), NOW, WALL);
    ASSERT_TRUE(rig.take(order));
    EXPECT_EQ(order.config_epoch, NEW_EPOCH);
}

// --- Write limits --------------------------------------------------------

TEST(CommandCarry, AReloadGivesNoNewWriteBudget) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.take(order, true));
    ASSERT_TRUE(rig.answer(order, true, SCADA_RESULT_OK));
    rig.old_core.collect(NOW, WALL);
    // The new limits allow two a day: one more, not two.
    CommandCore& core =
        rig.reload(Rig::direct(make_config(false, {.max_per_day = 2})));
    core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 13.0, 6), NOW, WALL);
    EXPECT_EQ(core.in_flight(), 1U);
    core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 14.0, 7), NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::RATE_LIMITED));
}

TEST(CommandCarry, ACarriedReservationIsReleasedOnce) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    CommandCore& core =
        rig.reload(Rig::direct(make_config(false, {.max_per_day = 1})));
    // Reserved: the day's write is taken until the order ends.
    core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 13.0, 6), NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::RATE_LIMITED));
    Order order{};
    ASSERT_TRUE(rig.take(order));
    ASSERT_TRUE(rig.link.refuse(order, Reason::COMM_FAIL));  // nothing sent
    core.collect(NOW, WALL);
    core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 14.0, 7), NOW, WALL);
    EXPECT_EQ(core.in_flight(), 1U);
}

// --- Fail-safe write budgets (D-272) -------------------------------------

// Every device's output gets a safe order, so its limited target has a
// fail-safe budget slot.
CompiledConfig& with_safe(CompiledConfig& config) {
    for (CompiledDevice& device : config.channels[0].devices) {
        device.outputs[0].fail_safe.safe =
            OrderChoice{.list = OrderList::VALUE, .pattern = 125, .width = 16};
    }
    return config;
}

// The scan thread's side of a slot: asks, and once granted sends.
struct ScanSide {
    detail::FailSafeBudgets* budgets = nullptr;
    std::uint32_t slot = 0;
    std::int64_t expiry = 0;
    detail::BudgetTake take() {
        bool asked = false;
        return budgets->take(slot, expiry, asked);
    }
};

std::uint32_t pump_slot(const detail::FailSafeBudgets& budgets,
                        const CompiledConfig& config) {
    return budgets.slot_of(0, device_named(config.channels[0], "pump"), 0);
}

TEST(FailSafeBudgetServe, AFailSafeWriteIsCountedLikeAnyWrite) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    ASSERT_EQ(scan.take(), detail::BudgetTake::WAIT);
    EXPECT_FALSE(rig.old_core.serve_fail_safe(NOW));
    ASSERT_EQ(scan.take(), detail::BudgetTake::SEND);
    budgets.used(scan.slot, true, NOW, scan.expiry);
    EXPECT_FALSE(rig.old_core.serve_fail_safe(NOW));
    // The day's one write was the fail-safe write: an operator's is refused
    // by the same limit, whatever its source (CS `write_limits`).
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::RATE_LIMITED));
}

TEST(FailSafeBudgetServe, AGrantHoldsItsWriteUntilItIsGivenBack) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    (void)scan.take();
    (void)rig.old_core.serve_fail_safe(NOW);
    ASSERT_EQ(budgets.state(scan.slot), detail::BudgetSlot::GRANTED);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::RATE_LIMITED));
    // The condition ends unused: the reservation is given back.
    budgets.give_back(scan.slot);
    (void)rig.old_core.serve_fail_safe(NOW);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 13.0, 6),
                      NOW, WALL);
    EXPECT_EQ(rig.old_core.in_flight(), 1U);
}

// The scan thread takes its wish back between the reservation and the
// grant: the grant fails, and the reservation is released, so the day's
// one write is still free (the C++ review of PR 358).
TEST(FailSafeBudgetServe, AWishTakenBackBeforeItsGrantReleasesTheReservation) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    ASSERT_EQ(scan.take(), detail::BudgetTake::WAIT);
    int seen = 0;
    rig.old_core.set_between_reserve_and_grant_for_test(
        [&budgets, &seen](std::uint32_t slot) {
            ++seen;
            budgets.give_back(slot);
        });
    (void)rig.old_core.serve_fail_safe(NOW);
    EXPECT_EQ(seen, 1);
    EXPECT_EQ(budgets.state(scan.slot), detail::BudgetSlot::EMPTY);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    EXPECT_EQ(rig.old_core.in_flight(), 1U);
}

TEST(FailSafeBudgetServe, NotWrittenGivesTheReservationBack) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    (void)scan.take();
    (void)rig.old_core.serve_fail_safe(NOW);
    ASSERT_EQ(scan.take(), detail::BudgetTake::SEND);
    budgets.used(scan.slot, false, NOW, scan.expiry);  // NOT_WRITTEN
    (void)rig.old_core.serve_fail_safe(NOW);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    EXPECT_EQ(rig.old_core.in_flight(), 1U);
}

TEST(FailSafeBudgetServe, ASpentDayIsSpent) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.take(order, true));
    ASSERT_TRUE(rig.answer(order, true, SCADA_RESULT_OK));
    rig.old_core.collect(NOW, WALL);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    (void)scan.take();
    EXPECT_FALSE(rig.old_core.serve_fail_safe(NOW));
    EXPECT_EQ(budgets.state(scan.slot), detail::BudgetSlot::SPENT);
    EXPECT_EQ(scan.take(), detail::BudgetTake::SPENT);
}

TEST(FailSafeBudgetServe, AMinimumIntervalKeepsTheSlotWanted) {
    Rig rig(WriteLimits{.min_interval_ns = 10 * SECOND}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 12.5, 5),
                      NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.take(order, true));
    ASSERT_TRUE(rig.answer(order, true, SCADA_RESULT_OK));
    rig.old_core.collect(NOW, WALL);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    (void)scan.take();
    // Not spent, only early: still asked for, and looked at again.
    EXPECT_TRUE(rig.old_core.serve_fail_safe(NOW + SECOND));
    EXPECT_EQ(budgets.state(scan.slot), detail::BudgetSlot::WANTED);
    EXPECT_FALSE(rig.old_core.serve_fail_safe(NOW + (11 * SECOND)));
    EXPECT_EQ(budgets.state(scan.slot), detail::BudgetSlot::GRANTED);
}

TEST(FailSafeBudgetCarry, AHeldGrantFollowsItsOutputAcrossAReload) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    (void)scan.take();
    (void)rig.old_core.serve_fail_safe(NOW);
    const std::int64_t expiry = budgets.expiry(scan.slot);
    std::optional<detail::FailSafeBudgets> fresh;
    rig.edit_carry = [&rig, &fresh](CommandCarry& /*carry*/) {
        fresh.emplace(rig.new_config.channels);
        rig.now_core->attach_fail_safe_budgets(&*fresh);
    };
    // The devices swap places: the grant follows the pump's output.
    CompiledConfig next = Rig::direct(make_config(true, {.max_per_day = 1}));
    CommandCore& core = rig.reload(std::move(with_safe(next)));
    ASSERT_TRUE(fresh.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    const std::uint32_t moved = pump_slot(*fresh, rig.new_config);
    EXPECT_EQ(fresh->state(moved), detail::BudgetSlot::GRANTED);
    EXPECT_EQ(fresh->expiry(moved), expiry);
    // Its reservation came with it: the day's write is still held.
    core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 13.0, 6), NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::RATE_LIMITED));
    // Sent on the new side, it is counted once.
    ScanSide next_scan{&*fresh, moved};
    ASSERT_EQ(next_scan.take(), detail::BudgetTake::SEND);
    fresh->used(moved, true, NOW, next_scan.expiry);
    // NOLINTEND(bugprone-unchecked-optional-access)
    (void)core.serve_fail_safe(NOW);
    core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 14.0, 7), NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::RATE_LIMITED));
}

TEST(FailSafeBudgetCarry, AUseNotYetTakenIsCountedAcrossAReload) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    (void)scan.take();
    (void)rig.old_core.serve_fail_safe(NOW);
    ASSERT_EQ(scan.take(), detail::BudgetTake::SEND);
    budgets.used(scan.slot, true, NOW, scan.expiry);  // not yet served
    CompiledConfig next = Rig::direct(make_config(false, {.max_per_day = 1}));
    CommandCore& core = rig.reload(std::move(next));
    core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 13.0, 6), NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::RATE_LIMITED));
}

TEST(FailSafeBudgetCarry, AGrantWithNoSlotAfterAReloadIsReleased) {
    Rig rig(WriteLimits{.max_per_day = 1}, true);
    detail::FailSafeBudgets budgets(with_safe(rig.old_config).channels);
    rig.old_core.attach_fail_safe_budgets(&budgets);
    ScanSide scan{&budgets, pump_slot(budgets, rig.old_config)};
    (void)scan.take();
    (void)rig.old_core.serve_fail_safe(NOW);
    ASSERT_EQ(budgets.state(scan.slot), detail::BudgetSlot::GRANTED);
    // The new configuration has no safe order: no slot holds the grant,
    // and its reservation is given back.
    CompiledConfig next = Rig::direct(make_config(false, {.max_per_day = 1}));
    CommandCore& core = rig.reload(std::move(next));
    core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 13.0, 6), NOW, WALL);
    EXPECT_EQ(core.in_flight(), 1U);
}

// Three writes counted at 1, 2 and 3 s after NOW, a day's limit of 3.
WriteLimiter three_writes() {
    WriteLimiter old(WriteLimits{.max_per_day = 3});
    for (std::int64_t second = 1; second <= 3; ++second) {
        old.commit(NOW + (second * SECOND), 0);
    }
    return old;
}

constexpr std::int64_t DAY = 86'400 * SECOND;

TEST(WriteLimiterHistory, TheLatestWritesAreKeptWithinTheNewCapacity) {
    const WriteLimiter old = three_writes();
    WriteLimiter smaller(WriteLimits{.max_per_day = 2});
    smaller.take_history(old);
    EXPECT_FALSE(smaller.allows(NOW + (4 * SECOND)));
    // The latest two, not the oldest: both still in the day just before
    // the second one leaves it.
    EXPECT_FALSE(smaller.allows(NOW + SECOND + DAY + 1));
    EXPECT_TRUE(smaller.allows(NOW + (2 * SECOND) + DAY));
}

TEST(WriteLimiterHistory, ALargerCapacityKeepsEveryWrite) {
    const WriteLimiter old = three_writes();
    WriteLimiter larger(WriteLimits{.max_per_day = 5});
    larger.take_history(old);
    EXPECT_TRUE(larger.reserve(NOW + (4 * SECOND), NOW + (9 * SECOND)));
    EXPECT_TRUE(larger.reserve(NOW + (4 * SECOND), NOW + (10 * SECOND)));
    EXPECT_FALSE(larger.allows(NOW + (4 * SECOND)));
    larger.release(NOW + (10 * SECOND));
    EXPECT_TRUE(larger.allows(NOW + (4 * SECOND)));
}

TEST(WriteLimiterHistory, TheLastWriteHoldsTheInterval) {
    const WriteLimiter old = three_writes();
    WriteLimiter interval(WriteLimits{.min_interval_ns = 10 * SECOND});
    interval.take_history(old);
    EXPECT_FALSE(interval.allows(NOW + (5 * SECOND)));
    EXPECT_TRUE(interval.allows(NOW + (13 * SECOND)));
}

TEST(WriteLimiterHistory, ReservationsAreKept) {
    WriteLimiter old(WriteLimits{.max_per_day = 1});
    ASSERT_TRUE(old.reserve(NOW, NOW + SECOND));
    WriteLimiter now(WriteLimits{.max_per_day = 1});
    now.take_history(old);
    EXPECT_FALSE(now.allows(NOW));
    now.release(NOW + SECOND);
    EXPECT_TRUE(now.allows(NOW));
}

// --- A changed max_pending_writes (the lead's Q1 on 10b-2) ---------------

// The running configuration with `pending` orders a channel; the links
// keep their capacity of 4.
CompiledConfig with_pending(std::size_t pending) {
    CompiledConfig config = Rig::direct(make_config());
    config.channels[0].max_pending_writes = pending;
    return config;
}

// DIRECTs of the fan's speed, ids from 20, until one is refused BUSY; the
// orders admitted.
std::size_t admitted_until_busy(Rig& rig, CommandCore& core) {
    for (std::uint64_t request_id = 20; request_id < 30; ++request_id) {
        core.take(0, Rig::request(FAN_SPEED, SCADA_OP_DIRECT, 1.0, request_id),
                  NOW, WALL);
        if (!rig.results.posted.empty() &&
            rig.last().protocol_error == code_of(Reason::BUSY)) {
            return request_id - 20;
        }
    }
    return 10;
}

TEST(CommandCarryPending, ALowerValueAppliesAtOnce) {
    Rig rig({}, true);
    CommandCore& core = rig.reload(with_pending(2));
    EXPECT_EQ(admitted_until_busy(rig, core), 2U);
}

TEST(CommandCarryPending, AHigherValueStopsAtTheLinksCapacity) {
    Rig rig({}, true);
    CommandCore& core = rig.reload(with_pending(8));
    EXPECT_EQ(admitted_until_busy(rig, core), 4U);
    const std::vector<CappedPendingWrites> capped =
        capped_pending_writes(rig.new_config, rig.links);
    ASSERT_EQ(capped.size(), 1U);
    EXPECT_EQ(capped[0].channel, 0U);
    EXPECT_EQ(capped[0].wanted, 8U);
    EXPECT_EQ(capped[0].capacity, 4U);
    EXPECT_TRUE(capped_pending_writes(rig.old_config, rig.links).empty());
}

// --- The rate's reference (D-150) ----------------------------------------

// The pump's speed at 10 per second, `config` direct.
CompiledConfig rated(CompiledConfig config) {
    config.channels[0]
        .devices[device_named(config.channels[0], "pump")]
        .outputs[0]
        .limits.rate = 10.0;
    return config;
}

TEST(CommandCarry, AKeptOutputKeepsItsRateReference) {
    Rig rig({}, true);
    rig.old_config = rated(Rig::direct(make_config()));
    rig.reads.mode_reading = good_int(MODE_AUTO);
    rig.reads.target_reading = good_float(50.0);
    rig.old_core.take(0,
                      Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 50.0, 5, 0,
                                   SCADA_SOURCE_AUTO),
                      NOW, WALL);  // the first write: from the GOOD 50, 1 s
    ASSERT_EQ(rig.old_core.in_flight(), 1U);
    CommandCore& core = rig.reload(rated(Rig::direct(make_config(true))));
    // 10 ms later, from the accepted 50: 0.1 at most. Without the
    // reference, the first-write rule would allow 10.
    const std::int64_t later = NOW + (SECOND / 100);
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 50.5, 6, 0,
                           SCADA_SOURCE_AUTO, later),
              later, WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::INVALID_VALUE));
}

TEST(CommandCarry, AnEndedOutputsRateReferenceIsDropped) {
    Rig rig({}, true);
    rig.old_config = rated(Rig::direct(make_config()));
    rig.reads.mode_reading = good_int(MODE_AUTO);
    rig.reads.target_reading = good_float(50.0);
    rig.old_core.take(0,
                      Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 50.0, 5, 0,
                                   SCADA_SOURCE_AUTO),
                      NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.take(order, true));
    ASSERT_TRUE(rig.answer(order, true, SCADA_RESULT_OK));
    rig.old_core.collect(NOW, WALL);
    CommandCore& core = rig.reload(rated(Rig::direct(make_config(true))),
                                   Rows{.ends = {"pump.speed_cmd"}});
    // The first-write rule again: from the GOOD 50, 1 s.
    const std::int64_t later = NOW + (SECOND / 100);
    core.take(0,
              Rig::request(PUMP_SPEED, SCADA_OP_DIRECT, 50.5, 6, 0,
                           SCADA_SOURCE_AUTO, later),
              later, WALL);
    EXPECT_EQ(core.in_flight(), 1U);
}

// --- Held results and counts ---------------------------------------------

TEST(CommandCarry, HeldResultsAndCountsAreKept) {
    Rig rig;
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 5),
                      NOW, WALL);
    rig.results.codes = {SCADA_E_FULL};
    // A DIRECT on an sbo output: refused at once; its answer is held.
    rig.old_core.take(0, Rig::request(FAN_SPEED, SCADA_OP_DIRECT, 1.0, 9), NOW,
                      WALL);
    ASSERT_EQ(rig.old_core.held(), 1U);
    CommandCore& core = rig.reload(make_config(true));
    EXPECT_EQ(rig.old_core.held(), 0U);
    EXPECT_EQ(core.held(), 1U);
    EXPECT_EQ(core.selections_made(), 1U);
    core.retry(NOW + SECOND);
    EXPECT_EQ(core.held(), 0U);
    EXPECT_EQ(rig.last().request_id, 9U);
}

TEST(CommandCarry, AHeldSelectResultFollowsItsOutput) {
    Rig rig;
    rig.results.codes = {SCADA_E_FULL};
    rig.old_core.take(0, Rig::request(PUMP_SPEED, SCADA_OP_SELECT, 12.5, 5),
                      NOW, WALL);
    ASSERT_EQ(rig.old_core.held(), 1U);
    // The pump's output is the second now.
    CommandCore& core = rig.reload(make_config(true));
    // Not posted by the request's expiry: its requester never learns the
    // SELECT passed, so the pump's selection ends, under its new place.
    core.retry(NOW + (11 * SECOND));
    EXPECT_EQ(core.selections_ended(SelectionEnd::ANSWER_LOST), 1U);
    ASSERT_EQ(rig.ended.ends.size(), 1U);
    EXPECT_EQ(rig.ended.ends[0],
              std::make_pair(std::size_t{1}, SelectionEnd::ANSWER_LOST));
}

// --- The carry from a plan -----------------------------------------------

TEST(CommandCarryPlan, IsBuiltFromThePlanByName) {
    const CompiledConfig old = make_config();
    const CompiledConfig now = make_config(true);
    ReloadPlan plan;
    ChannelPlan channel{.old_index = 0, .new_index = 0};
    channel.devices.push_back(
        DevicePlan{.old_index = 0, .new_index = 1, .point_from = {0, 1}});
    channel.devices.push_back(DevicePlan{
        .old_index = 1, .new_index = 0, .reset = true, .point_from = {1, 0}});
    plan.channels.push_back(channel);
    plan.outputs.push_back(OutputPlan{
        .old_place = {.device = 1}, .new_place = {.device = 0}, .ends = true});
    plan.outputs.push_back(OutputPlan{.old_place = {.device = 0},
                                      .new_place = {.device = 1},
                                      .authority = true});
    const Result<CommandCarry> carry = command_carry(plan, old, now);
    ASSERT_TRUE(carry.ok());
    const CommandDeviceMove& pump = carry.value().devices[0][0];
    EXPECT_EQ(pump.device, 1U);
    EXPECT_FALSE(pump.reset);
    EXPECT_EQ(pump.point_to, (std::vector<std::uint32_t>{0, 1}));
    EXPECT_EQ(pump.outputs[0].device, 1U);
    EXPECT_FALSE(pump.outputs[0].ends);
    EXPECT_TRUE(pump.outputs[0].authority);
    const CommandDeviceMove& fan = carry.value().devices[0][1];
    EXPECT_EQ(fan.device, 0U);
    EXPECT_TRUE(fan.reset);
    // Points by name: the new fan's first point is the old second.
    EXPECT_EQ(fan.point_to, (std::vector<std::uint32_t>{1, 0}));
    EXPECT_TRUE(fan.outputs[0].ends);
}

TEST(CommandCarryPlan, APlanThatDoesNotPairIsRefused) {
    const CompiledConfig old = make_config();
    ReloadPlan refused;
    refused.refusal = "a point added";
    EXPECT_EQ(command_carry(refused, old, old).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ReloadPlan wrong;
    ChannelPlan channel{.old_index = 0, .new_index = 0};
    channel.devices.push_back(
        DevicePlan{.old_index = 0, .new_index = 7, .point_from = {0, 1}});
    wrong.channels.push_back(channel);
    EXPECT_EQ(command_carry(wrong, old, old).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

// The plan of IsBuiltFromThePlanByName, which places everything.
ReloadPlan full_plan() {
    ReloadPlan plan;
    ChannelPlan channel{.old_index = 0, .new_index = 0};
    channel.devices.push_back(
        DevicePlan{.old_index = 0, .new_index = 1, .point_from = {0, 1}});
    channel.devices.push_back(
        DevicePlan{.old_index = 1, .new_index = 0, .point_from = {1, 0}});
    plan.channels.push_back(channel);
    plan.outputs.push_back(
        OutputPlan{.old_place = {.device = 1}, .new_place = {.device = 0}});
    plan.outputs.push_back(
        OutputPlan{.old_place = {.device = 0}, .new_place = {.device = 1}});
    return plan;
}

TEST(CommandCarryPlan, APlanThatLeavesADeviceOrOutputWithoutAPlaceIsRefused) {
    const CompiledConfig old = make_config();
    const CompiledConfig now = make_config(true);
    ASSERT_TRUE(command_carry(full_plan(), old, now).ok());
    // An order a worker claimed for it could not be answered.
    ReloadPlan no_device = full_plan();
    no_device.channels[0].devices.pop_back();
    EXPECT_EQ(command_carry(no_device, old, now).status().code(),
              StatusCode::INVALID_ARGUMENT);
    ReloadPlan no_output = full_plan();
    no_output.outputs.pop_back();
    EXPECT_EQ(command_carry(no_output, old, now).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

// --- The thread's hand-over ----------------------------------------------

TEST(CommandThreadReload, OneReloadIsOfferedAtATime) {
    const CompiledConfig old = make_config();
    const CompiledConfig now = make_config(true);
    OrderLink link(4, 2);
    const test::SimClock clock;
    CommandThread thread(nullptr, old, {&link}, clock);
    thread.set_config_epoch(OLD_EPOCH);
    EXPECT_EQ(thread.acknowledged_epoch(), OLD_EPOCH);
    std::unique_ptr<CommandReload> first =
        thread.prepare_reload(now, {&link}, CommandCarry{}, NEW_EPOCH);
    EXPECT_EQ(first->epoch(), NEW_EPOCH);
    ASSERT_TRUE(thread.offer_reload(first));
    EXPECT_EQ(first, nullptr);
    std::unique_ptr<CommandReload> second =
        thread.prepare_reload(now, {&link}, CommandCarry{}, NEW_EPOCH + 1);
    EXPECT_FALSE(thread.offer_reload(second));
    EXPECT_NE(second, nullptr);  // left with the caller
    EXPECT_EQ(thread.take_retired(), nullptr);
    // Not started: nothing is taken over, and the destructor frees it.
    EXPECT_EQ(thread.acknowledged_epoch(), OLD_EPOCH);
}

// D-335: the command thread runs under the normal scheduler whatever its
// creator does; a process started under a real-time policy must not run it
// so. SCHED_BATCH stands for such a policy: it needs no privilege.
TEST(CommandThreadPolicy, IsTheNormalOneWhateverTheCreators) {
    const CompiledConfig config = make_config();
    OrderLink link(4, 2);
    const test::SimClock clock;
    CommandThread thread(nullptr, config, {&link}, clock);
    std::atomic<int> seen{-1};
    thread.set_take_gate([&seen] {
        seen.store(::sched_getscheduler(0), std::memory_order_release);
        return true;
    });
    int creators = -1;
    bool started = false;
    std::thread creator([&] {
        const sched_param none{};
        (void)::pthread_setschedparam(::pthread_self(), SCHED_BATCH, &none);
        creators = ::sched_getscheduler(0);
        started = thread.start().ok();
    });
    creator.join();
    ASSERT_EQ(creators, SCHED_BATCH);
    ASSERT_TRUE(started);
    // A wake, so that the gate is asked at once.
    const std::uint64_t one = 1;
    ASSERT_EQ(::write(thread.outcome_wake(), &one, sizeof(one)),
              static_cast<ssize_t>(sizeof(one)));
    const auto limit =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (seen.load(std::memory_order_acquire) < 0 &&
           std::chrono::steady_clock::now() < limit) {
        std::this_thread::yield();
    }
    EXPECT_EQ(seen.load(), SCHED_OTHER);
}

// A started command thread over one link and no queues; its take gate
// counts the wakes that would take requests.
class StartedThread {
public:
    StartedThread()
        : old_(make_config()),
          now_(make_config(true)),
          link_(4, 2),
          thread_(nullptr, old_, {&link_}, clock_) {
        thread_.set_config_epoch(OLD_EPOCH);
        thread_.set_take_gate([this] {
            takes_.fetch_add(1, std::memory_order_release);
            return true;
        });
        EXPECT_TRUE(thread_.start().ok());
    }

    // A reload to the swapped configuration at `epoch`.
    std::unique_ptr<CommandReload> reload(std::uint64_t epoch) {
        return thread_.prepare_reload(now_, {&link_}, carry_of(old_, now_, {}),
                                      epoch);
    }
    // Wakes the thread, as an outcome does, and waits for that wake's end.
    bool wake() {
        const std::uint64_t before = thread_.wakes();
        const std::uint64_t one = 1;
        if (::write(thread_.outcome_wake(), &one, sizeof(one)) !=
            static_cast<ssize_t>(sizeof(one))) {
            return false;
        }
        return until([&] { return thread_.wakes() > before; });
    }
    // Waits, with a bound, for `done`: the thread gives no signal for it.
    template <typename Done>
    static bool until(Done done) {
        const auto limit =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!done()) {
            if (std::chrono::steady_clock::now() > limit) {
                return false;
            }
            std::this_thread::yield();
        }
        return true;
    }
    [[nodiscard]] std::uint64_t takes() const {
        return takes_.load(std::memory_order_acquire);
    }
    CommandThread& thread() { return thread_; }

private:
    CompiledConfig old_;
    CompiledConfig now_;
    OrderLink link_;
    test::SimClock clock_;
    std::atomic<std::uint64_t> takes_{0};
    CommandThread thread_;
};

// What a held thread did: requests taken and sweeps run, at the start of
// the hold.
struct Held {
    std::uint64_t takes = 0;
    std::uint64_t sweeps = 0;
};

// Three more wakes, all held: nothing taken, no sweep, not taken over.
void still_held(StartedThread& rig, const Held& held) {
    for (int wake = 0; wake < 3; ++wake) {
        EXPECT_TRUE(rig.wake());
    }
    CommandThread& thread = rig.thread();
    EXPECT_EQ(rig.takes(), held.takes);
    EXPECT_EQ(thread.sweeps(), held.sweeps);
    EXPECT_EQ(thread.acknowledged_epoch(), OLD_EPOCH);
    EXPECT_EQ(thread.take_retired(), nullptr);
}

// Offers the reload of NEW_EPOCH and checks that the thread holds it.
Held offer_and_hold(StartedThread& rig) {
    CommandThread& thread = rig.thread();
    std::unique_ptr<CommandReload> reload = rig.reload(NEW_EPOCH);
    EXPECT_TRUE(thread.offer_reload(reload));
    EXPECT_TRUE(StartedThread::until(
        [&] { return thread.holding_epoch() == NEW_EPOCH; }));
    EXPECT_TRUE(rig.wake());  // a wake that began holding has ended
    const Held held{.takes = rig.takes(), .sweeps = thread.sweeps()};
    still_held(rig, held);
    return held;
}

TEST(CommandThreadReload, AnOfferHoldsRequestsAndTheSweep) {
    StartedThread rig;
    offer_and_hold(rig);
}

TEST(CommandThreadReload, AReleasedReloadIsTakenOverAndAcknowledged) {
    StartedThread rig;
    CommandThread& thread = rig.thread();
    const Held held = offer_and_hold(rig);
    thread.release_reload();
    EXPECT_EQ(thread.withdraw_reload(), nullptr);  // released: too late
    ASSERT_TRUE(StartedThread::until(
        [&] { return thread.acknowledged_epoch() == NEW_EPOCH; }));
    std::unique_ptr<CommandReload> retired;
    ASSERT_TRUE(StartedThread::until([&] {
        retired = thread.take_retired();
        return retired != nullptr;
    }));
    EXPECT_EQ(thread.holding_epoch(), 0U);
    EXPECT_TRUE(StartedThread::until([&] {
        return rig.takes() > held.takes && thread.sweeps() > held.sweeps;
    }));
}

TEST(CommandThreadReload, AWithdrawnReloadLeavesTheRunningCore) {
    StartedThread rig;
    CommandThread& thread = rig.thread();
    std::unique_ptr<CommandReload> reload = rig.reload(NEW_EPOCH);
    ASSERT_TRUE(thread.offer_reload(reload));
    ASSERT_TRUE(StartedThread::until(
        [&] { return thread.holding_epoch() == NEW_EPOCH; }));
    ASSERT_TRUE(rig.wake());
    const std::uint64_t takes = rig.takes();
    std::unique_ptr<CommandReload> back = thread.withdraw_reload();
    ASSERT_NE(back, nullptr);
    EXPECT_EQ(back->epoch(), NEW_EPOCH);
    EXPECT_EQ(thread.withdraw_reload(), nullptr);  // nothing offered now
    // Requests taken again from the wake the withdraw raised.
    EXPECT_TRUE(StartedThread::until(
        [&] { return thread.holding_epoch() == 0 && rig.takes() > takes; }));
    EXPECT_EQ(thread.acknowledged_epoch(), OLD_EPOCH);
    EXPECT_EQ(thread.take_retired(), nullptr);
    // A later offer is taken as any other.
    std::unique_ptr<CommandReload> later = rig.reload(NEW_EPOCH + 1);
    ASSERT_TRUE(thread.offer_reload(later));
    thread.release_reload();
    ASSERT_TRUE(StartedThread::until(
        [&] { return thread.acknowledged_epoch() == NEW_EPOCH + 1; }));
}

TEST(CommandThreadReload, NoOfferIsTakenWhileTheThreadDrains) {
    StartedThread rig;
    CommandThread& thread = rig.thread();
    ASSERT_TRUE(thread.begin_stop());
    std::unique_ptr<CommandReload> reload = rig.reload(NEW_EPOCH);
    EXPECT_FALSE(thread.offer_reload(reload));
    EXPECT_NE(reload, nullptr);  // refused: left with the caller
    thread.stop();
    EXPECT_FALSE(thread.offer_reload(reload));
}

// --- A started thread fed by the test (TestPorts) -----------------------

// A clock the test moves while the thread reads it.
class SharedClock final : public Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        return now_ns_.load(std::memory_order_acquire);
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return monotonic_ns() + WALL;
    }
    void advance_to(std::int64_t time_ns) noexcept {
        now_ns_.store(time_ns, std::memory_order_release);
    }

private:
    std::atomic<std::int64_t> now_ns_{NOW};
};

// The results the thread posted, kept under a lock.
class SharedResults final : public ResultPort {
public:
    int post(std::size_t /*source*/,
             const scada_write_result& result) noexcept override {
        const std::scoped_lock lock(mutex_);
        posted_.push_back(result);
        return SCADA_OK;
    }
    // The results of `request_id` so far.
    [[nodiscard]] std::vector<scada_write_result> of(
        std::uint64_t request_id) const {
        const std::scoped_lock lock(mutex_);
        std::vector<scada_write_result> found;
        for (const scada_write_result& result : posted_) {
            if (result.request_id == request_id) {
                found.push_back(result);
            }
        }
        return found;
    }

private:
    mutable std::mutex mutex_;
    std::vector<scada_write_result> posted_;
};

// A thread over the pump and the fan (sbo, a selection of 30 s), whose
// requests, reads and posts the test gives and sees; the test is the
// worker of its one link.
class FedThread {
public:
    explicit FedThread(WriteLimits limits = {})
        : old_(make_config(false, limits)),
          now_(make_config(true, limits)),
          link_(4, 2),
          thread_(nullptr, old_, {&link_}, clock_) {
        EXPECT_TRUE(link_.open(thread_.outcome_wake()).ok());
        link_.device(0).publish(DeviceStatus::RUNNING);
        link_.device(1).publish(DeviceStatus::RUNNING);
        thread_.add_target(PUMP_SPEED, target_of(old_, "pump"));
        thread_.add_target(FAN_SPEED, target_of(old_, "fan"));
        thread_.set_config_epoch(OLD_EPOCH);
        thread_.set_test_ports(CommandThread::TestPorts{
            .reads = &reads_,
            .results = &results_,
            .requests = [this](std::size_t& source,
                               scada_write_request& request) {
                const std::scoped_lock lock(mutex_);
                if (queued_.empty()) {
                    return false;
                }
                source = 0;
                request = queued_.front();
                queued_.pop_front();
                return true;
            }});
        EXPECT_TRUE(thread_.start().ok());
    }

    // `operation` on `handle` (naming `names`), and its result once it
    // came; nothing if none came within the bound.
    std::optional<scada_write_result> ask(std::uint32_t handle,
                                          std::uint8_t operation,
                                          std::uint64_t request_id,
                                          std::uint64_t names = 0) {
        post(handle, operation, request_id, names);
        std::optional<scada_write_result> got;
        StartedThread::until([&] {
            const std::vector<scada_write_result> found =
                results_.of(request_id);
            if (!found.empty()) {
                got = found.front();
            }
            return got.has_value();
        });
        return got;
    }
    void post(std::uint32_t handle, std::uint8_t operation,
              std::uint64_t request_id, std::uint64_t names = 0) {
        {
            const std::scoped_lock lock(mutex_);
            queued_.push_back(Rig::request(handle, operation, 12.5, request_id,
                                           names, SCADA_SOURCE_OPERATOR,
                                           clock_.monotonic_ns()));
        }
        wake();
    }
    // The worker's next order, claimed; false if none came.
    bool take(Order& order) {
        return StartedThread::until([&] { return link_.take_order(order); }) &&
               link_.claim(order.cell, order.sequence);
    }
    // The worker answers `order` sent and OK.
    bool answer(const Order& order) {
        return link_.answer(Outcome{.ticket = order.ticket,
                                    .generation = order.generation,
                                    .slot = order.slot,
                                    .cell = order.cell,
                                    .status = SCADA_RESULT_OK,
                                    .sent = true,
                                    .sent_ns = clock_.monotonic_ns(),
                                    .last_sent_ns = clock_.monotonic_ns()});
    }
    // A reload to the swapped configuration at NEW_EPOCH, its targets
    // named.
    std::unique_ptr<CommandReload> reload() {
        std::unique_ptr<CommandReload> made = thread_.prepare_reload(
            now_, {&link_}, carry_of(old_, now_, {}), NEW_EPOCH);
        made->add_target(PUMP_SPEED, target_of(now_, "pump"));
        made->add_target(FAN_SPEED, target_of(now_, "fan"));
        return made;
    }
    // Wakes the thread and waits for that wake's end.
    bool wake() {
        const std::uint64_t before = thread_.wakes();
        const std::uint64_t one = 1;
        if (::write(thread_.outcome_wake(), &one, sizeof(one)) !=
            static_cast<ssize_t>(sizeof(one))) {
            return false;
        }
        return StartedThread::until([&] { return thread_.wakes() > before; });
    }

    CommandThread& thread() { return thread_; }
    SharedClock& clock() { return clock_; }
    [[nodiscard]] const SharedResults& results() const { return results_; }

private:
    static TargetRef target_of(const CompiledConfig& config,
                               const std::string& device) {
        return TargetRef{.device = device_named(config.channels[0], device),
                         .output = 0};
    }

    CompiledConfig old_;
    CompiledConfig now_;
    OrderLink link_;
    SharedClock clock_;
    Reads reads_;  // set before the start, read on the thread only
    SharedResults results_;
    std::mutex mutex_;
    std::deque<scada_write_request> queued_;
    CommandThread thread_;
};

// The pump selected, then a reload offered and held.
::testing::AssertionResult selected_and_held(FedThread& rig) {
    CommandThread& thread = rig.thread();
    if (!is_ok(rig.ask(PUMP_SPEED, SCADA_OP_SELECT, 5))) {
        return ::testing::AssertionFailure() << "no selection";
    }
    std::unique_ptr<CommandReload> reload = rig.reload();
    if (!thread.offer_reload(reload) || !StartedThread::until([&] {
            return thread.holding_epoch() == NEW_EPOCH;
        }) ||
        !rig.wake()) {
        return ::testing::AssertionFailure() << "not held";
    }
    return ::testing::AssertionSuccess();
}

// Three wakes past the selection's 30 s, none of which sweeps.
::testing::AssertionResult lapsed_unswept(FedThread& rig,
                                          std::uint64_t sweeps) {
    rig.clock().advance_to(NOW + (40 * SECOND));
    for (int wake = 0; wake < 3; ++wake) {
        if (!rig.wake()) {
            return ::testing::AssertionFailure() << "no wake";
        }
    }
    if (rig.thread().sweeps() != sweeps) {
        return ::testing::AssertionFailure() << "swept while held";
    }
    return ::testing::AssertionSuccess();
}

// The selection's timeout passes while the reload is held: not swept then,
// swept once at the first wake after the hold ends, by `end`.
void a_selection_lapses_while_held(
    const std::function<void(CommandThread&)>& end) {
    FedThread rig;
    CommandThread& thread = rig.thread();
    ASSERT_TRUE(selected_and_held(rig));
    const std::uint64_t sweeps = thread.sweeps();
    EXPECT_TRUE(lapsed_unswept(rig, sweeps));
    end(thread);
    ASSERT_TRUE(StartedThread::until([&] { return thread.sweeps() > sweeps; }));
    thread.stop();
    EXPECT_EQ(thread.selections_ended(SelectionEnd::TIMEOUT), 1U);
}

TEST(CommandThreadReload, ASelectionLapsingWhileHeldIsSweptOnceAfterRelease) {
    a_selection_lapses_while_held([](CommandThread& thread) {
        thread.release_reload();
        EXPECT_TRUE(StartedThread::until(
            [&] { return thread.acknowledged_epoch() == NEW_EPOCH; }));
    });
}

TEST(CommandThreadReload, ASelectionLapsingWhileHeldIsSweptOnceAfterWithdraw) {
    a_selection_lapses_while_held([](CommandThread& thread) {
        EXPECT_NE(thread.withdraw_reload(), nullptr);
    });
}

// What a withdraw keeps: a selection made before the offer is operated
// after it, and an order in flight across it is answered once and its
// write counted once (the day's one write is used).
TEST(CommandThreadReload, AWithdrawKeepsSelectionsAndOrdersInFlight) {
    FedThread rig(WriteLimits{.max_per_day = 1});
    CommandThread& thread = rig.thread();
    ASSERT_TRUE(is_ok(rig.ask(PUMP_SPEED, SCADA_OP_SELECT, 5)));
    ASSERT_TRUE(is_ok(rig.ask(FAN_SPEED, SCADA_OP_SELECT, 7)));
    rig.post(FAN_SPEED, SCADA_OP_OPERATE, 8, 7);
    Order in_flight{};
    ASSERT_TRUE(rig.take(in_flight));
    std::unique_ptr<CommandReload> reload = rig.reload();
    ASSERT_TRUE(thread.offer_reload(reload));
    ASSERT_TRUE(StartedThread::until(
        [&] { return thread.holding_epoch() == NEW_EPOCH; }));
    ASSERT_NE(thread.withdraw_reload(), nullptr);
    ASSERT_TRUE(rig.answer(in_flight));
    ASSERT_TRUE(rig.wake());
    ASSERT_TRUE(
        StartedThread::until([&] { return !rig.results().of(8).empty(); }));
    // The pump's selection survived: its OPERATE becomes an order.
    rig.post(PUMP_SPEED, SCADA_OP_OPERATE, 6, 5);
    Order operated{};
    ASSERT_TRUE(rig.take(operated));
    ASSERT_TRUE(rig.answer(operated));
    // The fan's day is used: its next SELECT is refused (check 9 asks the
    // limiter at a SELECT).
    const std::optional<scada_write_result> again =
        rig.ask(FAN_SPEED, SCADA_OP_SELECT, 9);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(again.value_or(scada_write_result{}).protocol_error,
              code_of(Reason::RATE_LIMITED));
    thread.stop();
    EXPECT_EQ(rig.results().of(8).size(), 1U);
    EXPECT_EQ(rig.results().of(8).front().status, SCADA_RESULT_OK);
    EXPECT_EQ(rig.results().of(6).size(), 1U);
    EXPECT_EQ(rig.results().of(6).front().status, SCADA_RESULT_OK);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver::detail
