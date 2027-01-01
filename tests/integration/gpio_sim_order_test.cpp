// The negative control of the order assertions on gpio-sim (#107 slice
// 107-g3d-2, D-411; the committee's review of PR 692). The process tests find
// no violation in what scada-io and scada-io-safe do to a line. That says
// something only if the same tracer and the same checker, with the same rule,
// report a program that does it wrongly: scada-gpio-line-order, on a line of
// the kernel's simulator. Needs root and gpio-sim, as IoGpioSim does (D-345,
// D-348).

#include "gpio_sim.h"
#include "line_order.h"
#include "scada/test/child_process.h"
#include "scada/test/skip.h"

#include <gtest/gtest.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGKILL is POSIX's, declared here

#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test {
namespace {

using Records = std::vector<std::string>;

constexpr unsigned LAMP = 1;
constexpr int EXIT_KILLED = 128 + SIGKILL;

class IoGpioSimOrderControl : public ::testing::Test {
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
        skip_program_if(!why.empty(), why);
    }

    void SetUp() override {
        std::string why;
        std::optional<GpioSim> made =
            GpioSim::create({GpioSimBank{.lines = 4, .names = {}}}, why);
        if (!made.has_value()) {
            FAIL() << why;
        }
        sim_ = std::make_unique<GpioSim>(std::move(*made));
        // For the tracer, which inherits it.
        const std::string lines = sim_->directory(0);
        // NOLINTNEXTLINE(concurrency-mt-unsafe): no thread runs
        ASSERT_EQ(::setenv("SCADA_TRACE_LINES_DIR", lines.c_str(), 1), 0);
    }

    void TearDown() override {
        if (sim_ != nullptr) {
            EXPECT_TRUE(sim_->remove()) << "a gpio-sim device was left";
        }
    }

    // What the tracer recorded of the control program in `order`, which ends
    // with `status`.
    [[nodiscard]] Records traced(const std::string& order, int status = 0) {
        // NOLINTBEGIN(concurrency-mt-unsafe): nothing changes the environment now
        const char* const tracer = std::getenv("SCADA_TRACE_LINES");
        const char* const control = std::getenv("SCADA_GPIO_LINE_ORDER");
        // NOLINTEND(concurrency-mt-unsafe)
        if (tracer == nullptr || control == nullptr) {
            ADD_FAILURE() << "the programs are not set";
            return {};
        }
        const std::vector<std::string> command{tracer, control, sim_->device(0),
                                               std::to_string(LAMP), order};
        std::optional<ChildProcess> child = ChildProcess::start(command);
        if (!child.has_value()) {
            ADD_FAILURE() << "the tracer did not start";
            return {};
        }
        EXPECT_EQ(child->wait_for_exit(std::chrono::seconds(30)), status)
            << child->err();
        return records_of(child->out());
    }

private:
    std::unique_ptr<GpioSim> sim_;
};

// The right order passes, so a violation below is the wrong order's.
TEST_F(IoGpioSimOrderControl, TheRightOrderBreaksNothing) {
    const Records records = traced("right");
    EXPECT_EQ(records, (Records{"request 1 output", "set 1 1", "close 1 1",
                                "request 1 output", "set 1 1", "close 1 1"}));
    EXPECT_EQ(order_violations(records, safe_when_on(LAMP)), Records{});
}

TEST_F(IoGpioSimOrderControl, ALineGivenUpWithoutItsSafeWriteIsReported) {
    EXPECT_EQ(order_violations(traced("no-safe-write"), safe_when_on(LAMP)),
              Records{"line 1: given up without its safe write"});
}

TEST_F(IoGpioSimOrderControl, ALineRequestedBeforeItIsGivenUpIsReported) {
    EXPECT_EQ(order_violations(traced("request-first"), safe_when_on(LAMP)),
              Records{"line 1: requested before its holder gave it up"});
}

// SIGKILL: the records made before it are there, and the missing `exit` is no
// violation, whether or not this kernel stops a killed program.
TEST_F(IoGpioSimOrderControl, AKilledProgramsRecordsAreKept) {
    const Records records = traced("killed", EXIT_KILLED);
    ASSERT_FALSE(records.empty());
    EXPECT_EQ(records.front(), "request 1 output");
    EXPECT_EQ(order_violations(records, safe_when_on(LAMP), ProgramEnd::KILLED),
              Records{});
}

}  // namespace
}  // namespace scada::test
