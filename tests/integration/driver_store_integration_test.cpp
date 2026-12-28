// A driver started from the version store (driver interface contract 10;
// configuration schemas contract 13.5, 13.7; slice 8a-3b; the review of
// 8a-3, Q1, Q2, B1 to B3): scada-drv-test --store against scada-tagd and
// the test protocol's simulator, with a store written as scada-conf writes
// it.

#include "compile_fixture.h"
#include "driver_fixture.h"
#include "reference_load.h"
#include "requester.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "tzif_builder.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <ios>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGTERM is POSIX's, declared here
#include <sys/stat.h>
#include <unistd.h>

namespace scada::test::driver_it {
namespace {

namespace fs = std::filesystem;
using scada::driver::test::one_device;

constexpr std::string_view ID_A =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view ID_B =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
// No generation has this hash.
constexpr std::string_view OTHER_HASH =
    "1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::int64_t SOME_TIME_MS = 1'700'000'000'000;
// The first 64 bits of ID_A and ID_B, the `config_id` system tag.
constexpr std::uint64_t ID_A_TAG = 0xAAAA'AAAA'AAAA'AAAAU;
constexpr std::uint64_t ID_B_TAG = 0xBBBB'BBBB'BBBB'BBBBU;
// `config_state` (DI 11.1).
constexpr std::uint64_t LOADING = 0;
constexpr std::uint64_t APPLIED = 1;
constexpr std::uint64_t REFUSED = 2;
constexpr std::uint64_t OLD = 3;
// An output's mode MANUAL, and the reason NOT_SUPPORTED of a result (DI
// 9.4: the reason in the upper 16 bits).
constexpr std::int64_t MANUAL = 2;
constexpr std::int32_t NOT_SUPPORTED = 24 << 16;
// The mode AUTO, and the reason LOCAL_AUTHORITY (DI 8.2 check 6).
constexpr std::int64_t AUTO = 1;
constexpr std::int32_t LOCAL_AUTHORITY = 70 << 16;
// A value the previous life of the driver left GOOD.
constexpr std::int64_t OLD_VALUE = 77;
// What the simulator holds at unit 1, holding register 1.
constexpr std::int64_t SIM_VALUE = 42;

// One point `p` of device `d1` on channel `c1`, holding register 1.
constexpr std::string_view ONE_POINT =
    "          - { name: p, address: { table: holding, register: 1, type: "
    "uint16 } }\n";

// The tags of that configuration in the fixture's tag set.
std::vector<ChannelTags> channels() {
    return {{.name = "c1", .tags = {"d1.p"}}};
}

std::string hex(const scada::tag::ConfigHash& hash) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned HIGH_SHIFT = 4;
    constexpr std::uint8_t LOW = 0x0FU;
    std::string text;
    for (const std::uint8_t byte : hash) {
        text += DIGITS[byte >> HIGH_SHIFT];
        text += DIGITS[byte & LOW];
    }
    return text;
}

// BAD with NOT_INIT: 9.1's walk, not a value of the previous life.
bool not_init(const scada_value& value) {
    return value.quality == SCADA_QUALITY_BAD &&
           (value.quality_flags & SCADA_FLAG_NOT_INIT) != 0;
}

// Receives messages until a status text that starts with `prefix` and ends
// with `suffix` arrives (a time between them, D-320). Watchdog, READY and
// other status messages before it are skipped; any other message, or none
// within WAIT_LIMIT, fails.
::testing::AssertionResult receives_status(NotifyListener& listener,
                                           std::string_view prefix,
                                           std::string_view suffix) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + WAIT_LIMIT;
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
        const std::optional<std::string> message = listener.receive(left);
        if (!message.has_value()) {
            return ::testing::AssertionFailure()
                   << "no '" << prefix << "...' within the time limit";
        }
        if (message->starts_with(prefix) && message->ends_with(suffix)) {
            return ::testing::AssertionSuccess();
        }
        if (*message != "WATCHDOG=1" && *message != "READY=1" &&
            !message->starts_with("STATUS=")) {
            return ::testing::AssertionFailure()
                   << "got '" << *message << "' while waiting for '" << prefix
                   << "'";
        }
    }
}

class StoreStart : public DriverProcess {
protected:
    void SetUp() override {
        DriverProcess::SetUp();
        store_ = temp_dir() / "store";
        fs::create_directories(store_ / "versions");
    }

    // The `config_hash` of the tag set the fixture wrote last.
    std::string generation_hash() {
        std::ifstream file(tag_set_file(), std::ios::binary);
        std::string text(fs::file_size(tag_set_file()), '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        std::string detail;
        const scada::Result<scada::tag::TagSet> set =
            scada::tag::parse_tag_set_json(text, detail);
        EXPECT_TRUE(set.ok()) << detail;
        if (!set.ok()) {
            return {};
        }
        const scada::Result<scada::tag::ConfigHash> hash =
            scada::tag::config_hash(set.value(), detail);
        EXPECT_TRUE(hash.ok()) << detail;
        return hash.ok() ? hex(hash.value()) : std::string();
    }

    // `versions/<number>` with its meta.json and, unless `yaml` is empty,
    // the expanded file of process drv-test, as scada-conf writes them.
    // With `panels`, the area of each output it names blocks AUTO while
    // that output's BOOL tag reads true (`local_blocks_auto`, `local_panel:
    // { input, active: true }`; CS 7.1).
    void add_version(scada::confstore::VersionNumber number,
                     std::string_view config_id, const std::string& hash,
                     std::string_view yaml,
                     const std::vector<std::string>& sources = {},
                     const std::string& change_limit = "5s",
                     const std::map<std::string, std::string>& panels = {}) {
        const fs::path dir =
            store_ / "versions" / scada::confstore::version_name(number);
        fs::create_directories(dir / "expanded");
        scada::confstore::Meta meta;
        meta.version = number;
        meta.author = {0, "root"};
        meta.time_ms = SOME_TIME_MS;
        meta.config_id = std::string(config_id);
        meta.config_hash = hash;
        meta.expanded_format = "1";
        const scada::Result<std::string> text =
            scada::confstore::write_meta(meta);
        ASSERT_TRUE(text.ok());
        std::ofstream(dir / "meta.json") << text.value();
        if (yaml.empty()) {
            return;
        }
        std::optional<scada::conf::ExpandedConfig> file =
            scada::driver::test::expanded_of(yaml);
        if (!file.has_value()) {
            FAIL() << "no file";
        }
        file->process = "drv-test";
        file->config_id = std::string(config_id);
        file->config_hash = hash;
        file->sources = sources;
        // Each output's authority entry is placed, as the writer places it.
        for (scada::conf::OutputAuthority& authority : file->authority) {
            authority.at.file = "drivers/modbus/c1.yaml";
            authority.at.line = 1;
            authority.at.column = 1;
            if (const auto panel = panels.find(authority.output);
                panel != panels.end()) {
                authority.local_blocks_auto = "true";
                authority.panel_input = panel->second;
                authority.panel_active = "true";
            }
        }
        file->process_settings.generation_change_limit = change_limit;
        file->process_settings.control_attach_grace = "60s";
        ASSERT_TRUE(scada::conf::resolve_process_settings(
            file->process_settings, file->process));
        const scada::Result<std::string> expanded =
            scada::conf::write_expanded_config(*file);
        ASSERT_TRUE(expanded.ok()) << expanded.status().message();
        std::ofstream(dir / "expanded" / "drv-test.json") << expanded.value();
    }

    void set_active(scada::confstore::VersionNumber number) {
        const fs::path temporary = store_ / "active.tmp";
        fs::remove(temporary);
        fs::create_symlink(scada::confstore::link_target(number), temporary);
        fs::rename(temporary, store_ / "active");
    }

    // scada-drv-test --store, its channel c1 at the simulator's port.
    std::optional<ChildProcess> start_from_store(
        const ChildProcess& sim, std::vector<std::string> extra = {}) {
        std::vector<std::string> args{"--store",
                                      store_.string(),
                                      "--endpoint",
                                      "c1",
                                      "tcp",
                                      "127.0.0.1",
                                      std::to_string(port_of(sim))};
        args.insert(args.end(), extra.begin(), extra.end());
        return start_driver(args);
    }

    // The simulator, then scada-drv-test --store at its port with `extra`;
    // false if either did not start.
    bool launch(std::vector<std::string> extra = {},
                const std::vector<std::string>& sim_extra = {}) {
        std::optional<ChildProcess> sim = sim_with_value(sim_extra);
        if (!sim.has_value()) {
            return false;
        }
        sim_.emplace(std::move(*sim));
        std::optional<ChildProcess> driver =
            start_from_store(*sim_, std::move(extra));
        if (!driver.has_value()) {
            return false;
        }
        driver_.emplace(std::move(*driver));
        return true;
    }
    // The simulator, then scada-drv-test --store with channel c1 at its
    // port and c2 at `c2_port` on this host; false if either did not start.
    bool launch_two(std::uint16_t c2_port) {
        std::optional<ChildProcess> sim = sim_with_value({});
        if (!sim.has_value()) {
            return false;
        }
        sim_.emplace(std::move(*sim));
        std::optional<ChildProcess> driver = start_from_store(
            *sim_,
            {"--endpoint", "c2", "tcp", "127.0.0.1", std::to_string(c2_port)});
        if (!driver.has_value()) {
            return false;
        }
        driver_.emplace(std::move(*driver));
        return true;
    }
    // scada-drv-test --store with channel c1 at `port` on this host, and
    // no simulator; false if it did not start.
    bool launch_at(std::uint16_t port, std::vector<std::string> extra = {}) {
        std::vector<std::string> args{
            "--store", store_.string(), "--endpoint",        "c1",
            "tcp",     "127.0.0.1",     std::to_string(port)};
        args.insert(args.end(), extra.begin(), extra.end());
        std::optional<ChildProcess> driver = start_driver(args);
        if (!driver.has_value()) {
            return false;
        }
        driver_.emplace(std::move(*driver));
        return true;
    }

    // scada-drv-test --store with channel c1 on the serial line `path`;
    // false if it did not start.
    bool launch_serial(const std::string& path) {
        std::optional<ChildProcess> driver =
            start_driver({"--store", store_.string(), "--endpoint", "c1",
                          "serial", path, "19200"});
        if (!driver.has_value()) {
            return false;
        }
        driver_.emplace(std::move(*driver));
        return true;
    }

    // SIGTERM ends the driver with exit 0.
    ::testing::AssertionResult stops_cleanly() {
        const std::optional<ChildEnding> ending = end_with(driver(), SIGTERM);
        if (!ending.has_value() || ending->by_signal ||
            ending->number != EXIT_OK) {
            return ::testing::AssertionFailure()
                   << "no clean stop: " << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // What `launch` started; the test has asserted that it did.
    ChildProcess& sim() {
        if (!sim_.has_value()) {
            std::abort();
        }
        return *sim_;
    }
    ChildProcess& driver() {
        if (!driver_.has_value()) {
            std::abort();
        }
        return *driver_;
    }

    static std::optional<ChildProcess> sim_with_value(
        const std::vector<std::string>& extra = {}) {
        std::vector<std::string> args{
            "--map", "1", "3", "0", "3",
            "--set", "1", "3", "1", std::to_string(SIM_VALUE)};
        args.insert(args.end(), extra.begin(), extra.end());
        return start_sim(args);
    }

    [[nodiscard]] const fs::path& store() const { return store_; }

private:
    fs::path store_;
    std::optional<ChildProcess> sim_;
    std::optional<ChildProcess> driver_;
};

// A FIFO a test holds the driver's loads on (--hold-load).
class HoldFifo {
public:
    explicit HoldFifo(fs::path path) : path_(std::move(path)) {
        EXPECT_EQ(::mkfifo(path_.c_str(), 0600), 0);
    }

    [[nodiscard]] std::string path() const { return path_.string(); }

    // Lets one load go on: waits, within WAIT_LIMIT, until a load opened
    // the read end, writes one byte and closes it, so that a write never
    // meets a reader that has gone. False if no load came within the limit.
    [[nodiscard]] bool release() const {
        const int writer = wait_held();
        return writer >= 0 && let_go(writer);
    }

    // Waits, within WAIT_LIMIT, until a load is held here (the write end's
    // open waits for the load to open the read end), so that a test acts
    // while it is; the load goes on once `let_go` writes to the descriptor
    // returned. -1 if no load came within the limit or the open failed.
    [[nodiscard]] int wait_held() const {
        std::promise<int> opened;
        std::future<int> writer = opened.get_future();
        std::thread opener([this, &opened] {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
            opened.set_value(::open(path_.c_str(), O_WRONLY | O_CLOEXEC));
        });
        if (writer.wait_for(WAIT_LIMIT) == std::future_status::ready) {
            opener.join();
            return writer.get();
        }
        // No load came: a reader of the test's own ends the open's wait,
        // and the test fails rather than hangs.
        ADD_FAILURE() << "no load was held at " << path_ << " within "
                      << std::chrono::duration_cast<std::chrono::seconds>(
                             WAIT_LIMIT)
                             .count()
                      << " s";
        constexpr int READER_FLAGS = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const int reader = ::open(path_.c_str(), READER_FLAGS);
        opener.join();
        const int late = writer.get();
        if (late >= 0) {
            (void)::close(late);
        }
        if (reader >= 0) {
            (void)::close(reader);
        }
        return -1;
    }

    // Lets the load `wait_held` saw go on, and closes `writer`.
    [[nodiscard]] static bool let_go(int writer) {
        const char byte = 1;
        const bool written = ::write(writer, &byte, 1) == 1;
        (void)::close(writer);
        return written;
    }

private:
    fs::path path_;
};

// The checked configuration runs: its tags read the device, `config_id`
// and `config_state` 1 are written, the start log names the version, and
// the service manager was told READY at once (Q1).
TEST_F(StoreStart, TheGenerationsFileIsLoadedAndRun) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="driver-config-loaded")"));
    EXPECT_TRUE(has(driver().err(), R"(VERSION="1")"));
    EXPECT_TRUE(has(driver().err(),
                    std::string("CONFIG_ID=\"") + std::string(ID_A) + "\""));
    observe();
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_A_TAG);
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, APPLIED);
    EXPECT_TRUE(end_with(driver(), SIGTERM).has_value());
}

// B1: a version without the process's file: idle, ready to the service
// manager, nothing attached, and a stop ends it.
TEST_F(StoreStart, AVersionWithoutTheFileIsIdle) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), "");
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-idle-no-file")"));
    EXPECT_TRUE(stops_cleanly());
}

// Not in the generation's process table: idle and trying again, never an
// exit (Q1, B1).
TEST_F(StoreStart, AProcessNotInTheTableIsIdle) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    // The file is drv-test's: give it to a process the table lacks.
    fs::copy_file(store() / "versions" / scada::confstore::version_name(1) /
                      "expanded" / "drv-test.json",
                  store() / "versions" / scada::confstore::version_name(1) /
                      "expanded" / "drv-other.json");
    ASSERT_TRUE(launch({"--process", "drv-other"}));
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-idle-not-in-table")"));
    EXPECT_TRUE(stops_cleanly());
}

// No version carries the generation's hash: `config_state` 2 with no
// `config_id`, the refused record, and the tags of the previous life not
// good from the attach on (B3), nothing sent to the device.
TEST_F(StoreStart, NoMatchingVersionIsRefusedAndTheTagsAreNotGood) {
    start_tagd(channels());
    ASSERT_TRUE(write_as_driver("d1.p", OLD_VALUE));
    add_version(1, ID_A, std::string(OTHER_HASH), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    EXPECT_TRUE(logs(driver(), R"(CASE="no_matching_version")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, 0U);
    EXPECT_TRUE(not_init(read(handle("d1.p"))));
    EXPECT_EQ(count_of(sim().out(), "request "), 0U);
    EXPECT_TRUE(stops_cleanly());
}

// B3: every owned tag is NOT_INIT before any load result; nothing is sent
// to the device before the checked load; then it runs.
TEST_F(StoreStart, EveryOwnedTagIsNotInitBeforeTheLoadEnds) {
    start_tagd(channels());
    ASSERT_TRUE(write_as_driver("d1.p", OLD_VALUE));
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-loading")"));
    observe();
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_NOT_INIT) != 0;
    }));
    EXPECT_EQ(count_of(sim().out(), "request "), 0U);
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-running")"));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    EXPECT_TRUE(end_with(driver(), SIGTERM).has_value());
}

// B2: a load that ends after its generation retired is dropped; the driver
// attaches to the new generation and loads its version.
TEST_F(StoreStart, ALoadOfARetiredGenerationIsDroppedAndDoneAgain) {
    start_tagd(channels());
    const std::string first = generation_hash();
    add_version(1, ID_A, first, one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-loading")"));
    // A new generation, of another tag set, while the load is held.
    const std::vector<ChannelTags> changed{
        {.name = "c1", .tags = {"d1.p", "d1.extra"}}};
    restart_tagd(&changed);
    const std::string second = generation_hash();
    ASSERT_NE(first, second);
    add_version(2, ID_B, second, one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-dropped")"));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_TRUE(end_with(driver(), SIGTERM).has_value());
}

// The review of PR 254, item 3: a generation that retires while a load
// runs is left at once, the load still held, so that scada-tagd's
// retirement never waits for it; the load is dropped when it ends, and the
// new generation's is done.
TEST_F(StoreStart, ARetiredGenerationIsLeftAtOnceDuringALoad) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-loading")"));
    const std::vector<ChannelTags> changed{
        {.name = "c1", .tags = {"d1.p", "d1.extra"}}};
    restart_tagd(&changed);
    // Detached while the load is still held.
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reattach")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-load-dropped")"));
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-dropped")"));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_TRUE(stops_cleanly());
}

// DI 10 (the review of PR 254, item 5): a stop while a load is held ends
// the driver at once with exit 0; the load is abandoned, never waited for.
TEST_F(StoreStart, AStopDuringAHeldLoadEndsTheDriver) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-loading")"));
    EXPECT_TRUE(stops_cleanly());
    // The process has ended: its standard error is complete.
    EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="driver-load-abandoned")"));
    EXPECT_EQ(count_of(sim().out(), "request "), 0U);
}

// #324: a generation change of a running driver with two channels. The
// reattach starts both workers again on new threads, and each worker's log
// queue, kept across the change (D-213), passes to its new thread (D-260).
// c2's connects are refused, so that its worker pushes into its queue both
// before the change and after it: without the hand-over that push ended
// the process. (A worker that never pushed left its queue without a
// producer, and no change of thread was seen.)
TEST_F(StoreStart, AGenerationChangeOfTwoChannelsRunsTheNewGeneration) {
    const std::string two_channels =
        one_device(ONE_POINT) +
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c2, type: tcp }\n"
        "    devices:\n"
        "      - name: d2\n"
        "        unit_id: 1\n"
        "        points:\n"
        "          - { name: q, address: { table: holding, register: 1, "
        "type: uint16 } }\n";
    constexpr std::string_view C2_REFUSED =
        R"(MESSAGE_ID="driver-connection-refused" CHANNEL="c2")";
    constexpr std::string_view REATTACH = R"(MESSAGE_ID="driver-reattach")";
    start_tagd(
        {{.name = "c1", .tags = {"d1.p"}}, {.name = "c2", .tags = {"d2.q"}}});
    add_version(1, ID_A, generation_hash(), two_channels);
    set_active(1);
    const LocalPort refused(false);
    ASSERT_TRUE(launch_two(refused.port()));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    ASSERT_TRUE(logs(driver(), C2_REFUSED));  // c2's worker has pushed
    // A new generation, of another tag set, while both workers run.
    const std::vector<ChannelTags> changed{
        {.name = "c1", .tags = {"d1.p"}},
        {.name = "c2", .tags = {"d2.q", "d2.extra"}}};
    restart_tagd(&changed);
    add_version(2, ID_B, generation_hash(), two_channels);
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    // The new c2 worker pushes too, and the driver goes on.
    EXPECT_TRUE(driver().wait_for_error(
        [&](std::string_view err) {
            const std::size_t reattach = err.find(REATTACH);
            return reattach != std::string_view::npos &&
                   err.find(C2_REFUSED, reattach) != std::string_view::npos;
        },
        WAIT_LIMIT))
        << driver().err();
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    // c1 still works: after the reattach its point is BAD with NOT_INIT
    // until the new generation's first poll (conformance test 30), so
    // GOOD here is a read of the new generation.
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    })) << driver().err();
    EXPECT_FALSE(has(driver().err(), "a second thread pushed"));
    EXPECT_TRUE(stops_cleanly());
}

// The review of PR 254, item 1: `config_id` and `config_state` 1 are
// written before any worker begins: held there, the device has seen no
// request; let go, the driver runs.
TEST_F(StoreStart, TheConfigStateIsWrittenBeforeAnyRequest) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-start", hold.path()}));
    observe();
    ASSERT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == APPLIED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_A_TAG);
    EXPECT_EQ(count_of(sim().out(), "request "), 0U);
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-running")"));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    EXPECT_TRUE(stops_cleanly());
}

// Q1 (the review of PR 254, item 2): a generation that retires while the
// start waits for its workers is left and the next one attached, never an
// exit.
TEST_F(StoreStart, AGenerationRetiredDuringTheStartIsAttachedAgain) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-start", hold.path()}));
    observe();
    ASSERT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == APPLIED; }));
    const std::vector<ChannelTags> changed{
        {.name = "c1", .tags = {"d1.p", "d1.extra"}}};
    restart_tagd(&changed);
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-start-retired")"));
    // The start of the new generation holds there again.
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-start-failed")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_TRUE(stops_cleanly());
}

// The review of PR 254, item 4: a damaged `active` (a directory where the
// process's file should be) is attached to and refused, `config_state` 2
// with the damaged record, so that scada-conf reports it refused.
TEST_F(StoreStart, ADamagedActiveIsRefused) {
    start_tagd(channels());
    ASSERT_TRUE(write_as_driver("d1.p", OLD_VALUE));
    add_version(1, ID_A, generation_hash(), "");
    fs::create_directories(store() / "versions" /
                           scada::confstore::version_name(1) / "expanded" /
                           "drv-test.json");
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    EXPECT_TRUE(logs(driver(), R"(CASE="damaged_version")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_TRUE(not_init(read(handle("d1.p"))));
    EXPECT_EQ(count_of(sim().out(), "request "), 0U);
    EXPECT_TRUE(stops_cleanly());
}

// D-320 (#442; the owner's question on #437): a store present but
// unusable at the start (here a link loop, FAILED_PRECONDITION) is a
// deployment fault a retry does not mend. The driver attaches and refuses:
// `config_state` 2 with `config_id` 0, since no version could be read, and
// `driver-config-refused` CASE `store_unusable` with the store and the
// errno in REASON. Before, it idled without a state (#437). It opens the
// store again every 5 s, logging nothing while the store stays unusable,
// and starts once the store can be used.
TEST_F(StoreStart, AStoreThroughALinkLoopIsRefusedUntilItCanBeUsed) {
    start_tagd(channels());
    const fs::path real = temp_dir() / "store-real";
    fs::rename(store(), real);
    fs::create_symlink(temp_dir() / "loop", store());
    fs::create_symlink(store(), temp_dir() / "loop");
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, R"(CASE="store_unusable")")) << err;
    EXPECT_TRUE(has(err, R"(CONFIG_ID="")")) << err;
    EXPECT_TRUE(has(
        err, "the version store " + store().string() +
                 " cannot be used: " + std::generic_category().message(ELOOP)))
        << err;
    // Logged after the refused records: waited for, not read at once.
    EXPECT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-waiting-change")"));
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-idle-no-version")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-loading")")) << err;
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, 0U);
    // Past one poll (every 5 s): the store was opened again, and nothing
    // more was logged (the lead's ruling on the plan of D-320).
    constexpr std::chrono::seconds PAST_A_POLL{6};
    EXPECT_FALSE(driver().wait_for_error(
        [](std::string_view text) {
            return count_of(text, R"(MESSAGE_ID="driver-config-refused")") > 1;
        },
        PAST_A_POLL))
        << driver().err();
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="driver-config-refused")"),
              1U);
    EXPECT_EQ(count_of(sim().out(), "request "), 0U);
    // The store usable again, with an active version: started at a poll.
    fs::remove(store());
    fs::remove(temp_dir() / "loop");
    fs::rename(real, store());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == APPLIED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_A_TAG);
    EXPECT_TRUE(stops_cleanly());
}

// D-320 (#442): a store path too long to open (ENAMETOOLONG, as
// FAILED_PRECONDITION) is refused as a link loop is.
TEST_F(StoreStart, AStorePathTooLongIsRefused) {
    start_tagd(channels());
    fs::remove_all(store());
    constexpr std::size_t PAST_NAME_MAX = 300;
    fs::create_symlink(temp_dir() / std::string(PAST_NAME_MAX, 'x'), store());
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(CASE="store_unusable")"));
    EXPECT_TRUE(
        has(driver().err(), std::generic_category().message(ENAMETOOLONG)))
        << driver().err();
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, 0U);
    EXPECT_TRUE(stops_cleanly());
}

// D-320 (#442, Q1): a store that is missing (NOT_FOUND) still idles, as
// before: one WARNING naming the store and the errno (#437), no attach, no
// state, and no repeated WARNING of a failing load, since a missing store
// is no failure that passes.
TEST_F(StoreStart, AMissingStoreIdlesWithoutAFailingWarning) {
    start_tagd(channels());
    fs::remove_all(store());
    ASSERT_TRUE(launch({"--failing-warning-ms", "100"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-idle-no-version")"));
    EXPECT_TRUE(has(driver().err(),
                    "WARNING scada-drv-test: idle: the store cannot be "
                    "opened: NOT_FOUND"))
        << driver().err();
    EXPECT_TRUE(
        has(driver().err(),
            "REASON=\"" + std::generic_category().message(ENOENT) + "\""))
        << driver().err();
    // Ten periods of the test's warning, and one idle poll: none.
    constexpr std::chrono::seconds PAST_A_POLL{6};
    EXPECT_FALSE(driver().wait_for_error(
        [](std::string_view err) {
            return has(std::string(err), "driver-load-failing") ||
                   count_of(err, R"(MESSAGE_ID="driver-idle-no-version")") > 1;
        },
        PAST_A_POLL))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-config-refused")"));
    observe();
    const scada_value state = read(handle("sys.proc.drv-test.config_state"));
    EXPECT_EQ(state.quality, SCADA_QUALITY_BAD);
    EXPECT_NE(state.quality_flags & SCADA_FLAG_OWNER_DOWN, 0U);
    EXPECT_TRUE(stops_cleanly());
}

// The review of PR 254, item 5: a write of 9.1 refused on a store start
// fails it, as in the flag mode (D-142): the tag would keep the previous
// life's value.
TEST_F(StoreStart, ARefusedWriteOf91FailsTheStart) {
    start_tagd(channels());
    ASSERT_TRUE(write_as_driver("d1.p", OLD_VALUE));
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(
        launch({"--refuse-write", "d1.p", std::to_string(OLD_VALUE), "0"}));
    EXPECT_TRUE(fails_start(driver(), "a write of 9.1 was refused"));
    EXPECT_EQ(count_of(sim().out(), "request "), 0U);
}

// The review of PR 254, item 5, and its delta, item 1, with 8a-4's Q3: a
// setpoint on a whole register with a protocol that reports no raw shape
// writable (--unwritable-shapes) is refused by the shared compile, CF-641 at
// its target, as the check mode refuses it. `config_state` 2 with the
// version's `config_id`, nothing sent, never an exit.
TEST_F(StoreStart, AnOutputItsProtocolCannotWriteIsRefused) {
    constexpr std::string_view POINTS =
        "          - { name: p, address: { table: holding, register: 1, "
        "type: uint16 } }\n"
        "          - { name: level, access: rw, storage: volatile, address: "
        "{ table: holding, register: 2, type: uint16 } }\n";
    const std::string yaml =
        one_device(POINTS) +
        "outputs:\n"
        "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
        "setpoint, target: d1.level, no_feedback: true }\n";
    start_tagd({{.name = "c1", .tags = {"d1.p", "d1.level"}}});
    add_version(1, ID_A, generation_hash(), yaml);
    set_active(1);
    ASSERT_TRUE(launch({"--unwritable-shapes"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    // The record is read as it comes: wait for each part of it.
    EXPECT_TRUE(logs(driver(), R"(CASE="compile_refused")"));
    EXPECT_TRUE(logs(driver(),
                     "error CF-641: the target cannot be written "
                     "without an encoding"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_A_TAG);
    EXPECT_EQ(count_of(sim().out(), "request "), 0U);
    EXPECT_TRUE(stops_cleanly());
}

// Q1 (the committee's delta on PR 254, item 2): a generation that retires
// while the start waits for the writes of 9.1 is left and the next one
// attached, never an exit.
TEST_F(StoreStart, AGenerationRetiredDuringThe91WritesIsAttachedAgain) {
    start_tagd(channels());
    ASSERT_TRUE(write_as_driver("d1.p", OLD_VALUE));
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-written", hold.path()}));
    observe();
    // The writer has written 9.1; the main thread holds before its wait.
    ASSERT_TRUE(eventually(handle("d1.p"), not_init));
    const std::vector<ChannelTags> changed{
        {.name = "c1", .tags = {"d1.p", "d1.extra"}}};
    restart_tagd(&changed);
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-start-retired")"));
    // The attach to the new generation holds there again.
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-start-failed")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_TRUE(stops_cleanly());
}

// Q1: the tag database not there yet is waited for in-process, ready to
// the service manager meanwhile; the driver attaches once it comes.
TEST_F(StoreStart, TheTagDatabaseIsWaitedFor) {
    prepare_tag_set(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver().err();
    // The service manager is told what the driver waits for (Q1).
    EXPECT_TRUE(receives(listener(), "STATUS=waiting for the tag database"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-waiting-tagd")"));
    start_tagd(channels());
    EXPECT_TRUE(receives(listener(), "STATUS=running"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    EXPECT_TRUE(end_with(driver(), SIGTERM).has_value());
}

// Q2: refused, the driver polls `active`; a new version of the
// generation's hash is loaded and runs.
TEST_F(StoreStart, ARefusedDriverLoadsANewActive) {
    start_tagd(channels());
    add_version(1, ID_A, std::string(OTHER_HASH), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, APPLIED);
    EXPECT_TRUE(end_with(driver(), SIGTERM).has_value());
}

// DI 10, Q2: while running, an `active` of another hash is `config_state`
// 3 with the old `config_id`; the link back to the running version is 1.
TEST_F(StoreStart, AnActiveOfAnotherHashIsState3) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, std::string(OTHER_HASH), one_device(ONE_POINT));
    set_active(2);
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == OLD; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_A_TAG);
    set_active(1);
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == APPLIED; }));
    EXPECT_TRUE(end_with(driver(), SIGTERM).has_value());
}

// The lead's ruling on slice 9, Q6 (D-213), as the owner revised it
// (#301, D-292): a load that fails in a way that passes is UNREADABLE,
// not a refusal: `config_state` stays 0 while it is retried after the
// back-off, with one `driver-load-retrying` naming the reason and no
// `driver-config-refused`; the next load runs. Held at its second load,
// the driver shows state 0.
TEST_F(StoreStart, AnUnreadableLoadIsRetriedAndThenRuns) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(
        launch({"--unreadable-loads", "1", "--hold-load", hold.path()}));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"));
    EXPECT_TRUE(has(driver().err(), R"(REASON=")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-config-refused")"));
    // The retry's load is held: the state of the failure is what is read.
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == LOADING; }));
    EXPECT_NE(read(handle("sys.proc.drv-test.config_state")).value, REFUSED);
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == APPLIED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_A_TAG);
    EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="driver-load-retrying")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-waiting-change")"));
    EXPECT_TRUE(stops_cleanly());
}

// #299 (D-250): at the start, a protocol `plan` or `configure` out of
// memory is a load that passes (D-213): retried after the back-off, never
// a refusal of the tree, and the process goes on.
TEST_F(StoreStart, APlanOutOfMemoryAtTheStartIsRetried) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--fail-plan-allocation", "1"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"));
    EXPECT_TRUE(has(driver().err(), "out of memory while loading"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-waiting-change")"));
    EXPECT_TRUE(stops_cleanly());
}

TEST_F(StoreStart, AConfigureOutOfMemoryAtTheStartIsRetried) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--fail-configure-allocation", "1"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"));
    EXPECT_TRUE(has(driver().err(), "out of memory while loading"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-waiting-change")"));
    EXPECT_TRUE(stops_cleanly());
}

// A setpoint `out1` on d1's point `level`, whose `on_shutdown` is `safe`:
// R-22 holds it (DI 8.13, interim).
std::string r22_yaml() {
    constexpr std::string_view POINTS =
        "          - { name: p, address: { table: holding, register: 1, "
        "type: uint16 } }\n"
        "          - { name: level, access: rw, storage: volatile, address: "
        "{ table: holding, register: 2, type: uint16 } }\n";
    return one_device(POINTS) +
           "outputs:\n"
           "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d1.level, no_feedback: true, on_shutdown: safe "
           "}\n";
}

// An operator's DIRECT of `value` to `target`.
scada_write_request direct(std::uint32_t target, std::uint64_t value) {
    scada_write_request request{};
    request.target_handle = target;
    request.operation = SCADA_OP_DIRECT;
    request.source = SCADA_SOURCE_OPERATOR;
    request.value_type = SCADA_TYPE_INT64;
    request.value = value;
    request.user_id = 1;
    return request;
}

// Posts `request` and returns its result. The requester attached before
// the driver: it sees the driver's process up once its library looks
// again, within about a second (TD 8.4); until then a post is PEER_DOWN
// and nothing is queued.
std::optional<scada_write_result> post_and_answer(
    Requester& requester, const scada_write_request& request) {
    constexpr milliseconds RESULT_WAIT{50};
    int posted = requester.post(0, request);
    const auto until = SteadyClock::now() + WAIT_LIMIT;
    while (posted == SCADA_E_PEER_DOWN && SteadyClock::now() < until) {
        // A wait on the result queue, which nothing fills yet.
        (void)requester.result(0, RESULT_WAIT);
        posted = requester.post(0, request);
    }
    if (posted != SCADA_OK) {
        ADD_FAILURE() << "post refused: " << posted;
        return std::nullopt;
    }
    return requester.result(0);
}

// The result is REJECTED NOT_SUPPORTED: check 3 refused it, nothing sent.
::testing::AssertionResult rejected_not_supported(
    const std::optional<scada_write_result>& result) {
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != SCADA_RESULT_REJECTED ||
        result->protocol_error != NOT_SUPPORTED) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    return ::testing::AssertionSuccess();
}

// The review of 8a-3 ("also required"): a command to an output R-22 holds,
// straight after the start, is refused at check 3 with nothing sent; and
// nothing at all is written to the device.
TEST_F(StoreStart, ACommandToAnR22OutputRightAfterTheStartIsRefused) {
    constexpr std::uint64_t ANY_VALUE = 5;
    with_requester({.sources = {"cmd"}, .tags = {{"out1.mode", "int64"}}});
    start_tagd({{.name = "c1", .tags = {"d1.p", "d1.level"}}});
    add_version(1, ID_A, generation_hash(), r22_yaml(), {"cmd"});
    set_active(1);
    std::unique_ptr<Requester> requester =
        Requester::attach(base().string(), {"cmd"});
    ASSERT_TRUE(requester != nullptr &&
                requester->write_int("out1.mode", MANUAL));
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="driver-output-held")"));
    observe();
    EXPECT_TRUE(rejected_not_supported(
        post_and_answer(*requester, direct(handle("d1.level"), ANY_VALUE))));
    EXPECT_EQ(count_of(sim().out(), "write "), 0U);
    EXPECT_TRUE(end_with(driver(), SIGTERM).has_value());
    EXPECT_EQ(count_of(sim().out(), "write "), 0U);
}

// The generation change at run time (driver interface contract 9.2;
// conformance test 30; the lead's rulings on slice 9; D-213). Each
// generation's tag set adds a tag, so that its `config_hash` differs and
// scada-tagd builds a new generation; its version is written and made
// `active` before scada-tagd starts again, as an apply does (CS 13.5, G1
// to G4). Review by a person: command handling, restart behaviour.

constexpr std::int32_t NOT_STARTED = 60 << 16;
constexpr std::int32_t NOT_SELECTED = 13 << 16;
constexpr std::int64_t DEVICE_RUNNING = 3;
// The value of the SELECT and OPERATE of the selection test.
constexpr std::uint64_t SELECTED_VALUE = 42;
// The values of the requests in flight, taken and not started, and queued.
constexpr std::uint64_t IN_FLIGHT_VALUE = 50;
constexpr std::uint64_t NOT_STARTED_VALUE = 51;
constexpr std::uint64_t QUEUED_VALUE = 52;
// The late test's generation_change_limit, in ms and as CS writes it.
constexpr std::int64_t LATE_LIMIT_MS = 1'000;
// Long enough for any request to outlive the test's waits.
constexpr milliseconds LONG_LIFETIME{60'000};
// How long a test looks for a result that must not come.
constexpr milliseconds NONE_WITHIN{500};

// d1's points `p` and `level`, the target of the setpoint `out1`; its
// fail-safe holds at every rule, so that R-22 lets its commands through,
// and its safe write is 0. `extra` goes into the output's entry.
std::string output_yaml(std::string_view extra = "") {
    constexpr std::string_view POINTS =
        "          - { name: p, address: { table: holding, register: 1, "
        "type: uint16 } }\n"
        "          - { name: level, access: rw, storage: volatile, address: "
        "{ table: holding, register: 2, type: uint16 } }\n";
    return one_device(POINTS) +
           "outputs:\n"
           "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d1.level, no_feedback: true" +
           std::string(extra) + " }\n";
}

// The result came with `status` and `error`.
::testing::AssertionResult is(const std::optional<scada_write_result>& result,
                              std::uint8_t status, std::int32_t error) {
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != status || result->protocol_error != error) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    return ::testing::AssertionSuccess();
}

// The threads of process `pid`.
std::size_t threads_of(int pid) {
    std::size_t count = 0;
    std::error_code error;
    for (fs::directory_iterator entry(
             fs::path("/proc") / std::to_string(pid) / "task", error);
         !error && entry != fs::directory_iterator(); entry.increment(error)) {
        ++count;
    }
    return count;
}

// The values of the field `key` in the records of `err` that hold
// `message_id`, in order; a record without it is left out.
std::vector<std::int64_t> fields_of(const std::string& err,
                                    std::string_view message_id,
                                    std::string_view key) {
    std::vector<std::int64_t> values;
    const std::string prefix = std::string(key) + "=\"";
    for (std::size_t record = err.find(message_id); record != std::string::npos;
         record = err.find(message_id, record + message_id.size())) {
        const std::size_t start = err.rfind('\n', record);
        const std::size_t begin = start == std::string::npos ? 0 : start + 1;
        const std::size_t end = err.find('\n', record);
        const std::string line = err.substr(
            begin, end == std::string::npos ? std::string::npos : end - begin);
        const std::size_t place = line.find(prefix);
        if (place != std::string::npos) {
            values.push_back(std::stoll(line.substr(place + prefix.size())));
        }
    }
    return values;
}

// --- The live reload (DI 12, conformance test 31; D-218) -----------------

// The tag of a `config_id` of 64 times `digit`, as `id_of` makes them.
constexpr std::uint64_t ID_3_TAG = 0x3333'3333'3333'3333U;
// The digits of a `config_id`.
constexpr std::size_t ID_LENGTH = 64;

// `yaml` with channel c1's `key: value` added to its channel entry.
std::string with_channel_key(std::string yaml, std::string_view key,
                             std::string_view value) {
    const std::string tcp = "type: tcp }";
    yaml.replace(
        yaml.find(tcp), tcp.size(),
        "type: tcp, " + std::string(key) + ": " + std::string(value) + " }");
    return yaml;
}

// A suite of its own, so that its CTest test has its own time.
// The descriptors process `pid` holds open on a version's expanded file,
// removed or not: none once a reload has ended (the committee on PR 277).
std::size_t open_version_files(int pid) {
    std::size_t count = 0;
    std::error_code error;
    const fs::path fds = fs::path("/proc") / std::to_string(pid) / "fd";
    for (const fs::directory_entry& entry :
         fs::directory_iterator(fds, error)) {
        const fs::path target = fs::read_symlink(entry.path(), error);
        if (!error && target.string().find("/expanded/drv-test.json") !=
                          std::string::npos) {
            ++count;
        }
    }
    return count;
}

class LiveReload : public StoreStart {
protected:
    // Version 1 running behind a memory bound of 1 byte, then version 2
    // made active with one hold fault of `kind` armed: true once the
    // driver logged the retry, with nothing stopped yet.
    ::testing::AssertionResult hold_fails_once(
        std::string_view kind, const std::vector<std::string>& more = {}) {
        const fs::path faults = temp_dir() / "faults";
        start_tagd(channels());
        add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
        set_active(1);
        std::vector<std::string> args{"--reload-fallback-bytes", "1",
                                      "--fault-holds", std::string(kind),
                                      faults.string()};
        args.insert(args.end(), more.begin(), more.end());
        if (!launch(args)) {
            return ::testing::AssertionFailure() << "not launched";
        }
        if (const ::testing::AssertionResult running =
                logs(driver(), R"(MESSAGE_ID="driver-running")");
            !running) {
            return running;
        }
        std::ofstream(faults) << "1\n";
        add_version(2, ID_B, generation_hash(),
                    one_device(ONE_POINT, "        timeout: 2s\n"));
        set_active(2);
        return logs(driver(), R"(MESSAGE_ID="driver-load-retrying")");
    }

    // Version 1 running, then version 2 made active with one start fault
    // armed: a start that fails after the detach, behind the memory
    // bound's detach or a channel's enable change. True once the driver
    // logged the recovery.
    ::testing::AssertionResult fails_to_start_after_the_detach(bool by_memory) {
        const fs::path faults = temp_dir() / "faults";
        start_tagd(channels());
        add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
        set_active(1);
        std::vector<std::string> args{"--fault-starts", faults.string()};
        if (by_memory) {
            args.insert(args.end(), {"--reload-fallback-bytes", "1"});
        }
        if (!launch(args)) {
            return ::testing::AssertionFailure() << "not launched";
        }
        if (const ::testing::AssertionResult running =
                logs(driver(), R"(MESSAGE_ID="driver-running")");
            !running) {
            return running;
        }
        std::ofstream(faults) << "1\n";
        add_version(2, ID_B, generation_hash(),
                    by_memory ? one_device(ONE_POINT, "        timeout: 2s\n")
                              : with_channel_key(one_device(ONE_POINT),
                                                 "enabled", "false"));
        set_active(2);
        return logs(driver(), R"(MESSAGE_ID="driver-reload-recovered")");
    }

    // After fails_to_start_after_the_detach(): version 2 refused behind
    // the fallback, version 1 running again with state 1 and its point
    // reading, then a clean stop.
    void expect_version_1_recovered() {
        EXPECT_EQ(open_version_files(driver().pid()), 0U);
        const std::string err = driver().err();
        EXPECT_TRUE(has(err, R"(MESSAGE_ID="driver-reload-fallback")") &&
                    has(err, R"(MESSAGE_ID="driver-reload-refused")") &&
                    has(err, R"(MESSAGE_ID="driver-reload-recovering")"))
            << err;
        EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
        expect_version_1_runs();
    }

    // Version 1 runs: its `config_id` with state 1 and its point reading,
    // then a clean stop.
    void expect_version_1_runs() {
        observe();
        EXPECT_TRUE(eventually(
            handle("sys.proc.drv-test.config_id"),
            [](const scada_value& value) { return value.value == ID_A_TAG; }));
        EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value,
                  APPLIED);
        EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
            return good_with(value, SIM_VALUE);
        })) << driver().err();
        EXPECT_TRUE(stops_cleanly());
    }

    // The driver has logged `line` `times` times.
    ::testing::AssertionResult logs_times_of(std::string_view line,
                                             std::size_t times) {
        if (driver().wait_for_error(
                [&](std::string_view err) {
                    return count_of(err, line) >= times;
                },
                WAIT_LIMIT)) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << driver().err();
    }

    // The `times`th reload applied through the detach and reattach
    // (D-222), with `config_id` tag `id_tag` and state 1.
    ::testing::AssertionResult applied_through_the_detach(std::uint64_t id_tag,
                                                          std::size_t times) {
        if (!driver().wait_for_error(
                [&](std::string_view err) {
                    return count_of(err, R"(FALLBACK="1")") >= times;
                },
                WAIT_LIMIT)) {
            return ::testing::AssertionFailure() << driver().err();
        }
        const std::string err = driver().err();
        if (count_of(err, R"(MESSAGE_ID="driver-reload-fallback")") < times ||
            count_of(err, R"(MESSAGE_ID="driver-reattach")") < times ||
            has(err, "driver-generation-retiring")) {
            return ::testing::AssertionFailure() << err;
        }
        observe();
        if (!eventually(handle("sys.proc.drv-test.config_id"),
                        [&](const scada_value& value) {
                            return value.value == id_tag;
                        }) ||
            read(handle("sys.proc.drv-test.config_state")).value != APPLIED) {
            return ::testing::AssertionFailure() << "not applied: " << err;
        }
        return ::testing::AssertionSuccess();
    }

    // The driver started on the serial line at `path`, running, its point
    // reading the simulator's value.
    ::testing::AssertionResult runs_serial(const std::string& path) {
        if (!launch_serial(path) ||
            !logs(driver(), R"(MESSAGE_ID="driver-running")")) {
            return ::testing::AssertionFailure() << "not running";
        }
        observe();
        if (!eventually(handle("d1.p"), [](const scada_value& value) {
                return good_with(value, SIM_VALUE);
            })) {
            return ::testing::AssertionFailure() << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // The driver started again comes up on version 2 with state 1, and
    // stops cleanly.
    ::testing::AssertionResult restarts_on_version_2() {
        std::optional<ChildProcess> again = start_from_store(sim());
        if (!again.has_value()) {
            return ::testing::AssertionFailure() << "no restart";
        }
        ChildProcess& restarted = again.value();
        if (!logs(restarted, R"(MESSAGE_ID="driver-running")")) {
            return ::testing::AssertionFailure() << restarted.err();
        }
        observe();
        if (!eventually(handle("sys.proc.drv-test.config_id"),
                        [](const scada_value& value) {
                            return value.value == ID_B_TAG;
                        }) ||
            read(handle("sys.proc.drv-test.config_state")).value != APPLIED) {
            return ::testing::AssertionFailure() << "not on version 2";
        }
        if (!end_with(restarted, SIGTERM).has_value()) {
            return ::testing::AssertionFailure() << "no stop";
        }
        return ::testing::AssertionSuccess();
    }
};

// A version of the running tag set under another `config_id` is reloaded
// live: the new `config_id` with state 0, then 1 within 2 s (reference
// 15.2), on the same connection (one accept), and logged with its time.
TEST_F(LiveReload, ASameHashVersionIsReloadedLiveOnTheSameConnection) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, APPLIED);
    const std::vector<std::int64_t> took =
        fields_of(driver().err(), "driver-reload-applied", "DURATION_MS");
    ASSERT_EQ(took.size(), 1U);
    EXPECT_LE(took.front(), 2000);
    // Started by the watch of `active`, not by the poll 5 s later (D-222).
    EXPECT_TRUE(has(driver().err(), R"(TRIGGER="watch")")) << driver().err();
    // A request after the reload, on the same connection: still one
    // accept.
    const std::size_t before = count_of(sim().out(), "request ");
    EXPECT_TRUE(sim().wait_for_output(
        [&](std::string_view out) {
            return count_of(std::string(out), "request ") > before + 1;
        },
        WAIT_LIMIT));
    EXPECT_EQ(count_of(sim().out(), "accepted"), 1U) << sim().out();
    EXPECT_TRUE(stops_cleanly());
}

// A plan the reload refuses (other command sources) leaves the running
// configuration: state 2 with the new `config_id`, logged at ERROR naming
// the running one, and the device still polled.
TEST_F(LiveReload, ARefusedReloadKeepsTheRunningConfiguration) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT), {"hmi"});
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-refused")"));
    EXPECT_TRUE(has(driver().err(), R"(RUNNING_CONFIG_ID=")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_B_TAG);
    const std::size_t before = count_of(sim().out(), "request ");
    EXPECT_TRUE(sim().wait_for_output(
        [&](std::string_view out) {
            return count_of(std::string(out), "request ") > before;
        },
        WAIT_LIMIT));
    EXPECT_TRUE(stops_cleanly());
}

// #437 (the systems review of PR 444), where the store's errno mapping
// decides at a reload: the loader opens the store a moment after the poll
// read `active` there, and the result is classified only if `active` still
// reads the same once the load is done (B2; a store that cannot be read
// then is "the active version moved", a dropped load, whatever the
// mapping). So the store is a link loop at the loader's open and itself
// again when the load ends: ELOOP is FAILED_PRECONDITION, a damaged load,
// and the reload is refused (state 2 with the new `config_id`) and never
// retried; the running configuration goes on, with no detach. As an I/O
// error (the old mapping) it passed and was retried after the back-off.
TEST_F(LiveReload, AStoreThroughALinkLoopAtTheReloadsLoadIsARefusal) {
    const HoldFifo open_hold(temp_dir() / "hold-open");
    const HoldFifo load_hold(temp_dir() / "hold-load");
    start_tagd(channels());
    // The store's path is a link to its directory, so that the loop can
    // replace the link without touching the directory the driver watches.
    const fs::path real = temp_dir() / "store-real";
    fs::rename(store(), real);
    fs::create_symlink(real, store());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--hold-load-open", open_hold.path(), "--hold-load",
                        load_hold.path()}));
    ASSERT_TRUE(open_hold.release());  // the start's load
    ASSERT_TRUE(load_hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-loading")"));
    // Before the loader opens the store: a link loop in its place.
    fs::remove(store());
    fs::create_symlink(temp_dir() / "loop", store());
    fs::create_symlink(store(), temp_dir() / "loop");
    ASSERT_TRUE(open_hold.release());
    // The load is done (its open met the loop): the store is itself again
    // before the result is looked at.
    const int held = load_hold.wait_held();
    ASSERT_GE(held, 0);
    fs::remove(store());
    fs::create_symlink(real, store());
    ASSERT_TRUE(HoldFifo::let_go(held));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-refused")"));
    EXPECT_TRUE(has(driver().err(), "the version store cannot be opened"))
        << driver().err();
    // Two back-off periods (1 s, then 2 s; D-292): no retry.
    constexpr std::chrono::seconds TWO_BACKOFFS{3};
    EXPECT_FALSE(driver().wait_for_error(
        [](std::string_view err) {
            return err.find("driver-load-retrying") != std::string_view::npos;
        },
        TWO_BACKOFFS))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-load-dropped")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_B_TAG);
    // The running configuration goes on.
    const std::size_t before = count_of(sim().out(), "request ");
    EXPECT_TRUE(sim().wait_for_output(
        [&](std::string_view out) {
            return count_of(std::string(out), "request ") > before;
        },
        WAIT_LIMIT));
    EXPECT_TRUE(stops_cleanly());
}

// #299 (D-250), as the owner ruled on #301 (D-292): a reload whose
// protocol `plan` runs out of memory does not end the process, and is not
// a refusal. The running configuration goes on; `config_state` stays 0
// with the new `config_id` while the load is retried after the back-off,
// logged once with its cause; the retry applies it. Held at the retry's
// load, the driver shows state 0. Without the protocol's catch the
// std::bad_alloc meets a noexcept function and the driver terminates.
//
// The running poll is held (D-320): the reload comes from the watch, and
// `systemctl status` says "running" again as the reload applies, not at
// the next poll (the C++ review of PR 429). Meanwhile the status text says
// since when the load fails.
TEST_F(LiveReload, APlanOutOfMemoryAtAReloadIsRetriedAndThenApplied) {
    const HoldFifo hold(temp_dir() / "hold");
    const fs::path gate = temp_dir() / "gate-polls";
    std::ofstream(gate) << "held\n";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--fail-plan-allocation", "7",
                        "--fail-plan-allocations", "1", "--hold-load",
                        hold.path(), "--gate-running-polls", gate.string()}));
    ASSERT_TRUE(hold.release());  // the start's load
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::string unit_seven = one_device(ONE_POINT);
    const std::string unit_one = "unit_id: 1\n";
    const std::size_t found = unit_seven.find(unit_one);
    ASSERT_NE(found, std::string::npos);
    unit_seven.replace(found, unit_one.size(), "unit_id: 7\n");
    add_version(2, ID_B, generation_hash(), unit_seven);
    set_active(2);
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver().err();
    ASSERT_TRUE(hold.release());  // version 2's load: out of memory
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"));
    EXPECT_TRUE(has(driver().err(), "out of memory while loading"));
    // `systemctl status` says so (the systems review of PR 429), and since
    // when the load fails (D-320).
    EXPECT_TRUE(receives_status(listener(), "STATUS=load failing since ",
                                "; running; a reload is retrying"));
    // The retry's load is held: the state while it is retried is read.
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, LOADING);
    const std::size_t before = count_of(sim().out(), "request ");
    EXPECT_TRUE(sim().wait_for_output(
        [&](std::string_view out) {
            return count_of(std::string(out), "request ") > before;
        },
        WAIT_LIMIT));             // the running configuration goes on
    ASSERT_TRUE(hold.release());  // the retry's load, which passes
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == APPLIED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_B_TAG);
    // The poll is held: "running" comes from the apply itself.
    EXPECT_TRUE(receives(listener(), "STATUS=running"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-refused")"));
    // Shorter than a period (10 min): no WARNING, so no end is logged.
    EXPECT_FALSE(has(driver().err(), "driver-load-failing")) << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The review of PR 429 (D-292): the NOTICE `driver-load-retrying` is
// logged once per reason, not once per try. Three loads that cannot read
// their file (the first try and two back-off retries, 1 s and 2 s apart)
// log it once; the fourth try, whose load passes and whose plan runs out
// of memory, has another reason and logs it again.
TEST_F(LiveReload, TheRetryRecordIsLoggedOncePerReason) {
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(
        launch({"--fault-loads", faults.string(), "--fail-plan-allocation", "7",
                "--fail-plan-allocations", "1"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "3\n";
    std::string unit_seven = one_device(ONE_POINT);
    const std::string unit_one = "unit_id: 1\n";
    const std::size_t found = unit_seven.find(unit_one);
    ASSERT_NE(found, std::string::npos);
    unit_seven.replace(found, unit_one.size(), "unit_id: 7\n");
    add_version(2, ID_B, generation_hash(), unit_seven);
    set_active(2);
    ASSERT_TRUE(logs_times_of(R"(MESSAGE_ID="driver-load-retrying")", 2));
    const std::string err = driver().err();
    EXPECT_EQ(count_of(err, R"(MESSAGE_ID="driver-load-retrying")"), 2U) << err;
    EXPECT_EQ(count_of(err, "REASON=\"a file cannot be read now (test)\""), 1U)
        << err;
    EXPECT_TRUE(has(err, "out of memory while loading")) << err;
    // Every load fault was taken: three tries with the first reason.
    std::uint64_t left = 1;
    std::ifstream(faults) >> left;
    EXPECT_EQ(left, 0U);
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-refused")")) << err;
    EXPECT_TRUE(stops_cleanly());
}

// D-292: a failure that passes, then a real refusal at the retry (a plan
// the reload refuses, other command sources): state 2 with the new
// `config_id`, as for a refusal at the first try.
TEST_F(LiveReload, ARefusalAtTheRetryIsStillARefusal) {
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--fault-loads", faults.string()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "1\n";
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT), {"hmi"});
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-refused")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_B_TAG);
    EXPECT_TRUE(stops_cleanly());
}

// D-292: `active` moves while a retry waits out its back-off (held here
// by the retry gate): the retry is dropped, logged naming the version it
// was for, and the new active version is reloaded and applied at once.
TEST_F(LiveReload, AnActiveThatMovesDuringTheBackOffDropsTheRetry) {
    const fs::path faults = temp_dir() / "faults";
    const fs::path gate = temp_dir() / "retries";
    std::ofstream(gate).put('\n');
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch(
        {"--fault-loads", faults.string(), "--gate-retries", gate.string()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "1\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"));
    add_version(3, std::string(ID_LENGTH, '3'), generation_hash(),
                one_device(ONE_POINT));
    set_active(3);
    ASSERT_TRUE(
        logs(driver(), R"(MESSAGE_ID="driver-load-dropped" VERSION="2")"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_3_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, APPLIED);
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="driver-reload-applied")"),
              1U);
    EXPECT_TRUE(stops_cleanly());
}

// D-292, the owner's ruling 2: at a reload through the memory bound's
// detach (D-223), a hold of the running file that fails because the store
// cannot be opened or memory ran out passes: nothing has stopped, state
// stays 0, and the retry holds the file and applies the reload through
// the detach. One of another `config_id` is a refusal. The store's open
// failing with an I/O error, the case ruling Q14 keeps passing: held at the
// retry, state 0 with the new `config_id`.
TEST_F(LiveReload, AStoreNotOpenedForTheHoldIsRetried) {
    const fs::path gate = temp_dir() / "retries";
    std::ofstream(gate).put('\n');
    ASSERT_TRUE(hold_fails_once("store", {"--gate-retries", gate.string()}));
    EXPECT_TRUE(has(driver().err(), R"(REASON="the store cannot be opened")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, LOADING);
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-refused")"));
    fs::remove(gate);
    EXPECT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    EXPECT_TRUE(stops_cleanly());
}

TEST_F(LiveReload, MemoryRunOutForTheHoldIsRetried) {
    ASSERT_TRUE(hold_fails_once("memory"));
    EXPECT_TRUE(has(driver().err(), R"(REASON="out of memory")"));
    EXPECT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    EXPECT_TRUE(stops_cleanly());
}

// The owner's ruling 12A on #301 (D-292): an I/O error on the running
// file passes as the load's I/O errors do.
TEST_F(LiveReload, AnIoErrorOnTheHeldFileIsRetried) {
    ASSERT_TRUE(hold_fails_once("io"));
    EXPECT_TRUE(
        has(driver().err(),
            R"(REASON="the running configuration's file cannot be read now")"));
    EXPECT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    EXPECT_TRUE(stops_cleanly());
}

// The owner's ruling Q14 on #301, narrowing 10A: a store that cannot be
// opened for the hold for a reason a retry does not mend (here a path that
// does not exist, through the store's own open: NOT_FOUND) is a refusal:
// state 2 with the new `config_id`, no retry, no detach. An I/O error there
// still passes (AStoreNotOpenedForTheHoldIsRetried).
TEST_F(LiveReload, AStoreMissingForTheHoldIsARefusal) {
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", "1", "--fault-holds",
                        "store-missing", faults.string()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "1\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-refused")"));
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, "a retry will not open it")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-load-retrying")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-fallback")")) << err;
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_B_TAG);
    EXPECT_TRUE(stops_cleanly());
}

TEST_F(LiveReload, AHeldFileOfAnotherConfigIdIsARefusal) {
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", "1", "--fault-holds",
                        "other-id", faults.string()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "1\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-refused")"));
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, "of another config_id")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-load-retrying")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-fallback")")) << err;
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == REFUSED; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_id")).value, ID_B_TAG);
    EXPECT_TRUE(stops_cleanly());
}

// The lead's C: a worker that does not take the hand-over within its
// bound is a stall. Logged at ERROR naming the thread, the epoch and both
// `config_id`s; the process exits as at a stall, and its restart comes up
// on the active, new, configuration with state 1.
TEST_F(LiveReload, AReloadNotAcknowledgedRestartsOntoTheNewConfiguration) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--reload-ignore-offers"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-stalled")"));
    const std::string& err = driver().err();
    EXPECT_TRUE(has(err, R"(THREAD="channel c1")")) << err;
    EXPECT_TRUE(has(err, R"(EPOCH="2")")) << err;
    EXPECT_TRUE(ends_with(driver(), EXIT_STALL));
    EXPECT_TRUE(restarts_on_version_2());
}

// The committee on PR 271: a reload that raises `connect_timeout` past the
// running stall limit, while the endpoint takes no connection, is no
// stall: the worker stores the new limit at its take-over.
TEST_F(LiveReload, ARaisedConnectTimeoutWhileTheEndpointIsDownIsNoStall) {
    const LocalPort endpoint(true);  // takes no connection
    start_tagd(channels());
    add_version(
        1, ID_A, generation_hash(),
        with_channel_key(one_device(ONE_POINT), "connect_timeout", "1s"));
    set_active(1);
    ASSERT_TRUE(launch_at(endpoint.port()));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    // About 18 s of limit now, against about 3.5 s before: a connect waits
    // 6 s.
    add_version(
        2, ID_B, generation_hash(),
        with_channel_key(one_device(ONE_POINT), "connect_timeout", "6s"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    constexpr std::chrono::seconds PAST_A_CONNECT{10};
    EXPECT_FALSE(driver().wait_for_error(
        [](std::string_view err) {
            return err.find("driver-stall") != std::string_view::npos;
        },
        PAST_A_CONNECT))
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The simulator on a pseudo-terminal, unit 1 holding SIM_VALUE; its line's
// path in `path`.
std::optional<ChildProcess> pty_sim(std::string& path) {
    std::optional<ChildProcess> sim = ChildProcess::start(
        command_from("SCADA_DRIVER_TEST_SIM_COMMAND",
                     {"--pty", "--map", "1", "3", "0", "3", "--set", "1", "3",
                      "1", std::to_string(SIM_VALUE)}));
    if (!sim.has_value() || !sim->wait_for_output(
                                [](std::string_view out) {
                                    return out.find('\n') !=
                                           std::string_view::npos;
                                },
                                WAIT_LIMIT)) {
        return std::nullopt;
    }
    std::istringstream first(sim->out());
    std::string word;
    first >> word >> path;
    if (word != "pty") {
        return std::nullopt;
    }
    return sim;
}

// one_device(ONE_POINT) on a serial line (RTU) with `pending` writes: a
// change of `pending` is a reconnect.
std::string serial(std::string_view pending) {
    std::string yaml = one_device(ONE_POINT);
    const std::string tcp = "type: tcp }";
    yaml.replace(yaml.find(tcp), tcp.size(),
                 "type: rtu, device: /dev/ttyS0, max_pending_writes: " +
                     std::string(pending) + " }");
    return yaml;
}

// True once the simulator logs a request more than it had logged now.
bool asked_again(ChildProcess& sim) {
    const std::size_t before = count_of(sim.out(), "request ");
    return sim.wait_for_output(
        [&](std::string_view out) {
            return count_of(std::string(out), "request ") > before;
        },
        WAIT_LIMIT);
}

// The committee on PR 271: a reconnect closes the old transport before the
// new engine first uses its own. On a serial line the new open would meet
// the old descriptor's exclusive lock (`flock`, 7.2) and back off; here it
// opens at once, refused never.
TEST_F(LiveReload, ASerialReconnectOpensTheLineAfterTheOldIsClosed) {
    std::string path;
    std::optional<ChildProcess> started = pty_sim(path);
    if (!started.has_value()) {
        FAIL() << "no simulator on a pseudo-terminal";
    }
    ChildProcess& sim = *started;
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), serial("16"));
    set_active(1);
    ASSERT_TRUE(runs_serial(path));
    add_version(2, ID_B, generation_hash(), serial("8"));  // a reconnect
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(has(driver().err(), R"(CHANNELS_RECONNECTED="1")"))
        << driver().err();
    // The line answers again after the swap, through the new open.
    EXPECT_TRUE(asked_again(sim));
    EXPECT_FALSE(has(driver().err(), "driver-connection-refused"))
        << driver().err();
    EXPECT_TRUE(stops_cleanly() && end_with(sim, SIGTERM).has_value());
}

// R1 (D3): while the new version loads, its `config_id` reads state 0.
TEST_F(LiveReload, TheNewConfigIdReadsState0WhileItLoads) {
    const HoldFifo hold(temp_dir() / "hold");
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    ASSERT_TRUE(hold.release());  // the start's load
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-loading")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, 0U);
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == APPLIED; }));
    EXPECT_TRUE(stops_cleanly());
}

// D2: a newer active during the load drops it (driver-load-dropped), and
// the next poll loads the newer one, which is applied.
TEST_F(LiveReload, ANewerActiveDuringTheLoadDropsItAndIsLoaded) {
    const HoldFifo hold(temp_dir() / "hold");
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-loading")"));
    add_version(3, std::string(ID_LENGTH, '3'), generation_hash(),
                one_device(ONE_POINT));
    set_active(3);
    ASSERT_TRUE(hold.release());  // version 2's load ends, too late
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-dropped")"));
    ASSERT_TRUE(hold.release());  // version 3's
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_3_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, APPLIED);
    EXPECT_TRUE(stops_cleanly());
}

// D-222, the committee's f07 on PR 274: refused, the driver looks at
// `active` when the watch reports its rename (driver-store-look,
// TRIGGER="watch"), not at the next 5 s poll, and loads the new version.
TEST_F(LiveReload, RefusedTheWatchBringsTheNextLookForward) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(),
                one_device(ONE_POINT, "        demote_after: 1000\n"));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    const std::string err = driver().err();
    const std::size_t look = err.find(R"(MESSAGE_ID="driver-store-look")");
    EXPECT_NE(look, std::string::npos) << err;
    EXPECT_LT(look, err.find(R"(MESSAGE_ID="driver-running")")) << err;
    EXPECT_TRUE(stops_cleanly());
}

// D-222, the committee's f06 on PR 274: a watch lost with its store
// (moved away) is set up again at a 5 s look once the store is back, and
// the next reload is started by it, not by the poll.
TEST_F(LiveReload, ALostWatchIsSetUpAgainAtTheNextLook) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    const fs::path away = store().string() + ".away";
    fs::rename(store(), away);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-watch-unavailable")"));
    fs::rename(away, store());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-watch-restored")"));
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, R"(TRIGGER="watch")")) << err;
    EXPECT_FALSE(has(err, R"(TRIGGER="poll")")) << err;
    EXPECT_TRUE(stops_cleanly());
}

// The owner's (b) (D-222): a channel disabled by a reload goes through the
// detach and reattach. The driver runs the new `config_id`, state 1; the
// channel sends nothing more and its point reads BAD NOT_INIT; enabled
// again by the next reload, it reads.
TEST_F(LiveReload, AChannelDisabledByAReloadGoesThroughTheDetach) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(),
                with_channel_key(one_device(ONE_POINT), "enabled", "false"));
    set_active(2);
    ASSERT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    const std::size_t sent = count_of(sim().out(), "request ");
    EXPECT_TRUE(eventually(handle("d1.p"), not_init)) << driver().err();
    EXPECT_EQ(count_of(sim().out(), "request "), sent) << sim().out();
    add_version(3, std::string(ID_LENGTH, '3'), generation_hash(),
                one_device(ONE_POINT));
    set_active(3);
    ASSERT_TRUE(applied_through_the_detach(ID_3_TAG, 2));
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    })) << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// DI 12 (0.44; #528): a device with an output that a reload disables goes
// through the detach, so that the output ends; a device without one is
// disabled live, as before.
TEST_F(LiveReload, ADeviceWithAnOutputDisabledGoesThroughTheDetach) {
    const auto disabled = [](std::string yaml) {
        constexpr std::string_view POINTS = "        points:\n";
        return yaml.insert(yaml.find(POINTS), "        enabled: false\n");
    };
    start_tagd({{.name = "c1", .tags = {"d1.p", "d1.level"}}});
    add_version(1, ID_A, generation_hash(), output_yaml());
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(), disabled(output_yaml()));
    set_active(2);
    ASSERT_TRUE(logs(driver(), "a device with outputs disabled"));
    EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(stops_cleanly());
}

TEST_F(LiveReload, ADeviceWithoutAnOutputIsDisabledLive) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        enabled: false\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The owner's (a) (D-223): both expanded files together at the memory
// bound (forced here by a bound of 1 byte) go through the detach and
// reattach, with no load aside; the attach loads the new version.
TEST_F(LiveReload, AReloadAtTheMemoryBoundGoesThroughTheDetach) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", "1"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    EXPECT_EQ(open_version_files(driver().pid()), 0U);
    EXPECT_TRUE(has(driver().err(), "memory bound")) << driver().err();
    EXPECT_TRUE(has(driver().err(), R"(BOUND_BYTES="1")")) << driver().err();
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    })) << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The size of version `number`'s expanded file in the store.
std::uintmax_t expanded_bytes(const fs::path& store,
                              scada::confstore::VersionNumber number) {
    return fs::file_size(store / "versions" /
                         scada::confstore::version_name(number) / "expanded" /
                         "drv-test.json");
}

// The committee on PR 277 (blocking): the bound takes the size of the
// configuration running now, not of the one the driver started with. Three
// versions of growing size; the bound lets 1 and 2 reload live and stops 2
// and 3: the second reload must go through the detach. Caught when only the
// start records the running size: 1 and 3 together are under the bound.
TEST_F(LiveReload, TheBoundTakesTheSizeOfTheConfigurationRunningNow) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    add_version(3, std::string(ID_LENGTH, '3'), generation_hash(),
                with_channel_key(one_device(ONE_POINT, "        timeout: 2s\n"),
                                 "connect_timeout", "6s"));
    const std::uintmax_t one = expanded_bytes(store(), 1);
    const std::uintmax_t two = expanded_bytes(store(), 2);
    const std::uintmax_t three = expanded_bytes(store(), 3);
    ASSERT_LT(one, two);
    ASSERT_LT(two, three);
    const std::uintmax_t bound = one + three + 1;  // > 1+2 and 1+3; <= 2+3
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", std::to_string(bound)}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(driver().err(), R"(FALLBACK="1")")) << driver().err();
    set_active(3);
    ASSERT_TRUE(applied_through_the_detach(ID_3_TAG, 1));
    EXPECT_TRUE(has(driver().err(),
                    R"(BYTES=")" + std::to_string(two + three) + R"(")"))
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The committee on PR 277 (systems): after a channel-enable fallback the
// running size is the new configuration's, not 0. Version 2 disables the
// channel (the enable fallback, under the bound); version 3, larger and
// still disabled, must take the memory fallback, as 2 and 3 together
// reach the bound. Caught when the kept load carries no size: 3 alone is
// under it.
TEST_F(LiveReload, AReloadAfterAnEnableFallbackCountsItsSize) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    add_version(2, ID_B, generation_hash(),
                with_channel_key(one_device(ONE_POINT), "enabled", "false"));
    add_version(3, std::string(ID_LENGTH, '3'), generation_hash(),
                with_channel_key(one_device(ONE_POINT, "        timeout: 2s\n"),
                                 "enabled", "false, connect_timeout: 6s"));
    const std::uintmax_t one = expanded_bytes(store(), 1);
    const std::uintmax_t two = expanded_bytes(store(), 2);
    const std::uintmax_t three = expanded_bytes(store(), 3);
    ASSERT_GT(three, one);
    const std::uintmax_t bound = one + two + 1;  // > 1+2 and 3; <= 2+3
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", std::to_string(bound)}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    set_active(2);
    ASSERT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    EXPECT_TRUE(
        has(driver().err(), R"(REASON="a channel enabled or disabled")"))
        << driver().err();
    set_active(3);
    ASSERT_TRUE(applied_through_the_detach(ID_3_TAG, 2));
    EXPECT_TRUE(has(driver().err(),
                    R"(BYTES=")" + std::to_string(two + three) + R"(")"))
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// D-244, the systems review of PR 318: a channel the protocol can no
// longer run, and then can again, goes through the detach and reattach as
// an enable change (DI 12). Version 2 makes the channel rtu_over_tcp,
// which the protocol declares not runnable (`--not-run-rtu`): its point
// BAD with NOT_INIT, `state` 0, one record. Version 3 makes it tcp again:
// it reads, and no record is added.
TEST_F(LiveReload, AChannelNotRunAndRunAgainGoesThroughTheDetach) {
    start_tagd(channels());
    const std::string tcp = one_device(ONE_POINT);
    std::string rtu = tcp;
    const std::string_view type = "type: tcp }";
    rtu.replace(rtu.find(type), type.size(), "type: rtu_over_tcp }");
    add_version(1, ID_A, generation_hash(), tcp);
    add_version(2, ID_B, generation_hash(), rtu);
    add_version(3, std::string(ID_LENGTH, '3'), generation_hash(), tcp);
    set_active(1);
    ASSERT_TRUE(launch({"--not-run-rtu"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    ASSERT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    })) << driver().err();
    EXPECT_FALSE(has(driver().err(), "driver-channel-not-run"));

    set_active(2);
    ASSERT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    EXPECT_TRUE(
        has(driver().err(), R"(REASON="a channel enabled or disabled")"))
        << driver().err();
    EXPECT_TRUE(driver().wait_for_error(
        [](std::string_view err) {
            return count_of(err,
                            R"(MESSAGE_ID="driver-channel-not-run" )"
                            R"(CHANNEL="c1" )"
                            R"(REASON="rtu framing is not in this build")") ==
                   1;
        },
        WAIT_LIMIT))
        << driver().err();
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return not_init(value);
    })) << driver().err();
    EXPECT_TRUE(eventually(handle("sys.drv.c1.state"),
                           [](const scada_value& value) {
                               return value.quality == SCADA_QUALITY_GOOD &&
                                      value.value == 0;
                           }))
        << driver().err();

    set_active(3);
    ASSERT_TRUE(applied_through_the_detach(ID_3_TAG, 2));
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    })) << driver().err();
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(count_of(driver().err(), "driver-channel-not-run"), 1U)
        << driver().err();
}

// C++ S2 on PR 277: a bound that neither file reaches alone, only both
// together, is reached: the reload goes through the detach. Caught when the
// new file's size is left out.
TEST_F(LiveReload, TheBoundIsReachedByTheTwoFilesTogether) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    const std::uintmax_t one = expanded_bytes(store(), 1);
    const std::uintmax_t two = expanded_bytes(store(), 2);
    const std::uintmax_t bound = std::max(one, two) + 1;
    ASSERT_LE(bound, one + two);
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", std::to_string(bound)}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    set_active(2);
    ASSERT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    EXPECT_TRUE(stops_cleanly());
}

// D-223: the new configuration fails after the detach (one load fault, a
// failure that passes): the running one, loaded again from its file held
// since before the detach, runs again: state 1, its point reading. The
// owner's ruling 11B on #301 (D-292): not a refusal, one NOTICE
// `driver-reload-not-applied`, and no retry (each would detach again).
TEST_F(LiveReload, ANewConfigurationThatFailsAfterTheDetachRecovers) {
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch(
        {"--reload-fallback-bytes", "1", "--fault-loads", faults.string()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "1\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-recovered")"));
    EXPECT_EQ(open_version_files(driver().pid()), 0U);
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, R"(MESSAGE_ID="driver-reload-not-applied")") &&
                has(err, R"(FALLBACK="1")") &&
                has(err, R"(MESSAGE_ID="driver-reload-recovering")"))
        << err;
    EXPECT_EQ(count_of(err, R"(MESSAGE_ID="driver-reload-not-applied")"), 1U)
        << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-refused")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_A_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, APPLIED);
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    })) << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// D-223: a start that fails after the detach recovers as a load that
// fails does, whichever fallback detached: a channel disabled by the
// reload (the owner's (b)) or the memory bound. The new `config_id` is
// refused; the running one, loaded again from its held file, runs again.
TEST_F(LiveReload, AStartFailingAfterAnEnableFallbackRecovers) {
    ASSERT_TRUE(fails_to_start_after_the_detach(false));
    expect_version_1_recovered();
}

TEST_F(LiveReload, AStartFailingAfterAMemoryFallbackRecovers) {
    ASSERT_TRUE(fails_to_start_after_the_detach(true));
    expect_version_1_recovered();
}

// The committee on PR 277 (SCADA S3), with the owner's ruling 11B on #301
// (D-292): the version not applied after the detach is published, its
// `config_id` with state 0 (not refused: the failure passes), while the
// running one loads again; and it is not loaded again until `active`
// moves: a rename of `active` to the same version, once looked at, starts
// no reload.
TEST_F(LiveReload, TheVersionNotAppliedIsPublishedAndWaitsForActiveToMove) {
    const HoldFifo hold(temp_dir() / "hold");
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", "1", "--fault-loads",
                        faults.string(), "--hold-load", hold.path()}));
    ASSERT_TRUE(hold.release());  // the start's load
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "1\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(hold.release());  // version 2's load, which fails
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-recovering")"));
    // The running configuration's load is held: the state is readable.
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, LOADING);
    ASSERT_TRUE(hold.release());  // the running configuration's load
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-recovered")"));
    const std::size_t looks =
        count_of(driver().err(), R"(MESSAGE_ID="driver-store-look")");
    set_active(2);
    ASSERT_TRUE(logs_times_of(R"(MESSAGE_ID="driver-store-look")", looks + 1));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="driver-reload-loading")"),
              1U)
        << driver().err();
}

// The review of PR 429 (D-292, 11B): a start behind the memory bound's
// detach that fails as out of memory passes: state 0 with the new
// `config_id` while the running configuration loads again, one NOTICE
// `driver-reload-not-applied` with FALLBACK=1, no refusal, and no retry
// until `active` moves. A start failing otherwise stays a refusal
// (AStartFailingAfterAMemoryFallbackRecovers).
TEST_F(LiveReload, AStartOutOfMemoryAfterTheDetachIsNotApplied) {
    const HoldFifo hold(temp_dir() / "hold");
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", "1", "--fault-starts",
                        faults.string(), "--fault-starts-memory", "--hold-load",
                        hold.path()}));
    ASSERT_TRUE(hold.release());  // the start's load
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "1\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(hold.release());  // version 2's load; its start fails
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-recovering")"));
    // The running configuration's load is held: the state is readable.
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, LOADING);
    ASSERT_TRUE(hold.release());  // the running configuration's load
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-recovered")"));
    const std::string err = driver().err();
    EXPECT_EQ(count_of(err, R"(MESSAGE_ID="driver-reload-not-applied")"), 1U)
        << err;
    EXPECT_TRUE(has(err, R"(FALLBACK="1")")) << err;
    EXPECT_TRUE(has(err, "out of memory (test)")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-refused")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_A_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, APPLIED);
    // No retry: `active` renamed to the same version, once looked at,
    // starts no reload.
    const std::size_t looks =
        count_of(driver().err(), R"(MESSAGE_ID="driver-store-look")");
    set_active(2);
    ASSERT_TRUE(logs_times_of(R"(MESSAGE_ID="driver-store-look")", looks + 1));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="driver-reload-loading")"),
              1U)
        << driver().err();
}

// D-223: the new configuration fails after the detach and so does the
// running one's reload (two faults): refused, as slice 9 does, and retried
// from the store after the back-off, which then loads the new version.
TEST_F(LiveReload, BothConfigurationsFailingIsRefusedThenRetried) {
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch(
        {"--reload-fallback-bytes", "1", "--fault-loads", faults.string()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "2\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(
        logs(driver(), R"(MESSAGE_ID="driver-reload-recovery-failed")"));
    ASSERT_TRUE(logs_times_of(R"(MESSAGE_ID="driver-running")", 2));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, APPLIED);
    EXPECT_TRUE(stops_cleanly());
}

// The committee on PR 277 (SCADA S1, C++ S1): the new configuration's
// start fails after the detach, and so does the recovered one's (two start
// faults): refused and retried from the store with the back-off, as two
// load failures are, never an exit; the retry then runs the new version.
TEST_F(LiveReload, BothStartsFailingIsRefusedThenRetried) {
    const HoldFifo hold(temp_dir() / "hold");
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", "1", "--fault-starts",
                        faults.string(), "--hold-load", hold.path()}));
    ASSERT_TRUE(hold.release());  // the start's load
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "2\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(hold.release());  // version 2's load; its start fails
    // Each release after the record of the step before it: a release
    // racing a load that has not yet closed the FIFO would be lost.
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-recovering")"));
    ASSERT_TRUE(hold.release());  // the held file's load; its start fails
    ASSERT_TRUE(
        logs(driver(), R"(MESSAGE_ID="driver-reload-recovery-failed")"));
    // Refused at the attach, then the retry from the store after the
    // back-off (at least 1 s); its load is held, so the refusal is
    // readable meanwhile.
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"));
    const std::size_t loadings =
        count_of(driver().err(), R"(MESSAGE_ID="driver-loading")");
    ASSERT_TRUE(logs_times_of(R"(MESSAGE_ID="driver-loading")", loadings + 1));
    // The configuration that failed last, the running one, is published
    // refused (version 2's refusal was written before its recovery).
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_A_TAG; }));
    EXPECT_EQ(read(handle("sys.proc.drv-test.config_state")).value, REFUSED);
    // The retry's load comes after the back-off of at least 1 s, counted
    // from the attach after the second failure (whose record comes before
    // that attach).
    const std::string err = driver().err();
    const std::vector<std::int64_t> failed =
        record_times_ms(err, R"(MESSAGE_ID="driver-reload-recovery-failed")");
    const std::vector<std::int64_t> loading =
        record_times_ms(err, R"(MESSAGE_ID="driver-loading")");
    ASSERT_FALSE(failed.empty());
    ASSERT_FALSE(loading.empty());
    constexpr std::int64_t LEAST_BACKOFF_MS = 1000;
    EXPECT_GE(loading.back() - failed.back(), LEAST_BACKOFF_MS) << err;
    ASSERT_TRUE(hold.release());  // the retry's load: version 2 runs
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_state"),
        [](const scada_value& value) { return value.value == APPLIED; }));
    EXPECT_TRUE(stops_cleanly());
}

// Two devices, d1 at unit 1 and d2 at unit 2, each with its point `p` at
// holding register 1; d2 first when `swapped`.
std::string two_devices(bool swapped) {
    const auto device = [](std::string_view name, std::string_view unit) {
        return "      - name: " + std::string(name) +
               "\n        unit_id: " + std::string(unit) +
               "\n        points:\n          - { name: p, address: { table: "
               "holding, register: 1, type: uint16 } }\n";
    };
    return "channels:\n  - protocol: modbus\n    file: "
           "drivers/modbus/c1.yaml\n    channel: { name: c1, type: tcp }\n"
           "    devices:\n" +
           (swapped ? device("d2", "2") + device("d1", "1")
                    : device("d1", "1") + device("d2", "2"));
}

// w06: devices in another order keep writing their own tags (the writer
// is rebound to the new positions) and their own device states.
TEST_F(LiveReload, ReorderedDevicesWriteTheirOwnTagsAfterTheSwap) {
    constexpr std::int64_t OTHER_VALUE = 17;
    start_tagd({{.name = "c1", .tags = {"d1.p", "d2.p"}}});
    add_version(1, ID_A, generation_hash(), two_devices(false));
    set_active(1);
    ASSERT_TRUE(launch({}, {"--map", "2", "3", "0", "3", "--set", "2", "3", "1",
                            std::to_string(OTHER_VALUE)}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(), two_devices(true));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    // Both devices polled again, twice each, after the swap.
    const std::size_t before = count_of(sim().out(), "request ");
    ASSERT_TRUE(sim().wait_for_output(
        [&](std::string_view out) {
            return count_of(std::string(out), "request ") >= before + 4;
        },
        WAIT_LIMIT));
    observe();
    EXPECT_TRUE(good_with(read(handle("d1.p")), SIM_VALUE));
    EXPECT_TRUE(good_with(read(handle("d2.p")), OTHER_VALUE));
    EXPECT_EQ(read(handle("sys.dev.d1.state")).value, 3U);  // RUNNING
    EXPECT_EQ(read(handle("sys.dev.d2.state")).value, 3U);
    EXPECT_TRUE(stops_cleanly());
}

// D-237 at a reload (the committee on PR 295, SCADA S1): the hand-over
// carries a pending room sized for the new configuration. Without it, the
// worker kept the room of the old one, and its first STRING write after
// the reload ended the process.

// Point `s` of d1, a STRING of 2 bytes at holding register 2, which the
// simulator holds as "AB"; `s2` at register 3, "CD".
constexpr std::string_view TEXT_POINT =
    "          - { name: s, address: { table: holding, register: 2, type: "
    "string, length: 2 } }\n";
constexpr std::string_view TEXT_POINT_2 =
    "          - { name: s2, address: { table: holding, register: 3, type: "
    "string, length: 2 } }\n";
constexpr std::string_view TEXT_AB = "16706";  // 0x4142
constexpr std::string_view TEXT_CD = "17220";  // 0x4344

class ReloadedStrings : public LiveReload {
protected:
    // The driver runs `first`, then reloads live onto `second` (another
    // poll timeout, so the plan is the same connection's).
    ::testing::AssertionResult reloads(const std::string& first,
                                       const std::string& second,
                                       std::vector<std::string> extra = {}) {
        start_tagd({{.name = "c1",
                     .tags = {"d1.p"},
                     .typed_tags = {{"d1.s", "string"}, {"d1.s2", "string"}}}});
        add_version(1, ID_A, generation_hash(), first);
        set_active(1);
        if (!launch(std::move(extra),
                    {"--set", "1", "3", "2", std::string(TEXT_AB), "--set", "1",
                     "3", "3", std::string(TEXT_CD)}) ||
            !logs(driver(), R"(MESSAGE_ID="driver-running")")) {
            return ::testing::AssertionFailure() << "not running";
        }
        add_version(2, ID_B, generation_hash(), second);
        set_active(2);
        return logs(driver(), R"(MESSAGE_ID="driver-reload-applied")");
    }

    // The STRING tag `name` is written after now, GOOD with `text`.
    ::testing::AssertionResult written_after_now(const std::string& name,
                                                 std::string_view text) {
        const std::int64_t now =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                SteadyClock::now().time_since_epoch())
                .count();
        observe();
        const std::uint32_t tag = handle(name);
        if (!eventually(tag, [&](const scada_value& value) {
                return value.update_mono_ns > now;
            })) {
            return ::testing::AssertionFailure()
                   << name << " not written: " << driver().err();
        }
        std::uint8_t quality = SCADA_QUALITY_BAD;
        const std::string found = read_text(tag, quality);
        if (found != text || quality != SCADA_QUALITY_GOOD) {
            return ::testing::AssertionFailure()
                   << name << " reads \"" << found << "\" quality "
                   << int{quality} << " flags " << read(tag).quality_flags;
        }
        return ::testing::AssertionSuccess();
    }
};

TEST_F(ReloadedStrings, AReloadThatKeepsAStringPointGoesOnWritingIt) {
    const std::string points = std::string(ONE_POINT) + std::string(TEXT_POINT);
    ASSERT_TRUE(reloads(one_device(points),
                        one_device(points, "        timeout: 2s\n")));
    EXPECT_TRUE(written_after_now("d1.s", "AB"));
    EXPECT_TRUE(written_after_now("d1.s", "AB"));  // and the step after
    EXPECT_TRUE(stops_cleanly());
}

// The hand-over at a step whose STRING writes are still pending, every
// time (--offer-with-strings-pending): the worker writes them while the
// old engine, whose texts they view, is alive, then rebinds. Without
// `write_pending` in Worker::adopt the rebind ends the process, and the
// reload is never applied (D-238; the C++ review of PR 295).
TEST_F(ReloadedStrings, AHandOverWithAStringWritePendingWritesItFirst) {
    const std::string points = std::string(ONE_POINT) + std::string(TEXT_POINT);
    ASSERT_TRUE(reloads(one_device(points),
                        one_device(points, "        timeout: 2s\n"),
                        {"--offer-with-strings-pending"}))
        << driver().err();
    EXPECT_TRUE(written_after_now("d1.s", "AB"));
    EXPECT_TRUE(stops_cleanly());
}

// A live reload cannot add a STRING point (reload_plan refuses an added
// point or a changed tag type), so the room grows only with the largest
// delivery: one value per request, then all three points in one, a room
// of 2 + 1 then 2 + 3.
TEST_F(ReloadedStrings, AReloadThatGrowsTheLargestDeliveryWritesEveryString) {
    const std::string points = std::string(ONE_POINT) +
                               std::string(TEXT_POINT) +
                               std::string(TEXT_POINT_2);
    ASSERT_TRUE(
        reloads(one_device(points, "        max_values_per_request: 1\n"),
                one_device(points)));
    EXPECT_TRUE(written_after_now("d1.s", "AB"));
    EXPECT_TRUE(written_after_now("d1.s2", "CD"));
    EXPECT_TRUE(stops_cleanly());
}

// Waits until `sim` took `accepts` connections.
::testing::AssertionResult took(ChildProcess& sim, std::size_t accepts) {
    if (sim.wait_for_output(
            [&](std::string_view out) {
                return count_of(out, "accepted") >= accepts;
            },
            WAIT_LIMIT)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "fewer than " << accepts
           << " accepts within WAIT_LIMIT: " << sim.out();
}

class GenerationChange : public StoreStart {
protected:
    // The tags of generation `number`: d1.p and d1.level, then one more
    // per generation after the first.
    static std::vector<ChannelTags> tags_of(std::size_t number) {
        ChannelTags channel{.name = "c1", .tags = {"d1.p", "d1.level"}};
        for (std::size_t more = 1; more < number; ++more) {
            channel.tags.push_back("d1.extra" + std::to_string(more));
        }
        return {channel};
    }

    // Generation `number`: its tag set, its version with `yaml` made
    // `active`, then scada-tagd started again on it.
    void change_to(std::size_t number, const std::string& yaml,
                   const std::vector<std::string>& sources = {},
                   const std::string& limit = "5s") {
        prepare_tag_set(tags_of(number));
        add_version(number, number == 2 ? ID_B : id_of(number),
                    generation_hash(), yaml, sources, limit);
        set_active(number);
        restart_tagd();
    }

    // A `config_id` for versions past the second.
    static std::string id_of(std::size_t number) {
        constexpr std::size_t ID_DIGITS = 64;
        constexpr std::size_t DECIMAL = 10;
        // Not a braced list: that would be a string of two characters.
        std::string config_id(ID_DIGITS,
                              static_cast<char>('0' + (number % DECIMAL)));
        return config_id;
    }

    // A requester of source `cmd` attached to the current generation,
    // `out1.mode` MANUAL; null, with a failure, if it cannot be had.
    std::unique_ptr<Requester> attach_requester() {
        std::unique_ptr<Requester> requester =
            Requester::attach(base().string(), {"cmd"});
        if (requester == nullptr ||
            !requester->write_int("out1.mode", MANUAL)) {
            ADD_FAILURE() << "no requester";
            return nullptr;
        }
        mode_written_ = SteadyClock::now();
        return requester;
    }

    // Generation 1 with `yaml` from the store, the requester attached
    // before the driver, the driver started with `extra` and the simulator
    // with `sim_extra`; once d1 runs, the requester. Null on a failure.
    std::unique_ptr<Requester> run_first(
        const std::string& yaml, const std::vector<std::string>& extra = {},
        const std::vector<std::string>& sim_extra = {},
        const std::string& limit = "5s") {
        with_requester({.sources = {"cmd"}, .tags = {{"out1.mode", "int64"}}});
        start_tagd(tags_of(1));
        add_version(1, ID_A, generation_hash(), yaml, {"cmd"}, limit);
        set_active(1);
        std::unique_ptr<Requester> requester = attach_requester();
        if (requester == nullptr || !launch(extra, sim_extra) ||
            !logs(driver(), R"(MESSAGE_ID="driver-running")")) {
            ADD_FAILURE() << "no driver";
            return nullptr;
        }
        observe();
        if (!device_runs()) {
            return nullptr;
        }
        return requester;
    }

    // d1 reads RUNNING in the observed generation (check 8 takes writes
    // only then).
    // The connection was not kept across the change, and opened again.
    ::testing::AssertionResult reopened() {
        if (has(driver().err(), "driver-connection-kept")) {
            return ::testing::AssertionFailure()
                   << "driver-connection-kept: " << driver().err();
        }
        return took(sim(), 2);
    }

    bool device_runs() {
        if (!eventually(handle("sys.dev.d1.state"),
                        [](const scada_value& value) {
                            return std::bit_cast<std::int64_t>(value.value) ==
                                   DEVICE_RUNNING;
                        })) {
            ADD_FAILURE() << "d1 did not run: " << driver().err();
            return false;
        }
        return true;
    }

    // `yaml` with its channel disabled as version 2, then as it is as
    // version 3, each applied through the detach (D-222).
    ::testing::AssertionResult disabled_then_enabled(const std::string& yaml) {
        add_version(2, ID_B, generation_hash(),
                    with_channel_key(yaml, "enabled", "false"), {"cmd"});
        set_active(2);
        if (const ::testing::AssertionResult first =
                logs_times(R"(FALLBACK="1")", 1);
            !first) {
            return first;
        }
        add_version(3, id_of(3), generation_hash(), yaml, {"cmd"});
        set_active(3);
        return logs_times(R"(FALLBACK="1")", 2);
    }

    // The driver has logged `line` `times` times.
    ::testing::AssertionResult logs_times(std::string_view line,
                                          std::size_t times) {
        if (driver().wait_for_error(
                [&](std::string_view err) {
                    return count_of(err, line) >= times;
                },
                WAIT_LIMIT)) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << "fewer than " << times << " "
                                             << line << ": " << driver().err();
    }

    // A SELECT of `requester` answered OK, then the driver's `times`th log
    // of a selection of out1 ended by its timeout (#324).
    ::testing::AssertionResult selection_times_out(Requester& requester,
                                                   std::size_t times) {
        if (!selected(requester).has_value()) {
            return ::testing::AssertionFailure() << "no selection";
        }
        return logs_times(R"(MESSAGE_ID="driver-selection-ended" )"
                          R"(OUTPUT="out1" REASON="timeout")",
                          times);
    }

    // The `write` lines of the simulator: the writes that reached d1.
    std::size_t writes() { return count_of(sim().out(), "write "); }

    // The new generation's `config_id` is that of version `number`, with
    // `config_state` `state`.
    ::testing::AssertionResult reports(std::uint64_t id_tag,
                                       std::uint64_t state) {
        if (!eventually(handle("sys.proc.drv-test.config_state"),
                        [state](const scada_value& value) {
                            return value.value == state;
                        })) {
            // The last pair read and the driver's log (#379): a state stuck
            // at 0 is a change that never finished, 2 one that was refused.
            const std::string err = driver().err();
            constexpr std::size_t LOG_TAIL = 4096;
            return ::testing::AssertionFailure()
                   << "no config_state " << state << " (last config_state "
                   << read(handle("sys.proc.drv-test.config_state")).value
                   << ", config_id "
                   << read(handle("sys.proc.drv-test.config_id")).value
                   << "); the driver's log ends: "
                   << err.substr(err.size() - std::min(err.size(), LOG_TAIL));
        }
        const std::uint64_t config_id =
            read(handle("sys.proc.drv-test.config_id")).value;
        if (config_id != id_tag) {
            return ::testing::AssertionFailure() << "config_id " << config_id;
        }
        return ::testing::AssertionSuccess();
    }

    // One write in flight, its answer held by the simulator.
    ::testing::AssertionResult held_write(Requester& requester) {
        if (requester.post(
                0, direct(requester.handle("d1.level"), IN_FLIGHT_VALUE),
                LONG_LIFETIME) != SCADA_OK ||
            !prints(sim(), "held 1")) {
            return ::testing::AssertionFailure() << "no write in flight";
        }
        return ::testing::AssertionSuccess();
    }

    // One write in flight (its answer held by the simulator), one taken
    // and not started behind it, then the takes stopped by `gate` and one
    // request queued.
    ::testing::AssertionResult three_requests(Requester& requester,
                                              const fs::path& gate) {
        const std::uint32_t target = requester.handle("d1.level");
        if (requester.post(0, direct(target, IN_FLIGHT_VALUE), LONG_LIFETIME) !=
                SCADA_OK ||
            !prints(sim(), "held 1")) {
            return ::testing::AssertionFailure() << "no write in flight";
        }
        // The request after the second, refused at once (d1.p is no
        // output's target), says the second was taken.
        if (requester.post(0, direct(target, NOT_STARTED_VALUE),
                           LONG_LIFETIME) != SCADA_OK ||
            requester.post(0, direct(requester.handle("d1.p"), 1),
                           LONG_LIFETIME) != SCADA_OK) {
            return ::testing::AssertionFailure() << "not posted";
        }
        const scada_write_result refused =
            requester.result(0).value_or(scada_write_result{});
        if (refused.status != SCADA_RESULT_REJECTED) {
            return ::testing::AssertionFailure() << "no refusal";
        }
        std::ofstream(gate).put('\n');
        if (requester.post(0, direct(target, QUEUED_VALUE), LONG_LIFETIME) !=
            SCADA_OK) {
            return ::testing::AssertionFailure() << "the third not posted";
        }
        return ::testing::AssertionSuccess();
    }

    // The next two results are ABORTED: one the worker's NOT_STARTED, the
    // other the library's. Without a retirement (a reload through the
    // detach, D-222) the library drains nothing: both are the command
    // thread's NOT_STARTED.
    static ::testing::AssertionResult two_aborted(Requester& requester,
                                                  bool retired = true) {
        const std::optional<scada_write_result> first = requester.result(0);
        const std::optional<scada_write_result> second = requester.result(0);
        if (!first.has_value() || !second.has_value()) {
            return ::testing::AssertionFailure() << "fewer than two results";
        }
        const int not_started = (first->protocol_error == NOT_STARTED ? 1 : 0) +
                                (second->protocol_error == NOT_STARTED ? 1 : 0);
        if (first->status != SCADA_RESULT_ABORTED ||
            second->status != SCADA_RESULT_ABORTED ||
            not_started != (retired ? 1 : 2)) {
            return ::testing::AssertionFailure()
                   << "status " << int{first->status} << " and "
                   << int{second->status} << ", protocol_error "
                   << first->protocol_error << " and " << second->protocol_error
                   << ", request_id " << first->request_id << " and "
                   << second->request_id;
        }
        return ::testing::AssertionSuccess();
    }

    // A requester attached to the new generation has no result.
    ::testing::AssertionResult nothing_answered_anew() {
        const std::unique_ptr<Requester> again = attach_requester();
        if (again == nullptr) {
            return ::testing::AssertionFailure() << "no requester";
        }
        if (again->result(0, NONE_WITHIN).has_value()) {
            return ::testing::AssertionFailure() << "a result in the new "
                                                    "generation";
        }
        return ::testing::AssertionSuccess();
    }

    // Check 5 (the source against the output's mode) answers NOT_AUTHORISED
    // with no reason while the driver reads `out1.mode` BAD with
    // OWNER_DOWN: the requester that writes it is a new process to the
    // driver after a change, and the driver's library maps its region at
    // its next look, at most once a second (TD 11.2). Any other refusal,
    // check 6's LOCAL_AUTHORITY included, is not this (#376).
    static bool mode_not_seen_yet(const scada_write_result& answer) {
        return answer.status == SCADA_RESULT_NOT_AUTHORISED &&
               answer.protocol_error == 0;
    }

    // Check 5's refusal is accepted only this long after attach_requester
    // wrote `out1.mode`: one look of the driver's library (at most 1 s, TD
    // 11.2), and about as much again for a sanitizer build on a loaded
    // machine. Measured under tsan with every core busy, 80 answers: the
    // first OK at 1.0 s on average, 1.09 s at worst. A refusal later than
    // this fails the test, so a driver that kept refusing commands after a
    // change would not pass (#376).
    static constexpr milliseconds MODE_SEEN_WITHIN{2000};

    // How long since attach_requester wrote `out1.mode`, in ms.
    [[nodiscard]] std::int64_t since_mode_written() const {
        return std::chrono::duration_cast<milliseconds>(SteadyClock::now() -
                                                        mode_written_)
            .count();
    }

    // Check 5 still refuses: within MODE_SEEN_WITHIN, true (ask again);
    // later, a failure, and false.
    [[nodiscard]] bool mode_may_be_unseen() const {
        if (SteadyClock::now() - mode_written_ <= MODE_SEEN_WITHIN) {
            return true;
        }
        ADD_FAILURE() << "check 5 still refused " << since_mode_written()
                      << " ms after out1.mode was written";
        return false;
    }

    // The SELECT of SELECTED_VALUE on d1.level answered OK: its id. Check
    // 5's refusal is asked again within MODE_SEEN_WITHIN of the mode's
    // write (#376); any other answer ends it.
    std::optional<std::uint64_t> selected(Requester& requester) const {
        scada_write_request select =
            direct(requester.handle("d1.level"), SELECTED_VALUE);
        select.operation = SCADA_OP_SELECT;
        for (;;) {
            if (requester.post(0, select, LONG_LIFETIME) != SCADA_OK) {
                return std::nullopt;
            }
            const std::optional<scada_write_result> result =
                requester.result(0);
            if (!result.has_value()) {
                return std::nullopt;
            }
            if (is(result, SCADA_RESULT_OK, 0)) {
                return result->request_id;
            }
            if (!mode_not_seen_yet(*result) || !mode_may_be_unseen()) {
                return std::nullopt;
            }
        }
    }

    // The OPERATE naming `selection` is refused NOT_SELECTED. Until the
    // driver sees the requester's tags another check may refuse it first:
    // check 5 within MODE_SEEN_WITHIN of the mode's write (#376), any other
    // as REJECTED within WAIT_LIMIT. It is never executed.
    ::testing::AssertionResult not_selected(Requester& again,
                                            std::uint64_t selection) const {
        scada_write_request named =
            direct(again.handle("d1.level"), SELECTED_VALUE);
        named.operation = SCADA_OP_OPERATE;
        named.select_request_id = selection;
        const auto until = SteadyClock::now() + WAIT_LIMIT;
        while (SteadyClock::now() < until) {
            const scada_write_result answer =
                post_and_answer(again, named).value_or(scada_write_result{});
            if (mode_not_seen_yet(answer)) {
                if (!mode_may_be_unseen()) {
                    return ::testing::AssertionFailure()
                           << "check 5 past MODE_SEEN_WITHIN";
                }
                continue;
            }
            if (answer.status != SCADA_RESULT_REJECTED) {
                return ::testing::AssertionFailure()
                       << "status " << int{answer.status};
            }
            if (answer.protocol_error == NOT_SELECTED) {
                return ::testing::AssertionSuccess();
            }
        }
        return ::testing::AssertionFailure() << "never NOT_SELECTED";
    }

    // While the write is held: the order not started and the queued request
    // answered ABORTED, one write only; then the write's answer, OK, before
    // the detach, and nothing more in the old generation. `begun` and
    // `ended` are the records of the change: a generation change's, or a
    // reload's through the detach (D-222).
    ::testing::AssertionResult answered_across(
        Requester& requester,
        std::string_view begun = R"(MESSAGE_ID="driver-generation-retiring")",
        std::string_view ended = R"(MESSAGE_ID="driver-generation-changed")",
        bool retired = true) {
        if (!logs(driver(), begun)) {
            return ::testing::AssertionFailure() << "no change";
        }
        if (::testing::AssertionResult aborted =
                two_aborted(requester, retired);
            !aborted) {
            // The driver's log says what answered each request (#456).
            return aborted << "\n" << driver().err();
        }
        if (writes() != 1U || !sim().send_signal(SIGUSR1)) {
            return ::testing::AssertionFailure() << sim().out();
        }
        if (const ::testing::AssertionResult done =
                is(requester.result(0), SCADA_RESULT_OK, 0);
            !done) {
            return done;
        }
        if (!logs(driver(), ended)) {
            return ::testing::AssertionFailure() << "the change did not end";
        }
        if (requester.result(0, NONE_WITHIN).has_value()) {
            return ::testing::AssertionFailure() << "a result after the "
                                                    "detach";
        }
        return ::testing::AssertionSuccess();
    }

    // #379: the change began and the drain answered what was queued, while
    // `stop_gate` holds the workers' stop; then the held write's answer and
    // its result come, the gate goes, and the change ends.
    ::testing::AssertionResult answered_during_drain(
        Requester& requester, const fs::path& stop_gate) {
        if (!logs(driver(), R"(MESSAGE_ID="driver-generation-retiring")")) {
            return ::testing::AssertionFailure() << "no change";
        }
        if (::testing::AssertionResult aborted = two_aborted(requester);
            !aborted) {
            // The driver's log says what answered each request (#456).
            return aborted << "\n" << driver().err();
        }
        if (!sim().send_signal(SIGUSR1)) {
            return ::testing::AssertionFailure() << sim().out();
        }
        if (const ::testing::AssertionResult done =
                is(requester.result(0), SCADA_RESULT_OK, 0);
            !done) {
            return done;
        }
        fs::remove(stop_gate);
        if (!logs(driver(), R"(MESSAGE_ID="driver-generation-changed")")) {
            return ::testing::AssertionFailure() << "the change did not end";
        }
        return ::testing::AssertionSuccess();
    }

    // #379: the change began, and the drain, held by `drain_gate`, answered
    // what was queued; the held write's answer comes while the main thread
    // still waits for the drain, until that wait's bound passes
    // (driver-commands-stop-late: the worker read the answer long before);
    // then the gate goes and the change ends.
    ::testing::AssertionResult answered_inside_the_drain(
        Requester& requester, const fs::path& drain_gate) {
        if (!logs(driver(), R"(MESSAGE_ID="driver-generation-retiring")")) {
            return ::testing::AssertionFailure() << "no change";
        }
        if (::testing::AssertionResult aborted = two_aborted(requester);
            !aborted) {
            // The driver's log says what answered each request (#456).
            return aborted << "\n" << driver().err();
        }
        if (!sim().send_signal(SIGUSR1) ||
            !logs(driver(), R"(MESSAGE_ID="driver-commands-stop-late")")) {
            return ::testing::AssertionFailure() << driver().err();
        }
        fs::remove(drain_gate);
        if (const ::testing::AssertionResult done =
                is(requester.result(0), SCADA_RESULT_OK, 0);
            !done) {
            return done;
        }
        if (!logs(driver(), R"(MESSAGE_ID="driver-generation-changed")")) {
            return ::testing::AssertionFailure() << "the change did not end";
        }
        return ::testing::AssertionSuccess();
    }

    // The late test's records: one RETIRING, one late WARNING naming out1,
    // and DURATION_MS from the first RETIRING, past the limit.
    ::testing::AssertionResult late_once() {
        const std::string& err = driver().err();
        const std::vector<std::int64_t> took =
            fields_of(err, "driver-generation-changed", "DURATION_MS");
        if (count_of(err, "driver-generation-retiring") != 1U ||
            count_of(err, "driver-generation-change-late\"") != 1U ||
            !has(err, R"(OUTPUT="out1")") || took.size() != 1U ||
            took.front() < LATE_LIMIT_MS) {
            return ::testing::AssertionFailure() << err;
        }
        return ::testing::AssertionSuccess();
    }

    // The new generation runs version 2, with no stale outcome counted.
    ::testing::AssertionResult runs_anew() {
        observe();
        if (const ::testing::AssertionResult applied =
                reports(ID_B_TAG, APPLIED);
            !applied) {
            return applied;
        }
        const std::uint64_t stale =
            read(handle("sys.proc.drv-test.stale_outcomes")).value;
        if (stale != 0) {
            return ::testing::AssertionFailure() << stale << " stale outcomes";
        }
        return ::testing::AssertionSuccess();
    }

    // runs_anew() and reopened(), both checked; a failure names the half
    // that failed and keeps its message (#379).
    ::testing::AssertionResult runs_anew_and_reopened() {
        const ::testing::AssertionResult anew = runs_anew();
        const ::testing::AssertionResult again = reopened();
        if (anew && again) {
            return ::testing::AssertionSuccess();
        }
        ::testing::AssertionResult failure = ::testing::AssertionFailure();
        if (!anew) {
            failure << "runs_anew: " << anew.message() << '\n';
        }
        if (!again) {
            failure << "reopened: " << again.message();
        }
        return failure;
    }

    // `changes` records of `driver-generation-changed`, each with the same
    // LOG_QUEUES, above 0.
    ::testing::AssertionResult queues_flat(std::size_t changes) {
        const std::vector<std::int64_t> queues = fields_of(
            driver().err(), "driver-generation-changed", "LOG_QUEUES");
        if (queues.size() != changes || queues.front() <= 0 ||
            static_cast<std::size_t>(std::count(queues.begin(), queues.end(),
                                                queues.front())) != changes) {
            return ::testing::AssertionFailure() << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // `driver-config-released` came before the `nth` record holding
    // `line` (B1: nothing of the generation left is held from there).
    ::testing::AssertionResult released_before(std::string_view line,
                                               std::size_t nth) {
        if (!logs(driver(), R"(MESSAGE_ID="driver-config-released")") ||
            !logs_times(line, nth)) {
            return ::testing::AssertionFailure() << driver().err();
        }
        const std::string& err = driver().err();
        std::size_t place = 0;
        for (std::size_t seen = 0; seen < nth; ++seen) {
            place = err.find(line, seen == 0 ? 0 : place + 1);
        }
        if (err.find("driver-config-released") > place) {
            return ::testing::AssertionFailure()
                   << "released after it: " << err;
        }
        return ::testing::AssertionSuccess();
    }

    // Generation 1 of output_yaml() running from the store.
    ::testing::AssertionResult runs_first_plain() {
        start_tagd(tags_of(1));
        add_version(1, ID_A, generation_hash(), output_yaml());
        set_active(1);
        if (!launch() || !logs(driver(), R"(MESSAGE_ID="driver-running")")) {
            return ::testing::AssertionFailure() << "no driver";
        }
        return ::testing::AssertionSuccess();
    }

    // scada-tagd started again on the same tag set, with the current
    // generation's directory given a mode it does not reuse (TD 3.1,
    // 11.1): a new generation of the same `config_hash`.
    void same_hash_generation() {
        const fs::path generation = fs::canonical(base() / "current");
        fs::permissions(generation, fs::perms::owner_all);
        restart_tagd();
    }

    // The change to generation `number` ends, with the command thread
    // running again and the driver's threads `threads`.
    ::testing::AssertionResult changes_keeping(std::size_t number,
                                               std::size_t threads) {
        change_to(number, output_yaml(), {"cmd"});
        if (!logs_times(R"(MESSAGE_ID="driver-generation-changed")",
                        number - 1) ||
            !logs_times(R"(MESSAGE_ID="driver-commands-running")", number)) {
            return ::testing::AssertionFailure() << driver().err();
        }
        const std::size_t now = threads_of(driver().pid());
        if (now != threads) {
            return ::testing::AssertionFailure()
                   << now << " threads, not " << threads;
        }
        return ::testing::AssertionSuccess();
    }

    // Generation `number`'s tags with d1.p retained (D-266).
    static std::vector<ChannelTags> retained_tags_of(std::size_t number) {
        std::vector<ChannelTags> tags = tags_of(number);
        tags.front().retain = true;
        return tags;
    }

    // The driver runs generation 1 with d1.p retained and good.
    ::testing::AssertionResult runs_retained() {
        start_tagd(retained_tags_of(1));
        add_version(1, ID_A, generation_hash(), output_yaml());
        set_active(1);
        if (!launch() || !logs(driver(), R"(MESSAGE_ID="driver-running")")) {
            return ::testing::AssertionFailure() << driver().err();
        }
        observe();
        if (!eventually(handle("d1.p"), [](const scada_value& value) {
                return good_with(value, SIM_VALUE);
            })) {
            return ::testing::AssertionFailure() << "d1.p is not good";
        }
        return ::testing::AssertionSuccess();
    }

private:
    // When attach_requester last wrote `out1.mode` MANUAL (#376).
    SteadyClock::time_point mode_written_;
};

// --- The live reload's commands (DI 12, conformance test 31; D-217, D-218)

// A live reload of generation 1 (same tag set, another `config_id`): its
// own suite, beside GenerationChange whose helpers it uses.
std::string slow_output_yaml();

class LiveReloadCommands : public GenerationChange {
protected:
    // Version 1 of slow_output_yaml() running with a write held in flight
    // at the device, then version 2, its channel disabled, made active:
    // true once the reload goes through the detach (driver-reload-fallback),
    // the held write keeping the workers from stopping.
    // `extra`: more driver arguments; with `--reload-fallback-bytes 1` among
    // them, version 2 changes only a channel key and the memory bound takes
    // the reload through the detach instead.
    ::testing::AssertionResult detaching_with_a_held_write(
        std::unique_ptr<Requester>& requester,
        const std::vector<std::string>& extra = {}) {
        requester =
            run_first(slow_output_yaml(), extra, {"--hold-writes", "1"});
        if (requester == nullptr) {
            return ::testing::AssertionFailure() << "no requester or driver";
        }
        if (const ::testing::AssertionResult held = held_write(*requester);
            !held) {
            return held;
        }
        const bool by_memory =
            std::find(extra.begin(), extra.end(), "--reload-fallback-bytes") !=
            extra.end();
        add_version(2, ID_B, generation_hash(),
                    with_channel_key(slow_output_yaml(),
                                     by_memory ? "connect_timeout" : "enabled",
                                     by_memory ? "6s" : "false"),
                    {"cmd"});
        set_active(2);
        return logs(driver(), R"(MESSAGE_ID="driver-reload-fallback")");
    }

    // The driver ends on version 3: its `config_id`, then a clean stop.
    ::testing::AssertionResult runs_version_3() {
        observe();
        if (!eventually(handle("sys.proc.drv-test.config_id"),
                        [](const scada_value& value) {
                            return value.value == ID_3_TAG;
                        })) {
            return ::testing::AssertionFailure() << driver().err();
        }
        return stops_cleanly();
    }

    // Version `number` of `yaml` under the running tag set, made active;
    // true once the driver logged it applied: one `driver-reload-applied`
    // more than before, so that a second reload waits for its own.
    ::testing::AssertionResult reload_to(std::size_t number,
                                         const std::string& yaml) {
        constexpr std::string_view RELOAD_APPLIED =
            R"(MESSAGE_ID="driver-reload-applied")";
        const std::size_t before = count_of(driver().err(), RELOAD_APPLIED);
        add_version(number, number == 2 ? ID_B : id_of(number),
                    generation_hash(), yaml, {"cmd"});
        set_active(number);
        if (!driver().wait_for_error(
                [&](std::string_view err) {
                    return count_of(err, RELOAD_APPLIED) > before;
                },
                WAIT_LIMIT)) {
            return ::testing::AssertionFailure() << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // Generation 1 of an sbo output_yaml() running, the requester in
    // `requester`, and the id of its SELECT answered OK; nothing (with a
    // failure) if any of it did not happen.
    std::optional<std::uint64_t> selected_at_start(
        std::unique_ptr<Requester>& requester) {
        requester = run_first(output_yaml(", sbo: true"));
        if (requester == nullptr) {
            ADD_FAILURE() << "no requester or driver";
            return std::nullopt;
        }
        std::optional<std::uint64_t> selection = selected(*requester);
        if (!selection.has_value()) {
            ADD_FAILURE() << "no selection";
        }
        return selection;
    }

    // The OPERATE naming `selection`, answered.
    static std::optional<scada_write_result> operate(Requester& requester,
                                                     std::uint64_t selection) {
        scada_write_request named =
            direct(requester.handle("d1.level"), SELECTED_VALUE);
        named.operation = SCADA_OP_OPERATE;
        named.select_request_id = selection;
        return post_and_answer(requester, named);
    }

    // A SELECT of d1.level is refused REJECTED NOT_SUPPORTED (D-258).
    static ::testing::AssertionResult select_refused(Requester& requester) {
        scada_write_request select =
            direct(requester.handle("d1.level"), SELECTED_VALUE);
        select.operation = SCADA_OP_SELECT;
        return rejected_not_supported(post_and_answer(requester, select));
    }

    // A SELECT of d1.level answered OK, its OPERATE answered OK, and the
    // simulator saw a write.
    ::testing::AssertionResult selects_and_operates(Requester& requester) {
        const std::optional<std::uint64_t> selection = selected(requester);
        if (!selection.has_value()) {
            return ::testing::AssertionFailure()
                   << "no selection: " << driver().err();
        }
        if (const ::testing::AssertionResult done =
                is(operate(requester, *selection), SCADA_RESULT_OK, 0);
            !done) {
            return done;
        }
        return prints(sim(), "write ");
    }
};

// A selection on an output the reload leaves alone is kept: its OPERATE
// passes and is written once.
TEST_F(LiveReloadCommands, AKeptOutputsSelectionIsOperatedAfterTheReload) {
    std::unique_ptr<Requester> requester;
    const std::optional<std::uint64_t> selection = selected_at_start(requester);
    if (!selection.has_value()) {
        return;
    }
    ASSERT_TRUE(reload_to(2, output_yaml(", sbo: true")));
    EXPECT_TRUE(is(operate(*requester, selection.value()), SCADA_RESULT_OK, 0));
    EXPECT_TRUE(prints(sim(), "write "));
    EXPECT_EQ(count_of(sim().out(), "accepted"), 1U) << sim().out();
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 1U) << sim().out();
}

// A selection whose output's own row changes ends at the swap: its
// OPERATE is refused NOT_SELECTED and nothing is written.
TEST_F(LiveReloadCommands, AnEndedOutputsSelectionCannotBeOperated) {
    std::unique_ptr<Requester> requester;
    const std::optional<std::uint64_t> selection = selected_at_start(requester);
    if (!selection.has_value()) {
        return;
    }
    ASSERT_TRUE(reload_to(2, output_yaml(", sbo: true, select_timeout: 20s")));
    EXPECT_TRUE(is(operate(*requester, selection.value()),
                   SCADA_RESULT_REJECTED, NOT_SELECTED));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 0U) << sim().out();
}

// --- An output its protocol cannot write yet (DI 8.2 check 3, 0.15;
// D-258). Review by a person: command handling. scada-drv-test
// --held-from 2 holds every output whose target starts at register 2 or
// later: out1 on d1.level (register 2).

// The reason NOTHING_TO_CANCEL of a result (DI 9.4: the reason in the upper
// 16 bits).
constexpr std::int32_t NOTHING_TO_CANCEL = 2 << 16;

// output_yaml() with d1.level on register `level`, out1 on it.
std::string output_yaml_at(std::uint32_t level) {
    const std::string points =
        "          - { name: p, address: { table: holding, register: 1, "
        "type: uint16 } }\n"
        "          - { name: level, access: rw, storage: volatile, address: "
        "{ table: holding, register: " +
        std::to_string(level) + ", type: uint16 } }\n";
    return one_device(points) +
           "outputs:\n"
           "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d1.level, no_feedback: true, sbo: true }\n";
}

// The SELECT, an OPERATE and the DIRECT are refused REJECTED
// NOT_SUPPORTED with nothing sent; CANCEL follows its own rules (no
// selection: OK NOTHING_TO_CANCEL); READ_NOW is carried out; the start log
// names the output with the protocol's reason.
TEST_F(LiveReloadCommands,
       AnOutputItsProtocolHoldsRefusesEveryWriteButNotReadNow) {
    std::unique_ptr<Requester> requester =
        run_first(output_yaml_at(2), {"--held-from", "2"});
    ASSERT_NE(requester, nullptr);
    EXPECT_TRUE(has(driver().err(),
                    R"(MESSAGE_ID="driver-output-held" OUTPUT="out1" )"
                    R"(TARGET="d1.level" RULE="protocol")"))
        << driver().err();
    EXPECT_TRUE(
        has(driver().err(),
            R"(REASON="writes from this register on are not in this build")"));
    const std::uint32_t level = requester->handle("d1.level");
    scada_write_request request = direct(level, SELECTED_VALUE);
    request.operation = SCADA_OP_SELECT;
    EXPECT_TRUE(rejected_not_supported(post_and_answer(*requester, request)));
    request.operation = SCADA_OP_OPERATE;
    request.select_request_id = 1;
    EXPECT_TRUE(rejected_not_supported(post_and_answer(*requester, request)));
    request.operation = SCADA_OP_DIRECT;
    request.select_request_id = 0;
    request.source = SCADA_SOURCE_AUTO;
    request.user_id = 0;
    EXPECT_TRUE(rejected_not_supported(post_and_answer(*requester, request)));
    // CANCEL and READ_NOW carry no value.
    request = direct(level, 0);
    request.value_type = 0;
    request.operation = SCADA_OP_CANCEL;
    request.select_request_id = 1;
    EXPECT_TRUE(is(post_and_answer(*requester, request), SCADA_RESULT_OK,
                   NOTHING_TO_CANCEL));
    request.operation = SCADA_OP_READ_NOW;
    request.select_request_id = 0;
    EXPECT_TRUE(is(post_and_answer(*requester, request), SCADA_RESULT_OK, 0));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 0U) << sim().out();
}

// The hold follows the output's keys across live reloads: out1 is held on
// register 2, takes a SELECT and its OPERATE once moved to register 0 (and
// is written once), and is held again back on register 2, with nothing
// more written.
TEST_F(LiveReloadCommands, AReloadKeepsTheProtocolsHoldOnlyWhileItApplies) {
    std::unique_ptr<Requester> requester =
        run_first(output_yaml_at(2), {"--held-from", "2"});
    ASSERT_NE(requester, nullptr);
    EXPECT_TRUE(select_refused(*requester));
    // The point's register is on the device's reset row: d1 starts again,
    // and check 8 takes writes once it runs.
    ASSERT_TRUE(reload_to(2, output_yaml_at(0)));
    ASSERT_TRUE(device_runs());
    EXPECT_TRUE(selects_and_operates(*requester));
    ASSERT_TRUE(reload_to(3, output_yaml_at(2)));
    EXPECT_TRUE(select_refused(*requester));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 1U) << sim().out();
}

// A channel key on the reconnect row (here `max_pending_writes`) closes
// the connection and opens a new one: a second accept, and d1 runs again.
TEST_F(LiveReloadCommands, AReconnectRowOpensANewConnection) {
    ASSERT_TRUE(runs_first_plain());
    ASSERT_TRUE(prints(sim(), "accepted"));
    std::string yaml = output_yaml();
    const std::string tcp = "type: tcp }";
    yaml.replace(yaml.find(tcp), tcp.size(),
                 "type: tcp, max_pending_writes: 8 }");
    add_version(2, ID_B, generation_hash(), yaml);
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(has(driver().err(), R"(CHANNELS_RECONNECTED="1")"))
        << driver().err();
    // The old connection closed in order (a FIN, by the main thread;
    // D-218), then the engine's requests on the new one.
    EXPECT_TRUE(sim().wait_for_output(
        [](std::string_view out) {
            const std::string text(out);
            const std::size_t second =
                text.find("accepted", text.find("accepted") + 1);
            return second != std::string::npos &&
                   text.find("request ", second) != std::string::npos;
        },
        WAIT_LIMIT))
        << sim().out();
    const std::string out = sim().out();
    const std::size_t second = out.find("accepted", out.find("accepted") + 1);
    EXPECT_NE(out.find("peer closed"), std::string::npos) << out;
    EXPECT_LT(out.find("peer closed"), second) << out;
    observe();
    EXPECT_TRUE(device_runs());
    EXPECT_TRUE(reports(ID_B_TAG, APPLIED));
    EXPECT_TRUE(stops_cleanly());
}

// A device key on the reset row (here `on_mismatch`) starts the device
// again on the same connection: counted reset, one accept, and d1 runs.
TEST_F(LiveReloadCommands, AResetRowStartsTheDeviceAgainOnTheSameConnection) {
    ASSERT_TRUE(runs_first_plain());
    ASSERT_TRUE(prints(sim(), "accepted"));
    std::string yaml = output_yaml();
    const std::string unit = "        unit_id: 1\n";
    yaml.replace(yaml.find(unit), unit.size(),
                 unit + "        on_mismatch: warn\n");
    add_version(2, ID_B, generation_hash(), yaml);
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(has(driver().err(), R"(DEVICES_RESET="1")")) << driver().err();
    EXPECT_TRUE(has(driver().err(), R"(CHANNELS_RECONNECTED="0")"))
        << driver().err();
    observe();
    EXPECT_TRUE(device_runs());
    EXPECT_TRUE(reports(ID_B_TAG, APPLIED));
    EXPECT_EQ(count_of(sim().out(), "accepted"), 1U) << sim().out();
    EXPECT_TRUE(stops_cleanly());
}

// A stop while the workers hold off the hand-over: the command side is
// withdrawn, the stop ends with exit 0, and no stall is logged.
TEST_F(LiveReloadCommands, AStopDuringTheHandOverEndsCleanly) {
    start_tagd(tags_of(1));
    add_version(1, ID_A, generation_hash(), output_yaml());
    set_active(1);
    ASSERT_TRUE(launch({"--reload-ignore-offers"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(),
                output_yaml(", select_timeout: 20s"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-handing")"));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_FALSE(has(driver().err(), "driver-reload-stalled"))
        << driver().err();
}

// output_yaml() with a connect_timeout of 10 s: a stall limit of about
// 30 s, so that a hand-over held by a test outlasts a poll of the store.
std::string patient_yaml() {
    return with_channel_key(output_yaml(), "connect_timeout", "10s");
}

// D-292, the owner's ruling 2: the command thread refuses a reload while
// an earlier one is not taken back, or a stop or a generation change is
// in progress (D-217). That passes: state 0 while it waits, one
// `driver-load-retrying` naming it, and the retry applies the reload.
TEST_F(LiveReloadCommands, AReloadTheCommandThreadRefusesIsRetried) {
    const fs::path refusals = temp_dir() / "refusals";
    std::ofstream(refusals) << "1\n";
    const std::unique_ptr<Requester> requester = run_first(
        output_yaml(), {"--refuse-command-reloads", refusals.string()});
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    ASSERT_TRUE(reload_to(2, output_yaml()));
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, R"(MESSAGE_ID="driver-load-retrying")") &&
                has(err, R"(REASON="the command thread refused the reload")") &&
                has(err, R"(HELD_EPOCH="2")"))
        << err;
    observe();
    EXPECT_TRUE(reports(ID_B_TAG, APPLIED));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-refused")"));
    EXPECT_TRUE(stops_cleanly());
}

// The committee on PR 271: a newer active during a hand-over is not lost.
// It is not recorded while the hand-over runs, and is loaded once the
// reload is applied: the run ends on version 3, state 1.
TEST_F(LiveReloadCommands, ANewerActiveDuringTheHandOverIsLoadedAfterIt) {
    const fs::path gate = temp_dir() / "offers";
    std::ofstream(gate).put('\n');
    start_tagd(tags_of(1));
    add_version(1, ID_A, generation_hash(), patient_yaml());
    set_active(1);
    ASSERT_TRUE(launch({"--gate-offers", gate.string()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    add_version(2, ID_B, generation_hash(), patient_yaml());
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-handing")"));
    add_version(3, id_of(3), generation_hash(), patient_yaml());
    set_active(3);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-deferred")"));
    fs::remove(gate);
    ASSERT_TRUE(logs_times(R"(MESSAGE_ID="driver-reload-applied")", 2));
    observe();
    EXPECT_TRUE(reports(ID_3_TAG, APPLIED));
    EXPECT_TRUE(stops_cleanly());
}

// d08: the workers are offered the reload only once the command thread
// holds requests for it.
TEST_F(LiveReloadCommands, TheWorkersAreOfferedOnlyOnceTheCommandThreadHolds) {
    const std::unique_ptr<Requester> requester = run_first(output_yaml());
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    ASSERT_TRUE(reload_to(2, output_yaml()));
    EXPECT_TRUE(has(driver().err(), R"(HELD_EPOCH="2")")) << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// A stop once the worker took the reload over, before the command thread
// is released: the command side is withdrawn after the drain, and the run
// ends with exit 0 and no stall.
TEST_F(LiveReloadCommands, AStopAfterTheWorkerTookOverEndsCleanly) {
    const fs::path gate = temp_dir() / "release";
    std::ofstream(gate).put('\n');
    const std::unique_ptr<Requester> requester =
        run_first(output_yaml(), {"--gate-release", gate.string()});
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    add_version(2, ID_B, generation_hash(),
                output_yaml(", select_timeout: 20s"), {"cmd"});
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-handed")"));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_FALSE(has(driver().err(), "driver-reload-stalled"))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), "driver-stall")) << driver().err();
}

// The same with a generation change: the change completes, and the new
// generation runs its version.
TEST_F(LiveReloadCommands, AGenerationChangeAfterTheWorkerTookOverCompletes) {
    const fs::path gate = temp_dir() / "release";
    std::ofstream(gate).put('\n');
    const std::unique_ptr<Requester> requester =
        run_first(output_yaml(), {"--gate-release", gate.string()});
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    add_version(2, ID_B, generation_hash(),
                output_yaml(", select_timeout: 20s"), {"cmd"});
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-handed")"));
    change_to(3, output_yaml(), {"cmd"});
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    observe();
    EXPECT_TRUE(reports(ID_3_TAG, APPLIED));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_FALSE(has(driver().err(), "driver-stall")) << driver().err();
}

// The owner's (b) (D-222): a reload that disables the channel goes through
// the detach and reattach, which ends what a generation change ends: the
// write in flight completes once, the order not started and the queued
// request are answered ABORTED NOT_STARTED (the command thread's: no
// retirement, so the library drains nothing), and nothing is answered
// after.
TEST_F(LiveReloadCommands, AChannelDisabledAbortsWhatAGenerationChangeAborts) {
    const fs::path gate = temp_dir() / "gate";
    const std::unique_ptr<Requester> requester = run_first(
        output_yaml(), {"--gate-takes", gate.string()}, {"--hold-writes", "1"});
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    ASSERT_TRUE(three_requests(*requester, gate));
    add_version(2, ID_B, generation_hash(),
                with_channel_key(output_yaml(), "enabled", "false"), {"cmd"});
    set_active(2);
    ASSERT_TRUE(answered_across(*requester,
                                R"(MESSAGE_ID="driver-reload-fallback")",
                                R"(FALLBACK="1")", false));
    fs::remove(gate);
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 1U) << sim().out();
}

// The same, for a selection: disabled and enabled again by two reloads,
// each through the detach, the channel's selection made before is
// NOT_SELECTED, and nothing is written.
TEST_F(LiveReloadCommands, AChannelDisabledAndEnabledEndsItsSelection) {
    const std::unique_ptr<Requester> requester =
        run_first(output_yaml(", sbo: true"));
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    const std::optional<std::uint64_t> selection = selected(*requester);
    if (!selection.has_value()) {
        FAIL() << "no selection";
    }
    ASSERT_TRUE(disabled_then_enabled(output_yaml(", sbo: true")));
    observe();
    ASSERT_TRUE(device_runs());
    EXPECT_TRUE(not_selected(*requester, *selection));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 0U) << sim().out();
}

// output_yaml() with a 10 s write timeout: the stop's budget holds a write
// in flight long enough for a test to change `active` or the generation
// during a reload's detach.
std::string slow_output_yaml() {
    std::string yaml = output_yaml();
    const std::string unit = "        unit_id: 1\n";
    yaml.replace(yaml.find(unit), unit.size(), unit + "        timeout: 10s\n");
    return yaml;
}

// The committee on PR 274 (SCADA S1, C++ f03): a version activated during
// the detach of a reload through it does not drop the configuration kept
// for it. The driver comes up on v2 (the channel disabled), state 1, and
// then reloads v3 at its next look (TRIGGER="after-reload").
TEST_F(LiveReloadCommands, AVersionActivatedDuringTheDetachFollowsTheKeptOne) {
    std::unique_ptr<Requester> requester;
    ASSERT_TRUE(detaching_with_a_held_write(requester));
    add_version(3, id_of(3), generation_hash(), slow_output_yaml(), {"cmd"});
    set_active(3);
    ASSERT_TRUE(sim().send_signal(SIGUSR1));  // the write's answer
    ASSERT_TRUE(logs_times(R"(FALLBACK="1")", 2));
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, R"(CONFIG_ID=")" + std::string(ID_B) + R"(" )") &&
                has(err, R"(TRIGGER="after-reload")") &&
                !has(err, "driver-load-dropped"))
        << err;
    EXPECT_TRUE(runs_version_3());
}

// C++ f04: the generation changed during the detach: the kept
// configuration, of another tag set, is dropped and the new generation's
// version is loaded as usual, with no FALLBACK=1 record.
TEST_F(LiveReloadCommands, AGenerationChangedDuringTheDetachDropsTheKeptOne) {
    std::unique_ptr<Requester> requester;
    ASSERT_TRUE(detaching_with_a_held_write(requester));
    change_to(3, slow_output_yaml(), {"cmd"});
    ASSERT_TRUE(sim().send_signal(SIGUSR1));  // the write's answer
    ASSERT_TRUE(logs(driver(), R"(REASON="the generation changed")"));
    ASSERT_TRUE(logs_times(R"(MESSAGE_ID="driver-running")", 2));
    EXPECT_FALSE(has(driver().err(), R"(FALLBACK="1")")) << driver().err();
    EXPECT_TRUE(runs_version_3());
}

// The committee on PR 277 (SCADA S2): the generation changed during a
// memory fallback's detach. The reload ends as a generation change: the
// held file is released, so the new generation's load failing once (a
// load fault) is retried as any passing failure, never a recovery onto the
// old generation's configuration, and no FALLBACK=1 record.
TEST_F(LiveReloadCommands, AGenerationChangedDuringAMemoryFallbackDropsIt) {
    const fs::path faults = temp_dir() / "faults";
    std::unique_ptr<Requester> requester;
    ASSERT_TRUE(detaching_with_a_held_write(
        requester,
        {"--reload-fallback-bytes", "1", "--fault-loads", faults.string()}));
    change_to(3, slow_output_yaml(), {"cmd"});
    std::ofstream(faults) << "1\n";
    ASSERT_TRUE(sim().send_signal(SIGUSR1));  // the write's answer
    ASSERT_TRUE(logs(driver(), R"(REASON="the generation changed")"));
    ASSERT_TRUE(logs_times(R"(MESSAGE_ID="driver-running")", 2));
    const std::string err = driver().err();
    EXPECT_FALSE(has(err, R"(FALLBACK="1")")) << err;
    EXPECT_FALSE(has(err, "driver-reload-recovering")) << err;
    EXPECT_TRUE(runs_version_3());
}

// Check 8's refusal of a device that never answered, INITIALISING (DI 8.2).
// The engine answers a write sent to a silent device COMM_FAIL instead,
// and gives DEVICE_UNAVAILABLE only to a DEMOTED one.
constexpr std::int32_t DEVICE_UNAVAILABLE = 27 << 16;

// d1 (unit 1) and d2 (unit 2), each with its setpoint `p` the target of
// out1 and out2, polled every 10 s; d2 first when `swapped`. A silent
// device stays INITIALISING and is never DEMOTED (100 polls at 10 s are
// beyond any test's length), and the worker passes only for its polls and
// its system tags (each second): an idle worker.
std::string idle_pair(bool swapped) {
    const auto device = [](std::string_view name, std::string_view unit) {
        return "      - name: " + std::string(name) +
               "\n        unit_id: " + std::string(unit) +
               "\n        timeout: 100ms\n        retries: 0\n"
               "        demote_after: 100\n        points:\n"
               "          - { name: p, access: rw, storage: volatile, "
               "poll_group: slow, address: { table: holding, register: 1, "
               "type: uint16 } }\n";
    };
    return "channels:\n  - protocol: modbus\n    file: "
           "drivers/modbus/c1.yaml\n    channel: { name: c1, type: tcp, "
           "connect_timeout: 10s, poll_groups: { slow: { period: 10s, "
           "priority: 1 } } }\n    devices:\n" +
           (swapped ? device("d2", "2") + device("d1", "1")
                    : device("d1", "1") + device("d2", "2")) +
           "outputs:\n"
           "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d1.p, no_feedback: true }\n"
           "  - { name: out2, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d2.p, no_feedback: true }\n";
}

// True when a write of 1 to `target` is refused at check 8 for its device's
// state.
bool refused_at_check_8(Requester& requester, std::uint32_t target) {
    const std::optional<scada_write_result> result =
        post_and_answer(requester, direct(target, 1));
    return result.has_value() && result->status == SCADA_RESULT_REJECTED &&
           result->protocol_error == DEVICE_UNAVAILABLE;
}

// True once a write to `target` is refused at check 8, within WAIT_LIMIT.
bool refused_within(Requester& requester, std::uint32_t target) {
    const auto until = SteadyClock::now() + WAIT_LIMIT;
    bool refused = refused_at_check_8(requester, target);
    while (!refused && SteadyClock::now() < until) {
        refused = refused_at_check_8(requester, target);
    }
    return refused;
}

// The committee on PR 271 (SCADA S5, C++ w04): the device views are
// published by the new positions at the take-over. d1 runs and d2 does not;
// they swap places. Right after the reload, before an idle worker's next
// pass, a write to d2 is refused at check 8 (REJECTED DEVICE_UNAVAILABLE), not
// taken under d1's RUNNING, which the view at d2's new position held
// before the swap: taken, it would be sent and answered COMM_FAIL.
TEST_F(LiveReloadCommands, AFailedDeviceMovedIntoARunningOnesSlotIsRefused) {
    with_requester({.sources = {"cmd"},
                    .tags = {{"out1.mode", "int64"}, {"out2.mode", "int64"}}});
    start_tagd({{.name = "c1", .tags = {"d1.p", "d2.p"}}});
    add_version(1, ID_A, generation_hash(), idle_pair(false), {"cmd"});
    set_active(1);
    std::unique_ptr<Requester> requester =
        Requester::attach(base().string(), {"cmd"});
    ASSERT_TRUE(requester != nullptr &&
                requester->write_int("out1.mode", MANUAL) &&
                requester->write_int("out2.mode", MANUAL));
    ASSERT_TRUE(launch({}, {"--silent", "2"}) &&
                logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    const std::uint32_t target = requester->handle("d2.p");
    // d2 is down first: its write refused at check 8.
    ASSERT_TRUE(refused_within(*requester, target)) << driver().err();
    // d1 runs: its slot, d2's after the swap, holds RUNNING.
    ASSERT_TRUE(device_runs());
    ASSERT_TRUE(reload_to(2, idle_pair(true)));
    EXPECT_TRUE(refused_at_check_8(*requester, target));
    EXPECT_TRUE(stops_cleanly());
}

// The reload's performance on the reference load (reference 15.2; the
// lead's Q3 on slice 10, D-223): 50,000 points over 10 channels, each
// channel's 30 devices on a simulator of their own. A version whose only
// change is the `normal` poll group's period is reloaded live; the time
// from the rename of `active` to `config_state` 1 with the new `config_id`
// is held to 2 s. A suite of its own, labelled perf (CMakeLists.txt).
class ReferenceReload : public StoreStart {
protected:
    // The 10 simulators, then scada-drv-test --store with each channel at
    // its simulator; false if any did not start.
    bool launch_reference() {
        namespace ref = reference;
        std::vector<std::string> args{"--store", store().string()};
        for (std::size_t channel = 0; channel < ref::CHANNELS; ++channel) {
            std::optional<ChildProcess> sim = start_sim(ref::sim_args());
            if (!sim.has_value()) {
                return false;
            }
            args.insert(args.end(),
                        {"--endpoint", ref::channel_name(channel), "tcp",
                         "127.0.0.1", std::to_string(port_of(*sim))});
            sims_.push_back(std::move(*sim));
        }
        std::optional<ChildProcess> driver = start_driver(args);
        if (!driver.has_value()) {
            return false;
        }
        reference_driver_.emplace(std::move(*driver));
        return true;
    }

    ChildProcess& reference_driver() {
        if (!reference_driver_.has_value()) {
            std::abort();
        }
        return *reference_driver_;
    }

    // Version 2's `config_id` with state 1, seen within WAIT_LIMIT.
    ::testing::AssertionResult applied_b() {
        if (!eventually(handle("sys.proc.drv-test.config_id"),
                        [](const scada_value& value) {
                            return value.value == ID_B_TAG;
                        }) ||
            !eventually(handle("sys.proc.drv-test.config_state"),
                        [](const scada_value& value) {
                            return value.value == APPLIED;
                        })) {
            return ::testing::AssertionFailure() << reference_driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // Version 1 of the reference load from the store, running, the last
    // channel's last device answering.
    ::testing::AssertionResult runs_reference() {
        namespace ref = reference;
        with_requester({.sources = {"cmd"}, .tags = ref::output_tags()});
        start_tagd(ref::channels());
        add_version(1, ID_A, generation_hash(), ref::yaml("1s"), {"cmd"});
        set_active(1);
        if (!launch_reference() ||
            !logs(reference_driver(), R"(MESSAGE_ID="driver-running")")) {
            return ::testing::AssertionFailure() << "not running";
        }
        observe();
        if (!eventually(handle("c10d30.f19"), [](const scada_value& value) {
                return value.quality == SCADA_QUALITY_GOOD;
            })) {
            return ::testing::AssertionFailure() << reference_driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // The figures of the reload, for the log and the test's record.
    static void report_reference(const std::string& err, std::int64_t took_ms) {
        const auto field = [&](std::string_view key) {
            const std::vector<std::int64_t> values =
                fields_of(err, "driver-reload-applied", key);
            return values.empty() ? std::int64_t{-1} : values.front();
        };
        ::testing::Test::RecordProperty("reload_ms", std::to_string(took_ms));
        std::cout << "reference reload: rename to config_state 1 " << took_ms
                  << " ms; driver-reload-applied " << field("DURATION_MS")
                  << " ms (load " << field("LOAD_MS") << " ms, build aside "
                  << field("BUILD_MS") << " ms)\n";
    }

private:
    std::vector<ChildProcess> sims_;
    std::optional<ChildProcess> reference_driver_;
};

TEST_F(ReferenceReload, ALiveReloadOfTheReferenceLoadTakesUnderTwoSeconds) {
    namespace ref = reference;
    constexpr std::int64_t LIMIT_MS = 2'000;
    ASSERT_TRUE(runs_reference());
    add_version(2, ID_B, generation_hash(), ref::yaml("2s"), {"cmd"});
    const auto renamed = SteadyClock::now();
    set_active(2);
    ASSERT_TRUE(applied_b());
    const auto took_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             SteadyClock::now() - renamed)
                             .count();
    ASSERT_TRUE(
        logs(reference_driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    const std::string err = reference_driver().err();
    report_reference(err, took_ms);
    EXPECT_LE(took_ms, LIMIT_MS);
    EXPECT_TRUE(has(err, R"(TRIGGER="watch")")) << err;
    EXPECT_FALSE(has(err, R"(FALLBACK="1")")) << err;
    EXPECT_TRUE(end_with(reference_driver(), SIGTERM).has_value());
}

// Conformance test 30, the requests: one in flight, one taken and not
// started, one still queued when the generation retires. The queued one
// is answered ABORTED by the library, the one not started ABORTED
// NOT_STARTED, the write in flight executed once and answered OK before
// the detach; nothing is answered in the new generation, and nothing more
// reaches the device. The write outstanding at the stop closes its
// connection, which the new generation opens again (the lead's Q3; D-226).
TEST_F(GenerationChange, EachRequestIsAnsweredOnceAndNoneIsActedOnAfterIt) {
    const fs::path gate = temp_dir() / "gate";
    const std::unique_ptr<Requester> requester = run_first(
        output_yaml(), {"--gate-takes", gate.string()}, {"--hold-writes", "1"});
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    ASSERT_TRUE(three_requests(*requester, gate));
    change_to(2, output_yaml(), {"cmd"});
    ASSERT_TRUE(answered_across(*requester));
    fs::remove(gate);
    EXPECT_TRUE(nothing_answered_anew());
    EXPECT_TRUE(runs_anew_and_reopened());
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 1U) << sim().out();
}

// output_yaml() whose points are polled every 60 s: after the first poll,
// nothing but the test's write is exchanged during a test, so no poll's
// exchange is open when the workers stop (#379).
std::string quiet_output_yaml() {
    std::string yaml = output_yaml();
    const std::string channel = "    channel: { name: c1, type: tcp }\n";
    yaml.replace(yaml.find(channel), channel.size(),
                 "    channel: { name: c1, type: tcp, poll_groups: { normal: "
                 "{ period: 60s, priority: 2 } } }\n");
    return yaml;
}

// #379, D-226: a write in flight when the change began, answered after the
// drain (DI 9.2 steps 1 to 5) but before the workers were asked to stop
// (step 6), ended after the stop began: its connection is not kept.
// --gate-stop holds the workers' stop until the answer is in, which load
// alone did once in about 400 runs; the 60 s poll keeps a poll's exchange
// from closing the connection on its own.
TEST_F(GenerationChange, AWriteAnsweredDuringTheDrainClosesItsConnection) {
    const fs::path gate = temp_dir() / "gate";
    const fs::path stop_gate = temp_dir() / "stop-gate";
    std::ofstream(stop_gate).put('\n');
    const std::unique_ptr<Requester> requester = run_first(
        quiet_output_yaml(),
        {"--gate-takes", gate.string(), "--gate-stop", stop_gate.string()},
        {"--hold-writes", "1"});
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    ASSERT_TRUE(three_requests(*requester, gate));
    change_to(2, quiet_output_yaml(), {"cmd"});
    // The drain answers what was queued; the workers are not asked to stop
    // while the stop gate is there, and the held answer comes then.
    ASSERT_TRUE(answered_during_drain(*requester, stop_gate));
    fs::remove(gate);
    EXPECT_TRUE(reopened());
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 1U) << sim().out();
}

// #379, D-226: the same write answered during the drain itself, while the
// main thread waits in `begin_retire`: the workers were asked to keep
// their connections before the drain began, so the answer counts and the
// connection is not kept. --gate-drain holds the drain; the worker reads
// the answer long before the main thread's wait for the drain gives up.
TEST_F(GenerationChange, AWriteAnsweredInsideTheDrainClosesItsConnection) {
    const fs::path gate = temp_dir() / "gate";
    const fs::path drain_gate = temp_dir() / "drain-gate";
    std::ofstream(drain_gate).put('\n');
    const std::unique_ptr<Requester> requester = run_first(
        quiet_output_yaml(),
        {"--gate-takes", gate.string(), "--gate-drain", drain_gate.string()},
        {"--hold-writes", "1"});
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    ASSERT_TRUE(three_requests(*requester, gate));
    change_to(2, quiet_output_yaml(), {"cmd"});
    ASSERT_TRUE(answered_inside_the_drain(*requester, drain_gate));
    fs::remove(gate);
    EXPECT_TRUE(reopened());
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 1U) << sim().out();
}

// Conformance test 30, the selection: a SELECT of the old generation
// cannot be operated in the new one, where request ids start again and
// the old id names the new generation's first request.
TEST_F(GenerationChange, ASelectionOfTheOldGenerationCannotBeOperated) {
    const std::unique_ptr<Requester> requester =
        run_first(output_yaml(", sbo: true"));
    if (requester == nullptr) {
        FAIL() << "no requester or driver";
    }
    const std::optional<std::uint64_t> selection = selected(*requester);
    if (!selection.has_value()) {
        FAIL() << "no selection";
    }
    change_to(2, output_yaml(", sbo: true"), {"cmd"});
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    const std::unique_ptr<Requester> again = attach_requester();
    if (again == nullptr) {
        FAIL() << "no requester in the new generation";
    }
    observe();
    ASSERT_TRUE(device_runs());
    EXPECT_TRUE(not_selected(*again, *selection));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 0U) << sim().out();
}

// #324: the command thread's log queue, kept across the change (D-213),
// passes to the new command thread (D-260). A selection's end is logged by
// the command thread, before the change and after it; --park-at-starts
// keeps the old command thread's id taken at the start, so that the new
// command thread is certainly another thread. Without the hand-over its
// first push ended the process.
TEST_F(GenerationChange, TheNewCommandThreadLogsASelectionsEnd) {
    const std::string yaml = output_yaml(", sbo: true, select_timeout: 1s");
    const std::unique_ptr<Requester> requester =
        run_first(yaml, {"--park-at-starts"});
    ASSERT_NE(requester, nullptr) << "no requester or driver";
    // The old command thread's push.
    ASSERT_TRUE(selection_times_out(*requester, 1));
    change_to(2, yaml, {"cmd"});
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    const std::unique_ptr<Requester> again = attach_requester();
    ASSERT_NE(again, nullptr) << "no requester in the new generation";
    observe();
    ASSERT_TRUE(device_runs());
    // The new command thread's push.
    EXPECT_TRUE(selection_times_out(*again, 2));
    EXPECT_FALSE(has(driver().err(), "a second thread pushed"));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 0U) << sim().out();
}

// Conformance test 30, the tags: after the reattach every owned tag is
// BAD with NOT_INIT, never the old generation's GOOD value, until the
// first poll of the new configuration; the load is held to look.
TEST_F(GenerationChange, EveryTagIsNotInitAfterTheReattachUntilItsFirstPoll) {
    const HoldFifo hold(temp_dir() / "hold");
    start_tagd(tags_of(1));
    add_version(1, ID_A, generation_hash(), output_yaml());
    set_active(1);
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    ASSERT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    change_to(2, output_yaml());
    ASSERT_TRUE(logs_times(R"(MESSAGE_ID="driver-loading")", 2));
    observe();
    EXPECT_TRUE(eventually(handle("d1.p"), not_init));
    EXPECT_TRUE(not_init(read(handle("d1.level"))));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    EXPECT_TRUE(reports(ID_B_TAG, APPLIED));
    EXPECT_TRUE(stops_cleanly());
}

// The value of FIELD in the `index`th record of `err` that holds `line`
// (0 for the first), or an empty string.
std::string field_of_record(std::string_view err, std::string_view line,
                            std::size_t index, std::string_view field) {
    std::size_t found = 0;
    for (std::size_t seen = 0;; ++seen) {
        found = err.find(line, found);
        if (found == std::string_view::npos) {
            return {};
        }
        if (seen == index) {
            break;
        }
        found += line.size();
    }
    const std::size_t begin = err.rfind('\n', found);
    const std::size_t end = err.find('\n', found);
    const std::string_view record =
        err.substr(begin == std::string_view::npos ? 0 : begin + 1,
                   end == std::string_view::npos ? std::string_view::npos
                                                 : end - (begin + 1));
    const std::string key = std::string(field) + "=\"";
    const std::size_t value = record.find(key);
    if (value == std::string_view::npos) {
        return {};
    }
    const std::size_t from = value + key.size();
    const std::size_t stop = record.find('"', from);
    if (stop == std::string_view::npos) {
        return {};
    }
    return std::string(record.substr(from, stop - from));
}

// The records of a load that keeps failing (D-320).
constexpr std::string_view FAILING = R"(MESSAGE_ID="driver-load-failing")";
constexpr std::string_view FAILING_ENDED =
    R"(MESSAGE_ID="driver-load-failing-ended")";

// The records of `driver-load-failing` in `err` (the quote after the name
// leaves the ended ones out).
std::size_t failing_count(std::string_view err) {
    return count_of(err, FAILING);
}

// The first `driver-load-failing` record whose COUNT is `count`; true if
// it came within WAIT_LIMIT.
::testing::AssertionResult warns_with_count(ChildProcess& process,
                                            std::string_view count) {
    if (process.wait_for_error(
            [&](std::string_view err) {
                for (std::size_t index = 0;; ++index) {
                    const std::string seen =
                        field_of_record(err, FAILING, index, "COUNT");
                    if (seen.empty()) {
                        return false;
                    }
                    if (seen == count) {
                        return true;
                    }
                }
            },
            WAIT_LIMIT)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "no WARNING with COUNT " << count << " in: " << process.err();
}

// Every `driver-load-failing` record of `err` has FIRST_TIME_US `first`.
::testing::AssertionResult all_first_at(std::string_view err,
                                        const std::string& first) {
    for (std::size_t index = 0;; ++index) {
        const std::string seen =
            field_of_record(err, FAILING, index, "FIRST_TIME_US");
        if (seen.empty()) {
            return index > 0 ? ::testing::AssertionSuccess()
                             : ::testing::AssertionFailure() << "none";
        }
        if (seen != first) {
            return ::testing::AssertionFailure()
                   << "FIRST_TIME_US " << seen << ", not " << first;
        }
    }
}

// D-266: after each attach the driver logs what the attach did with its
// retained values. The first attach finds no file; the attach after a
// generation change restores the values of the generation left, none of
// them by a FINAL wait that ran out.
TEST_F(GenerationChange, EachAttachLogsTheRetainedValuesItRestored) {
    constexpr std::string_view RETAINED = R"(MESSAGE_ID="driver-retained")";
    ASSERT_TRUE(runs_retained());
    EXPECT_EQ(field_of_record(driver().err(), RETAINED, 0, "VALUES_RESTORED"),
              "0");
    prepare_tag_set(retained_tags_of(2));
    add_version(2, ID_B, generation_hash(), output_yaml());
    set_active(2);
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    ASSERT_TRUE(logs_times(RETAINED, 2));
    const std::string restored =
        field_of_record(driver().err(), RETAINED, 1, "VALUES_RESTORED");
    EXPECT_FALSE(restored.empty()) << driver().err();
    EXPECT_NE(restored, "0") << driver().err();
    EXPECT_EQ(
        field_of_record(driver().err(), RETAINED, 1, "FINAL_WAITS_EXPIRED"),
        "0");
    EXPECT_TRUE(stops_cleanly());
}

// A new generation whose configuration the compile refuses: `config_state`
// 2 with its `config_id`, the driver attached and waiting for a change,
// nothing written to the device.
TEST_F(GenerationChange, ARefusedNewGenerationIsReportedAndNothingRuns) {
    start_tagd(tags_of(1));
    add_version(1, ID_A, generation_hash(), output_yaml());
    set_active(1);
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    change_to(2, one_device("          - { name: p, address: { table: holding, "
                            "register: 1, bit: 16 } }\n"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    // The configuration left was released before the load (B1), and its
    // output, which no generation drives now, has its on_shutdown record.
    EXPECT_TRUE(released_before(R"(MESSAGE_ID="driver-loading")", 2));
    EXPECT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-output-removed")"));
    observe();
    EXPECT_TRUE(reports(ID_B_TAG, REFUSED));
    EXPECT_FALSE(
        has(driver().err(), R"(MESSAGE_ID="driver-generation-changed")"));
    EXPECT_TRUE(stops_cleanly());
    EXPECT_EQ(writes(), 0U);
}

// The lead's ruling on slice 9: a generation that retires again during a
// change keeps the time of the first RETIRING; past the limit (1 s here)
// the late change is logged once at WARNING, naming the hold output left
// held (Q2); the change's duration counts from the first RETIRING.
TEST_F(GenerationChange, ARetirementDuringTheChangeKeepsItsStartAndIsLate) {
    const HoldFifo hold(temp_dir() / "hold");
    start_tagd(tags_of(1));
    add_version(1, ID_A, generation_hash(), output_yaml(), {}, "1s");
    set_active(1);
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    ASSERT_TRUE(hold.release());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(
        has(driver().err(), R"(MESSAGE_ID="driver-late-change-not-acted")"));
    change_to(2, output_yaml());
    ASSERT_TRUE(logs_times(R"(MESSAGE_ID="driver-loading")", 2));
    change_to(3, output_yaml());
    ASSERT_TRUE(logs_times(R"(MESSAGE_ID="driver-reattach")", 2));
    ASSERT_TRUE(
        logs(driver(), R"(MESSAGE_ID="driver-generation-change-late")"));
    // The held load of version 2 is dropped; that of version 3 runs.
    ASSERT_TRUE(hold.release() &&
                logs(driver(), R"(MESSAGE_ID="driver-load-dropped")"));
    ASSERT_TRUE(hold.release() &&
                logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    EXPECT_TRUE(late_once());
    EXPECT_TRUE(stops_cleanly());
}

// The leftovers of the lead's ruling: five changes, and the driver's
// threads are as many after each as after the first; the command thread's
// log queue, like the workers', is made once (D-213).
TEST_F(GenerationChange, FiveChangesKeepTheThreadsAndTheLogQueues) {
    constexpr std::size_t LAST_GENERATION = 6;
    const std::unique_ptr<Requester> requester = run_first(output_yaml());
    ASSERT_NE(requester, nullptr);
    const std::size_t threads = threads_of(driver().pid());
    ASSERT_GT(threads, 0U);
    for (std::size_t number = 2; number <= LAST_GENERATION; ++number) {
        ASSERT_TRUE(changes_keeping(number, threads)) << "change " << number;
    }
    EXPECT_TRUE(queues_flat(LAST_GENERATION - 1));
    EXPECT_TRUE(stops_cleanly());
}

// The committee on PR 265 (B1): a change into an idle state releases the
// configuration left at once; the idle driver holds none.
TEST_F(GenerationChange, AChangeToIdleReleasesTheConfigurationLeft) {
    ASSERT_TRUE(runs_first_plain());
    change_to(2, "");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-idle-no-file")"));
    EXPECT_TRUE(logs(driver(), R"(REASON="idle")"));
    EXPECT_TRUE(stops_cleanly());
}

// The same into a damaged version: released, then refused.
TEST_F(GenerationChange, AChangeToADamagedVersionReleasesTheConfigurationLeft) {
    ASSERT_TRUE(runs_first_plain());
    prepare_tag_set(tags_of(2));
    add_version(2, ID_B, generation_hash(), "");
    fs::create_directories(store() / "versions" /
                           scada::confstore::version_name(2) / "expanded" /
                           "drv-test.json");
    set_active(2);
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(CASE="damaged_version")"));
    EXPECT_TRUE(released_before(R"(CASE="damaged_version")", 1));
    EXPECT_TRUE(logs(driver(), R"(REASON="a damaged version")"));
    EXPECT_TRUE(stops_cleanly());
}

// D-213, the committee on PR 265: a new generation of the same version,
// `config_id` and `config_hash` reuses the configuration, with no load.
TEST_F(GenerationChange, TheSameVersionInANewGenerationIsReused) {
    ASSERT_TRUE(runs_first_plain());
    same_hash_generation();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="driver-config-reused")"));
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="driver-loading")"), 1U);
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-config-released")"));
    observe();
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    EXPECT_TRUE(stops_cleanly());
}

// The committee on PR 277 (C++): a configuration reused at a generation
// change keeps its file's size. Version 1, reused in a new generation of
// the same hash, then version 2, larger: the two together reach the bound
// and 2 alone does not, so the reload goes through the detach. Caught when
// the reused configuration carries no size, with the start's check of the
// size removed (with it, the reused start is refused).
TEST_F(GenerationChange, AReloadAfterAReusedConfigurationCountsItsSize) {
    start_tagd(tags_of(1));
    add_version(1, ID_A, generation_hash(), output_yaml());
    add_version(2, ID_B, generation_hash(), slow_output_yaml());
    const std::uintmax_t one = expanded_bytes(store(), 1);
    const std::uintmax_t two = expanded_bytes(store(), 2);
    const std::uintmax_t bound = two + 1;  // > 2, <= 1+2
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", std::to_string(bound)}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    same_hash_generation();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-reused")"));
    ASSERT_TRUE(logs_times(R"(MESSAGE_ID="driver-running")", 2));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, R"(FALLBACK="1")")) << err;
    EXPECT_TRUE(has(err, R"(BYTES=")" + std::to_string(one + two) + R"(")"))
        << err;
    EXPECT_TRUE(stops_cleanly());
}

// Another version of the same tree (same `config_id` and `config_hash`)
// is loaded again: only the same version is reused.
TEST_F(GenerationChange, AnotherVersionOfTheSameTreeIsLoadedAgain) {
    ASSERT_TRUE(runs_first_plain());
    add_version(2, ID_A, generation_hash(), output_yaml());
    set_active(2);
    same_hash_generation();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-config-reused")"));
    EXPECT_TRUE(released_before(R"(MESSAGE_ID="driver-loading")", 2));
    EXPECT_TRUE(has(driver().err(), R"(VERSION="2")"));
    EXPECT_TRUE(stops_cleanly());
}

// The zone file `Test/Zone` under `dir`, a TZif of one type at `offset`
// seconds east of UTC.
void write_zone(const fs::path& dir, std::int32_t offset) {
    fs::create_directories(dir / "Test");
    const std::vector<std::byte> tzif = scada::driver::test::build_tzif(
        {.transitions = {}, .type_of = {}, .offsets = {offset}});
    std::string bytes;
    for (const std::byte byte : tzif) {
        bytes += static_cast<char>(std::to_integer<unsigned char>(byte));
    }
    std::ofstream(dir / "Test" / "Zone", std::ios::binary | std::ios::trunc)
        << bytes;
}

// The committee on PR 265 (mutant R7): the same version in a new
// generation is compiled again when a zone file it was compiled with
// changed; the reuse compares the zone files' digest.
TEST_F(GenerationChange, AChangedZoneFileIsCompiledAgain) {
    constexpr std::int32_t ONE_HOUR_S = 3'600;
    const fs::path zones = temp_dir() / "zones";
    write_zone(zones, 0);
    start_tagd(tags_of(1));
    add_version(1, ID_A, generation_hash(),
                one_device(ONE_POINT,
                           "        device_time: { zone: local, tz: "
                           "Test/Zone, trust: synced }\n"));
    set_active(1);
    ASSERT_TRUE(launch({"--zone-dir", zones.string()}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    write_zone(zones, ONE_HOUR_S);
    same_hash_generation();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-config-reused")"));
    EXPECT_TRUE(released_before(R"(MESSAGE_ID="driver-loading")", 2));
    EXPECT_TRUE(stops_cleanly());
}

// --- A connection kept across a generation change (#263, D-226) ---------

// `ChannelLink::CONNECTED` in `sys.drv.<channel>.state` (DI 11.1).
constexpr std::int64_t LINK_CONNECTED = 2;

// The test protocol's point of a device, as ONE_POINT, on unit 1 of a
// channel of its own simulator. The `normal` group polls every 60 s, so
// that after the first poll a channel is idle at any later stop: whether
// it is kept depends on the rule, never on a read that happened to be in
// flight.
std::string channel_yaml(std::string_view channel, std::string_view device,
                         std::string_view channel_keys,
                         std::string_view device_keys,
                         std::string_view points = ONE_POINT) {
    return "  - protocol: modbus\n    file: drivers/modbus/c1.yaml\n"
           "    channel: { name: " +
           std::string(channel) +
           ", type: tcp, poll_groups: { normal: { period: 60s, priority: 2 "
           "} }" +
           std::string(channel_keys) +
           " }\n    devices:\n      - name: " + std::string(device) +
           "\n        unit_id: 1\n" + std::string(device_keys) +
           "        points:\n" + std::string(points);
}

// What a version's channels are: c1 (device d1) always, c2 (device e1)
// when `second`, each with its own keys.
struct Channels {
    bool second = true;
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
    std::string_view c1_keys{};
    std::string_view c2_keys{};
    std::string_view d1_keys{};
    std::string_view d1_points{};  // ONE_POINT when empty
    // NOLINTEND(readability-redundant-member-init)
};

std::string channels_yaml(const Channels& what) {
    std::string text =
        "channels:\n" +
        channel_yaml("c1", "d1", what.c1_keys, what.d1_keys,
                     what.d1_points.empty() ? ONE_POINT : what.d1_points);
    if (what.second) {
        text += channel_yaml("c2", "e1", what.c2_keys, "");
    }
    return text;
}

// True when one line of `err` is the log of a kept connection of `channel`.
bool kept(const std::string& err, std::string_view channel) {
    std::istringstream lines(err);
    std::string line;
    const std::string named = R"(CHANNEL=")" + std::string(channel) + R"(")";
    while (std::getline(lines, line)) {
        if (has(line, R"(MESSAGE_ID="driver-connection-kept")") &&
            has(line, named)) {
            return true;
        }
    }
    return false;
}

// Waits until `sim` said its `requests`th request: what it said before,
// its connections taken and closed, is then captured.
::testing::AssertionResult requested(ChildProcess& sim, std::size_t requests) {
    if (sim.wait_for_output(
            [&](std::string_view out) {
                return count_of(out, "request ") >= requests;
            },
            WAIT_LIMIT)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << sim.out();
}

// The connections a simulator took, and whether it saw one closed by the
// driver.
std::size_t accepts(ChildProcess& sim) {
    return count_of(sim.out(), "accepted");
}
bool closed_by_driver(ChildProcess& sim) {
    return has(sim.out(), "peer closed") || has(sim.out(), "peer reset");
}
// Waits until `sim` saw a connection closed by the driver.
::testing::AssertionResult closes(ChildProcess& sim) {
    if (sim.wait_for_output(
            [](std::string_view out) {
                return out.find("peer closed") != std::string_view::npos ||
                       out.find("peer reset") != std::string_view::npos;
            },
            WAIT_LIMIT)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << sim.out();
}

class KeptConnection : public LiveReload {
protected:
    // The tags of generation `number`: d1.p, e1.p when `second`, and one
    // tag that names the generation, so that each tag set is a new one.
    static std::vector<ChannelTags> tags_of(std::size_t number,
                                            bool second = true) {
        std::vector<ChannelTags> tags{
            {.name = "c1",
             .tags = {"d1.p", "d1.gen" + std::to_string(number)}}};
        if (second) {
            tags.push_back({.name = "c2", .tags = {"e1.p"}});
        }
        return tags;
    }

    // Version 1 of `what` running from the store, c1 at `sim()` (with
    // `c1_sim`) and c2 at `second_sim()`, every device read once.
    ::testing::AssertionResult runs_first(
        const Channels& what, const std::vector<std::string>& extra = {},
        const std::vector<std::string>& c1_sim = {}) {
        start_tagd(tags_of(1, what.second));
        add_version(1, ID_A, generation_hash(), channels_yaml(what));
        set_active(1);
        std::optional<ChildProcess> second = sim_with_value();
        if (!second.has_value()) {
            return ::testing::AssertionFailure() << "no second simulator";
        }
        second_sim_.emplace(std::move(*second));
        std::vector<std::string> args{"--endpoint", "c2", "tcp", "127.0.0.1",
                                      std::to_string(port_of(second_sim()))};
        args.insert(args.end(), extra.begin(), extra.end());
        if (!launch(args, c1_sim) ||
            !logs(driver(), R"(MESSAGE_ID="driver-running")")) {
            return ::testing::AssertionFailure() << "not running";
        }
        return c1_sim.empty() ? read_once(what.second)
                              : ::testing::AssertionSuccess();
    }

    // Generation `number`: its tag set, version `number` of `what` made
    // `active`, scada-tagd started again; the change logged.
    ::testing::AssertionResult changes_to(std::size_t number,
                                          const Channels& what) {
        prepare_tag_set(tags_of(number, what.second));
        add_version(number,
                    number == 2 ? std::string(ID_B)
                                : std::string(ID_LENGTH,
                                              static_cast<char>('0' + number)),
                    generation_hash(), channels_yaml(what));
        set_active(number);
        restart_tagd();
        ++changes_;
        return logs_times_of(R"(MESSAGE_ID="driver-generation-changed")",
                             changes_);
    }

    // Each device's point GOOD in the observed generation.
    ::testing::AssertionResult read_once(bool second = true) {
        observe();
        const auto good = [](const scada_value& value) {
            return good_with(value, SIM_VALUE);
        };
        if (!eventually(handle("d1.p"), good) ||
            (second && !eventually(handle("e1.p"), good))) {
            return ::testing::AssertionFailure() << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // c1's state CONNECTED and its counter `connects`, read now.
    ::testing::AssertionResult c1_connected(std::uint64_t connects) {
        const scada_value state = read(handle("sys.drv.c1.state"));
        const scada_value counter = read(handle("sys.drv.c1.connects"));
        if (std::bit_cast<std::int64_t>(state.value) != LINK_CONNECTED ||
            counter.value != connects) {
            return ::testing::AssertionFailure()
                   << "state " << state.value << ", connects " << counter.value;
        }
        return ::testing::AssertionSuccess();
    }

    // c1_connected at every read, as fast as the reads go, until the
    // driver logs a reload applied through the detach.
    ::testing::AssertionResult c1_connected_until_applied(
        std::uint64_t connects) {
        const auto applied = [](std::string_view err) {
            return err.find(R"(FALLBACK="1")") != std::string_view::npos;
        };
        const auto until = std::chrono::steady_clock::now() + WAIT_LIMIT;
        std::size_t reads = 0;
        while (
            !driver().wait_for_error(applied, std::chrono::milliseconds(0))) {
            if (std::chrono::steady_clock::now() >= until) {
                return ::testing::AssertionFailure() << "not applied";
            }
            if (::testing::AssertionResult now = c1_connected(connects); !now) {
                return now << " at read " << reads;
            }
            ++reads;
        }
        if (reads == 0) {
            return ::testing::AssertionFailure() << "never read";
        }
        return ::testing::AssertionSuccess();
    }

    // Version 1 of the serial channel on `path`, then version 2 by a live
    // reload whose reconnect row changed: c1's counter reads 2.
    ::testing::AssertionResult serial_reconnected(const std::string& path) {
        start_tagd({{.name = "c1", .tags = {"d1.p", "d1.gen1"}}});
        add_version(1, ID_A, generation_hash(), serial("16"));
        set_active(1);
        if (const ::testing::AssertionResult running = runs_serial(path);
            !running) {
            return running;
        }
        add_version(2, ID_B, generation_hash(), serial("8"));  // a reconnect
        set_active(2);
        if (!logs(driver(), R"(MESSAGE_ID="driver-reload-applied")") ||
            !eventually(
                handle("sys.drv.c1.connects"),
                [](const scada_value& value) { return value.value == 2U; })) {
            return ::testing::AssertionFailure() << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // Generation 3 with version 3 the line of version 2, its point read.
    ::testing::AssertionResult serial_generation_3() {
        prepare_tag_set({{.name = "c1", .tags = {"d1.p", "d1.gen3"}}});
        add_version(3, std::string(ID_LENGTH, '3'), generation_hash(),
                    serial("8"));
        set_active(3);
        restart_tagd();
        if (const ::testing::AssertionResult changed =
                logs(driver(), R"(MESSAGE_ID="driver-generation-changed")");
            !changed) {
            return changed;
        }
        return read_once(false);
    }

    ChildProcess& second_sim() {
        if (!second_sim_.has_value()) {
            std::abort();
        }
        return *second_sim_;
    }

private:
    std::optional<ChildProcess> second_sim_;
    std::size_t changes_ = 0;
};

// The lead's Q1 and the order of closes and opens: c1 unchanged is kept
// (one connection, never closed, its point read again in the new
// generation); c2, whose reconnect row changed (`max_pending_writes`), is
// closed before its new connection opens: its simulator saw no connection
// waiting while the old one was open.
TEST_F(KeptConnection, TheUnchangedChannelIsKeptAndTheChangedOneClosedFirst) {
    ASSERT_TRUE(runs_first({}));
    ASSERT_TRUE(changes_to(2, {.c2_keys = ", max_pending_writes: 8"}));
    ASSERT_TRUE(read_once());
    ASSERT_TRUE(requested(sim(), 2));
    ASSERT_TRUE(requested(second_sim(), 2));
    const std::string err = driver().err();
    EXPECT_TRUE(kept(err, "c1")) << err;
    EXPECT_FALSE(kept(err, "c2")) << err;
    EXPECT_EQ(accepts(sim()), 1U) << sim().out();
    EXPECT_FALSE(closed_by_driver(sim())) << sim().out();
    const std::string out = second_sim().out();
    EXPECT_EQ(count_of(out, "accepted"), 2U) << out;
    EXPECT_FALSE(has(out, "pending")) << out;
    const std::size_t again = out.find("accepted", out.find("accepted") + 1);
    EXPECT_LT(out.find("peer closed"), again) << out;
    EXPECT_TRUE(stops_cleanly());
}

// The lead's Q1: #263's "the devices" is the reset row's, not a reopen: a
// device key on the reset row (`on_mismatch`) keeps the connection, and
// the device is read again on it.
TEST_F(KeptConnection, ADeviceKeyChangeKeepsTheConnection) {
    ASSERT_TRUE(runs_first({}));
    ASSERT_TRUE(changes_to(2, {.d1_keys = "        on_mismatch: warn\n"}));
    ASSERT_TRUE(read_once());
    ASSERT_TRUE(requested(sim(), 2));
    ASSERT_TRUE(requested(second_sim(), 2));
    EXPECT_TRUE(kept(driver().err(), "c1")) << driver().err();
    EXPECT_TRUE(kept(driver().err(), "c2")) << driver().err();
    EXPECT_EQ(accepts(sim()), 1U) << sim().out();
    EXPECT_EQ(accepts(second_sim()), 1U) << second_sim().out();
    EXPECT_TRUE(stops_cleanly());
}

// A channel added opens its connection; a channel removed has its
// connection closed; c1 is kept through both.
TEST_F(KeptConnection, ARemovedChannelIsClosedAndAnAddedOneOpens) {
    ASSERT_TRUE(runs_first({.second = false}));
    EXPECT_EQ(accepts(second_sim()), 0U);
    ASSERT_TRUE(changes_to(2, {}));
    ASSERT_TRUE(read_once());
    ASSERT_TRUE(requested(second_sim(), 1));
    EXPECT_EQ(accepts(second_sim()), 1U) << second_sim().out();
    ASSERT_TRUE(changes_to(3, {.second = false}));
    ASSERT_TRUE(read_once(false));
    EXPECT_TRUE(prints(second_sim(), "peer closed"));
    ASSERT_TRUE(requested(sim(), 3));
    EXPECT_EQ(accepts(sim()), 1U) << sim().out();
    EXPECT_FALSE(closed_by_driver(sim())) << sim().out();
    EXPECT_EQ(count_of(driver().err(), "driver-connection-kept"), 2U)
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The lead's Q3: a read in flight at the stop is given up, and its
// connection is closed and opened again; c2, idle, is kept.
TEST_F(KeptConnection, AReadInFlightAtTheStopReopens) {
    ASSERT_TRUE(runs_first({.d1_keys = "        timeout: 10s\n"}, {},
                           {"--silent", "1"}));
    ASSERT_TRUE(prints(sim(), "request "));  // d1 never answers it
    observe();
    ASSERT_TRUE(eventually(handle("e1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    ASSERT_TRUE(changes_to(2, {.d1_keys = "        timeout: 10s\n"}));
    EXPECT_TRUE(closes(sim()));
    EXPECT_TRUE(took(sim(), 2));
    EXPECT_FALSE(kept(driver().err(), "c1")) << driver().err();
    EXPECT_TRUE(kept(driver().err(), "c2")) << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The lead's Q3: a channel whose last request timed out is not kept, for
// its answer may still come; its connection is opened again.
TEST_F(KeptConnection, ATimedOutLastRequestReopens) {
    ASSERT_TRUE(runs_first({.d1_keys = "        timeout: 100ms\n"}, {},
                           {"--silent", "1"}));
    observe();
    ASSERT_TRUE(eventually(handle("e1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    }));
    // A second request: the first timed out. The stop finds the last one
    // timed out, or in flight and given up: neither is kept.
    ASSERT_TRUE(sim().wait_for_output(
        [](std::string_view out) { return count_of(out, "request ") >= 2; },
        WAIT_LIMIT))
        << sim().out();
    ASSERT_TRUE(changes_to(2, {.d1_keys = "        timeout: 100ms\n"}));
    EXPECT_TRUE(closes(sim()));
    EXPECT_TRUE(took(sim(), 2));
    EXPECT_FALSE(kept(driver().err(), "c1")) << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The lead's status tags: a kept channel's connects counter does not
// move, and it shows connected. c1 reconnects once by a live reload
// (`max_pending_writes`), so its counter is 2; a new engine counting
// its own connect would show 1.
TEST_F(KeptConnection, TheConnectsCounterOfAKeptChannelDoesNotMove) {
    ASSERT_TRUE(runs_first({}));
    add_version(2, ID_B, generation_hash(),
                channels_yaml({.c1_keys = ", max_pending_writes: 8"}));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    ASSERT_TRUE(
        eventually(handle("sys.drv.c1.connects"),
                   [](const scada_value& value) { return value.value == 2U; }))
        << driver().err();
    ASSERT_TRUE(changes_to(3, {.c1_keys = ", max_pending_writes: 8"}));
    ASSERT_TRUE(read_once());
    // The live reload kept the group's timing: the new generation's read
    // is the second request.
    ASSERT_TRUE(requested(sim(), 2));
    EXPECT_TRUE(kept(driver().err(), "c1")) << driver().err();
    EXPECT_TRUE(c1_connected(2));
    EXPECT_EQ(accepts(sim()), 2U) << sim().out();
    EXPECT_TRUE(stops_cleanly());
}

// The lead's Q2 and the status tags: the enable fallback (c2 disabled)
// keeps c1 through the detach and reattach. Read throughout, in the one
// generation, c1's state shows connected and its counter does not move;
// c2's connection is closed.
TEST_F(KeptConnection, AnEnableFallbackKeepsTheOtherChannel) {
    ASSERT_TRUE(runs_first({}));
    ASSERT_TRUE(
        eventually(handle("sys.drv.c1.state"), [](const scada_value& value) {
            return std::bit_cast<std::int64_t>(value.value) == LINK_CONNECTED;
        }));
    // The counters are written at their period (D-146): read once 1.
    ASSERT_TRUE(
        eventually(handle("sys.drv.c1.connects"),
                   [](const scada_value& value) { return value.value == 1U; }));
    const std::uint64_t connects = 1;
    add_version(2, ID_B, generation_hash(),
                channels_yaml({.c2_keys = ", enabled: false"}));
    set_active(2);
    EXPECT_TRUE(c1_connected_until_applied(connects));
    ASSERT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    EXPECT_TRUE(c1_connected(connects));
    EXPECT_TRUE(kept(driver().err(), "c1")) << driver().err();
    ASSERT_TRUE(read_once(false));
    ASSERT_TRUE(requested(sim(), 2));
    EXPECT_EQ(accepts(sim()), 1U) << sim().out();
    EXPECT_TRUE(prints(second_sim(), "peer closed"));
    EXPECT_TRUE(stops_cleanly());
}

// The lead's Q2: the memory fallback (forced by a bound of 1 byte) keeps
// both channels, whose reconnect rows are unchanged.
TEST_F(KeptConnection, AMemoryFallbackKeepsTheConnections) {
    ASSERT_TRUE(runs_first({}, {"--reload-fallback-bytes", "1"}));
    add_version(2, ID_B, generation_hash(),
                channels_yaml({.d1_keys = "        timeout: 2s\n"}));
    set_active(2);
    ASSERT_TRUE(applied_through_the_detach(ID_B_TAG, 1));
    ASSERT_TRUE(read_once());
    ASSERT_TRUE(requested(sim(), 2));
    ASSERT_TRUE(requested(second_sim(), 2));
    EXPECT_TRUE(kept(driver().err(), "c1")) << driver().err();
    EXPECT_TRUE(kept(driver().err(), "c2")) << driver().err();
    EXPECT_EQ(accepts(sim()), 1U) << sim().out();
    EXPECT_EQ(accepts(second_sim()), 1U) << second_sim().out();
    EXPECT_TRUE(stops_cleanly());
}

// The committee's S2 (k08): a new generation the driver refuses, or that
// has no file for it (idle), starts nothing, so the connections kept for
// it are closed, in order.
TEST_F(KeptConnection, ARefusedNewGenerationClosesTheKeptConnections) {
    ASSERT_TRUE(runs_first({}));
    prepare_tag_set(tags_of(2));
    add_version(2, ID_B, generation_hash(),
                channels_yaml({.d1_points = "          - { name: p, address: "
                                            "{ table: holding, register: 1, "
                                            "bit: 16 } }\n"}));
    set_active(2);
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    EXPECT_TRUE(prints(sim(), "peer closed"));
    EXPECT_TRUE(prints(second_sim(), "peer closed"));
    EXPECT_FALSE(has(driver().err(), "driver-connection-kept"))
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

TEST_F(KeptConnection, AnIdleNewGenerationClosesTheKeptConnections) {
    ASSERT_TRUE(runs_first({}));
    prepare_tag_set(tags_of(2));
    add_version(2, ID_B, generation_hash(), "");
    set_active(2);
    restart_tagd();
    EXPECT_TRUE(prints(sim(), "peer closed"));
    EXPECT_TRUE(prints(second_sim(), "peer closed"));
    EXPECT_FALSE(has(driver().err(), "driver-connection-kept"))
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// Renames `from` back to `to` when it goes, whatever ends the test, with
// the error_code form, which does not throw.
class PutBack {
public:
    PutBack(fs::path from, fs::path back_to)
        : from_(std::move(from)), to_(std::move(back_to)) {}
    PutBack(const PutBack&) = delete;
    PutBack& operator=(const PutBack&) = delete;
    PutBack(PutBack&&) = delete;
    PutBack& operator=(PutBack&&) = delete;
    ~PutBack() {
        std::error_code ignored;
        if (fs::exists(from_, ignored)) {
            fs::rename(from_, to_, ignored);
        }
    }

private:
    fs::path from_;
    fs::path to_;
};

// The committee's S3 on PR 280: while the driver waits for the tag
// database, the kept connections are closed. The wait is reached by the
// attach finding no `current` (TD 11.2, SCADA_E_IO with ENOENT): it is moved
// aside before an enable fallback's reattach, and back after. The running
// scada-tagd is not touched (a stopped one would not do: an attach to its
// generation succeeds, TD 10.1, 11.2; #281). Once `current` is back, the
// driver attaches, loads version 2 and c1 connects again.
TEST_F(KeptConnection, WaitingForTheTagDatabaseClosesTheKeptConnections) {
    ASSERT_TRUE(runs_first({}));
    const fs::path current = base() / "current";
    const fs::path aside = base() / "current.aside";
    fs::rename(current, aside);
    // Put back whatever ends the test: an ASSERT between the two renames
    // would otherwise leave the database without `current` (the systems
    // review of PR 282).
    const PutBack put_back(aside, current);
    add_version(2, ID_B, generation_hash(),
                channels_yaml({.c2_keys = ", enabled: false"}));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-waiting-tagd")"));
    EXPECT_TRUE(prints(sim(), "peer closed"));
    EXPECT_TRUE(prints(second_sim(), "peer closed"));
    std::error_code renamed;
    fs::rename(aside, current, renamed);
    ASSERT_FALSE(renamed) << renamed.message();
    // The kept load was dropped at the wait (D-213 B1): version 2 is
    // loaded again from the store and runs.
    ASSERT_TRUE(logs_times_of(R"(MESSAGE_ID="driver-running")", 2));
    EXPECT_TRUE(took(sim(), 2));
    EXPECT_FALSE(has(driver().err(), "driver-connection-kept"))
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// The lead's follow-up on PR 280 (D-229): the worker that keeps a
// connection passes its transaction counter to the next generation's
// engine. c1's first request had id 0; the new engine's first is id 1, not
// 0 again.
TEST_F(KeptConnection, TheWorkerPassesTheTransactionCounterOn) {
    ASSERT_TRUE(runs_first({}, {}, {"--transactions"}));
    ASSERT_TRUE(read_once());
    ASSERT_TRUE(changes_to(2, {.d1_keys = "        on_mismatch: warn\n"}));
    ASSERT_TRUE(read_once());
    ASSERT_TRUE(requested(sim(), 2));
    EXPECT_TRUE(kept(driver().err(), "c1")) << driver().err();
    EXPECT_TRUE(sim().wait_for_output(
        [](std::string_view out) { return count_of(out, "transaction ") >= 2; },
        WAIT_LIMIT));
    const std::string out = sim().out();
    const std::size_t first = out.find("transaction ");
    const std::size_t second = out.find("transaction ", first + 1);
    ASSERT_NE(second, std::string::npos) << out;
    EXPECT_EQ(out.substr(first, out.find('\n', first) - first), "transaction 0")
        << out;
    EXPECT_EQ(out.substr(second, out.find('\n', second) - second),
              "transaction 1")
        << out;
    EXPECT_EQ(accepts(sim()), 1U) << out;
    EXPECT_TRUE(stops_cleanly());
}

// A serial line is kept as a stream is: the generation change neither
// closes nor opens it (no refused open, no connect counted: c1's counter
// stays 2 after the live reload's reconnect), and the line answers on.
TEST_F(KeptConnection, ASerialLineIsKept) {
    std::string path;
    std::optional<ChildProcess> started = pty_sim(path);
    if (!started.has_value()) {
        FAIL() << "no simulator on a pseudo-terminal";
    }
    ChildProcess& line = *started;
    ASSERT_TRUE(serial_reconnected(path));
    ASSERT_TRUE(serial_generation_3());
    EXPECT_TRUE(asked_again(line));
    const std::string err = driver().err();
    EXPECT_TRUE(kept(err, "c1") && !has(err, "driver-connection-refused"))
        << err;
    EXPECT_TRUE(c1_connected(2));
    EXPECT_TRUE(stops_cleanly() && end_with(line, SIGTERM).has_value());
}

// R-21 through a reload (DI 12, R-23; D-233, #285): an AUTO order queued
// before a reload that makes its output's panel block AUTO is checked
// under the new entry at its first byte, and refused with nothing sent.
// The device's `min_write_interval` of 20 s holds the second write back,
// so the reload is applied before it can start.
class AutoAcrossAReload : public LiveReloadCommands {
protected:
    static std::string paced_yaml() {
        std::string yaml = output_yaml();
        const std::string unit = "        unit_id: 1\n";
        yaml.replace(yaml.find(unit), unit.size(),
                     unit + "        min_write_interval: 20s\n");
        return yaml;
    }

    // d1 and d2 both read RUNNING.
    bool both_run() {
        for (const std::string device : {"d1", "d2"}) {
            if (!eventually(handle("sys.dev." + device + ".state"),
                            [](const scada_value& value) {
                                return std::bit_cast<std::int64_t>(
                                           value.value) == DEVICE_RUNNING;
                            })) {
                ADD_FAILURE() << device << " did not run: " << driver().err();
                return false;
            }
        }
        return true;
    }

    // An AUTO DIRECT of `value` to `target`.
    static scada_write_request auto_write(std::uint32_t target,
                                          std::uint64_t value) {
        scada_write_request request = direct(target, value);
        request.source = SCADA_SOURCE_AUTO;
        request.user_id = 0;
        return request;
    }

    // A, an AUTO write to d1.p, held in flight; B to d2.p and C to d1.p
    // admitted behind it (a request to no tag, posted with them, is
    // answered first, so both were taken); out1's panel goes local and A's
    // answer is released. A and B are OK, C is NOT_AUTHORISED
    // LOCAL_AUTHORITY, and the device saw A's and B's writes.
    // `first_id` is A's request id.
    ::testing::AssertionResult only_the_other_panel_is_written(
        Requester& requester, std::uint64_t first_id) {
        constexpr std::uint64_t A_VALUE = 50;
        constexpr std::uint64_t B_VALUE = 60;
        constexpr std::uint64_t C_VALUE = 51;
        constexpr std::uint32_t NO_TAG = Requester::NO_TAG;
        const std::uint32_t on_d1 = requester.handle("d1.p");
        const std::uint32_t on_d2 = requester.handle("d2.p");
        if (requester.post(0, auto_write(on_d1, A_VALUE), LONG_LIFETIME) !=
                SCADA_OK ||
            !prints(sim(), "held 1")) {
            return ::testing::AssertionFailure()
                   << "A not held: " << sim().out();
        }
        if (requester.post_all(
                0, {auto_write(on_d2, B_VALUE), auto_write(on_d1, C_VALUE),
                    auto_write(NO_TAG, 1)}) != SCADA_OK) {
            return ::testing::AssertionFailure() << "B and C not posted";
        }
        const std::optional<scada_write_result> refused = requester.result(0);
        if (!refused.has_value() || refused->request_id != first_id + 3) {
            return ::testing::AssertionFailure() << "B and C not taken";
        }
        if (!requester.write_bool("area.panel", true) ||
            !sim().send_signal(SIGUSR1)) {
            return ::testing::AssertionFailure() << "no panel or release";
        }
        std::map<std::uint64_t, std::pair<int, std::int32_t>> got;
        for (int each = 0; each < 3; ++each) {
            const std::optional<scada_write_result> result =
                requester.result(0);
            if (!result.has_value()) {
                return ::testing::AssertionFailure()
                       << "a result missing: " << sim().out();
            }
            got[result->request_id] = {result->status, result->protocol_error};
        }
        const std::map<std::uint64_t, std::pair<int, std::int32_t>> want{
            {first_id, {SCADA_RESULT_OK, 0}},
            {first_id + 1, {SCADA_RESULT_OK, 0}},
            {first_id + 2, {SCADA_RESULT_NOT_AUTHORISED, LOCAL_AUTHORITY}}};
        if (got != want) {
            return ::testing::AssertionFailure() << "results differ";
        }
        if (writes() != 2) {
            return ::testing::AssertionFailure() << sim().out();
        }
        return ::testing::AssertionSuccess();
    }

    // out1 on `panel`, or on no panel when it is empty.
    static std::map<std::string, std::string> out1_on(
        const std::string& panel) {
        if (panel.empty()) {
            return {};
        }
        return {{"out1", panel}};
    }

    // Version 1 with `panel_1` (none when empty) running with out1 in
    // AUTO, area.panel reading true (local) and area.panel2 false (remote):
    // the requester, or nothing (a failure is added).
    std::unique_ptr<Requester> runs_paced(const std::string& panel_1) {
        with_requester({.sources = {"cmd"},
                        .tags = {{"out1.mode", "int64"},
                                 {"area.panel", "bool"},
                                 {"area.panel2", "bool"}}});
        start_tagd(tags_of(1));
        add_version(1, ID_A, generation_hash(), paced_yaml(), {"cmd"}, "5s",
                    out1_on(panel_1));
        set_active(1);
        std::unique_ptr<Requester> requester = attach_requester();
        if (requester == nullptr ||
            !requester->write_bool("area.panel", true) ||
            !requester->write_bool("area.panel2", false) ||
            !requester->write_int("out1.mode", AUTO) || !launch() ||
            !logs(driver(), R"(MESSAGE_ID="driver-running")")) {
            ADD_FAILURE() << "no requester or driver";
            return nullptr;
        }
        observe();
        if (!device_runs()) {
            return nullptr;
        }
        return requester;
    }

    // An AUTO write answered OK, then a second AUTO write posted: held
    // back by the device's pacing.
    static ::testing::AssertionResult second_auto_write_queued(
        Requester& requester) {
        const std::uint32_t target = requester.handle("d1.level");
        scada_write_request first = direct(target, IN_FLIGHT_VALUE);
        first.source = SCADA_SOURCE_AUTO;
        first.user_id = 0;
        if (const ::testing::AssertionResult answered =
                is(post_and_answer(requester, first), SCADA_RESULT_OK, 0);
            !answered) {
            return answered;
        }
        scada_write_request second = direct(target, IN_FLIGHT_VALUE + 1);
        second.source = SCADA_SOURCE_AUTO;
        second.user_id = 0;
        if (const int code = requester.post(0, second, LONG_LIFETIME);
            code != SCADA_OK) {
            return ::testing::AssertionFailure() << "post refused: " << code;
        }
        return ::testing::AssertionSuccess();
    }

    // Once version 2 is applied, the queued write was not answered before
    // it (its pacing held it back), and is then NOT_AUTHORISED
    // LOCAL_AUTHORITY.
    ::testing::AssertionResult refused_after_the_reload(Requester& requester) {
        if (const ::testing::AssertionResult applied =
                logs(driver(), R"(MESSAGE_ID="driver-reload-applied")");
            !applied) {
            return applied;
        }
        if (requester.result(0, NONE_WITHIN).has_value()) {
            return ::testing::AssertionFailure()
                   << "answered before the reload: " << sim().out();
        }
        constexpr milliseconds PACED{30'000};
        return is(requester.result(0, PACED), SCADA_RESULT_NOT_AUTHORISED,
                  LOCAL_AUTHORITY);
    }

    // Version 1 with `panel_1` running, an AUTO write answered and a second
    // queued behind its pacing, then version 2 with `panel_2` applied. The
    // second write is refused NOT_AUTHORISED LOCAL_AUTHORITY, and the
    // device saw one write.
    void queued_auto_refused_after_reload(const std::string& panel_1,
                                          const std::string& panel_2) {
        const std::unique_ptr<Requester> requester = runs_paced(panel_1);
        ASSERT_NE(requester, nullptr);
        ASSERT_TRUE(second_auto_write_queued(*requester));
        add_version(2, ID_B, generation_hash(), paced_yaml(), {"cmd"}, "5s",
                    out1_on(panel_2));
        set_active(2);
        EXPECT_TRUE(refused_after_the_reload(*requester));
        EXPECT_TRUE(stops_cleanly());
        EXPECT_EQ(writes(), 1U) << sim().out();
    }
};

TEST_F(AutoAcrossAReload,
       AReloadThatTurnsThePanelLocalRefusesAQueuedAutoOrder) {
    // Version 1: the area blocks nothing. Version 2: it blocks AUTO while
    // area.panel reads true, which it does.
    queued_auto_refused_after_reload("", "area.panel");
}

TEST_F(AutoAcrossAReload, AReloadToAnotherPanelTagRefusesAQueuedAutoOrder) {
    // Version 1: the panel is area.panel2, remote. Version 2: area.panel,
    // local.
    queued_auto_refused_after_reload("area.panel2", "area.panel");
}

TEST_F(AutoAcrossAReload,
       AReloadToAPanelTagTheSetLacksRefusesAQueuedAutoOrder) {
    // SCADA S1 on PR 286: version 2 names a panel input the tag set does
    // not have. Its handle does not resolve, and the worker's check fails
    // closed: LOCAL_AUTHORITY, nothing sent.
    queued_auto_refused_after_reload("", "area.nopanel");
}

// SCADA S2 on PR 286: two outputs on two devices, each on a panel of its
// own (out1 on area.panel, out2 on area.panel2), both remote. An AUTO write
// to out1 is held in flight; an AUTO write to out2 and a second to out1
// are admitted behind it. out1's panel goes local, and the held answer is
// released: the order to out2 is written, the second to out1 is refused
// NOT_AUTHORISED LOCAL_AUTHORITY. A worker that took another output's or
// device's panel would refuse the one or write the other.
TEST_F(AutoAcrossAReload, EachOutputIsCheckedAgainstItsOwnPanel) {
    with_requester({.sources = {"cmd"},
                    .tags = {{"out1.mode", "int64"},
                             {"out2.mode", "int64"},
                             {"area.panel", "bool"},
                             {"area.panel2", "bool"}}});
    start_tagd({{.name = "c1", .tags = {"d1.p", "d2.p"}}});
    add_version(1, ID_A, generation_hash(), idle_pair(false), {"cmd"}, "5s",
                {{"out1", "area.panel"}, {"out2", "area.panel2"}});
    set_active(1);
    const std::unique_ptr<Requester> requester =
        Requester::attach(base().string(), {"cmd"});
    ASSERT_NE(requester, nullptr);
    ASSERT_TRUE(requester->write_bool("area.panel", false) &&
                requester->write_bool("area.panel2", false) &&
                requester->write_int("out1.mode", AUTO) &&
                requester->write_int("out2.mode", AUTO));
    ASSERT_TRUE(launch({}, {"--hold-writes", "1"}) &&
                logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    ASSERT_TRUE(both_run());
    // The requester attached before the driver: its result queue's file
    // came later, and the requester finds it at its next look, at most once
    // a second (TD 9.2, D-51). The release below waits for the answer to
    // the request to no tag, and A's time-out is 100 ms: a result that came
    // late would let A time out and C be sent before out1's panel turns
    // local. So a result is seen first.
    const std::optional<std::uint64_t> seen =
        requester->results_flow(0, WAIT_LIMIT);
    if (!seen.has_value()) {
        FAIL() << "no result reached the requester";
    }
    EXPECT_TRUE(only_the_other_panel_is_written(*requester, *seen + 1));
    EXPECT_TRUE(stops_cleanly());
}

// D-389, D-400: an AUTO order to a channel whose devices are idle (the
// 60 s group) reaches the device at its order wake, well under the
// counters' period of 10 s, the worker's longest sleep. Before #622 it was
// sent only at the worker's next timed wake, and waited up to 10 s: this
// test failed at 9.95 s.
TEST_F(AutoAcrossAReload, AnOrderToAnIdleChannelIsSentAtItsOrderWake) {
    constexpr std::int64_t COUNTER_PERIOD_MS = 10'000;
    with_requester({.sources = {"cmd"},
                    .tags = {{"out1.mode", "int64"},
                             {"out2.mode", "int64"},
                             {"area.panel", "bool"},
                             {"area.panel2", "bool"}}});
    start_tagd({{.name = "c1", .tags = {"d1.p", "d2.p"}}});
    add_version(1, ID_A, generation_hash(), idle_pair(false), {"cmd"}, "5s",
                {{"out1", "area.panel"}, {"out2", "area.panel2"}});
    set_active(1);
    const std::unique_ptr<Requester> requester =
        Requester::attach(base().string(), {"cmd"});
    ASSERT_NE(requester, nullptr);
    ASSERT_TRUE(requester->write_bool("area.panel", false) &&
                requester->write_bool("area.panel2", false) &&
                requester->write_int("out1.mode", AUTO) &&
                requester->write_int("out2.mode", AUTO));
    ASSERT_TRUE(launch({}) && logs(driver(), R"(MESSAGE_ID="driver-running")"));
    observe();
    ASSERT_TRUE(both_run());
    constexpr std::uint64_t VALUE = 50;
    const auto posted = SteadyClock::now();
    ASSERT_EQ(requester->post(0, auto_write(requester->handle("d1.p"), VALUE),
                              LONG_LIFETIME),
              SCADA_OK);
    ASSERT_TRUE(prints(sim(), "write 1")) << sim().out();
    const auto took_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             SteadyClock::now() - posted)
                             .count();
    EXPECT_LT(took_ms, COUNTER_PERIOD_MS / 2) << sim().out();
    const std::optional<scada_write_result> result = requester->result(0);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value_or(scada_write_result{}).status, SCADA_RESULT_OK);
    EXPECT_TRUE(stops_cleanly());
}

// D-320 (#432): a load at the start that keeps failing for a reason that
// passes logs the WARNING `driver-load-failing` again every period (here
// 200 ms; 10 min in production) with REASON, COUNT (the failures so far)
// and FIRST_TIME_US (the first failure's wall time, the same in every
// record), and `systemctl status` says since when. Once a load applies,
// the NOTICE `driver-load-failing-ended` says so, with OUTCOME, COUNT and
// FIRST_TIME_US, and the status text loses its prefix. Each load is held,
// so that each step is waited for.
TEST_F(StoreStart, ALoadThatKeepsFailingWarnsUntilItApplies) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--unreadable-loads", "2", "--hold-load", hold.path(),
                        "--failing-warning-ms", "200"}));
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver().err();
    ASSERT_TRUE(hold.release());  // the first load: unreadable
    ASSERT_TRUE(warns_with_count(driver(), "1"));
    EXPECT_TRUE(
        receives_status(listener(), "STATUS=load failing since ",
                        "; the configuration cannot be read now: retrying"));
    const std::string first =
        field_of_record(driver().err(), FAILING, 0, "FIRST_TIME_US");
    EXPECT_FALSE(first.empty());
    EXPECT_FALSE(field_of_record(driver().err(), FAILING, 0, "REASON").empty());
    // The failing load's `config_id`, as its retry record names it (the
    // test's fault fires before the version is read: none here).
    EXPECT_EQ(
        field_of_record(driver().err(), FAILING, 0, "CONFIG_ID"),
        field_of_record(driver().err(), R"(MESSAGE_ID="driver-load-retrying")",
                        0, "CONFIG_ID"));
    ASSERT_TRUE(hold.release());  // the retry: unreadable again
    ASSERT_TRUE(warns_with_count(driver(), "2"));
    ASSERT_TRUE(hold.release());  // the third load applies
    ASSERT_TRUE(logs(driver(), std::string(FAILING_ENDED)));
    const std::string err = driver().err();
    EXPECT_EQ(field_of_record(err, FAILING_ENDED, 0, "OUTCOME"), "applied");
    EXPECT_EQ(field_of_record(err, FAILING_ENDED, 0, "COUNT"), "2");
    EXPECT_EQ(field_of_record(err, FAILING_ENDED, 0, "FIRST_TIME_US"), first);
    EXPECT_TRUE(all_first_at(err, first));
    EXPECT_GE(failing_count(err), 2U);
    EXPECT_TRUE(receives(listener(), "STATUS=running"));
    // Ended: no WARNING after the end.
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    const std::size_t warnings = failing_count(driver().err());
    constexpr std::chrono::seconds PAST_PERIODS{1};
    EXPECT_FALSE(driver().wait_for_error(
        [&](std::string_view text) { return failing_count(text) > warnings; },
        PAST_PERIODS))
        << driver().err();
    EXPECT_TRUE(stops_cleanly());
}

// D-320: the episode ends at a refusal as at an apply: OUTCOME refused.
// The version's file is damaged between the first failure and the retry.
TEST_F(StoreStart, ALoadThatKeepsFailingEndsWithARefusal) {
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--unreadable-loads", "1", "--hold-load", hold.path(),
                        "--failing-warning-ms", "200"}));
    ASSERT_TRUE(hold.release());  // unreadable
    ASSERT_TRUE(warns_with_count(driver(), "1"));
    const fs::path file = store() / "versions" /
                          scada::confstore::version_name(1) / "expanded" /
                          "drv-test.json";
    fs::remove(file);
    fs::create_directories(file);
    ASSERT_TRUE(hold.release());  // the retry: damaged, refused
    ASSERT_TRUE(logs(driver(), std::string(FAILING_ENDED)));
    const std::string err = driver().err();
    EXPECT_TRUE(has(err, R"(CASE="damaged_version")")) << err;
    EXPECT_EQ(field_of_record(err, FAILING_ENDED, 0, "OUTCOME"), "refused");
    EXPECT_EQ(field_of_record(err, FAILING_ENDED, 0, "COUNT"), "1");
    EXPECT_TRUE(stops_cleanly());
}

// D-320: a reload that keeps failing for a reason that passes is an
// episode too, its WARNING naming the new `config_id`; it ends when the
// retry applies.
TEST_F(LiveReload, AReloadThatKeepsFailingWarnsUntilItApplies) {
    const HoldFifo hold(temp_dir() / "hold");
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(
        launch({"--fail-plan-allocation", "7", "--fail-plan-allocations", "1",
                "--hold-load", hold.path(), "--failing-warning-ms", "200"}));
    ASSERT_TRUE(hold.release());  // the start's load
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::string unit_seven = one_device(ONE_POINT);
    const std::string unit_one = "unit_id: 1\n";
    const std::size_t found = unit_seven.find(unit_one);
    ASSERT_NE(found, std::string::npos);
    unit_seven.replace(found, unit_one.size(), "unit_id: 7\n");
    add_version(2, ID_B, generation_hash(), unit_seven);
    set_active(2);
    ASSERT_TRUE(hold.release());  // version 2's load: out of memory
    ASSERT_TRUE(warns_with_count(driver(), "1"));
    EXPECT_EQ(field_of_record(driver().err(), FAILING, 0, "CONFIG_ID"), ID_B);
    ASSERT_TRUE(hold.release());  // the retry applies
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    ASSERT_TRUE(logs(driver(), std::string(FAILING_ENDED)));
    EXPECT_EQ(field_of_record(driver().err(), FAILING_ENDED, 0, "OUTCOME"),
              "applied");
    EXPECT_TRUE(stops_cleanly());
}

// D-320 (Q3): ruling 11B's reload that is not applied after the detach is
// an episode that lasts until `active` moves: the recovery applies the
// running configuration, not the new one, so the WARNING goes on after it;
// a version activated later that applies ends it.
TEST_F(LiveReload, AReloadNotAppliedAfterTheDetachWarnsUntilActiveMoves) {
    const fs::path faults = temp_dir() / "faults";
    start_tagd(channels());
    add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
    set_active(1);
    ASSERT_TRUE(launch({"--reload-fallback-bytes", "1", "--fault-loads",
                        faults.string(), "--failing-warning-ms", "200"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    std::ofstream(faults) << "1\n";
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-recovered")"));
    const std::size_t at_recovery = failing_count(driver().err());
    EXPECT_TRUE(driver().wait_for_error(
        [&](std::string_view err) { return failing_count(err) > at_recovery; },
        WAIT_LIMIT))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), std::string(FAILING_ENDED)))
        << driver().err();
    EXPECT_EQ(field_of_record(driver().err(), FAILING, 0, "CONFIG_ID"), ID_B);
    const std::string id_3(ID_LENGTH, '3');
    add_version(3, id_3, generation_hash(), one_device(ONE_POINT));
    set_active(3);
    ASSERT_TRUE(applied_through_the_detach(ID_3_TAG, 2));
    ASSERT_TRUE(logs(driver(), std::string(FAILING_ENDED)));
    EXPECT_EQ(field_of_record(driver().err(), FAILING_ENDED, 0, "OUTCOME"),
              "applied");
    EXPECT_TRUE(stops_cleanly());
}

// D-327 (#502): scada-tagd stopped (SIGSTOP) until the tag library reports
// it down (TD 10.1, its heartbeat timeout HEARTBEAT_TIMEOUT), then
// continued. The fixture continues it in its teardown, so that a failed
// test never leaves it stopped.
class TagdDown : public StoreStart {
protected:
    static constexpr std::string_view DOWN = R"(MESSAGE_ID="driver-tagd-down")";
    static constexpr std::string_view BACK = R"(MESSAGE_ID="driver-tagd-back")";

    void SetUp() override {
        StoreStart::SetUp();
        short_tagd_heartbeat();
    }

    // scada-tagd running with version 1 active.
    void with_version_one() {
        start_tagd(channels());
        add_version(1, ID_A, generation_hash(), one_device(ONE_POINT));
        set_active(1);
    }

    // scada-tagd stopped until the driver warns that it is down.
    ::testing::AssertionResult tagd_seen_down() {
        if (!stop_tagd()) {
            return ::testing::AssertionFailure() << "scada-tagd not stopped";
        }
        return logs(driver(), std::string(DOWN));
    }

    // scada-tagd continued until the driver notices it is back.
    ::testing::AssertionResult tagd_seen_back() {
        if (!continue_tagd()) {
            return ::testing::AssertionFailure() << "scada-tagd not continued";
        }
        return logs(driver(), std::string(BACK));
    }
};

// The WARNING at once with the first time down, the status text's prefix
// meanwhile; the driver runs on; the NOTICE when scada-tagd is back, with
// the same first time, and "running" again.
TEST_F(TagdDown, AStoppedTagdIsWarnedAndItsReturnNoticed) {
    with_version_one();
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    ASSERT_TRUE(tagd_seen_down());
    EXPECT_TRUE(receives_status(listener(), "STATUS=scada-tagd down since ",
                                "; running"));
    const std::string first =
        field_of_record(driver().err(), DOWN, 0, "FIRST_TIME_US");
    EXPECT_FALSE(first.empty());
    EXPECT_FALSE(field_of_record(driver().err(), DOWN, 0, "DOWN_S").empty());
    ASSERT_TRUE(tagd_seen_back());
    const std::string err = driver().err();
    EXPECT_EQ(field_of_record(err, BACK, 0, "FIRST_TIME_US"), first);
    EXPECT_FALSE(field_of_record(err, BACK, 0, "DOWN_S").empty());
    EXPECT_EQ(count_of(err, DOWN), 1U) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-load-dropped")")) << err;
    EXPECT_TRUE(receives(listener(), "STATUS=running"));
    EXPECT_TRUE(stops_cleanly());
}

// The WARNING again every period (here 300 ms) while scada-tagd stays
// down, each with the same first time.
TEST_F(TagdDown, TheWarningRepeatsWhileTagdStaysDown) {
    with_version_one();
    ASSERT_TRUE(launch({"--failing-warning-ms", "300"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    ASSERT_TRUE(tagd_seen_down());
    ASSERT_TRUE(driver().wait_for_error(
        [](std::string_view err) { return count_of(err, DOWN) >= 2; },
        WAIT_LIMIT))
        << driver().err();
    const std::string err = driver().err();
    EXPECT_EQ(field_of_record(err, DOWN, 1, "FIRST_TIME_US"),
              field_of_record(err, DOWN, 0, "FIRST_TIME_US"));
    ASSERT_TRUE(tagd_seen_back());
    EXPECT_TRUE(stops_cleanly());
}

// The start's load, ended while scada-tagd is down, is held, not dropped:
// nothing runs until scada-tagd is back, and then it applies.
TEST_F(TagdDown, AStartLoadIsHeldUntilTagdIsBack) {
    with_version_one();
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    const int held = hold.wait_held();
    ASSERT_GE(held, 0);
    ASSERT_TRUE(tagd_seen_down());
    ASSERT_TRUE(HoldFifo::let_go(held));
    ASSERT_TRUE(receives_status(listener(), "STATUS=scada-tagd down since ",
                                "; loaded; waiting for scada-tagd to apply it"))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-running")"))
        << driver().err();
    ASSERT_TRUE(tagd_seen_back());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-load-dropped")"))
        << driver().err();
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_A_TAG; }));
    EXPECT_TRUE(stops_cleanly());
}

// A version committed while a load is held replaces it: the held one is
// dropped, never applied over the newer, and the newer applies once
// scada-tagd is back (the lead's ruling on #502).
TEST_F(TagdDown, ANewerVersionReplacesTheHeldLoad) {
    with_version_one();
    const HoldFifo hold(temp_dir() / "hold");
    ASSERT_TRUE(launch({"--hold-load", hold.path()}));
    const int held = hold.wait_held();
    ASSERT_GE(held, 0);
    ASSERT_TRUE(tagd_seen_down());
    ASSERT_TRUE(HoldFifo::let_go(held));
    ASSERT_TRUE(receives_status(listener(), "STATUS=scada-tagd down since ",
                                "; loaded; waiting for scada-tagd to apply it"))
        << driver().err();
    add_version(2, ID_B, generation_hash(), one_device(ONE_POINT));
    set_active(2);
    ASSERT_TRUE(hold.release());  // version 2's load, held too
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-dropped")"));
    EXPECT_EQ(
        field_of_record(driver().err(), R"(MESSAGE_ID="driver-load-dropped")",
                        0, "CONFIG_ID"),
        ID_A);
    ASSERT_TRUE(tagd_seen_back());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(has(driver().err(),
                    std::string("CONFIG_ID=\"") + std::string(ID_B) + "\""));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_TRUE(stops_cleanly());
}

// A live reload is applied while scada-tagd is down, as before #502: the
// generation it runs in is unchanged (the lead's ruling on #502, (ii)).
TEST_F(TagdDown, ALiveReloadIsAppliedWhileTagdIsDown) {
    with_version_one();
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    ASSERT_TRUE(tagd_seen_down());
    add_version(2, ID_B, generation_hash(),
                one_device(ONE_POINT, "        timeout: 2s\n"));
    set_active(2);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(driver().err(), std::string(BACK))) << driver().err();
    ASSERT_TRUE(tagd_seen_back());
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.drv-test.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }));
    EXPECT_TRUE(stops_cleanly());
}

}  // namespace
}  // namespace scada::test::driver_it
