// The `gpio` backend's outputs on the kernel's GPIO simulator, through the
// I/O HAL and with no process (driver interface contract 13.4, 13.5; #107
// slice 107-g3, D-411). The unit tests run the backend on a kernel the test
// makes up; this shows that the real one behaves as they assume: a level in
// the request, a held line's configuration in place, a write, a chip that
// goes. A released gpio-sim line falls back to its pull, so each test pulls
// the line opposite to the level it expects. Needs root and gpio-sim, as
// IoGpioSim does (D-345, D-348).

#include "gpio_sim.h"
#include "io_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/io/io_hal.h"
#include "scada/test/skip.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <linux/gpio.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace scada::io {
namespace {

using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;
using driver::OpenKind;
using scada::test::GpioSim;
using scada::test::GpioSimBank;

constexpr unsigned LAMP = 1;  // the line of the output, point 0

class IoGpioSimHal : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        const std::string why = GpioSim::unavailable();
        // NOLINTNEXTLINE(concurrency-mt-unsafe): no thread runs yet
        const char* const required = std::getenv("SCADA_REQUIRE_GPIO_SIM");
        if (required != nullptr && std::string_view(required) == "1") {
            if (!why.empty()) {
                ADD_FAILURE() << why << " (SCADA_REQUIRE_GPIO_SIM=1)";
            }
            return;
        }
        scada::test::skip_program_if(!why.empty(), why);
    }

    void SetUp() override {
        std::string why;
        std::optional<GpioSim> made =
            GpioSim::create({GpioSimBank{.lines = 4, .names = {}}}, why);
        if (!made.has_value()) {
            FAIL() << why;
        }
        sim_ = std::make_unique<GpioSim>(std::move(*made));
    }

    void TearDown() override {
        close();
        if (sim_ != nullptr) {
            EXPECT_TRUE(sim_->remove()) << "a gpio-sim device was left";
        }
    }

    // The channel of the output `lamp`, `safe_state: off`, with `at_start`
    // and `more` of its line's keys.
    void compile(std::string_view at_start, std::string_view more = {}) {
        std::string point =
            "          - { name: lamp, access: rw, storage: volatile, "
            "address: { line: 1, direction: output, at_start: ";
        point.append(at_start).append(more).append(" } }\n");
        compiled_ = test::compile_io(test::io_tree(
            "backend: gpio, chip: " + sim_->label(0), point,
            "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
            "target: d1.lamp, no_feedback: true }\n"));
        ASSERT_TRUE(compiled_.status.ok()) << compiled_.errors;
    }

    [[nodiscard]] HalStatus open(OpenKind kind = OpenKind::START) {
        return hal_.open_channel(channel(), kind, state_);
    }

    void close() {
        if (state_ != nullptr) {
            hal_.close_channel(channel(), *state_);
            state_.reset();
        }
    }

    struct Written {
        HalStatus status = HalStatus::FAILED;
        HalWriteResult result = HalWriteResult::UNKNOWN;
    };
    [[nodiscard]] Written write(bool high, bool safe = false) {
        const std::array<HalWrite, 1> writes{
            HalWrite{.point = 0, .value = driver::raw_bool(high)}};
        std::array<HalWriteResult, 1> results{HalWriteResult::UNKNOWN};
        const HalStatus status =
            safe ? hal_.set_safe_state(channel(), *state_, writes, results)
                 : hal_.write_outputs(channel(), *state_, writes, results);
        return Written{.status = status, .result = results.front()};
    }

    // Whether a write of `high` was answered OK and the line is there.
    [[nodiscard]] ::testing::AssertionResult took(bool high, bool safe) {
        const Written written = write(high, safe);
        if (written.status == HalStatus::OK &&
            written.result == HalWriteResult::OK &&
            sim_->level(0, LAMP) == high) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << "status " << static_cast<int>(written.status) << ", result "
               << static_cast<int>(written.result);
    }

    [[nodiscard]] GpioSim& sim() { return *sim_; }
    [[nodiscard]] const IoHal& hal() const { return hal_; }

private:
    [[nodiscard]] const driver::CompiledChannel& channel() const {
        return compiled_.config.channels.at(0);
    }

    test::TestClock clock_;
    IoHal hal_{clock_};
    test::IoCompiled compiled_;
    std::unique_ptr<driver::HalChannelState> state_;
    std::unique_ptr<GpioSim> sim_;
};

// Driven at its safe state from the request on, whatever its pull, until
// the line is released.
TEST_F(IoGpioSimHal, ASafeOutputIsDrivenAgainstItsPull) {
    ASSERT_TRUE(sim().pull(0, LAMP, true));
    ASSERT_EQ(sim().level(0, LAMP), true);
    compile("safe");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(sim().level(0, LAMP), false);
    close();
    EXPECT_EQ(sim().level(0, LAMP), true) << "the line is released";
}

// `active_low` is the kernel's: `off` drives the line high.
TEST_F(IoGpioSimHal, ActiveLowIsAppliedToAnOutput) {
    ASSERT_TRUE(sim().pull(0, LAMP, false));
    compile("safe", ", active_low: true");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(sim().level(0, LAMP), true);
    EXPECT_EQ(write(true).status, HalStatus::OK);
    EXPECT_EQ(sim().level(0, LAMP), false);
}

// A held line stays at the level found, and is driven there: the pull,
// turned, no longer moves it.
class IoGpioSimHalHold
    : public IoGpioSimHal,
      public ::testing::WithParamInterface<std::tuple<bool, bool>> {};

TEST_P(IoGpioSimHalHold, TheLineIsDrivenAtTheLevelFound) {
    const auto [found, active_low] = GetParam();
    ASSERT_TRUE(sim().pull(0, LAMP, found));
    compile("hold", active_low ? ", active_low: true" : "");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(sim().level(0, LAMP), found);
    ASSERT_TRUE(sim().pull(0, LAMP, !found));
    EXPECT_EQ(sim().level(0, LAMP), found);
}

INSTANTIATE_TEST_SUITE_P(Levels, IoGpioSimHalHold,
                         ::testing::Combine(::testing::Bool(),
                                            ::testing::Bool()));

// Both writes set the line.
class IoGpioSimHalWrite : public IoGpioSimHal,
                          public ::testing::WithParamInterface<bool> {};

TEST_P(IoGpioSimHalWrite, TheLineTakesTheLevel) {
    ASSERT_TRUE(sim().pull(0, LAMP, false));
    compile("safe");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_TRUE(took(true, GetParam()));
    EXPECT_TRUE(took(false, GetParam()));
}

INSTANTIATE_TEST_SUITE_P(Calls, IoGpioSimHalWrite, ::testing::Bool());

// The chip unplugged: the write is GONE and did not go, a new open finds no
// chip, and the reopen after it is back drives the safe state, although
// `at_start` is hold (D-351).
TEST_F(IoGpioSimHal, AnUnpluggedChipIsGoneAndReopensAtTheSafeState) {
    ASSERT_TRUE(sim().pull(0, LAMP, true));
    compile("hold");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(open(), HalStatus::OK);
    ASSERT_TRUE(sim().live(false));
    const Written written = write(true);
    EXPECT_EQ(written.status, HalStatus::GONE);
    EXPECT_EQ(written.result, HalWriteResult::NOT_WRITTEN);
    close();
    EXPECT_EQ(open(OpenKind::REOPEN), HalStatus::ABSENT);
    ASSERT_TRUE(sim().live(true));
    ASSERT_TRUE(sim().pull(0, LAMP, true));
    ASSERT_EQ(open(OpenKind::REOPEN), HalStatus::OK);
    EXPECT_EQ(sim().level(0, LAMP), false);
}

// The kernel's own record of what is done to a line, through a chip opened
// for it alone: each request, release and reconfiguration, by whomever.
class LineWatch {
public:
    LineWatch(const std::string& device, std::uint32_t offset)
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the system call has no other form
        : chip_(::open(device.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)) {
        gpio_v2_line_info info{};
        info.offset = offset;
        const int answer =
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the system call has no other form
            ::ioctl(chip_, GPIO_V2_GET_LINEINFO_WATCH_IOCTL, &info);
        watching_ = answer == 0;
    }
    ~LineWatch() { (void)::close(chip_); }
    LineWatch(const LineWatch&) = delete;
    LineWatch& operator=(const LineWatch&) = delete;
    LineWatch(LineWatch&&) = delete;
    LineWatch& operator=(LineWatch&&) = delete;

    [[nodiscard]] bool watching() const { return watching_; }
    // What was done, by the kernel's event type, in order, to the release
    // numbered `releases`, or less when nothing more comes within 5 s. Since
    // Linux 6.13 the kernel notes a change a little after it, in the order
    // of the changes.
    [[nodiscard]] std::vector<std::uint32_t> wait(int releases) const {
        constexpr int WAIT_MS = 5000;
        std::vector<std::uint32_t> out;
        pollfd ready{.fd = chip_, .events = POLLIN, .revents = 0};
        while (releases > 0 && ::poll(&ready, 1, WAIT_MS) == 1) {
            gpio_v2_line_info_changed change{};
            if (::read(chip_, &change, sizeof change) <= 0) {
                break;
            }
            out.push_back(change.event_type);
            releases -=
                change.event_type == GPIO_V2_LINE_CHANGED_RELEASED ? 1 : 0;
        }
        return out;
    }
    // Whether nothing was noted so far.
    [[nodiscard]] bool nothing() const {
        pollfd ready{.fd = chip_, .events = POLLIN, .revents = 0};
        return ::poll(&ready, 1, 0) == 0;
    }

private:
    int chip_;
    bool watching_ = false;
};

// A channel on the chip `label` whose outputs, each `at_start: hold` with no
// feedback, are the lines `lines`.
test::IoCompiled outputs_on(const std::string& label,
                            const std::vector<unsigned>& lines) {
    std::string points;
    std::string outputs;
    for (const unsigned line : lines) {
        const std::string number = std::to_string(line);
        points.append("          - { name: p")
            .append(number)
            .append(", access: rw, storage: volatile, address: { line: ")
            .append(number)
            .append(", direction: output, at_start: hold } }\n");
        outputs.append("  - { name: o")
            .append(number)
            .append(", area: a, safe_state: off, kind: single, target: d1.p")
            .append(number)
            .append(", no_feedback: true }\n");
    }
    return test::compile_io(
        test::io_tree("backend: gpio, chip: " + label, points, outputs));
}

// One channel, open, between two versions.
struct HandOver {
    test::IoCompiled old;
    test::IoCompiled next;
    std::vector<driver::LineChange> changes;
    std::unique_ptr<driver::HalChannelState> state;
};

HandOver opened(const IoHal& hal, const std::string& label,
                const std::vector<unsigned>& old_lines,
                const std::vector<unsigned>& next_lines) {
    HandOver out{.old = outputs_on(label, old_lines),
                 .next = outputs_on(label, next_lines),
                 .changes = std::vector<driver::LineChange>(next_lines.size()),
                 .state = nullptr};
    EXPECT_TRUE(out.old.status.ok()) << out.old.errors;
    EXPECT_TRUE(out.next.status.ok()) << out.next.errors;
    const driver::CompiledChannel& old = out.old.config.channels.at(0);
    EXPECT_EQ(hal.open_channel(old, OpenKind::START, out.state), HalStatus::OK);
    hal.classify_change(old, out.next.config.channels.at(0), out.changes);
    return out;
}

HalStatus release(const IoHal& hal, const HandOver& each) {
    return hal.release_lines(each.old.config.channels.at(0),
                             each.next.config.channels.at(0), each.changes,
                             *each.state);
}

HalStatus request(const IoHal& hal, const HandOver& each) {
    return hal.reconfigure_channel(each.old.config.channels.at(0),
                                   each.next.config.channels.at(0),
                                   each.changes, *each.state);
}

// A line that moves between two channels of one chip (D-404): the real
// kernel refuses it while its old channel holds it, so it is released before
// it is requested. The output that stays keeps its level against its pull,
// and the kernel notes nothing done to its line.
TEST_F(IoGpioSimHal, ALineMovesBetweenChannelsAndItsNeighbourIsNotTouched) {
    ASSERT_TRUE(sim().pull(0, 1, true));
    const HandOver first = opened(hal(), sim().label(0), {1, 2}, {1});
    const HandOver second = opened(hal(), sim().label(0), {3}, {3, 2});
    ASSERT_TRUE(first.state != nullptr && second.state != nullptr);
    ASSERT_TRUE(sim().pull(0, 1, false));
    const LineWatch kept(sim().device(0), 1);
    const LineWatch moved(sim().device(0), 2);
    ASSERT_TRUE(kept.watching() && moved.watching());
    EXPECT_EQ(release(hal(), second), HalStatus::OK);
    EXPECT_EQ(release(hal(), first), HalStatus::OK);
    EXPECT_EQ(sim().level(0, 1), true);
    EXPECT_EQ(request(hal(), second), HalStatus::OK);
    EXPECT_EQ(request(hal(), first), HalStatus::OK);
    EXPECT_EQ(sim().level(0, 1), true);
    hal().close_channel(second.next.config.channels.at(0), *second.state);
    // The close is the last thing done to any line so far.
    const std::vector<std::uint32_t> done = moved.wait(2);
    ASSERT_GE(done.size(), 3U);
    EXPECT_EQ(done[0], std::uint32_t{GPIO_V2_LINE_CHANGED_RELEASED});
    EXPECT_EQ(done[1], std::uint32_t{GPIO_V2_LINE_CHANGED_REQUESTED});
    EXPECT_EQ(done.back(), std::uint32_t{GPIO_V2_LINE_CHANGED_RELEASED});
    EXPECT_TRUE(kept.nothing());
    hal().close_channel(first.next.config.channels.at(0), *first.state);
}

}  // namespace
}  // namespace scada::io
