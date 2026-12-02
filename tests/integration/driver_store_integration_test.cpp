// A driver started from the version store (driver interface contract 10;
// configuration schemas contract 13.5, 13.7; slice 8a-3b; the review of
// 8a-3, Q1, Q2, B1 to B3): scada-drv-test --store against scada-tagd and
// the test protocol's simulator, with a store written as scada-conf writes
// it.

#include "compile_fixture.h"
#include "driver_fixture.h"
#include "requester.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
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
constexpr std::uint64_t APPLIED = 1;
constexpr std::uint64_t REFUSED = 2;
constexpr std::uint64_t OLD = 3;
// An output's mode MANUAL, and the reason NOT_SUPPORTED of a result (DI
// 9.4: the reason in the upper 16 bits).
constexpr std::int64_t MANUAL = 2;
constexpr std::int32_t NOT_SUPPORTED = 24 << 16;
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
    void add_version(scada::confstore::VersionNumber number,
                     std::string_view config_id, const std::string& hash,
                     std::string_view yaml,
                     const std::vector<std::string>& sources = {}) {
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
        }
        file->process_settings.generation_change_limit = "5s";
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
    bool launch(std::vector<std::string> extra = {}) {
        std::optional<ChildProcess> sim = sim_with_value();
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

    static std::optional<ChildProcess> sim_with_value() {
        return start_sim({"--map", "1", "3", "0", "3", "--set", "1", "3", "1",
                          std::to_string(SIM_VALUE)});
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

    // Lets one load go on: opens the write end, which waits until a load
    // opened the read end, writes one byte and closes it, so that a write
    // never meets a reader that has gone.
    [[nodiscard]] bool release() const {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const int writer = ::open(path_.c_str(), O_WRONLY | O_CLOEXEC);
        if (writer < 0) {
            return false;
        }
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

}  // namespace
}  // namespace scada::test::driver_it
