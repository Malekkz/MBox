#ifndef SCADA_TESTS_INTEGRATION_DRIVER_FIXTURE_H
#define SCADA_TESTS_INTEGRATION_DRIVER_FIXTURE_H

// The fixture of the driver process tests (driver_integration_test.cpp,
// driver_stop_integration_test.cpp): scada-tagd, the test protocol's
// simulator (scada-driver-test-sim) and the driver process scada-drv-test
// as real processes, a listener standing in for the service manager of
// the driver, and an observer of the tags through the C interface. Every
// wait is on a condition with a time-out: a change of the observed owner,
// a line of output, a notification, or the end of a process.

#include "tagd_fixture.h"

#include "scada/common/fd.h"
#include "scada/service/notify_listener.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal numbers are declared here, not in <csignal>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace scada::test::driver_it {

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers): the test data

using scada::service::NotifyListener;
using scada::test::ChildEnding;
using scada::test::ChildProcess;
using scada::test::tagd::command_from;
using scada::test::tagd::receives;
using scada::test::tagd::RunningTagd;
using scada::test::tagd::stops_cleanly;
using scada::test::tagd::WAIT_LIMIT;
using std::chrono::milliseconds;
using SteadyClock = std::chrono::steady_clock;

inline constexpr mode_t BASE_DIR_MODE = 02750;
// scada::driver's exit statuses, and that of a failed thread check.
inline constexpr int EXIT_OK = 0;
inline constexpr int EXIT_ERROR = 1;
inline constexpr int EXIT_USAGE = 2;
inline constexpr int EXIT_THREAD_CHECK = 3;
inline constexpr int EXIT_STALL = 4;
// The driver's heartbeat timeout in the tag set.
inline constexpr milliseconds HEARTBEAT_TIMEOUT{1500};

// One channel of the tag set: its name and its INT64 tags
// `<device>.<point>`. The owner is `drv-test.<channel>` (CS 12.5, TD 1.1),
// unless `owner` names another; `drv-test` itself is the main thread's,
// with the `sys.proc.drv-test.*` tags (D-146).
// `retain` gives every tag RETAIN.
struct ChannelTags {
    std::string name;
    std::vector<std::string> tags;
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::string owner{};
    bool retain = false;
    // The system tags of the channel and its devices (11.1) are listed.
    bool system_tags = true;
    // The owner of those system tags when not the channel's: a tag set the
    // driver must refuse (review S3).
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::string system_owner{};
    // The devices with `identify`: they have the identity tags too (11.1).
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::string> identified{};
    // BOOL tags of the channel's owner: the tags of bits (CS 5.4).
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::string> bool_tags{};
    // Tags of the channel's owner of other types, as (name, type): the
    // FLOAT64 and STRING tags of the reference load (D-223).
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::pair<std::string, std::string>> typed_tags{};
};

// One system tag of driver interface contract 11.1: its signal and type.
struct SystemTag {
    std::string_view signal;
    std::string_view type;
};

// The system tags of 11.1 that slice 5b-1 writes, as CS 12.5 names them:
// written out here, not taken from the library, so that a wrong name or
// type in the driver fails the start (D-146).
inline constexpr std::array<SystemTag, 5> CHANNEL_SYSTEM_TAGS{{
    {.signal = "state", .type = "int64"},
    {.signal = "connects", .type = "uint64"},
    {.signal = "refused_connects", .type = "uint64"},
    {.signal = "secured", .type = "bool"},
    {.signal = "requests_per_s", .type = "float64"},
}};
inline constexpr std::array<SystemTag, 8> PROCESS_SYSTEM_TAGS{{
    {.signal = "realtime", .type = "bool"},
    {.signal = "config_id", .type = "uint64"},
    {.signal = "config_state", .type = "int64"},
    {.signal = "stale_outcomes", .type = "uint64"},
    {.signal = "answers_dropped", .type = "uint64"},
    {.signal = "safe_unjournalled", .type = "uint64"},
    {.signal = "log_dropped", .type = "uint64"},
    {.signal = "regions_refused", .type = "uint64"},
}};
// scada-drv-test's poll groups; "idle" polls every 60 s (D-236).
inline constexpr std::array<std::string_view, 4> POLL_GROUPS{"fast", "normal",
                                                             "slow", "idle"};
inline constexpr std::array<SystemTag, 15> DEVICE_SYSTEM_TAGS{{
    {.signal = "state", .type = "int64"},
    {.signal = "last_ok_time", .type = "int64"},
    {.signal = "requests", .type = "uint64"},
    {.signal = "errors", .type = "uint64"},
    {.signal = "timeouts", .type = "uint64"},
    {.signal = "response_ms", .type = "float64"},
    {.signal = "requests_per_scan", .type = "uint64"},
    {.signal = "pacing_limited", .type = "bool"},
    {.signal = "last_status", .type = "int64"},
    {.signal = "exceptions", .type = "uint64"},
    {.signal = "refusals", .type = "uint64"},
    {.signal = "sentinels", .type = "uint64"},
    {.signal = "invalid", .type = "uint64"},
    {.signal = "points_absent", .type = "uint64"},
    {.signal = "restarts", .type = "uint64"},
}};

// The device tags the validator generates for every device (11.1) that no
// slice built yet writes: the driver resolves none of them, and they read
// BAD with NOT_INIT, from the walk of 9.1, for the driver's whole life
// (the command slices bring them; review S2). `refresh_failures` and the
// identity tags are only for some devices.
inline constexpr std::array<SystemTag, 2> UNWRITTEN_DEVICE_TAGS{{
    {.signal = "selections_lost", .type = "uint64"},
    {.signal = "last_command_stage", .type = "int64"},
}};

// The devices of a channel's point tags, in order of first appearance:
// its INT64 tags, then its BOOL tags, then its tags of other types.
inline std::vector<std::string> devices_of(const ChannelTags& channel) {
    std::vector<std::string> devices;
    const auto add = [&devices](const std::string& tag) {
        std::string device = tag.substr(0, tag.find('.'));
        if (std::find(devices.begin(), devices.end(), device) ==
            devices.end()) {
            devices.push_back(std::move(device));
        }
    };
    for (const std::string& tag : channel.tags) {
        add(tag);
    }
    for (const std::string& tag : channel.bool_tags) {
        add(tag);
    }
    for (const auto& [tag, type] : channel.typed_tags) {
        add(tag);
    }
    return devices;
}

// The system tags of `channel` and of each device of its point tags
// (CS 12.5), with their types.
inline std::vector<std::pair<std::string, std::string_view>> system_tags_of(
    const ChannelTags& channel) {
    std::vector<std::pair<std::string, std::string_view>> out;
    const std::vector<std::string> devices = devices_of(channel);
    out.reserve(CHANNEL_SYSTEM_TAGS.size() + POLL_GROUPS.size() +
                (devices.size() *
                 (DEVICE_SYSTEM_TAGS.size() + UNWRITTEN_DEVICE_TAGS.size())));
    const std::string drv = "sys.drv." + channel.name + ".";
    for (const SystemTag& tag : CHANNEL_SYSTEM_TAGS) {
        out.emplace_back(drv + std::string(tag.signal), tag.type);
    }
    for (const std::string_view group : POLL_GROUPS) {
        out.emplace_back(drv + "period." + std::string(group), "float64");
    }
    for (const std::string& device : devices) {
        for (const SystemTag& tag : DEVICE_SYSTEM_TAGS) {
            out.emplace_back(
                "sys.dev." + device + "." + std::string(tag.signal), tag.type);
        }
        for (const SystemTag& tag : UNWRITTEN_DEVICE_TAGS) {
            out.emplace_back(
                "sys.dev." + device + "." + std::string(tag.signal), tag.type);
        }
        if (std::find(channel.identified.begin(), channel.identified.end(),
                      device) != channel.identified.end()) {
            out.emplace_back("sys.dev." + device + ".identity", "string");
            out.emplace_back("sys.dev." + device + ".identity_ok", "bool");
        }
    }
    return out;
}

// Appends the tag `name` of `owner`, of `type`, to the JSON list `tags`.
inline void append_tag(std::string& tags, const std::string& name,
                       const std::string& owner, std::string_view type,
                       bool retain) {
    tags += tags.empty() ? R"({"name": ")" : R"(, {"name": ")";
    tags += name;
    tags += R"(", "owner": ")";
    tags += owner;
    tags += R"(", "type": ")";
    tags += type;
    tags += retain ? R"(", "retain": true})" : R"("})";
}

// The port of the simulator's first line, `tcp <port>`; 0 if none.
inline std::uint16_t port_of(const ChildProcess& sim) {
    std::istringstream text(sim.out());
    std::string word;
    std::uint16_t port = 0;
    text >> word >> port;
    return word == "tcp" ? port : 0;
}

// The arguments of one channel and of one device of the driver.
inline std::vector<std::string> tcp_channel(
    const std::string& name, std::uint16_t port,
    const std::string& connect_ms = "1000") {
    return {"--channel",
            name,
            "tcp",
            "127.0.0.1",
            std::to_string(port),
            "--connect-timeout-ms",
            connect_ms,
            "--reconnect-ms",
            "100",
            "400"};
}

inline std::vector<std::string> device(const std::string& name, int unit,
                                       const std::string& group,
                                       const std::string& timeout_ms = "500") {
    return {"--device",
            name,
            std::to_string(unit),
            "--timeout-ms",
            timeout_ms,
            "--point",
            "v",
            "0",
            group};
}

template <class... Parts>
std::vector<std::string> joined(const Parts&... parts) {
    std::vector<std::string> out;
    (out.insert(out.end(), parts.begin(), parts.end()), ...);
    return out;
}

inline bool good_with(const scada_value& value, std::int64_t expected) {
    return value.quality == SCADA_QUALITY_GOOD &&
           std::bit_cast<std::int64_t>(value.value) == expected &&
           (value.quality_flags & SCADA_FLAG_STALE) == 0;
}

inline bool comm_fail(const scada_value& value) {
    return value.quality == SCADA_QUALITY_BAD &&
           (value.quality_flags & SCADA_FLAG_COMM_FAIL) != 0;
}

inline bool stale(const scada_value& value) {
    return (value.quality_flags & SCADA_FLAG_STALE) != 0;
}

inline bool owner_down(const scada_value& value) {
    return (value.quality_flags & SCADA_FLAG_OWNER_DOWN) != 0;
}

// True when `value` has `quality`, exactly the flags `flags` and the INT64
// `number`.
inline ::testing::AssertionResult holds(const scada_value& value,
                                        std::uint8_t quality,
                                        std::uint16_t flags,
                                        std::int64_t number) {
    if (value.quality == quality && value.quality_flags == flags &&
        std::bit_cast<std::int64_t>(value.value) == number) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "quality " << int{value.quality} << " flags "
           << value.quality_flags << " value "
           << std::bit_cast<std::int64_t>(value.value);
}

// The same, whatever the flags but those in `without`, which it must not
// have.
inline ::testing::AssertionResult holds_value(const scada_value& value,
                                              std::uint8_t quality,
                                              std::int64_t number,
                                              std::uint16_t without = 0) {
    return holds(value, quality,
                 static_cast<std::uint16_t>(value.quality_flags & ~without),
                 number);
}

// True when `out` holds `line` (a log record or a simulator line).
inline bool has(const std::string& out, std::string_view line) {
    return out.find(line) != std::string::npos;
}

// Waits until `process` has printed `line` on standard error.
inline ::testing::AssertionResult logs(ChildProcess& process,
                                       std::string_view line) {
    if (process.wait_for_error(
            [&](std::string_view err) { return has(std::string(err), line); },
            WAIT_LIMIT)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "no '" << line << "' in: " << process.err();
}

// The sum of the COUNT fields of the `driver-device-restart` records in
// `err` (D-147).
inline std::uint64_t restart_counts(std::string_view err) {
    constexpr std::string_view RECORD = R"(MESSAGE_ID="driver-device-restart")";
    constexpr std::string_view COUNT = R"(COUNT=")";
    std::uint64_t sum = 0;
    for (std::size_t at = err.find(RECORD); at != std::string_view::npos;
         at = err.find(RECORD, at + RECORD.size())) {
        const std::string_view line = err.substr(at, err.find('\n', at) - at);
        const std::size_t count = line.find(COUNT);
        if (count != std::string_view::npos) {
            sum += std::stoull(std::string(line.substr(count + COUNT.size())));
        }
    }
    return sum;
}

// The restart counts the stop held, in `err`: the COUNT of each
// `driver-held-at-stop` record that holds restarts only (KINDS 1, D-314).
// With `restart_counts`, every restart a driver saw before its stop.
inline std::uint64_t restart_counts_held_at_stop(std::string_view err) {
    constexpr std::string_view RECORD =
        "records held at the stop: device restart "
        R"(MESSAGE_ID="driver-held-at-stop")";
    constexpr std::string_view KINDS = R"(KINDS="1")";
    constexpr std::string_view COUNT = R"( COUNT=")";
    std::uint64_t sum = 0;
    for (std::size_t at = err.find(RECORD); at != std::string_view::npos;
         at = err.find(RECORD, at + RECORD.size())) {
        const std::string_view line = err.substr(at, err.find('\n', at) - at);
        const std::size_t count = line.find(COUNT);
        if (line.find(KINDS) != std::string_view::npos &&
            count != std::string_view::npos) {
            sum += std::stoull(std::string(line.substr(count + COUNT.size())));
        }
    }
    return sum;
}

// The times of day, in ms since midnight UTC, of the lines of `err` that
// hold `record`, in order: from the stream sink's leading
// "YYYY-MM-DDTHH:MM:SS.mmmZ" (log.h, `make_stream_sink`).
inline std::vector<std::int64_t> record_times_ms(std::string_view err,
                                                 std::string_view record) {
    constexpr std::size_t TIME_AT = 11;      // after "YYYY-MM-DDT"
    constexpr std::size_t TIME_LENGTH = 12;  // "HH:MM:SS.mmm"
    std::vector<std::int64_t> times;
    for (std::size_t at = err.find(record); at != std::string_view::npos;
         at = err.find(record, at + record.size())) {
        const std::size_t start = err.rfind('\n', at);
        const std::size_t line =
            start == std::string_view::npos ? 0 : start + 1;
        if (line + TIME_AT + TIME_LENGTH > err.size()) {
            continue;
        }
        const std::string time(err.substr(line + TIME_AT, TIME_LENGTH));
        const std::int64_t hours = std::stoll(time.substr(0, 2));
        const std::int64_t minutes = std::stoll(time.substr(3, 2));
        const std::int64_t seconds = std::stoll(time.substr(6, 2));
        const std::int64_t millis = std::stoll(time.substr(9, 3));
        times.push_back((((hours * 60) + minutes) * 60 + seconds) * 1000 +
                        millis);
    }
    return times;
}

// The times `line` is in `out`.
inline std::size_t count_of(std::string_view out, std::string_view line) {
    std::size_t count = 0;
    for (std::size_t at = out.find(line); at != std::string_view::npos;
         at = out.find(line, at + line.size())) {
        ++count;
    }
    return count;
}

// Waits until `process` has printed `line` `times` times on standard
// output.
inline ::testing::AssertionResult prints_times(
    ChildProcess& process, std::string_view line, std::size_t times,
    milliseconds limit = WAIT_LIMIT) {
    if (process.wait_for_output(
            [&](std::string_view out) { return count_of(out, line) >= times; },
            limit)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << "fewer than " << times << " '"
                                         << line << "' in: " << process.out();
}

// Waits until `process` has printed `line` on standard output.
inline ::testing::AssertionResult prints(ChildProcess& process,
                                         std::string_view line) {
    if (process.wait_for_output(
            [&](std::string_view out) { return has(std::string(out), line); },
            WAIT_LIMIT)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "no '" << line << "' in: " << process.out();
}

// Waits, at most `limit`, for the end of `process`, and checks that it
// exited with `status`.
inline ::testing::AssertionResult ends_with(ChildProcess& process, int status,
                                            milliseconds limit = WAIT_LIMIT) {
    const std::optional<ChildEnding> ending = process.wait_for_ending(limit);
    if (!ending.has_value()) {
        return ::testing::AssertionFailure()
               << "did not end: " << process.err();
    }
    if (ending->by_signal || ending->number != status) {
        return ::testing::AssertionFailure()
               << scada::test::tagd::describe(*ending) << ": " << process.err();
    }
    return ::testing::AssertionSuccess();
}

// The start of `process` failed: exit status 1, `message` on its standard
// error.
inline ::testing::AssertionResult fails_start(ChildProcess& process,
                                              std::string_view message) {
    const ::testing::AssertionResult ended = ends_with(process, EXIT_ERROR);
    if (ended && !has(process.err(), message)) {
        return ::testing::AssertionFailure()
               << "no '" << message << "' in: " << process.err();
    }
    return ended;
}

// Sends `signal_number` and waits for the end of `process`.
inline std::optional<ChildEnding> end_with(ChildProcess& process,
                                           int signal_number) {
    if (!process.send_signal(signal_number)) {
        return std::nullopt;
    }
    return process.wait_for_ending(WAIT_LIMIT);
}

// A socket on 127.0.0.1 with an ephemeral port: bound only, so that a
// connect is refused, or listening with an accept queue held full, so that
// a connect waits for its deadline.
class LocalPort {
public:
    explicit LocalPort(bool full_queue)
        : fd_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        address_.sin_family = AF_INET;
        (void)::inet_pton(AF_INET, "127.0.0.1", &address_.sin_addr);
        socklen_t length = sizeof(address_);
        EXPECT_EQ(::bind(fd_.get(), generic(), sizeof(address_)), 0);
        EXPECT_EQ(::getsockname(fd_.get(), generic(), &length), 0);
        if (full_queue) {
            // A backlog of 0 holds one connection; three keep it full.
            EXPECT_EQ(::listen(fd_.get(), 0), 0);
            for (int index = 0; index < 3; ++index) {
                fillers_.emplace_back(::socket(
                    AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
                const int begun = ::connect(fillers_.back().get(), generic(),
                                            sizeof(address_));
                EXPECT_TRUE(begun == 0 || errno == EINPROGRESS);
            }
        }
    }

    [[nodiscard]] std::uint16_t port() const {
        return ntohs(address_.sin_port);
    }

private:
    sockaddr* generic() {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the socket interface takes every address type through a sockaddr pointer
        return reinterpret_cast<sockaddr*>(&address_);
    }

    scada::Fd fd_;
    sockaddr_in address_{};
    std::vector<scada::Fd> fillers_;
};

// How the driver's service manager environment is set.
struct NotifyEnv {
    // The listener's socket when empty; else this value of NOTIFY_SOCKET.
    // NOLINTNEXTLINE(readability-redundant-member-init): as for ChannelTags::owner
    std::string socket{};
    // WATCHDOG_USEC, or none.
    // NOLINTNEXTLINE(readability-redundant-member-init): as for ChannelTags::owner
    std::optional<std::chrono::microseconds> watchdog{};
};

// A requester process `cmd` in the tag set (D-151): the queues of its
// sources, `cmd.test.<S>` to drv-test and `result.test.<S>` back, and its
// own tags, such as an output's mode tag and a panel input, by name and
// type. A long heartbeat timeout: it never beats while a test waits.
struct RequesterSetup {
    std::vector<std::string> sources;
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::pair<std::string, std::string>> tags{};
    // Powers of two (TD 9.1).
    std::uint32_t result_capacity = 1024;
    std::uint32_t request_capacity = 1024;
    // Tags of a second process, `control`, as scada-control owns the
    // `<output>.req_auto` tags. Empty: no such process.
    // NOLINTNEXTLINE(readability-redundant-member-init): as `tags`
    std::vector<std::pair<std::string, std::string>> control_tags{};
    // Long, so that a `control` attached in the test never beats; short for
    // one that is killed, which reads down once it has passed (TD 10.1).
    std::uint32_t control_timeout_ms = 600'000;
};

class DriverProcess : public ::testing::Test {
protected:
    // The driver process under test: its name in the tag set (CS 12.2), the
    // environment variable that names its command, and whether it takes
    // `--heartbeat-ms`. scada-drv-test by default; a fixture of another
    // driver sets them in its constructor (D-257).
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a fixture's settings for the fixtures built on it
    std::string process_name = "drv-test";
    std::string driver_command = "SCADA_DRV_TEST_COMMAND";
    bool driver_heartbeat_ms = true;
    // The driver's RLIMIT_NOFILE, soft and hard, for its next launch; 0:
    // the test's own (#107 107-e2b).
    std::uint64_t driver_nofile = 0;
    // The test's directory, with the tag database in it, on tmpfs
    // (/dev/shm), for a test that counts the page faults of a thread that
    // writes to the database (D-332). The test fails where /dev/shm is not
    // a tmpfs.
    bool on_tmpfs = false;
    // `NAME=value` words added to the driver's own environment, after the
    // notify variables: a switch of a test program, such as
    // SCADA_IO_COUNTED_TOUCH (D-357), that the test process itself never
    // sets. Empty: none.
    std::vector<std::string> driver_env;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)

    void SetUp() override {
        constexpr std::string_view PREFIX = "scada-driver-it-";
        std::filesystem::path parent;
        if (on_tmpfs) {
            const std::optional<std::filesystem::path> shared_memory =
                scada::test::tmpfs_shared_memory();
            if (!shared_memory.has_value()) {
                FAIL() << "/dev/shm is not a tmpfs: this test counts page "
                          "faults on the tag database, which a disk file "
                          "system's writeback adds (D-332)";
            }
            parent = *shared_memory;
        }
        std::optional<scada::test::TempDirectory> temp =
            on_tmpfs ? scada::test::TempDirectory::create_in(parent, PREFIX)
                     : scada::test::TempDirectory::create(PREFIX);
        if (!temp.has_value()) {
            FAIL() << "no temporary directory";
        }
        temp_.emplace(std::move(*temp));
        base_ = temp_->path() / "base";
        std::filesystem::create_directory(base_);
        ASSERT_EQ(::chmod(base_.c_str(), BASE_DIR_MODE), 0);
        scada::Result<NotifyListener> listener = NotifyListener::create();
        ASSERT_TRUE(listener.ok());
        listener_ =
            std::make_unique<NotifyListener>(std::move(listener).value());
    }

    void TearDown() override {
        close_observer();
        // A test that failed while scada-tagd was stopped must not leave it
        // stopped: continued first, so that it can stop (D-327).
        (void)continue_tagd();
        tagd_.reset();
        temp_.reset();
    }

    // The next tag sets give scada-tagd's own entry the heartbeat timeout
    // HEARTBEAT_TIMEOUT, so that a stopped scada-tagd is down soon (D-327).
    void short_tagd_heartbeat() { short_tagd_heartbeat_ = true; }
    // Stops scada-tagd with SIGSTOP: its heartbeat stops and, after its
    // timeout, the tag library reports it down (TD 10.1). False if it does
    // not run or the signal is refused.
    bool stop_tagd() {
        return tagd_.has_value() && tagd_->child.send_signal(SIGSTOP);
    }
    // Continues a scada-tagd stopped by `stop_tagd`; harmless otherwise.
    bool continue_tagd() {
        return tagd_.has_value() && tagd_->child.send_signal(SIGCONT);
    }

    void close_observer() {
        if (ctx_ != nullptr) {
            scada_sub_close(sub_);
            scada_tag_detach(ctx_);
            ctx_ = nullptr;
            sub_ = nullptr;
        }
    }

    // Writes the tag set and starts scada-tagd.
    // The next tag set has no owner `drv-test` and no `sys.proc` tags.
    void without_process_tags() { process_tags_ = false; }
    // The next tag sets lack the tag `name`, or give it `type` (review S4).
    void omit_tag(const std::string& name) { omitted_.push_back(name); }
    void retype_tag(const std::string& name, const std::string& type) {
        retyped_.emplace_back(name, type);
    }
    // The next tag sets give the owner `drv-test` the INT64 tag `name` too,
    // which no code of the driver writes (review M8).
    void add_process_tag(const std::string& name) {
        process_extra_tags_.push_back(name);
    }
    // Writes `value` GOOD to the tag `name` of process drv-test, attached as
    // that process, then detaches: what a previous life of the driver
    // would have left. False if any call is refused.
    bool write_as_driver(const std::string& name, std::int64_t value) {
        const scada_attach_opts options{.base_dir = base_.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{tagd_uid()}};
        scada_ctx* ctx = nullptr;
        if (scada_tag_attach_opts(process_name.c_str(), &options, &ctx) !=
            SCADA_OK) {
            return false;
        }
        std::uint32_t tag = SCADA_INVALID_HANDLE;
        scada_value written{};
        written.type = SCADA_TYPE_INT64;
        written.value = std::bit_cast<std::uint64_t>(value);
        written.quality = SCADA_QUALITY_GOOD;
        const bool done =
            scada_tag_resolve(ctx, name.c_str(), &tag) == SCADA_OK &&
            scada_tag_write(ctx, tag, &written) == SCADA_OK &&
            scada_tag_notify(ctx) == SCADA_OK;
        scada_tag_detach(ctx);
        return done;
    }
    // The next tag sets have the requester `cmd` (D-151).
    void with_requester(RequesterSetup setup) { requester_ = std::move(setup); }
    // scada-tagd runs as `uid` through `command` (scada-test-as-user, the
    // uid and group, then scada-tagd), and the driver and the observer take
    // `uid` as scada-tagd's: a root test whose tag set names the users
    // (the 300-device test, #108). start_tagd_on starts it so; a tag set
    // the fixture writes names `uid` as scada-tagd's (#107 107-e2c).
    void run_tagd_as(uid_t uid, std::vector<std::string> command) {
        tagd_as_ = TagdUser{.uid = uid, .command = std::move(command)};
    }
    // The uid the driver and the observer take as scada-tagd's.
    [[nodiscard]] uid_t tagd_uid() const {
        return tagd_as_.has_value() ? tagd_as_->uid : ::geteuid();
    }

    // The next tag sets give the driver process the user `uid`, and the
    // next drivers run as `uid` in group `gid` through `as_user`
    // (scada-test-as-user) as the command `driver`: the root tests, which
    // need a driver that is not root (D-271).
    void run_driver_as(uid_t uid, gid_t gid, std::vector<std::string> as_user,
                       std::vector<std::string> driver) {
        driver_user_ = DriverUser{.uid = uid,
                                  .gid = gid,
                                  .as_user = std::move(as_user),
                                  .driver = std::move(driver)};
    }
    // The next tag sets are whole again.
    void whole_tag_sets() {
        omitted_.clear();
        retyped_.clear();
    }

    void start_tagd(const std::vector<ChannelTags>& channels,
                    const std::vector<std::string>& extra_tags = {}) {
        write_tag_set(channels, extra_tags);
        if (tagd_as_.has_value()) {
            // Readable by a scada-tagd that runs as another user.
            std::filesystem::permissions(tag_set_path(),
                                         std::filesystem::perms::others_read,
                                         std::filesystem::perm_options::add);
        }
        std::optional<RunningTagd> started =
            tagd_as_.has_value()
                ? scada::test::tagd::ready_tagd_with(
                      tagd_as_->command, tag_set_path(), base_.string())
                : scada::test::tagd::ready_tagd(tag_set_path(), base_.string());
        if (!started.has_value()) {
            FAIL() << "scada-tagd did not start";
        }
        tagd_.emplace(std::move(*started));
    }

    // scada-tagd on a tag set written elsewhere, a committed version's own
    // (the 300-device test, #108): `tag_set` is copied to the fixture's tag
    // set path, and `owners` are its owners, the first the one observe()
    // subscribes to.
    void start_tagd_on(const std::filesystem::path& tag_set,
                       std::vector<std::string> owners) {
        std::filesystem::copy_file(
            tag_set, tag_set_path(),
            std::filesystem::copy_options::overwrite_existing);
        // Readable by a scada-tagd that runs as another user.
        std::filesystem::permissions(tag_set_path(),
                                     std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write |
                                         std::filesystem::perms::group_read |
                                         std::filesystem::perms::others_read);
        owners_ = std::move(owners);
        std::optional<RunningTagd> started =
            tagd_as_.has_value()
                ? scada::test::tagd::ready_tagd_with(
                      tagd_as_->command, tag_set_path(), base_.string())
                : scada::test::tagd::ready_tagd(tag_set_path(), base_.string());
        if (!started.has_value()) {
            FAIL() << "scada-tagd did not start";
        }
        tagd_.emplace(std::move(*started));
    }

    // Stops scada-tagd in order (its retained values are written) and
    // starts it again: on the same tag set, or on `channels` and
    // `extra_tags`, a changed tag set and so a new generation (TD 11).
    void restart_tagd(const std::vector<ChannelTags>* channels = nullptr,
                      const std::vector<std::string>& extra_tags = {}) {
        close_observer();
        if (tagd_.has_value()) {
            scada::test::tagd::stop(*tagd_);
            tagd_.reset();
        }
        if (channels != nullptr) {
            write_tag_set(*channels, extra_tags);
        }
        std::optional<RunningTagd> started =
            scada::test::tagd::ready_tagd(tag_set_path(), base_.string());
        if (!started.has_value()) {
            FAIL() << "scada-tagd did not start again";
        }
        tagd_.emplace(std::move(*started));
    }

    // The simulator serving units 1 and 2, registers 0 to 3, with `args`.
    static std::optional<ChildProcess> start_sim(
        const std::vector<std::string>& args) {
        std::vector<std::string> all{"--tcp", "--map", "1", "0", "0", "3",
                                     "--map", "2",     "0", "0", "3"};
        all.insert(all.end(), args.begin(), args.end());
        auto sim = ChildProcess::start(
            command_from("SCADA_DRIVER_TEST_SIM_COMMAND", all));
        if (!sim.has_value() || !sim->wait_for_output(
                                    [](std::string_view out) {
                                        return out.find('\n') !=
                                               std::string_view::npos;
                                    },
                                    WAIT_LIMIT)) {
            ADD_FAILURE() << "the simulator did not start";
            return std::nullopt;
        }
        return sim;
    }

    // scada-drv-test on this database, with `args` for its channels, its
    // service manager the fixture's listener (or as `env` says).
    [[nodiscard]] std::optional<ChildProcess> start_driver(
        const std::vector<std::string>& args, const NotifyEnv& env = {}) {
        // What an earlier driver sent is not this one's.
        while (listener_->receive(milliseconds{0}).has_value()) {
        }
        std::vector<std::string> command;
        if (driver_user_.has_value()) {
            command = driver_user_->as_user;
            command.push_back(std::to_string(driver_user_->uid));
            command.push_back(std::to_string(driver_user_->gid));
        }
        command.insert(command.end(),
                       {"env", "-u", "WATCHDOG_PID", "-u", "JOURNAL_STREAM",
                        "-u", "WATCHDOG_USEC"});
        command.push_back("NOTIFY_SOCKET=" + (env.socket.empty()
                                                  ? listener_->socket_name()
                                                  : env.socket));
        if (env.watchdog.has_value()) {
            command.push_back("WATCHDOG_USEC=" +
                              std::to_string(env.watchdog->count()));
        }
        command.insert(command.end(), driver_env.begin(), driver_env.end());
        std::vector<std::string> all{
            "--base-dir",   base_.string(),
            "--retain-dir", scada::test::tagd::retain_dir_for(base_.string()),
            "--tagd-uid",   std::to_string(tagd_uid())};
        if (driver_heartbeat_ms) {
            all.insert(all.end(), {"--heartbeat-ms", "50"});
        }
        all.insert(all.end(), args.begin(), args.end());
        std::vector<std::string> drv;
        if (driver_user_.has_value()) {
            drv = driver_user_->driver;
            drv.insert(drv.end(), all.begin(), all.end());
        } else {
            drv = command_from(driver_command.c_str(), all);
        }
        command.insert(command.end(), drv.begin(), drv.end());
        auto driver = ChildProcess::start(
            command, scada::test::ChildOptions{.working_directory = {},
                                               .descriptor_3 = -1,
                                               .nofile = driver_nofile});
        if (!driver.has_value()) {
            ADD_FAILURE() << "the driver did not start";
        }
        return driver;
    }

    NotifyListener& listener() { return *listener_; }

    // Observes the database and subscribes to the first owner, whose
    // changes are the waits of `eventually`.
    void observe() {
        if (ctx_ != nullptr) {
            return;
        }
        const scada_attach_opts options{.base_dir = base_.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{tagd_uid()}};
        ASSERT_EQ(scada_tag_observe_opts(&options, &ctx_), SCADA_OK);
        ASSERT_EQ(scada_sub_open(ctx_, owners_.front().c_str(), &sub_),
                  SCADA_OK);
    }

    std::uint32_t handle(const std::string& name) {
        std::uint32_t found = SCADA_INVALID_HANDLE;
        EXPECT_EQ(scada_tag_resolve(ctx_, name.c_str(), &found), SCADA_OK)
            << name;
        return found;
    }

    // The text of the STRING tag `tag`, and its quality in `quality`.
    std::string read_text(std::uint32_t tag, std::uint8_t& quality) {
        std::array<char, SCADA_STRING_MAX> buffer{};
        std::size_t length = 0;
        scada_value value{};
        if (scada_tag_read_string(ctx_, tag, buffer.data(), buffer.size(),
                                  &length, &value) != SCADA_OK) {
            quality = SCADA_QUALITY_BAD;
            return {};
        }
        quality = value.quality;
        return {buffer.data(), length};
    }

    // How the fixture reads a tag: `scada_tag_read`, or what a test gives
    // in its place (issue #186).
    using TagRead = std::function<int(scada_ctx*, std::uint32_t, scada_value*)>;
    void set_tag_read(TagRead read) { tag_read_ = std::move(read); }

    // One read of `tag`; nothing when the owner was mid-write for the
    // whole read (SCADA_E_BUSY), which the tag database documents as
    // transient: the reader keeps its previous copy and reads again (TD,
    // the read section; issue #186). Any other failure fails the test.
    std::optional<scada_value> try_read(std::uint32_t tag) {
        scada_value value{};
        const int code = tag_read_(ctx_, tag, &value);
        if (code == SCADA_E_BUSY) {
            return std::nullopt;
        }
        EXPECT_EQ(code, SCADA_OK);
        return value;
    }

    // A read of `tag`, read again while the owner is mid-write, up to
    // WAIT_LIMIT.
    scada_value read(std::uint32_t tag) {
        const auto end = SteadyClock::now() + WAIT_LIMIT;
        for (bool first = true; first || SteadyClock::now() < end;
             first = false) {
            if (std::optional<scada_value> value = try_read(tag)) {
                return *value;
            }
        }
        ADD_FAILURE() << "the owner of tag " << tag
                      << " was mid-write at every read";
        return {};
    }

    // The return code of one scada_sub_next on the observed owner, waiting
    // at most `timeout_ms`, with no look for missing regions first: what a
    // wait of the subscription alone does (#514).
    [[nodiscard]] int sub_next_code(int timeout_ms) {
        scada_change change{};
        return scada_sub_next(sub_, &change, timeout_ms);
    }

    // The next change of the observed owner within `limit`, gaps skipped.
    // A change is an entry of its ring: a write that changed value,
    // quality or flags (TD 8). The status call makes the observer look
    // again for a ring its owner made anew (scada_tag_notify). It knows no
    // tags to read again after a gap (TD 8.3): a wait for a change of a
    // given tag uses next_change_where with that tag.
    std::optional<scada_change> next_change(milliseconds limit = WAIT_LIMIT) {
        const auto end = SteadyClock::now() + limit;
        while (SteadyClock::now() < end) {
            looked_again();
            scada_change change{};
            const int code = scada_sub_next(sub_, &change, 50);
            if (code == SCADA_OK) {
                return change;
            }
        }
        return std::nullopt;
    }

    // The next change of the observed owner for which `wanted` holds,
    // within WAIT_LIMIT in all. After a gap (TD 8.3: whatever the ring
    // held may be lost; the consumer reads the tags) each tag of `watched`
    // is read, and judged as the change that read gives, with the update
    // time its record holds: a change written across the gap is not
    // missed (#514). Nothing when the limit passes; `seen` then names what
    // came, for the failure message.
    std::optional<scada_change> next_change_where(
        const std::function<bool(const scada_change&)>& wanted,
        std::span<const std::uint32_t> watched, std::string& seen) {
        seen.clear();
        const auto end = SteadyClock::now() + WAIT_LIMIT;
        while (SteadyClock::now() < end) {
            looked_again();
            scada_change change{};
            const int code = scada_sub_next(sub_, &change, 50);
            if (code == SCADA_OK) {
                if (wanted(change)) {
                    return change;
                }
                note_seen(seen, change);
            } else if (code == SCADA_E_GAP) {
                seen += "gap ";
                for (const std::uint32_t tag : watched) {
                    const std::optional<scada_change> now = as_change(tag);
                    if (now.has_value() && wanted(*now)) {
                        return now;
                    }
                }
            }
        }
        return std::nullopt;
    }

    // A read of `tag` as the change that would have stored it; nothing
    // for a busy read.
    std::optional<scada_change> as_change(std::uint32_t tag) {
        const std::optional<scada_value> value = try_read(tag);
        if (!value.has_value()) {
            return std::nullopt;
        }
        return scada_change{.handle = tag,
                            .type = value->type,
                            .quality = value->quality,
                            .quality_flags = value->quality_flags,
                            .value = value->value,
                            .source_time_ns = value->source_time_ns,
                            .update_mono_ns = value->update_mono_ns};
    }

    // Appends `change` to `seen`, about the first 64 changes only.
    static void note_seen(std::string& seen, const scada_change& change) {
        constexpr std::size_t MOST_NOTED_BYTES = 1536;  // about 64 changes
        if (seen.size() < MOST_NOTED_BYTES) {
            seen += std::to_string(change.handle) + ":q" +
                    std::to_string(change.quality) + ":f" +
                    std::to_string(change.quality_flags) + " ";
        }
    }

    // Waits for the end of `process`, and tells in `seen_down` whether the
    // library saw drv-test down meanwhile.
    std::optional<ChildEnding> end_watching(ChildProcess& process,
                                            bool& seen_down) {
        const auto end = SteadyClock::now() + WAIT_LIMIT;
        seen_down = false;
        std::optional<ChildEnding> ending;
        while (
            !(ending = process.wait_for_ending(milliseconds{20})).has_value() &&
            SteadyClock::now() < end) {
            seen_down = seen_down || driver_status().down != 0;
        }
        return ending;
    }

    // Stops `process` with SIGSTOP until `tag` reads OWNER_DOWN (its
    // heartbeat timeout), then continues it.
    ::testing::AssertionResult pause_until_down(ChildProcess& process,
                                                std::uint32_t tag) {
        if (!process.send_signal(SIGSTOP)) {
            return ::testing::AssertionFailure() << "no SIGSTOP";
        }
        const bool down = eventually(tag, owner_down);
        if (!process.send_signal(SIGCONT) || !down) {
            return ::testing::AssertionFailure() << "never down, or no SIGCONT";
        }
        return ::testing::AssertionSuccess();
    }

    // True when `count` more changes of the observed owner come.
    bool changes(int count) {
        for (int seen = 0; seen < count; ++seen) {
            if (!next_change().has_value()) {
                return false;
            }
        }
        return true;
    }

    // True when drv-test's cycle counter (`scada_tag_notify`) reaches
    // `before` + `count` within WAIT_LIMIT.
    bool cycles_since(std::uint32_t before, std::uint32_t count) {
        const auto end = SteadyClock::now() + WAIT_LIMIT;
        while (SteadyClock::now() < end) {
            if (driver_status().cycle_seq - before >= count) {
                return true;
            }
            scada_change change{};
            (void)scada_sub_next(sub_, &change, 50);
        }
        return false;
    }

    // True when, within `limit`, a read of `tag` right after a notify of
    // drv-test (its cycle counter, TD 10) holds `holds`: a value written
    // and its readers woken, not only written (review S4).
    bool notified_while(std::uint32_t tag,
                        const std::function<bool(const scada_value&)>& holds,
                        milliseconds limit = WAIT_LIMIT) {
        std::uint16_t index = 0;
        scada_waitset* set = nullptr;
        if (scada_proc_resolve(ctx_, process_name.c_str(), &index) !=
                SCADA_OK ||
            scada_waitset_create(ctx_, &set) != SCADA_OK) {
            return false;
        }
        bool seen = false;
        if (scada_waitset_add_cycle(set, index) == SCADA_OK) {
            const auto end = SteadyClock::now() + limit;
            while (!seen && SteadyClock::now() < end) {
                if (scada_waitset_wait(set, 50) == SCADA_OK) {
                    seen = holds(read(tag));
                }
            }
        }
        scada_waitset_destroy(set);
        return seen;
    }

    // Takes every change already in the ring.
    void drain() {
        scada_change change{};
        while (scada_sub_next(sub_, &change, 0) == SCADA_OK) {
        }
    }

    // What the library says of the process drv-test now.
    scada_proc_status_t driver_status() {
        std::uint16_t index = 0;
        EXPECT_EQ(scada_proc_resolve(ctx_, process_name.c_str(), &index),
                  SCADA_OK);
        scada_proc_status_t status{};
        EXPECT_EQ(scada_proc_status(ctx_, index, &status), SCADA_OK);
        return status;
    }

    // Waits until `holds` is true of a read of `tag`, up to `limit`;
    // each wait between reads is for the next change of the observed
    // owner, at most 50 ms. One read more once `limit` has passed: a last
    // wait that overran the deadline (a loaded machine) ends with a read
    // of the tag as it is then, not with none (#326). It passes only if
    // `holds` is true at that moment.
    //
    // A read that does not hold is followed by a look for missing regions
    // (`looked_again`), then by the wait: a tag resolved before its owner
    // made its regions reads BAD with OWNER_DOWN until a look finds them,
    // and scada_sub_next looks only while its own ring is missing (#514).
    // The wait comes right after the look, so that a ring the look mapped
    // is followed at once (TD 8.3: the subscription starts at the ring's
    // end, with a gap), never later, when it would pass over the changes
    // written in between. A read that holds at once returns without a look
    // and without taking a change, as before.
    bool eventually(std::uint32_t tag,
                    const std::function<bool(const scada_value&)>& holds,
                    milliseconds limit = WAIT_LIMIT) {
        const auto end = SteadyClock::now() + limit;
        while (SteadyClock::now() < end) {
            // A busy read is no answer: wait for the next change.
            if (holds_now(tag, holds)) {
                return true;
            }
            looked_again();
            scada_change change{};
            (void)scada_sub_next(sub_, &change, 50);
        }
        return holds_now(tag, holds);
    }

    // Whether `holds` is true of a read of `tag` within WAIT_LIMIT, read
    // every 20 ms after a look for missing regions, without polling the
    // subscription: a ring that a look maps is not followed by it (#514).
    // It polls instead of waiting on an event because the only event of
    // a write, the change ring, would be consumed by the wait, and the
    // test needs the ring left unfollowed until next_change_where.
    bool holds_unfollowed(
        std::uint32_t tag,
        const std::function<bool(const scada_value&)>& holds) {
        constexpr milliseconds POLL{20};
        const auto end = SteadyClock::now() + WAIT_LIMIT;
        while (SteadyClock::now() < end) {
            looked_again();
            if (holds_now(tag, holds)) {
                return true;
            }
            std::this_thread::sleep_for(POLL);
        }
        return false;
    }

    // TD 11.4 step 5: an observer calls scada_tag_status about once a
    // second and before it reports what it read; that is where it looks
    // again, at most once a second each, for the regions it asked for that
    // were missing. Its answer is not judged here: a test that cares about
    // a generation change or a down scada-tagd checks it itself.
    void looked_again() {
        scada_status status{};
        (void)scada_tag_status(ctx_, &status);
    }

    // True if a read of `tag` now holds `holds`; a busy read is false.
    bool holds_now(std::uint32_t tag,
                   const std::function<bool(const scada_value&)>& holds) {
        const std::optional<scada_value> value = try_read(tag);
        return value.has_value() && holds(*value);
    }

    // `channel` never connected, as a disabled one is (DI 3.5): its
    // `state`, `connects` and `refused_connects` GOOD and 0.
    ::testing::AssertionResult never_connected(const std::string& channel) {
        for (const char* const signal :
             {"state", "connects", "refused_connects"}) {
            const std::string name =
                "sys.drv." + channel + "." + std::string(signal);
            if (!eventually(handle(name), [](const scada_value& value) {
                    return holds_value(value, SCADA_QUALITY_GOOD, 0);
                })) {
                return ::testing::AssertionFailure()
                       << name << " is not GOOD and 0";
            }
        }
        return ::testing::AssertionSuccess();
    }

    // Runs the driver with `args` until `tag` holds `holds`, then stops it
    // with SIGTERM: a clean exit, and no thread check failed (test 1).
    ::testing::AssertionResult run_until(
        const std::vector<std::string>& args, const std::string& tag,
        const std::function<bool(const scada_value&)>& holds) {
        std::optional<ChildProcess> driver = start_driver(args);
        if (!driver.has_value()) {
            return ::testing::AssertionFailure() << "no driver";
        }
        observe();
        if (!eventually(handle(tag), holds)) {
            return ::testing::AssertionFailure()
                   << tag << " never held: " << driver->err();
        }
        const ::testing::AssertionResult stopped = stops_cleanly(*driver);
        if (stopped && has(driver->err(), "thread check failed")) {
            return ::testing::AssertionFailure() << driver->err();
        }
        return stopped;
    }

    [[nodiscard]] const std::filesystem::path& base() const { return base_; }

    // scada-tagd's process id, 0 when it is not running: the 300-device
    // perf test reads its memory (#108, 108-e).
    [[nodiscard]] int tagd_pid() const {
        return tagd_.has_value() ? tagd_->child.pid() : 0;
    }
    // Writes the tag set without starting scada-tagd, for a test that
    // starts the driver first (8a-3b).
    void prepare_tag_set(const std::vector<ChannelTags>& channels) {
        write_tag_set(channels, {});
    }
    // The tag-set file and the test's directory, for a test that builds a
    // version store beside them (8a-3b).
    [[nodiscard]] std::string tag_set_file() const { return tag_set_path(); }
    [[nodiscard]] std::filesystem::path temp_dir() const {
        return temp_.has_value() ? temp_->path() : std::filesystem::path();
    }

private:
    [[nodiscard]] std::string tag_set_path() const {
        return temp_.has_value() ? (temp_->path() / "tag-set.json").string()
                                 : std::string();
    }

    [[nodiscard]] std::string owner_of(const ChannelTags& channel) const {
        return channel.owner.empty() ? process_name + "." + channel.name
                                     : channel.owner;
    }
    // The tags the channel's owner has of it.
    [[nodiscard]] static std::size_t tags_owned(const ChannelTags& channel) {
        return channel.tags.size() + channel.bool_tags.size() +
               channel.typed_tags.size() +
               (channel.system_tags && channel.system_owner.empty()
                    ? system_tags_of(channel).size()
                    : 0);
    }

    void write_tag_set(const std::vector<ChannelTags>& channels,
                       const std::vector<std::string>& extra_tags) {
        std::string owners;
        std::string tags;
        owners_.clear();
        for (const ChannelTags& channel : channels) {
            const std::string owner = owner_of(channel);
            // The owner's change ring at least twice its tags (CF-1003).
            // Of every channel of this owner, `io.scan` most of all.
            std::size_t owned = 0;
            for (const ChannelTags& each : channels) {
                owned += owner_of(each) == owner ? tags_owned(each) : 0;
            }
            add_owner(owners, owner, true, ring_for(owned));
            add_point_tags(tags, channel, owner);
            // With the channel's owner (CS 12.5), or the one the test gives.
            if (channel.system_tags) {
                const std::string& system =
                    channel.system_owner.empty() ? owner : channel.system_owner;
                add_owner(owners, system, false);
                for (const auto& [name, type] : system_tags_of(channel)) {
                    add_tag(tags, name, system, type, false);
                }
            }
        }
        for (const std::string& tag : extra_tags) {
            add_tag(tags, tag, owners_.front(), "int64", false);
        }
        // The main thread's owner, unless a channel already took the name,
        // and its tags (11.1).
        if (process_tags_) {
            add_owner(owners, process_name, false);
            for (const std::string& extra : process_extra_tags_) {
                add_tag(tags, extra, process_name, "int64", false);
            }
            for (const SystemTag& tag : PROCESS_SYSTEM_TAGS) {
                add_tag(
                    tags,
                    "sys.proc." + process_name + "." + std::string(tag.signal),
                    process_name, tag.type, false);
            }
        }
        const std::string uid = std::to_string(::geteuid());
        std::string requester;
        std::string queues;
        add_requester(uid, requester, owners, tags, queues);
        std::ofstream file(tag_set_path());
        const std::string tagd_timeout =
            short_tagd_heartbeat_
                ? R"(, "heartbeat_timeout_ms": )" +
                      std::to_string(HEARTBEAT_TIMEOUT.count())
                : std::string();
        file << R"({"format": 1, "heartbeat_check_ms": 50, "processes": [)"
             << R"({"name": "tagd", "uid": )" << tagd_uid() << tagd_timeout
             << "}, " << R"({"name": ")" << process_name << R"(", "uid": )"
             << (driver_user_.has_value() ? std::to_string(driver_user_->uid)
                                          : uid)
             << R"(, "heartbeat_timeout_ms": )" << HEARTBEAT_TIMEOUT.count()
             << "}" << requester << R"(], "owners": [)" << owners
             << R"(], "queues": [)" << queues << R"(], "tags": [)" << tags
             << "]}\n";
    }

    // Appends the tag to `tags` as `append_tag` does, unless `omit_tag`
    // named it, with the type `retype_tag` gave it.
    void add_tag(std::string& tags, const std::string& name,
                 const std::string& owner, std::string_view type, bool retain) {
        if (std::find(omitted_.begin(), omitted_.end(), name) !=
            omitted_.end()) {
            return;
        }
        for (const auto& [retyped, other] : retyped_) {
            if (retyped == name) {
                type = other;
            }
        }
        append_tag(tags, name, owner, type, retain);
    }

    // Adds the tags of `channel`'s points and bits, of `owner`, to `tags`.
    void add_point_tags(std::string& tags, const ChannelTags& channel,
                        const std::string& owner) {
        for (const std::string& tag : channel.tags) {
            add_tag(tags, tag, owner, "int64", channel.retain);
        }
        for (const std::string& tag : channel.bool_tags) {
            add_tag(tags, tag, owner, "bool", channel.retain);
        }
        for (const auto& [tag, type] : channel.typed_tags) {
            add_tag(tags, tag, owner, type, channel.retain);
        }
    }

    // Adds `owner` of process drv-test to the JSON list `owners` once;
    // `observed`: it is one `observe` may subscribe to (a channel's).
    // The least change ring of the tag set's rules for `tags` tags: a power
    // of two, at least 1,024 and twice the tags (CF-1003).
    static std::size_t ring_for(std::size_t tags) {
        constexpr std::size_t LEAST = 1024;
        std::size_t ring = LEAST;
        while (ring < 2 * tags) {
            ring *= 2;
        }
        return ring;
    }

    static constexpr std::size_t LEAST_RING = 1024;

    // The requester `cmd` of `with_requester`, if any: its process, owner,
    // tags and queues, appended to the JSON lists (D-151).
    void add_requester(const std::string& uid, std::string& process,
                       std::string& owners, std::string& tags,
                       std::string& queues) {
        if (!requester_.has_value()) {
            return;
        }
        process = R"(, {"name": "cmd", "uid": )" + uid +
                  R"(, "heartbeat_timeout_ms": 600000})";
        add_owner(owners, "cmd", false, ring_for(requester_->tags.size()),
                  "cmd");
        for (const auto& [name, type] : requester_->tags) {
            add_tag(tags, name, "cmd", type, false);
        }
        if (!requester_->control_tags.empty()) {
            process += R"(, {"name": "control", "uid": )" + uid +
                       R"(, "heartbeat_timeout_ms": )" +
                       std::to_string(requester_->control_timeout_ms) + "}";
            add_owner(owners, "control", false,
                      ring_for(requester_->control_tags.size()), "control");
            for (const auto& [name, type] : requester_->control_tags) {
                add_tag(tags, name, "control", type, false);
            }
        }
        for (const std::string& source : requester_->sources) {
            add_queue(queues, "cmd." + short_name() + "." + source, "cmd",
                      process_name, requester_->request_capacity);
            add_queue(queues, "result." + short_name() + "." + source,
                      process_name, "cmd", requester_->result_capacity);
        }
    }

    // The process's short name in its queues' names (CS 12.3): `drv-test`
    // gives `test`, `drv-modbus` gives `modbus`.
    [[nodiscard]] std::string short_name() const {
        constexpr std::string_view DRIVER = "drv-";
        return process_name.starts_with(DRIVER)
                   ? process_name.substr(DRIVER.size())
                   : process_name;
    }

    static void add_queue(std::string& queues, const std::string& name,
                          const std::string& producer,
                          const std::string& consumer, std::uint32_t capacity) {
        queues += queues.empty() ? "" : ", ";
        queues += R"({"name": ")" + name + R"(", "producer": ")" + producer +
                  R"(", "consumer": ")" + consumer + R"(", "capacity": )" +
                  std::to_string(capacity) + "}";
    }

    void add_owner(std::string& owners, const std::string& owner,
                   bool observed = true, std::size_t ring = LEAST_RING,
                   const std::string& process = {}) {
        if (std::find(owners_.begin(), owners_.end(), owner) != owners_.end() ||
            owners.find(R"("name": ")" + owner + "\"") != std::string::npos) {
            return;
        }
        if (observed) {
            owners_.push_back(owner);
        }
        owners += owners.empty() ? R"({"name": ")" : R"(, {"name": ")";
        owners += owner;
        owners += R"(", "process": ")" +
                  (process.empty() ? process_name : process) +
                  R"(", "change_ring_capacity": )";
        owners += std::to_string(ring);
        owners += "}";
    }

    std::optional<scada::test::TempDirectory> temp_;
    std::filesystem::path base_;
    std::vector<std::string> owners_;
    std::vector<std::string> omitted_;
    std::vector<std::string> process_extra_tags_;
    std::vector<std::pair<std::string, std::string>> retyped_;
    bool process_tags_ = true;  // the process's owner and its tags
    std::optional<RequesterSetup> requester_;
    // `run_driver_as`.
    struct DriverUser {
        uid_t uid = 0;
        gid_t gid = 0;
        std::vector<std::string> as_user;
        std::vector<std::string> driver;
    };
    std::optional<DriverUser> driver_user_;
    std::optional<RunningTagd> tagd_;
    struct TagdUser {
        uid_t uid = 0;
        std::vector<std::string> command;
    };
    std::optional<TagdUser> tagd_as_;
    bool short_tagd_heartbeat_ = false;
    std::unique_ptr<NotifyListener> listener_;
    scada_ctx* ctx_ = nullptr;
    scada_sub* sub_ = nullptr;
    TagRead tag_read_ = scada_tag_read;
};

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

}  // namespace scada::test::driver_it

#endif  // SCADA_TESTS_INTEGRATION_DRIVER_FIXTURE_H
