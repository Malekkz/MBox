// The command line of scada-drv-test (drv_test_support.h): every number
// unsigned and in range, `--help`, a disabled channel and its faults.

#include "drv_test_support.h"
#include "channel_builder.h"
#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/identity.h"
#include "scada/driver/plan.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/types.h"

#include "scada/driver/driver.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): kill is POSIX's, declared here
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace scada::driver::test {
namespace {

std::optional<DrvTestOptions> parse(const std::vector<const char*>& args,
                                    std::string& err) {
    // One by one: GCC's release build sees a copy of the vector's range as
    // a possible overflow (-Wstringop-overflow), a false positive.
    std::vector<const char*> all{"scada-drv-test"};
    for (const char* arg : args) {
        all.push_back(arg);
    }
    std::ostringstream stream;
    std::optional<DrvTestOptions> options = parse_drv_test_args(all, stream);
    err = stream.str();
    return options;
}

TEST(DrvTestArgs, HelpIsTakenAlone) {
    std::string err;
    const auto options = parse({"--help"}, err);
    if (!options.has_value()) {
        FAIL() << err;
    }
    EXPECT_TRUE(options->help);
    EXPECT_NE(drv_test_usage().find("usage: scada-drv-test"),
              std::string_view::npos);
}

TEST(DrvTestArgs, AChannelWithADeviceAndAPoint) {
    std::string err;
    const auto options =
        parse({"--base-dir", "/b", "--retain-dir", "/r", "--channel", "c1",
               "tcp", "127.0.0.1", "502", "--hang", "--device", "d1", "7",
               "--point", "v", "3", "1"},
              err);
    if (!options.has_value()) {
        FAIL() << err;
    }
    const DrvTestOptions& parsed = *options;
    EXPECT_EQ(parsed.settings.retain_dir, "/r");
    ASSERT_EQ(parsed.config.channels.size(), 1U);
    EXPECT_TRUE(parsed.config.channels[0].enabled);
    EXPECT_EQ(parsed.endpoints[0].fault, Fault::HANG);
    EXPECT_EQ(parsed.config.channels[0].devices[0].unit, 7);
}

TEST(DrvTestArgs, AChannelThatHangsAfterSomeExchanges) {
    std::string err;
    const auto options = parse(
        {"--base-dir", "/b", "--channel", "c1", "tcp", "127.0.0.1", "502",
         "--hang-after", "5", "--device", "d1", "7", "--point", "v", "3", "1"},
        err);
    if (!options.has_value()) {
        FAIL() << err;
    }
    EXPECT_EQ(options->endpoints[0].fault, Fault::HANG_AFTER);
    EXPECT_EQ(options->endpoints[0].hang_after, 5U);
    EXPECT_FALSE(parse({"--base-dir", "/b", "--channel", "c1", "tcp",
                        "127.0.0.1", "502", "--hang-after", "x"},
                       err)
                     .has_value());
}

// One device d1 on a channel, with points v (0) and model (1) and `extra`.
std::optional<DrvTestOptions> with_points(const std::vector<const char*>& extra,
                                          std::string& err) {
    std::vector<const char*> args{
        "--base-dir", "/b",       "--channel", "c1",    "tcp",     "127.0.0.1",
        "502",        "--device", "d1",        "1",     "--point", "v",
        "0",          "0",        "--point",   "model", "1",       "0"};
    args.insert(args.end(), extra.begin(), extra.end());
    return parse(args, err);
}

TEST(DrvTestArgs, AnIdentityCheckOnAPointTheDeviceHas) {
    // D-147: `--on-mismatch-warn` runs a device whose check fails.
    std::string err;
    const auto options =
        with_points({"--identify-equals", "1", "7", "--on-mismatch-warn"}, err);
    if (!options.has_value()) {
        FAIL() << err;
    }
    const CompiledDevice& device = options->config.channels[0].devices[0];
    ASSERT_EQ(device.identify.size(), 1U);
    EXPECT_EQ(device.identify[0].point, 1U);
    ASSERT_EQ(device.identify[0].values.size(), 1U);
    EXPECT_EQ(device.identify[0].values[0].i, 7);
    EXPECT_FALSE(device.refuse_on_mismatch);
}

TEST(DrvTestArgs, ARestartRuleOnAPointTheDeviceHas) {
    std::string err;
    const auto options = with_points({"--restart-decreases", "0"}, err);
    if (!options.has_value()) {
        FAIL() << err;
    }
    const CompiledDevice& device = options->config.channels[0].devices[0];
    ASSERT_EQ(device.restart_indication.size(), 1U);
    EXPECT_EQ(device.restart_indication[0].point, 0U);
    EXPECT_EQ(device.restart_indication[0].kind, RestartRule::Kind::DECREASES);
    EXPECT_TRUE(device.refuse_on_mismatch);
}

TEST(DrvTestArgs, AnIdentityCheckOnAPointNotYetListedIsRefused) {
    std::string err;
    EXPECT_FALSE(parse({"--base-dir", "/b", "--channel", "c1", "tcp",
                        "127.0.0.1", "502", "--device", "d1", "1", "--point",
                        "v", "0", "0", "--identify-equals", "1", "7"},
                       err)
                     .has_value());
}

TEST(DrvTestArgs, ADisabledChannelAndASpinningOne) {
    std::string err;
    const auto options = parse({"--base-dir", "/b", "--channel", "off", "tcp",
                                "127.0.0.1", "502", "--disabled", "--channel",
                                "spin", "tcp", "127.0.0.1", "503", "--spin"},
                               err);
    if (!options.has_value()) {
        FAIL() << err;
    }
    EXPECT_FALSE(options->config.channels[0].enabled);
    EXPECT_EQ(options->endpoints[1].fault, Fault::SPIN);
}

TEST(DrvTestArgs, RefuseLog) {
    std::string err;
    const auto plain =
        parse({"--base-dir", "/b", "--channel", "c", "tcp", "h", "1"}, err);
    const auto refusing = parse({"--base-dir", "/b", "--refuse-log", "200",
                                 "--channel", "c", "tcp", "h", "1"},
                                err);
    if (!plain.has_value() || !refusing.has_value()) {
        FAIL() << err;
    }
    EXPECT_FALSE(plain->refuse_log);
    EXPECT_TRUE(refusing->refuse_log);
    EXPECT_EQ(refusing->refuse_log_ms, 200);
    EXPECT_FALSE(parse({"--base-dir", "/b", "--refuse-log", "1001", "--channel",
                        "c", "tcp", "h", "1"},
                       err)
                     .has_value());
    EXPECT_FALSE(parse({"--base-dir", "/b", "--refuse-log", "--channel", "c",
                        "tcp", "h", "1"},
                       err)
                     .has_value());
}

// The record reaches the sink inside, and the write is refused all the same.
TEST(DrvTestArgs, TheRefusingSinkWritesAndRefuses) {
    class Counting final : public LogSink {
    public:
        explicit Counting(int& count) : count_(count) {}
        [[nodiscard]] Status write(
            const LogRecord& /*record*/) noexcept override {
            ++count_;
            return {};
        }

    private:
        int& count_;
    };
    int count = 0;
    const std::unique_ptr<LogSink> sink =
        refusing_sink(std::make_unique<Counting>(count), 0);
    const LogRecord record{};
    EXPECT_FALSE(sink->write(record).ok());
    EXPECT_FALSE(sink->write(record).ok());
    EXPECT_EQ(count, 2);
}

// The output of AnOutputOnTheLastPoint, its limits and its target.
void expect_pump_limits(const OutputLimits& limits) {
    // An INT64 target's bounds are INT64 values (D-150).
    const TagValue none = string_value("none");
    EXPECT_EQ(limits.min.value_or(none).type, tag::TagType::INT64);
    EXPECT_EQ(limits.min.value_or(none).i, 0);
    EXPECT_EQ(limits.max.value_or(none).i, 100);
    EXPECT_EQ(limits.rate, std::optional<double>{5.0});
}

void expect_pump_panel(const CompiledOutput& output) {
    EXPECT_TRUE(output.local_blocks_auto);
    EXPECT_EQ(output.panel_input, "area.panel");
    EXPECT_FALSE(output.panel_active);
}

void expect_pump_speed(const CompiledDevice& device) {
    ASSERT_EQ(device.outputs.size(), 1U);
    const CompiledOutput& output = device.outputs[0];
    EXPECT_EQ(output.name, "pump.speed");
    EXPECT_EQ(output.point, 1U);
    EXPECT_EQ(output.kind, OutputKind::SETPOINT);
    EXPECT_EQ(output.model, ControlModel::SBO);
    expect_pump_limits(output.limits);
    expect_pump_panel(output);
    EXPECT_EQ(output.raw_width, 16U);
}

void expect_pump_target(const CompiledDevice& device) {
    ASSERT_GE(device.points.size(), 2U);
    EXPECT_EQ(device.points[1].access, Access::RW);
    EXPECT_EQ(device.points[1].write_limits.min_interval_ns, 500'000'000);
    EXPECT_EQ(device.points[1].write_limits.max_per_day, 10U);
}

TEST(DrvTestArgs, AnOutputOnTheLastPoint) {
    std::string err;
    const auto options = parse({"--base-dir",
                                "/b",
                                "--channel",
                                "c",
                                "tcp",
                                "h",
                                "1",
                                "--device",
                                "d1",
                                "1",
                                "--point",
                                "v",
                                "0",
                                "0",
                                "--point",
                                "set",
                                "1",
                                "0",
                                "--output",
                                "pump.speed",
                                "setpoint",
                                "--sbo",
                                "--min",
                                "0",
                                "--max",
                                "100",
                                "--rate",
                                "5",
                                "--local-panel",
                                "area.panel",
                                "--panel-active",
                                "0",
                                "--write-min-interval-ms",
                                "500",
                                "--write-max-per-day",
                                "10"},
                               err);
    if (!options.has_value()) {
        FAIL() << err;
    }
    const CompiledDevice& device = options->config.channels.at(0).devices.at(0);
    expect_pump_speed(device);
    expect_pump_target(device);
}

TEST(DrvTestArgs, OutputKinds) {
    std::string err;
    // A trigger and a pulse are on_only, and a panel is active at 1 by
    // default; an unknown kind is refused.
    const auto trigger = parse(
        {"--base-dir", "/b", "--channel", "c", "tcp", "h", "1", "--device",
         "d1", "1", "--point", "r", "0", "0", "--output", "reset", "trigger"},
        err);
    if (!trigger.has_value()) {
        FAIL() << err;
    }
    const CompiledOutput& reset =
        trigger->config.channels.at(0).devices.at(0).outputs.at(0);
    EXPECT_TRUE(reset.on_only);
    EXPECT_TRUE(reset.panel_active);
    EXPECT_FALSE(parse({"--base-dir", "/b", "--channel", "c", "tcp", "h", "1",
                        "--device", "d1", "1", "--point", "r", "0", "0",
                        "--output", "x", "latch"},
                       err)
                     .has_value());
}

TEST(DrvTestArgs, RefusedOutputOptions) {
    std::string err;
    // An output needs a point.
    EXPECT_FALSE(parse({"--base-dir", "/b", "--channel", "c", "tcp", "h", "1",
                        "--device", "d1", "1", "--output", "x", "setpoint"},
                       err)
                     .has_value());
    // max_per_day above the cap (S2) and a panel value other than 0 or 1.
    const auto with = [&](const char* option, const char* value) {
        return parse({"--base-dir", "/b", "--channel", "c", "tcp", "h", "1",
                      "--device", "d1", "1", "--point", "r", "0", "0",
                      "--output", "x", "setpoint", option, value},
                     err)
            .has_value();
    };
    EXPECT_TRUE(with("--write-max-per-day", "100000"));
    EXPECT_FALSE(with("--write-max-per-day", "100001"));
    EXPECT_FALSE(with("--panel-active", "2"));
}

TEST(DrvTestArgs, TheSelectTimeoutIsAtMostAMinute) {
    // CS `select_timeout`: at most 60 s, and above 0 (D-184).
    std::string err;
    const auto timeout = [&](const char* value) -> std::optional<std::int64_t> {
        const auto options = parse({"--base-dir",
                                    "/b",
                                    "--channel",
                                    "c",
                                    "tcp",
                                    "h",
                                    "1",
                                    "--device",
                                    "d1",
                                    "1",
                                    "--point",
                                    "r",
                                    "0",
                                    "0",
                                    "--output",
                                    "x",
                                    "setpoint",
                                    "--sbo",
                                    "--select-timeout-ms",
                                    value},
                                   err);
        if (!options.has_value()) {
            return std::nullopt;
        }
        return options->config.channels.at(0)
            .devices.at(0)
            .outputs.at(0)
            .select_timeout_ns;
    };
    EXPECT_EQ(timeout("2500"), 2'500'000'000);
    EXPECT_EQ(timeout("60000"), 60'000'000'000);
    EXPECT_FALSE(timeout("60001").has_value());
    EXPECT_FALSE(timeout("0").has_value());
}

TEST(DrvTestArgs, AWriteOnlyTargetWithFeedbackAndSettle) {
    // 8.10 (D-183): --wo makes the target write-only and unpolled;
    // --feedback names points of the device, at most two; --settle-ms.
    std::string err;
    const auto options =
        parse({"--base-dir",  "/b",       "--channel",  "c", "tcp",        "h",
               "1",           "--device", "d1",         "1", "--point",    "v",
               "0",           "0",        "--point",    "f", "1",          "2",
               "--point",     "w",        "2",          "0", "--output",   "x",
               "setpoint",    "--wo",     "--feedback", "0", "--feedback", "1",
               "--settle-ms", "250"},
              err);
    if (!options.has_value()) {
        FAIL() << err;
    }
    const CompiledDevice& device = options->config.channels.at(0).devices.at(0);
    const CompiledOutput& output = device.outputs.at(0);
    EXPECT_EQ(device.points.at(2).access, Access::WO);
    EXPECT_FALSE(device.points.at(2).poll_group.has_value());
    ASSERT_EQ(output.feedback_count, 2U);
    EXPECT_EQ(output.feedback_points[0], 0U);
    EXPECT_EQ(output.feedback_points[1], 1U);
    EXPECT_EQ(output.settle_ns, 250'000'000);
}

TEST(DrvTestArgs, RefusedFeedbackOptions) {
    // A point the device does not have yet, and a third feedback point.
    std::string err;
    const auto with = [&](std::vector<const char*> extra) {
        std::vector<const char*> args{
            "--base-dir", "/b",       "--channel", "c", "tcp",     "h",
            "1",          "--device", "d1",        "1", "--point", "v",
            "0",          "0",        "--output",  "x", "setpoint"};
        args.insert(args.end(), extra.begin(), extra.end());
        return parse(args, err).has_value();
    };
    EXPECT_TRUE(with({"--feedback", "0"}));
    EXPECT_FALSE(with({"--feedback", "1"}));
    EXPECT_FALSE(
        with({"--feedback", "0", "--feedback", "0", "--feedback", "0"}));
}

TEST(DrvTestArgs, TheWorkerLogQueueSize) {
    // Sized from the devices by default; 1 to the logger's limit (D-148).
    std::string err;
    const auto plain =
        parse({"--base-dir", "/b", "--channel", "c", "tcp", "h", "1"}, err);
    if (!plain.has_value()) {
        FAIL() << err;
    }
    EXPECT_EQ(plain->settings.worker_log_queue, DEFAULT_WORKER_LOG_QUEUE);
    const auto small = parse({"--base-dir", "/b", "--worker-log-queue", "1",
                              "--channel", "c", "tcp", "h", "1"},
                             err);
    if (!small.has_value()) {
        FAIL() << err;
    }
    EXPECT_EQ(small->settings.worker_log_queue, 1U);
    EXPECT_FALSE(parse({"--base-dir", "/b", "--worker-log-queue", "0",
                        "--channel", "c", "tcp", "h", "1"},
                       err)
                     .has_value());
    EXPECT_FALSE(parse({"--base-dir", "/b", "--worker-log-queue", "65537",
                        "--channel", "c", "tcp", "h", "1"},
                       err)
                     .has_value());
}

TEST(DrvTestArgs, SignsAndNumbersOutOfRangeAreRefused) {
    std::string err;
    const std::vector<std::vector<const char*>> bad{
        {"--base-dir", "/b", "--tagd-uid", "-1", "--channel", "c", "tcp", "h",
         "1"},
        {"--base-dir", "/b", "--heartbeat-ms", "+5", "--channel", "c", "tcp",
         "h", "1"},
        {"--base-dir", "/b", "--heartbeat-ms", "0", "--channel", "c", "tcp",
         "h", "1"},
        {"--base-dir", "/b", "--channel", "c", "tcp", "h", "65536"},
        {"--base-dir", "/b", "--channel", "c", "tcp", "h", "1", "--device", "d",
         "248"},
        {"--base-dir", "/b", "--channel", "c", "tcp", "h", "1", "--device", "d",
         "1", "--timeout-ms", "-5"},
        {"--channel", "c", "tcp", "h", "1"},  // no --base-dir
        {"--base-dir", "/b"},                 // no channel
    };
    for (const auto& args : bad) {
        EXPECT_FALSE(parse(args, err).has_value()) << args[2];
        EXPECT_NE(err.find("usage:"), std::string::npos);
    }
}

// --- DI conformance test 1: the thread check fires ------------------------

// One channel of one device, d1, with one point.
CompiledConfig one_device() {
    CompiledConfig config;
    config.channels.push_back(make_channel(
        {DeviceSpec{.name = "d1", .unit_id = 1, .points = adjacent(0, 1, 0)}},
        ReadRules{.max_units = 4}));
    return config;
}

// A worker's call for `device` on the calling thread: a decode of nothing.
void decode_on_this_thread(const ThreadCheckedProtocol& checked,
                           const CompiledDevice& device) {
    DeviceState state;
    std::array<DeliveredSample, 1> storage{};
    SampleSink sink(storage);
    (void)checked.decode(device, state, Request{}, Attempt{}, {}, sink);
}

// Runs `call` in a child process: success when the child ends with
// EXIT_THREAD_CHECK and "thread check failed: <name>" on its standard
// error. A fork, not a GoogleTest death test, so that the child may start
// threads of its own.
// Reads `descriptor` into `out` until its end; false when no end came
// within 10 s.
bool read_until_end(int descriptor, std::string& out) {
    constexpr int DEADLINE_MS = 10'000;
    constexpr std::size_t CHUNK = 256;
    const auto until = std::chrono::steady_clock::now() +
                       std::chrono::milliseconds{DEADLINE_MS};
    std::array<char, CHUNK> chunk{};
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            until - std::chrono::steady_clock::now());
        pollfd wait{.fd = descriptor, .events = POLLIN, .revents = 0};
        if (left.count() <= 0 ||
            ::poll(&wait, 1, static_cast<int>(left.count())) == 0) {
            return false;
        }
        const ssize_t got = ::read(descriptor, chunk.data(), chunk.size());
        if (got == 0) {
            return true;
        }
        if (got > 0) {
            out.append(chunk.data(), static_cast<std::size_t>(got));
        }
    }
}

::testing::AssertionResult ends_with_thread_check(
    const std::function<void()>& call, std::string_view name) {
    std::string err_of_child;
    std::array<int, 2> ends{};
    if (::pipe(ends.data()) != 0) {
        return ::testing::AssertionFailure() << "no pipe";
    }
    const pid_t child = ::fork();
    if (child == 0) {
        (void)::dup2(ends[1], STDERR_FILENO);
        (void)::close(ends[0]);
        (void)::close(ends[1]);
        call();
        ::_exit(0);
    }
    (void)::close(ends[1]);
    if (child < 0) {
        (void)::close(ends[0]);
        return ::testing::AssertionFailure() << "no child";
    }
    // Its standard error until it ends, within a deadline: a hung child is
    // killed and fails the test at once (the review of PR 292).
    const bool ended = read_until_end(ends[0], err_of_child);
    (void)::close(ends[0]);
    if (!ended) {
        (void)::kill(child, SIGKILL);
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child || !ended) {
        return ::testing::AssertionFailure() << "the child hung or was lost";
    }
    const std::string& err = err_of_child;
    const std::string expected = "thread check failed: " + std::string(name);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != EXIT_THREAD_CHECK ||
        err.find(expected) == std::string::npos) {
        return ::testing::AssertionFailure()
               << "status " << status << ", standard error: " << err;
    }
    return ::testing::AssertionSuccess();
}

TEST(ThreadCheck, AWorkersCallOnTheMainThreadEndsTheProcess) {
    // The check the process tests rely on (DI conformance test 1) fires: a
    // decode on the thread that built the protocol ends the process with
    // EXIT_THREAD_CHECK.
    const CompiledConfig config = one_device();
    EXPECT_TRUE(ends_with_thread_check(
        [&config] {
            const ThreadCheckedProtocol checked(config);
            decode_on_this_thread(checked, config.channels[0].devices[0]);
        },
        "decode"));
}

TEST(ThreadCheck, AMainCallOnAnotherThreadEndsTheProcess) {
    const CompiledConfig config = one_device();
    EXPECT_TRUE(ends_with_thread_check(
        [&config] {
            const ThreadCheckedProtocol checked(config);
            std::thread other([&checked, &config] {
                (void)checked.device_caps(config.channels[0].devices[0]);
            });
            other.join();
        },
        "device_caps"));
}

// Two worker threads call for one device, the first still alive when the
// second calls: a thread id is reused once its thread has ended.
void two_workers_for_one_device(const CompiledConfig& config) {
    const ThreadCheckedProtocol checked(config);
    const CompiledDevice& device = config.channels[0].devices[0];
    std::promise<void> called;
    std::promise<void> release;
    std::thread first([&] {
        decode_on_this_thread(checked, device);
        called.set_value();
        release.get_future().wait();
    });
    called.get_future().wait();
    std::thread second(
        [&checked, &device] { decode_on_this_thread(checked, device); });
    second.join();
    release.set_value();
    first.join();
}

TEST(ThreadCheck, ASecondWorkerThreadForOneDeviceEndsTheProcess) {
    const CompiledConfig config = one_device();
    EXPECT_TRUE(ends_with_thread_check(
        [&config] { two_workers_for_one_device(config); }, "decode"));
}

TEST(ThreadCheck, EachCallOnItsThreadGoesOn) {
    // The negative tests' control: the same calls, each on its thread.
    const CompiledConfig config = one_device();
    const ThreadCheckedProtocol checked(config);
    const CompiledDevice& device = config.channels[0].devices[0];
    (void)checked.device_caps(device);
    std::thread worker([&checked, &device] {
        decode_on_this_thread(checked, device);
        decode_on_this_thread(checked, device);
    });
    worker.join();
    SUCCEED();
}

}  // namespace
}  // namespace scada::driver::test
