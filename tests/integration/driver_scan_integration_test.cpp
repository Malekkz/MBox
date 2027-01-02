// A driver of local I/O (#107 slice 107-c1b1, D-305): scada-drv-scan-test
// runs `Driver(const Hal&, ...)` from a version store on the test HAL with
// scripted faults, against scada-tagd. Its tags are written by the scan
// thread (owner `io.scan`), its channels opened and retried by the main
// thread, and at a stop the channels are closed, then the HAL destroyed,
// then the tag database detached. Each wait is on a condition with a
// time-out.

#include "compile_fixture.h"
#include "driver_fixture.h"
#include "iio_dummy.h"
#if SCADA_IT_GPIO_SIM
#include "gpio_sim.h"
#include "line_order.h"
#include "scada/common/fd.h"
#include "scada/driver/check.h"
#include "scada/io/files_estimate.h"
#include "scada/io/gpio_kernel.h"
#include "scada/io/io_hal.h"
#include "scada/test/child_process.h"
#include "scada/test/compaction.h"
#include "scada/test/scheduling.h"
#include "scada/test/skip.h"
#endif
#include "requester.h"
#include "scada/common/clock.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <gtest/gtest.h>
#include <sys/resource.h>
#include <sys/utsname.h>

#include <charconv>
#include <limits>

#if SCADA_IT_GPIO_SIM
#include <fcntl.h>
#include <linux/gpio.h>
#include <sys/ioctl.h>
#endif
#include <sched.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGTERM is POSIX's, declared here
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <ios>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

namespace fs = std::filesystem;

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers): the test data

constexpr std::string_view ID_A =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view ID_B =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr std::uint64_t ID_B_TAG = 0xBBBB'BBBB'BBBB'BBBBU;
constexpr std::string_view ID_C =
    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
constexpr std::uint64_t ID_C_TAG = 0xCCCC'CCCC'CCCC'CCCCU;
constexpr std::int64_t SOME_TIME_MS = 1'700'000'000'000;

// Channel c1 of the test HAL: input `button` on line 3 and input `other`
// on line 4, INT64 tags so that the fixture's tag set types them. The
// back-off (1 s, doubling to 2 s) keeps a failed or absent channel BAD for
// a second or more, so that a test's reads see it, and still brings the
// retries of 13.5 within a few seconds.
constexpr std::string_view INPUTS =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1, reconnect: { min: 1s, max: 2s } }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        points:\n"
    "          - { name: button, value_type: int64, address: { line: 3, "
    "direction: input } }\n"
    "          - { name: other, value_type: int64, address: { line: 4, "
    "direction: input } }\n";

// INPUTS with the channel's largest back-off raised from 2 s to 3 s: a
// change a protocol driver hands over live (DI 3.2), on the same tag set.
constexpr std::string_view INPUTS_SLOWER_RETRY =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1, reconnect: { min: 1s, max: 3s } }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        points:\n"
    "          - { name: button, value_type: int64, address: { line: 3, "
    "direction: input } }\n"
    "          - { name: other, value_type: int64, address: { line: 4, "
    "direction: input } }\n";

// `yaml` with c1 on the scan thread by an explicit `scan: every_cycle`
// (D-421): a test whose subject is not placement or the slow-call move
// keeps its channel there, whether or not the run is granted SCHED_FIFO
// (D-410: the rule is never armed for an explicit placement).
std::string every_cycle(std::string yaml) {
    constexpr std::string_view MAP = "channel: { name: c1,";
    yaml.replace(yaml.find(MAP), MAP.size(),
                 "channel: { name: c1, scan: every_cycle,");
    return yaml;
}

// The driver's log of a run placed by every_cycle: c1 placed on the scan
// thread for its explicit `scan`, and never moved (D-421).
::testing::AssertionResult placed_explicitly(const std::string& err) {
    if (err.find(R"(MESSAGE_ID="io-channel-moved")") != std::string::npos) {
        return ::testing::AssertionFailure() << "moved: " << err;
    }
    for (std::size_t at = err.find(R"(MESSAGE_ID="io-channel-placement")");
         at != std::string::npos;
         at = err.find(R"(MESSAGE_ID="io-channel-placement")", at + 1)) {
        const std::size_t end = err.find('\n', at);
        const std::string_view line = std::string_view(err).substr(
            at, end == std::string::npos ? std::string::npos : end - at);
        if (line.find(R"(CHANNEL="c1")") == std::string_view::npos) {
            continue;
        }
        if (line.find(R"(PLACEMENT="scan")") == std::string_view::npos ||
            line.find(R"(WHY="scan_explicit")") == std::string_view::npos) {
            return ::testing::AssertionFailure() << "placed: " << line;
        }
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << "no placement: " << err;
}

// Channel c1 with `button` and a second local channel c2 with input
// `knob` on line 6.
constexpr std::string_view TWO_CHANNELS =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1 }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        points:\n"
    "          - { name: button, value_type: int64, address: { line: 3, "
    "direction: input } }\n"
    "  - protocol: io\n"
    "    file: drivers/io/c2.yaml\n"
    "    channel: { name: c2 }\n"
    "    devices:\n"
    "      - name: d2\n"
    "        points:\n"
    "          - { name: knob, value_type: int64, address: { line: 6, "
    "direction: input } }\n";

// The tags of channel c1, all of the scan thread's owner (CS 12.5: every
// local channel writes `io.scan`), with its system tags; `io` itself is
// the main thread's, with the `sys.proc.io.*` tags.
ChannelTags inputs_tags(std::vector<std::string> extra = {}) {
    ChannelTags channel{
        .name = "c1", .tags = {"d1.button", "d1.other"}, .owner = "io.scan"};
    for (std::string& tag : extra) {
        channel.tags.push_back(std::move(tag));
    }
    return channel;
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

// The counts scada-drv-scan-test prints once its HAL is destroyed.
struct HalCounts {
    std::uint64_t opens = 0;
    std::uint64_t closes = 0;
    std::uint64_t calls_after_close = 0;
    std::uint64_t attempts = 0;
    // The attempts by kind, and those with an output at the level written
    // last (#636).
    std::uint64_t start = 0;
    std::uint64_t reopen = 0;
    std::uint64_t level = 0;
    std::uint64_t reconfigures = 0;  // reconfigure_channel's calls (D-404)
};

// The line `scan-test: opens=A closes=B calls_after_close=C attempts=D
// start=E reopen=F level=G` of `err`, once, at the start of a line; nothing
// if it is missing, malformed or printed twice.
std::optional<HalCounts> hal_counts(std::string_view err) {
    constexpr std::string_view PREFIX = "\nscan-test: ";
    const std::size_t found = err.find(PREFIX);
    if (found == std::string_view::npos ||
        err.find(PREFIX, found + PREFIX.size()) != std::string_view::npos) {
        return std::nullopt;
    }
    // The counts, after the prefix, to the end of their line.
    const std::size_t start = found + PREFIX.size();
    const std::size_t end = err.find('\n', start);
    std::istringstream line(std::string(
        err.substr(start, end == std::string_view::npos ? end : end - start)));
    HalCounts counts;
    std::string word;
    int seen = 0;
    while (line >> word) {
        const std::size_t equals = word.find('=');
        if (equals == std::string::npos) {
            return std::nullopt;
        }
        const std::string key = word.substr(0, equals);
        const std::uint64_t value = std::stoull(word.substr(equals + 1));
        if (key == "opens") {
            counts.opens = value;
        } else if (key == "closes") {
            counts.closes = value;
        } else if (key == "calls_after_close") {
            counts.calls_after_close = value;
        } else if (key == "attempts") {
            counts.attempts = value;
        } else if (key == "start") {
            counts.start = value;
        } else if (key == "reopen") {
            counts.reopen = value;
        } else if (key == "level") {
            counts.level = value;
        } else if (key == "reconfigures") {
            counts.reconfigures = value;
        } else {
            return std::nullopt;
        }
        ++seen;
    }
    constexpr int KEYS = 8;
    if (seen != KEYS) {
        return std::nullopt;
    }
    return counts;
}

// True when one line of `err` holds every one of `parts`.
bool has_record(std::string_view err,
                const std::vector<std::string_view>& parts) {
    std::size_t start = 0;
    while (start < err.size()) {
        std::size_t end = err.find('\n', start);
        if (end == std::string_view::npos) {
            end = err.size();
        }
        const std::string_view line = err.substr(start, end - start);
        bool all = true;
        for (const std::string_view part : parts) {
            all = all && line.find(part) != std::string_view::npos;
        }
        if (all) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

// Waits until one line of `process`'s standard error holds every one of
// `parts`: a record logged while the process runs reaches the captured
// error some time after the effect the test saw (#666).
::testing::AssertionResult logs_record(
    ChildProcess& process, const std::vector<std::string_view>& parts) {
    if (process.wait_for_error(
            [&](std::string_view err) { return has_record(err, parts); },
            WAIT_LIMIT)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << "no record in: " << process.err();
}

bool good(const scada_value& value, std::int64_t expected) {
    return good_with(value, expected);
}

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::string_view RETIMED = R"(MESSAGE_ID="io-scan-retimed")";

class ScanProcess : public DriverProcess {
protected:
    // The command sources of the next `add_active` (CS 12.3); none: no
    // command thread runs.
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a fixture's setting for the fixtures built on it
    std::vector<std::string> sources;
    // The next `add_active`'s `generation_change_limit` (CS 13.5, G6).
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): as `sources`
    std::string change_limit = "5s";
    // The area's panel, a BOOL tag that is true for local; empty: none.
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): as `sources`
    std::string panel_input;
    // The next `add_active`'s `control_attach_grace` (DI 8.13.2, rule 3).
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): as `sources`
    std::string attach_grace = "60s";

    ScanProcess() {
        process_name = "io";
        driver_command = "SCADA_DRV_SCAN_TEST_COMMAND";
    }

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

    // `versions/<number>` with its meta.json and the expanded file of
    // process io, `expanded/io.json`, as scada-conf writes them, made
    // `active`. `period` is its `scan_period` (CS 13.3); empty: the file
    // has none, as a version written before the key was.
    void add_active(scada::confstore::VersionNumber number,
                    std::string_view config_id, std::string_view yaml,
                    std::string_view period = "10ms") {
        const fs::path dir =
            store_ / "versions" / scada::confstore::version_name(number);
        fs::create_directories(dir / "expanded");
        scada::confstore::Meta meta;
        meta.version = number;
        meta.author = {0, "root"};
        meta.time_ms = SOME_TIME_MS;
        meta.config_id = std::string(config_id);
        meta.config_hash = generation_hash();
        meta.expanded_format = "1";
        const scada::Result<std::string> text =
            scada::confstore::write_meta(meta);
        ASSERT_TRUE(text.ok());
        std::ofstream(dir / "meta.json") << text.value();
        std::optional<scada::conf::ExpandedConfig> file =
            scada::driver::test::expanded_of(yaml);
        if (!file.has_value()) {
            FAIL() << "the YAML did not expand";
        }
        file->process = "io";
        file->config_id = std::string(config_id);
        file->config_hash = meta.config_hash;
        file->sources = sources;
        for (scada::conf::OutputAuthority& authority : file->authority) {
            // The file expanded_of parsed the YAML as.
            authority.at.file = "drivers/modbus/c1.yaml";
            authority.at.line = 1;
            authority.at.column = 1;
            if (!panel_input.empty()) {
                authority.local_blocks_auto = "true";
                authority.panel_input = panel_input;
                authority.panel_active = "true";
            }
        }
        file->process_settings.generation_change_limit = change_limit;
        file->process_settings.control_attach_grace = attach_grace;
        // Required for `io` alone (CS 13.3); the lowest priority, so that
        // a run as root, where SCHED_FIFO is granted, takes the least from
        // the other tests while the stall test spins.
        file->process_settings.io_priority = "2";
        file->process_settings.scan_period =
            period.empty() ? "10ms" : std::string(period);
        ASSERT_TRUE(scada::conf::resolve_process_settings(
            file->process_settings, file->process));
        const scada::Result<std::string> expanded =
            scada::conf::write_expanded_config(*file);
        ASSERT_TRUE(expanded.ok()) << expanded.status().message();
        std::string written = expanded.value();
        if (period.empty()) {
            constexpr std::string_view KEY = R"(,"scan_period":"10ms")";
            const std::size_t key = written.find(KEY);
            ASSERT_NE(key, std::string::npos);
            written.erase(key, KEY.size());
        }
        std::ofstream(dir / "expanded" / "io.json") << written;
        const fs::path temporary = store_ / "active.tmp";
        fs::remove(temporary);
        fs::create_symlink(scada::confstore::link_target(number), temporary);
        fs::rename(temporary, store_ / "active");
    }

    // scada-drv-scan-test on the store with `extra`; false if it did not
    // start.
    bool launch(const std::vector<std::string>& extra = {}) {
        std::vector<std::string> args{"--store", store_.string()};
        if (!runtime_dir_.empty()) {
            args.insert(args.end(), {"--runtime-dir", runtime_dir_.string()});
        }
        args.insert(args.end(), extra.begin(), extra.end());
        std::optional<ChildProcess> driver = start_driver(args);
        if (!driver.has_value()) {
            return false;
        }
        driver_.emplace(std::move(*driver));
        return true;
    }

    // Generation 1 of the inputs tree, scada-tagd on its tag set, and the
    // driver with `extra`, observed.
    bool start_inputs(const std::vector<std::string>& extra,
                      std::string_view period = "10ms") {
        return start_inputs_in(INPUTS, extra, period);
    }
    // The same with `yaml` for the inputs tree.
    bool start_inputs_in(std::string_view yaml,
                         const std::vector<std::string>& extra,
                         std::string_view period = "10ms") {
        start_tagd({inputs_tags()});
        add_active(1, ID_A, yaml, period);
        if (HasFatalFailure() || !launch(extra)) {
            return false;
        }
        observe();
        return true;
    }

    void set_runtime_dir(fs::path dir) { runtime_dir_ = std::move(dir); }
    [[nodiscard]] const fs::path& runtime_dir() const { return runtime_dir_; }
    [[nodiscard]] const fs::path& store() const { return store_; }

    ChildProcess& driver() {
        if (!driver_.has_value()) {
            std::abort();
        }
        return *driver_;
    }

    // `tag` reads so that `holds` is true. A change made before the
    // observer subscribed is not in its ring, so a read, not a change, is
    // what is waited for.
    ::testing::AssertionResult reads_so(
        const std::string& tag,
        const std::function<bool(const scada_value&)>& holds) {
        // What was read instead, each quality and flags once, for the
        // message.
        std::string seen;
        const auto noted = [&](const scada_value& value) {
            const std::string each = " " + std::to_string(value.quality) + "/" +
                                     std::to_string(value.quality_flags);
            if (seen.find(each) == std::string::npos) {
                seen += each;
            }
            return holds(value);
        };
        if (eventually(handle(tag), noted)) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << tag << " never read so; read quality/flags" << seen << ": "
               << driver().err();
    }

    // `tag` reads `expected`, GOOD.
    ::testing::AssertionResult reads(const std::string& tag,
                                     std::int64_t expected) {
        if (eventually(handle(tag), [expected](const scada_value& value) {
                return good(value, expected);
            })) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << tag << " never read " << expected
               << " GOOD: " << driver().err();
    }

    // The scan thread sleeps `period_ns` from deadline to deadline, for the
    // `times`-th time since the start (scan_period_probe.cpp). The probe is
    // linked into scada-drv-scan-test only, never into a product build.
    ::testing::AssertionResult scans_at(std::int64_t period_ns,
                                        std::size_t times = 1) {
        const std::string line =
            "scan-period: ns=" + std::to_string(period_ns) + "\n";
        if (driver().wait_for_error(
                [&](std::string_view err) {
                    return count_of(err, line) >= times;
                },
                WAIT_LIMIT)) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << "no scan at " << period_ns << " ns: " << driver().err();
    }

    // Waits until `io` publishes `config_id`, reading `tag` at each poll: a
    // failure if the wait ends without it, or if any read was not `value`,
    // GOOD.
    ::testing::AssertionResult adopts_while_good(std::uint64_t config_id,
                                                 const std::string& tag,
                                                 std::int64_t value) {
        const std::uint32_t input = handle(tag);
        std::size_t blips = 0;
        const bool adopted = eventually(handle("sys.proc.io.config_id"),
                                        [&](const scada_value& published) {
                                            if (!good(read(input), value)) {
                                                ++blips;
                                            }
                                            return published.value == config_id;
                                        });
        if (adopted && blips == 0) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << (adopted ? "adopted" : "not adopted") << ", " << blips
               << " reads of " << tag << " not good: " << driver().err();
    }

    // SIGTERM ends the driver with exit 0; its HAL's counts. A failure, and
    // zero counts, if it does not stop so or prints none.
    HalCounts stop_cleanly() {
        const std::optional<ChildEnding> ending = end_with(driver(), SIGTERM);
        if (!ending.has_value() || ending->by_signal ||
            ending->number != EXIT_OK) {
            ADD_FAILURE() << "no clean stop: " << driver().err();
            return {};
        }
        return counts();
    }

    // The counts the driver printed; a failure, and zero counts, if it
    // printed none.
    HalCounts counts() {
        const std::optional<HalCounts> printed = hal_counts(driver().err());
        if (!printed.has_value()) {
            ADD_FAILURE() << "no single scan-test line: " << driver().err();
            return {};
        }
        return *printed;
    }

private:
    fs::path store_;
    // scada-io's runtime directory (D-354); empty for the framework's test
    // driver, which has none.
    fs::path runtime_dir_;
    std::optional<ChildProcess> driver_;
};

// a. Each input line reaches its tag, GOOD: the high line 1, the low one 0.
// The tests of ScanProcess that must see the system tags' counters written
// while the process runs, every 10 s (DI 11.1, D-389), or their tag stand
// still past that period: a suite of their own, so that `.scan` is no
// longer than on main and its part has room for their waits (D-270;
// the lead, #697).
class ScanCounters : public ScanProcess {};

TEST_F(ScanProcess, EachInputLineReachesItsTag) {
    ASSERT_TRUE(start_inputs({"--input-high", "3"}));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("d1.other", 0));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.attempts, 1U);
}

// b. An open that answers FAILED leaves the channel's points BAD with
// COMM_FAIL; the main thread retries it at the back-off, and the inputs
// read GOOD once it opens.
TEST_F(ScanProcess, AFailedOpenIsRetriedUntilTheInputsReadGood) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--fail-opens", "2"}));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="failed")"));
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) != 0;
    }));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("d1.other", 0));
    const HalCounts counts = stop_cleanly();
    // Two refused, the third opened; none after it.
    EXPECT_EQ(counts.attempts, 3U);
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
}

// b. An open that answers ABSENT leaves the points BAD with 5.2's ABSENT:
// without COMM_FAIL, and NOT_INIT since they were never read (DI 5.2, the
// outcome table; 13.5). It is retried at the channel's largest back-off,
// and the inputs then read GOOD.
TEST_F(ScanProcess, AnAbsentChannelIsBadAbsentUntilItIsFoundAgain) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--absent-opens", "1"}));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="absent")"));
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) == 0 &&
               (value.quality_flags & SCADA_FLAG_NOT_INIT) != 0;
    }));
    EXPECT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.attempts, 2U);
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
}

// b2. A channel whose chip goes away after the open (#525, DI 13.5,
// D-346): its reads answer GONE, the scan ends it and hands it back, the
// main thread closes it and opens it again as ABSENT at its largest
// back-off. Meanwhile its points read 5.2's ABSENT (BAD, no COMM_FAIL),
// its device CONNECTING and the channel's state 0. The chip is still away
// at the first reopen, then back: the channel reads again with no restart,
// and each change is logged once.
TEST_F(ScanProcess, AGoneChannelIsAbsentThenComesBackWithoutARestart) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--gone-after-reads", "20",
                              "--absent-reopens", "1"}));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="gone" WAS="open")"));
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) == 0;
    }));
    EXPECT_TRUE(reads("sys.dev.d1.state", 1));  // CONNECTING
    EXPECT_TRUE(reads("sys.drv.c1.state", 0));
    EXPECT_TRUE(reads("sys.dev.d1.points_absent", 2));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="open" WAS="gone")"));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("sys.dev.d1.state", 3));  // RUNNING
    EXPECT_TRUE(reads("sys.dev.d1.points_absent", 0));
    const HalCounts counts = stop_cleanly();
    // `connects` as the stop wrote it (written every 10 s, D-389).
    EXPECT_EQ(read(handle("sys.drv.c1.connects")).value, 2U);
    EXPECT_EQ(counts.opens, 2U);
    EXPECT_EQ(counts.closes, 2U);
    EXPECT_EQ(counts.calls_after_close, 0U);
    EXPECT_EQ(counts.attempts, 3U);  // the first, the ABSENT one, the reopen
    EXPECT_EQ(count_of(driver().err(), R"(STATE="absent")"), 0U)
        << driver().err();
}

// b2h. The same on a helper thread (13.1, 13.5; D-406): the helper's read
// answers GONE, the helper lets the state go before its answer, the scan
// ends the channel and hands it back, and the reopened state is handed to
// the same helper. Nothing is called on a state after its close.
TEST_F(ScanProcess, AGoneHelperChannelIsAbsentThenComesBackWithoutARestart) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--gone-after-reads", "20",
                              "--absent-reopens", "1", "--helper"}));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="gone" WAS="open")"));
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) == 0;
    }));
    EXPECT_TRUE(reads("sys.dev.d1.state", 1));  // CONNECTING
    EXPECT_TRUE(reads("sys.drv.c1.state", 0));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="open" WAS="gone")"));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("sys.dev.d1.state", 3));  // RUNNING
    const HalCounts counts = stop_cleanly();
    // `connects` as the stop wrote it (written every 10 s, D-389).
    EXPECT_EQ(read(handle("sys.drv.c1.connects")).value, 2U);
    EXPECT_EQ(counts.opens, 2U);
    EXPECT_EQ(counts.closes, 2U);
    EXPECT_EQ(counts.calls_after_close, 0U);
    EXPECT_EQ(counts.attempts, 3U);
    // One helper, started once, served both opens.
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="io-helper-started")"), 1U)
        << driver().err();
}

// b2r. The tests' assumption of realtime (D-410): scada-drv-scan-test's
// --assume-realtime reaches the scan, which logs it once at its start, and
// the run is otherwise a plain one. Its thresholds are the unit tests'.
TEST_F(ScanProcess, TheTestsRealtimeAssumptionIsLoggedOnce) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--assume-realtime"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-realtime-assumed")"))
        << driver().err();
    EXPECT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="io-realtime-assumed")"),
              1U)
        << driver().err();
}

// b2s. 13.1's move with the tests' assumption (D-410): three slow reads
// on the scan thread move the channel to a helper, logged once; the move
// lasts until the process restarts, so a reload in place (d2d-2) and a
// generation change each place it on a helper, WHY `moved`, though the
// HAL's placement says the scan thread. Every open is closed by the stop,
// and no HAL call follows a close.
TEST_F(ScanProcess, AMovedChannelStaysOnAHelperAcrossAReloadAndAGeneration) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--assume-realtime",
                              "--slow-read-after", "2", "--slow-read-ms", "5",
                              "--slow-read-count", "3"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-channel-moved")"))
        << driver().err();
    EXPECT_TRUE(has_record(
        driver().err(), {R"(MESSAGE_ID="io-channel-moved")", R"(CHANNEL="c1")",
                         R"(SLOW_CALLS="3")", R"(THREAD="io.h0")"}))
        << driver().err();
    EXPECT_TRUE(reads("d1.button", 1));
    constexpr std::string_view MOVED = R"(PLACEMENT="helper" WHY="moved")";
    // A reload in place (D-404, d2d-2): the scan is rebuilt with a new
    // opener, which marks the channel moved before its state is handed
    // over into it (`prepare_rebuild`), so the rebuilt scan has it on a
    // helper too.
    add_active(2, ID_B, INPUTS_SLOWER_RETRY, "20ms");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    EXPECT_TRUE(driver().wait_for_error(
        [&](std::string_view err) { return count_of(err, MOVED) >= 1; },
        WAIT_LIMIT))
        << driver().err();
    EXPECT_TRUE(reads("d1.button", 1));
    // Another tag set: a generation change.
    prepare_tag_set({inputs_tags({"d1.extra"})});
    add_active(3, ID_C, INPUTS);
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    EXPECT_TRUE(driver().wait_for_error(
        [&](std::string_view err) { return count_of(err, MOVED) >= 2; },
        WAIT_LIMIT))
        << driver().err();
    observe();
    EXPECT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 3U);
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.calls_after_close, 0U);
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="io-channel-moved")"), 1U)
        << driver().err();
}

// b2t. A channel MOVING when a reload in place pauses the scan (d2d-2;
// C++'s revised ruling on PR 683): the move is made, as at a generation's
// end (D-410). The test holds the main thread's end of the move
// (`--hold-moves`), so the channel is MOVING, its HAL calls stopped (its
// request count stands still), when the reload comes. The reload remembers
// it as moved, `io-channel-moved` THREAD `none` once, and the rebuilt scan's
// opener puts it on a helper, WHY `moved`, which starts. Its state was
// handed over once: one open, one close at the stop, no call after it.
TEST_F(ScanCounters, AChannelMovingAtALocalReloadIsOnAHelperAfterIt) {
    const fs::path hold = temp_dir() / "hold-moves";
    std::ofstream(hold) << "held\n";
    // Line 3 as the test sets it (`--input-file`), high to begin with.
    const fs::path input = temp_dir() / "input";
    std::ofstream(input) << "3 1\n";
    ASSERT_TRUE(start_inputs(
        {"--input-file", input.string(), "--reconfigure-same",
         "--assume-realtime", "--slow-read-after", "2", "--slow-read-ms", "5",
         "--slow-read-count", "3", "--hold-moves", hold.string()}));
    ASSERT_TRUE(reads("d1.button", 1));
    // MOVING: the requests stand still, so their tag, written only when it
    // changes, ages past the 10 s at which counters are published (DI 11.1,
    // D-389), by the 1.5 s of margin it had over the 1 s period before.
    constexpr std::int64_t STILL_NS = 11'500'000'000;
    EXPECT_TRUE(eventually(handle("sys.dev.d1.requests"),
                           [](const scada_value& value) {
                               return value.value > 0 &&
                                      value.age_ns > STILL_NS;
                           }))
        << "the channel never went MOVING";
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="io-channel-moved")"), 0U)
        << driver().err();
    add_active(2, ID_B, INPUTS_SLOWER_RETRY);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    constexpr std::string_view MOVED = R"(PLACEMENT="helper" WHY="moved")";
    ASSERT_TRUE(logs(driver(), MOVED)) << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-helper-started")"))
        << driver().err();
    {
        const std::string& err = driver().err();
        EXPECT_EQ(count_of(err, R"(MESSAGE_ID="io-channel-moved")"), 1U) << err;
        EXPECT_TRUE(has_record(err, {R"(MESSAGE_ID="io-channel-moved")",
                                     R"(CHANNEL="c1")", R"(THREAD="none")"}))
            << err;
        EXPECT_LT(err.find(R"(MESSAGE_ID="io-channel-moved")"), err.find(MOVED))
            << err;
    }
    // Served by the new helper (SCADA on #687): the input changed after the
    // reload reaches its tag both ways, not a value carried over.
    std::ofstream(input) << "3 0\n";
    EXPECT_TRUE(reads("d1.button", 0)) << driver().err();
    std::ofstream(input) << "3 1\n";
    EXPECT_TRUE(reads("d1.button", 1)) << driver().err();
    fs::remove(hold);
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// b3. A live re-time while the channel is gone (DI 12, D-323): the reload
// is applied, and the channel opened again scans at the new period.
TEST_F(ScanProcess, AChannelGoneDuringARetimeComesBackAtTheNewPeriod) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--gone-after-reads", "5",
                              "--absent-reopens", "1"},
                             "50ms"));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="gone" WAS="open")"));
    add_active(2, ID_B, INPUTS, "20ms");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="open" WAS="gone")"));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(scans_at(20 * NS_PER_MS));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 2U);
    EXPECT_EQ(counts.closes, 2U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// b4. A sample of another kind than its point's raw type (DI 5.1, 11.3;
// D-376): a backend's fault. The point is BAD with OUT_OF_RANGE, the sample
// is counted in the device's `invalid`, and the main thread logs
// `io-sample-kind` once for the device, however many scans follow; the
// other input is read as usual.
TEST_F(ScanCounters, ASampleOfAnotherKindIsBadCountedAndLoggedOnce) {
    // Point 0 of c1: d1's `button`, read as a bool.
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--wrong-kind-point", "0"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-sample-kind")"));
    EXPECT_TRUE(has_record(
        driver().err(),
        {R"(MESSAGE_ID="io-sample-kind")", R"(CHANNEL="c1")", R"(DEVICE="d1")",
         R"(POINT="button")", R"(KIND="unsigned")", R"(RAW_TYPE="bool")"}))
        << driver().err();
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_OUT_OF_RANGE) != 0;
    }));
    EXPECT_TRUE(reads_so("d1.other", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD;
    }));
    // Many scans later, each sample counted, the record still once.
    constexpr std::uint64_t SCANS = 50;
    EXPECT_TRUE(reads_so("sys.dev.d1.invalid", [](const scada_value& value) {
        return value.value >= SCANS;
    }));
    (void)stop_cleanly();
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="io-sample-kind")"), 1U)
        << driver().err();
}

// c. A scan that stops cycling (a read that never returns, without a
// system call) is a stall of the scan thread: logged with THREAD `scan
// thread`, and the process exits EXIT_STALL at once, destroying nothing
// (no counts printed).
TEST_F(ScanProcess, AScanThatStopsCyclingEndsTheProcessAsAStall) {
    ASSERT_TRUE(
        start_inputs({"--input-high", "3", "--stall-after-reads", "5"}));
    ASSERT_TRUE(ends_with(driver(), EXIT_STALL));
    EXPECT_TRUE(has_record(driver().err(), {R"(MESSAGE_ID="driver-stall")",
                                            R"(THREAD="scan thread")"}))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), "\nscan-test: ")) << driver().err();
}

// d. A generation change detaches, reattaches and runs the next
// generation's scan, without aborting (no path reaches `protocol_of`);
// the channel is closed at the detach and opened again, and every open
// is closed by the stop.
TEST_F(ScanProcess, AGenerationChangeRunsTheNextGeneration) {
    ASSERT_TRUE(start_inputs({"--input-high", "3"}));
    ASSERT_TRUE(reads("d1.button", 1));
    // Another tag set: a new generation, which retires the running one.
    prepare_tag_set({inputs_tags({"d1.extra"})});
    add_active(2, ID_B, INPUTS);
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.io.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }))
        << driver().err();
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("d1.other", 0));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 2U);
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// f. A stop signal: the scan thread is joined, the channel closed, then
// the HAL destroyed (it prints its counts) and the database detached:
// exit 0, every open closed, no HAL call after a close.
TEST_F(ScanProcess, AStopSignalClosesEveryChannelBeforeTheHalGoes) {
    ASSERT_TRUE(start_inputs({"--input-high", "3"}));
    ASSERT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// f2. The same stop while the scan thread is inside a read: each read
// after the first five is held for up to 300 ms, or until a channel is
// closed. The stop joins the scan thread before it closes the channel
// (D-305: step 3 before step 5), so no held read ever sees its channel
// closed; a close before the join would end the held read at once and its
// read would follow the close. On the scan thread explicitly (D-421): a
// run granted SCHED_FIFO would move it after three held reads.
TEST_F(ScanProcess, AChannelIsClosedOnlyAfterTheScanThreadIsJoined) {
    ASSERT_TRUE(
        start_inputs_in(every_cycle(std::string(INPUTS)),
                        {"--input-high", "3", "--hold-reads-after", "5"}));
    ASSERT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
    EXPECT_TRUE(placed_explicitly(driver().err()));
}

// h. A channel placed on a helper (13.1, 13.5 `placement`; D-359): its
// placement and its helper's start are logged, and its inputs reach their
// tags through the helper, one exchange later.
TEST_F(ScanProcess, EachInputLineReachesItsTagThroughAHelper) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--helper"}));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("d1.other", 0));
    EXPECT_TRUE(
        logs_record(driver(), {R"(MESSAGE_ID="io-channel-placement")",
                               R"(CHANNEL="c1")", R"(PLACEMENT="helper")",
                               R"(WHY="helper_explicit")", R"(BUS="none")"}));
    EXPECT_TRUE(
        logs_record(driver(), {R"(MESSAGE_ID="io-helper-started")",
                               R"(CHANNEL="c1")", R"(THREAD="io.h0")"}));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// h2. The stop while the helper is inside a read: each read after the
// first five is held for up to 300 ms, or until a channel is closed. The
// helpers are joined after the scan and before any channel is closed
// (D-305 step 4 before step 5), so no held read ever sees its channel
// closed.
TEST_F(ScanProcess, AHelperChannelIsClosedOnlyAfterItsHelperIsJoined) {
    // The call bound the 300 ms hold needs (D-421): past it, a paused
    // machine could give the helper up at the stop.
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--hold-reads-after", "5",
                              "--helper", "--call-bound-ms", "300"}));
    ASSERT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
    EXPECT_TRUE(logs_record(
        driver(), {R"(MESSAGE_ID="io-channel-placement")",
                   R"(PLACEMENT="helper")", R"(CALL_BOUND_NS="300000000")"}));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="io-helper-stuck")"))
        << driver().err();
}

// h4. A helper stuck in a call while the process runs (107-f1b; DI 13.1,
// 0.38; D-359): one read is held for 1.5 s, past the stall bound of the test
// HAL's channel (its 10 ms call bound plus 1 s). The scan applies it as a
// failed call: the inputs BAD COMM_FAIL and the device DEMOTED, the process
// running on. The late result is applied, and the device is RUNNING again
// after 10 OK reads.
TEST_F(ScanProcess, AHelperStuckInACallIsAFailedCallAndTheProcessRunsOn) {
    ASSERT_TRUE(start_inputs(
        {"--input-high", "3", "--slow-read-after", "20", "--helper"}));
    ASSERT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) != 0;
    })) << driver().err();
    EXPECT_TRUE(reads("sys.dev.d1.state", 4));  // DEMOTED
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("sys.dev.d1.state", 3));  // RUNNING
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-helper-stalled")"));
    EXPECT_TRUE(has_record(
        driver().err(), {R"(MESSAGE_ID="io-helper-stalled")", R"(CHANNEL="c1")",
                         R"(CALL_BOUND_NS="10000000")", R"(EPISODES="1")"}))
        << driver().err();
    // The return has no record of its own (the SCADA ruling on Q1).
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-device-recovered")"));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// h5. A helper stuck at the stop (107-f1b-2; DI 13.1, C2; D-359): one read
// held 8 s, far past the 10 ms bound plus 1 s, and the stop asked for once
// the scan saw the stall. The bounded wait gives up on the helper at once
// (its call has run past its own bound): `io-helper-stuck` names the call,
// and the process ends with the stall's status through `std::_Exit`, its
// channel never closed and nothing destroyed, well before the read returns.
TEST_F(ScanProcess, AHelperStuckAtTheStopEndsTheProcessAsAStall) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--slow-read-after", "20",
                              "--slow-read-ms", "8000", "--helper"}));
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-helper-stalled")"));
    const auto asked = std::chrono::steady_clock::now();
    const std::optional<ChildEnding> ending = end_with(driver(), SIGTERM);
    ASSERT_TRUE(ending.has_value()) << driver().err();
    const ChildEnding ended = ending.value_or(ChildEnding{});
    EXPECT_FALSE(ended.by_signal) << driver().err();
    EXPECT_EQ(ended.number, EXIT_STALL) << driver().err();
    // Within the 11 s cap and long before the 8 s read ends.
    EXPECT_LT(std::chrono::steady_clock::now() - asked,
              std::chrono::seconds(5));
    EXPECT_TRUE(
        has_record(driver().err(),
                   {R"(MESSAGE_ID="io-helper-stuck")", R"(CHANNEL="c1")",
                    R"(CALL="read_inputs")", R"(CALL_BOUND_NS="10000000")"}))
        << driver().err();
    // Ended by std::_Exit: the HAL was never destroyed, so it printed no
    // counts, and the stuck channel was never closed.
    EXPECT_FALSE(hal_counts(driver().err()).has_value()) << driver().err();
}

// h5b. With `--destroy-unjoined`, the Driver's own unjoined path is run
// over a stuck helper (driver.h): it destroys nothing the helper still uses,
// so the stuck channel is never closed and no call reaches a closed state.
TEST_F(ScanProcess, TheUnjoinedPathLeavesAStuckHelpersChannelOpen) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--slow-read-after", "20",
                              "--slow-read-ms", "8000", "--helper",
                              "--destroy-unjoined"}));
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-helper-stalled")"));
    const std::optional<ChildEnding> ending = end_with(driver(), SIGTERM);
    ASSERT_TRUE(ending.has_value()) << driver().err();
    EXPECT_EQ(ending.value_or(ChildEnding{}).number, EXIT_STALL)
        << driver().err();
    const HalCounts printed = counts();
    EXPECT_EQ(printed.opens, 1U);
    EXPECT_EQ(printed.closes, 0U);
    EXPECT_EQ(printed.calls_after_close, 0U);
}

// h6. The same at a generation change, which ends the helper's channel: the
// wait gives up on it, and the process ends with the stall's status rather
// than start the next generation beside a thread still in a call.
TEST_F(ScanProcess, AHelperStuckAtAGenerationChangeEndsTheProcessAsAStall) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--slow-read-after", "20",
                              "--slow-read-ms", "8000", "--helper"}));
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-helper-stalled")"));
    prepare_tag_set({inputs_tags({"d1.extra"})});
    add_active(2, ID_B, INPUTS);
    restart_tagd();
    EXPECT_TRUE(ends_with(driver(), EXIT_STALL)) << driver().err();
    EXPECT_TRUE(has_record(
        driver().err(), {R"(MESSAGE_ID="io-helper-stuck")", R"(CHANNEL="c1")",
                         R"(CALL="read_inputs")"}))
        << driver().err();
    EXPECT_FALSE(
        has(driver().err(), R"(MESSAGE_ID="driver-generation-changed")"))
        << driver().err();
    // Hazard 4 of D-404: no hand-over. The scripted HAL answers every
    // `reconfigure_channel` FAILED, which logs this: none was called.
    EXPECT_FALSE(
        has(driver().err(), R"(MESSAGE_ID="io-channel-handover-failed")"))
        << driver().err();
}

// h3. A generation change with a helper channel: the helper of the first
// generation is joined before its channel closes, the next generation's
// opens again on a helper, and every open is closed with no call after.
TEST_F(ScanProcess, AGenerationChangeWithAHelperRunsTheNextGeneration) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--helper"}));
    ASSERT_TRUE(reads("d1.button", 1));
    prepare_tag_set({inputs_tags({"d1.extra"})});
    add_active(2, ID_B, INPUTS);
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.io.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }))
        << driver().err();
    EXPECT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 2U);
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// g. A start that fails after the opener exists (a point's tag missing,
// found when the scan thread's handles are resolved) ends the run, exit
// 1, without hanging, with every opened channel closed.
TEST_F(ScanProcess, AFailedStartAfterTheAssignClosesWhatItOpened) {
    omit_tag("d1.other");
    ASSERT_TRUE(start_inputs({"--input-high", "3"}));
    ASSERT_TRUE(fails_start(driver(), "d1.other"));
    const HalCounts printed = counts();
    EXPECT_EQ(printed.closes, printed.opens);
    EXPECT_EQ(printed.calls_after_close, 0U);
}

// h. A new active version on the same tag set with a change of the io file
// (a slower retry and the period): handed over live by the scan's rebuild in
// place (D-404), never the detach. The HAL reconfigures its channel (each
// line SAME), so it counts one open, closed by the stop; the input reads
// GOOD through the reload, and the rebuilt scan runs at the new period.
TEST_F(ScanCounters, AChangedFileIsHandedOverLiveByARebuildInPlace) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--reconfigure-same"}));
    ASSERT_TRUE(reads("d1.button", 1));
    std::size_t blips = 0;
    const std::uint32_t button = handle("d1.button");
    // Its changes so far: the rebuilt scan takes its state over (D-404),
    // so the reload changes neither its value nor its quality nor its
    // flags, not even for a moment.
    const std::uint32_t changes = read(button).change_count;
    // And its device's counters go on from where they were: no display
    // shows a reload that keeps the device (SCADA).
    const std::uint32_t requests_tag = handle("sys.dev.d1.requests");
    constexpr std::uint64_t SOME_REQUESTS = 50;
    ASSERT_TRUE(eventually(requests_tag, [](const scada_value& value) {
        return value.value >= SOME_REQUESTS;
    }));
    const std::uint64_t requests = read(requests_tag).value;
    add_active(2, ID_B, INPUTS_SLOWER_RETRY, "20ms");
    EXPECT_TRUE(eventually(handle("sys.proc.io.config_id"),
                           [&](const scada_value& value) {
                               if (!good(read(button), 1)) {
                                   ++blips;
                               }
                               return value.value == ID_B_TAG;
                           }))
        << driver().err();
    EXPECT_EQ(blips, 0U) << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    EXPECT_FALSE(
        has(driver().err(), R"(MESSAGE_ID="io-channel-handover-failed")"))
        << driver().err();
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("d1.other", 0));
    EXPECT_TRUE(scans_at(20 * NS_PER_MS));
    EXPECT_EQ(read(button).change_count, changes)
        << "the reload changed the input's tag";
    ASSERT_TRUE(eventually(requests_tag, [requests](const scada_value& value) {
        return value.value != requests;
    }));
    EXPECT_GT(read(requests_tag).value, requests)
        << "the device's request count started again";
    // The take-over is logged as one, not as an open (DI 11.3, SCADA's
    // ruling on d2d-2): the first open's record and the hand-over's.
    {
        const std::string& err = driver().err();
        EXPECT_TRUE(has_record(
            err, {R"(MESSAGE_ID="io-channel-open")", R"(CHANNEL="c1")",
                  R"(STATE="open")", R"(WAS="handed")", "INFO"}))
            << err;
        EXPECT_EQ(count_of(err, R"(STATE="open" WAS="not_tried")"), 1U) << err;
    }
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.reconfigures, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// h1. The same with two local channels, both on the one scan thread: the
// plan pairs channels with the configuration, not with the threads (C++'s
// condition 4), so the reload is applied live, never refused.
TEST_F(ScanProcess, AReloadOfTwoLocalChannelsIsHandedOverLive) {
    start_tagd(
        {ChannelTags{.name = "c1", .tags = {"d1.button"}, .owner = "io.scan"},
         ChannelTags{.name = "c2", .tags = {"d2.knob"}, .owner = "io.scan"}});
    add_active(1, ID_A, TWO_CHANNELS);
    ASSERT_TRUE(launch({"--input-high", "3", "--reconfigure-same"}));
    observe();
    ASSERT_TRUE(reads("d1.button", 1));
    std::string slower(TWO_CHANNELS);
    constexpr std::string_view KEY = "channel: { name: c2 }";
    slower.replace(slower.find(KEY), KEY.size(),
                   "channel: { name: c2, reconnect: { min: 1s, max: 3s } }");
    add_active(2, ID_B, slower);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    const std::string& err = driver().err();
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-refused")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-fallback")")) << err;
    EXPECT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 2U);
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.reconfigures, 2U);
}

// h2. A new active version whose io file is the running one's but for its
// `config_id`, as a commit that changes only another process's file makes
// (D-324): reloaded live. The running configuration stays, the new
// `config_id` and `config_state` 1 are written, and no channel is ended or
// opened: the HAL counts one open and its close at the stop, and the input
// reads GOOD through the reload.
TEST_F(ScanProcess, AnIdenticalFileReloadsLiveWithoutTouchingAChannel) {
    ASSERT_TRUE(start_inputs({"--input-high", "3"}));
    ASSERT_TRUE(reads("d1.button", 1));
    add_active(2, ID_B, INPUTS);
    std::size_t blips = 0;
    const std::uint32_t button = handle("d1.button");
    EXPECT_TRUE(eventually(handle("sys.proc.io.config_id"),
                           [&](const scada_value& value) {
                               if (!good(read(button), 1)) {
                                   ++blips;
                               }
                               return value.value == ID_B_TAG;
                           }))
        << driver().err();
    EXPECT_EQ(blips, 0U) << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(
        eventually(handle("sys.proc.io.config_state"),
                   [](const scada_value& value) { return value.value == 1; }))
        << driver().err();
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    constexpr std::string_view OPENED = R"(CHANNEL="c1" STATE="open")";
    EXPECT_EQ(count_of(driver().err(), OPENED), 1U) << driver().err();
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// The record of `err` that holds `line`, the first, or an empty view.
std::string_view record_of(std::string_view err, std::string_view line) {
    const std::size_t found = err.find(line);
    if (found == std::string_view::npos) {
        return {};
    }
    const std::size_t begin = err.rfind('\n', found);
    const std::size_t from = begin == std::string_view::npos ? 0 : begin + 1;
    const std::size_t end = err.find('\n', found);
    return err.substr(from, end == std::string_view::npos
                                ? std::string_view::npos
                                : end - from);
}

// Receives messages until a status text that starts with `prefix` and ends
// with `suffix` arrives; watchdog, READY and other status messages before it
// are skipped.
::testing::AssertionResult receives_status_from(NotifyListener& listener,
                                                std::string_view prefix,
                                                std::string_view suffix = {}) {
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
                   << "...'";
        }
    }
}

// h4. After a live adopt, the running configuration names the new
// version (the C++ review of PR 500): a new generation of the same tag
// set then reuses it with no load (D-213), as after any other apply.
TEST_F(ScanProcess, AnIdenticalReloadThenANewGenerationReusesTheConfiguration) {
    ASSERT_TRUE(start_inputs({"--input-high", "3"}));
    ASSERT_TRUE(reads("d1.button", 1));
    add_active(2, ID_B, INPUTS);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    // The same tag set again: a new generation with the same
    // `config_hash`, whose version is still 2.
    const fs::path generation = fs::canonical(base() / "current");
    fs::permissions(generation, fs::perms::owner_all);
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-reused")"));
    const std::string err = driver().err();
    EXPECT_TRUE(
        has(std::string(record_of(err, R"(MESSAGE_ID="driver-config-reused")")),
            R"(CONFIG_ID=")" + std::string(ID_B) + R"(")"))
        << err;
    EXPECT_EQ(count_of(err, R"(MESSAGE_ID="driver-loading")"), 1U) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-config-released")")) << err;
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.proc.io.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }))
        << driver().err();
    EXPECT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 2U);
    EXPECT_EQ(counts.closes, counts.opens);
}

// h3. The live path settles a failing episode as the hand-over does
// (D-320, D-324; the systems review of PR 500): the identical file's
// reload fails for a reason that passes until the WARNING
// `driver-load-failing` is logged, then a retry applies it live. The
// NOTICE `driver-load-failing-ended` says OUTCOME applied, no WARNING
// follows, and `systemctl status` says "running" again.
TEST_F(ScanProcess, AnIdenticalReloadThatAppliesEndsTheFailingEpisode) {
    const fs::path faults = temp_dir() / "faults";
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--fault-loads",
                              faults.string(), "--failing-warning-ms", "200"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    // Enough failures that the WARNING, due 200 ms into the episode, is
    // logged before the retry that applies.
    std::ofstream(faults) << "3\n";
    add_active(2, ID_B, INPUTS);
    constexpr std::string_view FAILING = R"(MESSAGE_ID="driver-load-failing")";
    constexpr std::string_view FAILING_ENDED =
        R"(MESSAGE_ID="driver-load-failing-ended")";
    ASSERT_TRUE(logs(driver(), std::string(FAILING)));
    EXPECT_TRUE(receives_status_from(listener(), "STATUS=load failing since "));
    ASSERT_TRUE(logs(driver(), std::string(FAILING_ENDED)));
    const std::string err = driver().err();
    EXPECT_TRUE(
        has(std::string(record_of(err, FAILING_ENDED)), R"(OUTCOME="applied")"))
        << err;
    EXPECT_TRUE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-fallback")")) << err;
    EXPECT_TRUE(receives(listener(), "STATUS=running"));
    EXPECT_TRUE(eventually(
        handle("sys.proc.io.config_id"),
        [](const scada_value& value) { return value.value == ID_B_TAG; }))
        << driver().err();
    // Ended: no WARNING after the end.
    const std::size_t warnings = count_of(driver().err(), FAILING);
    constexpr std::chrono::seconds PAST_PERIODS{1};
    EXPECT_FALSE(driver().wait_for_error(
        [&](std::string_view text) {
            return count_of(text, FAILING) > warnings;
        },
        PAST_PERIODS))
        << driver().err();
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
}

// h5. A new active version that differs only in its scan period, as a
// commit that changes only the shortest task period makes (D-317): the
// scan is re-timed live, both ways across the whole range, 10 ms to 100 ms
// and back. No channel ends or opens, the input reads GOOD throughout, no
// stall is seen, and `io-scan-retimed` says each change once.
TEST_F(ScanProcess, APeriodOnlyChangeRetimesTheScanLive) {
    ASSERT_TRUE(start_inputs({"--input-high", "3"}));
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(scans_at(10 * NS_PER_MS));
    add_active(2, ID_B, INPUTS, "100ms");
    EXPECT_TRUE(adopts_while_good(ID_B_TAG, "d1.button", 1));
    ASSERT_TRUE(scans_at(100 * NS_PER_MS));
    add_active(3, ID_C, INPUTS, "10ms");
    EXPECT_TRUE(adopts_while_good(ID_C_TAG, "d1.button", 1));
    ASSERT_TRUE(scans_at(10 * NS_PER_MS, 2));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(
        eventually(handle("sys.proc.io.config_state"),
                   [](const scada_value& value) { return value.value == 1; }));
    ASSERT_TRUE(driver().wait_for_error(
        [](std::string_view err) {
            return count_of(err, R"(MESSAGE_ID="driver-reload-applied")") == 2;
        },
        WAIT_LIMIT))
        << driver().err();
    const HalCounts counts = stop_cleanly();
    const std::string err = driver().err();
    EXPECT_EQ(count_of(err, RETIMED), 2U) << err;
    EXPECT_TRUE(has_record(err, {RETIMED, R"(OLD_PERIOD_NS="10000000")",
                                 R"(NEW_PERIOD_NS="100000000")"}))
        << err;
    EXPECT_TRUE(has_record(err, {RETIMED, R"(OLD_PERIOD_NS="100000000")",
                                 R"(NEW_PERIOD_NS="10000000")"}))
        << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-fallback")")) << err;
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// h6. After a live re-time, a new generation of the same tag set reuses the
// running configuration (D-213) and scans at the new version's period, not
// at the one the configuration was loaded with.
TEST_F(ScanProcess, ARetimedConfigurationReusedKeepsItsNewPeriod) {
    ASSERT_TRUE(start_inputs({"--input-high", "3"}, "50ms"));
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(scans_at(50 * NS_PER_MS));
    add_active(2, ID_B, INPUTS, "20ms");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    ASSERT_TRUE(scans_at(20 * NS_PER_MS));
    fs::permissions(fs::canonical(base() / "current"), fs::perms::owner_all);
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-reused")"));
    // The new generation's scan thread, whose sleeps are noted anew.
    EXPECT_TRUE(scans_at(20 * NS_PER_MS, 2));
    // The main thread opens the channel after the scan has started: its
    // record a second time, so that the stop does not come before it.
    constexpr std::string_view OPENED = R"(CHANNEL="c1" STATE="open")";
    EXPECT_TRUE(driver().wait_for_error(
        [&](std::string_view err) { return count_of(err, OPENED) >= 2; },
        WAIT_LIMIT))
        << driver().err();
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(count_of(driver().err(), "scan-period: ns=50000000\n"), 1U)
        << driver().err();
    EXPECT_EQ(counts.opens, 2U);
}

// h7. A start's load that ends while scada-tagd is down is held until it is
// back (D-327), and only then applied: the scan runs at the period of its
// file from the first cycle, with nothing logged as a re-time.
TEST_F(ScanProcess, AStartLoadHeldWhileTagdIsDownScansAtItsPeriod) {
    const fs::path hold = temp_dir() / "hold-loads";
    std::ofstream(hold) << "held\n";
    short_tagd_heartbeat();
    ASSERT_TRUE(start_inputs(
        {"--input-high", "3", "--hold-loads", hold.string()}, "30ms"));
    ASSERT_TRUE(stop_tagd());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-tagd-down")"));
    fs::remove(hold);
    ASSERT_TRUE(
        receives_status_from(listener(), "STATUS=scada-tagd down since ",
                             "; loaded; waiting for scada-tagd to apply it"));
    EXPECT_FALSE(has(driver().err(), "scan-period: ")) << driver().err();
    ASSERT_TRUE(continue_tagd());
    ASSERT_TRUE(scans_at(30 * NS_PER_MS));
    EXPECT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    const std::string err = driver().err();
    // The first period the scan ran at, and the only one.
    EXPECT_EQ(count_of(err, "scan-period: "), 1U) << err;
    EXPECT_FALSE(has(err, RETIMED)) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-load-dropped")")) << err;
    EXPECT_EQ(counts.opens, 1U);
}

// i. Every local channel is the scan thread's (13.1): two channels whose
// tags are of two owners fail the start, naming the channel, and nothing
// is opened.
TEST_F(ScanProcess, LocalChannelsOfTwoOwnersAreRefused) {
    start_tagd(
        {ChannelTags{.name = "c1", .tags = {"d1.button"}, .owner = "io.scan"},
         ChannelTags{.name = "c2", .tags = {"d2.knob"}, .owner = "io.other"}});
    add_active(1, ID_A, TWO_CHANNELS);
    ASSERT_TRUE(launch());
    EXPECT_TRUE(fails_start(driver(),
                            "channel c2 writes another owner than the scan "
                            "thread's"));
    const HalCounts printed = counts();
    EXPECT_EQ(printed.attempts, 0U);
    EXPECT_EQ(printed.opens, 0U);
}

// i. A local channel whose tags are of the main thread's owner, `io`,
// fails the start (CS 12.5), and nothing is opened.
TEST_F(ScanProcess, ALocalChannelOfTheMainThreadsOwnerIsRefused) {
    start_tagd({ChannelTags{
        .name = "c1", .tags = {"d1.button", "d1.other"}, .owner = "io"}});
    add_active(1, ID_A, INPUTS);
    ASSERT_TRUE(launch());
    EXPECT_TRUE(fails_start(
        driver(), "channel c1 writes owner io, the main thread's (CS 12.5)"));
    const HalCounts printed = counts();
    EXPECT_EQ(printed.attempts, 0U);
    EXPECT_EQ(printed.opens, 0U);
}

// j. A Driver destroyed while its scan thread still runs (a stall, so
// `joined()` is false) leaves the scan runner, whose opener holds the
// channel's state: nothing is closed under the scan thread. The process
// then ends at once (std::_Exit), so the runner left is never reported as
// a leak.
TEST_F(ScanProcess, ADriverDestroyedUnjoinedClosesNothingUnderTheScan) {
    ASSERT_TRUE(start_inputs({"--input-high", "3", "--stall-after-reads", "5",
                              "--destroy-unjoined"}));
    ASSERT_TRUE(ends_with(driver(), EXIT_STALL));
    const HalCounts printed = counts();
    EXPECT_EQ(printed.opens, 1U);
    EXPECT_EQ(printed.closes, 0U);
}

// scada-io itself (#107 slice 107-c1b2): `run_process` over the simulator
// backend (DI 14), the state made by scada-io-sim and named by
// SCADA_IO_SIM_STATE, against scada-tagd.
constexpr std::string_view SIM_INPUTS =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1, backend: simulator, reconnect: { min: 1s, "
    "max: 2s } }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        points:\n"
    "          - { name: button, value_type: int64, address: { line: 3, "
    "direction: input } }\n"
    "          - { name: other, value_type: int64, address: { line: 4, "
    "direction: input } }\n";

// The words of the environment variable `name` split at `|` (an emulator
// first when cross-compiled), followed by `extra`.
std::vector<std::string> command_words(
    const char* name, std::initializer_list<std::string_view> extra) {
    std::vector<std::string> command;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const value = std::getenv(name);
    if (value == nullptr) {
        ADD_FAILURE() << name << " is not set";
        return command;
    }
    std::string_view rest(value);
    while (!rest.empty()) {
        const std::size_t end = rest.find('|');
        command.emplace_back(rest.substr(0, end));
        rest = end == std::string_view::npos ? std::string_view{}
                                             : rest.substr(end + 1);
    }
    command.insert(command.end(), extra.begin(), extra.end());
    return command;
}

// How many lines of `err` hold `part`.
std::size_t records_with(std::string_view err, std::string_view part) {
    std::size_t count = 0;
    for (std::size_t at = err.find(part); at != std::string_view::npos;
         at = err.find(part, at + part.size())) {
        ++count;
    }
    return count;
}

// True when a thread of process `pid` is named `name`
// (/proc/<pid>/task/<tid>/comm).
bool has_thread_named(int pid, std::string_view name) {
    std::error_code error;
    const fs::path tasks = fs::path("/proc") / std::to_string(pid) / "task";
    for (const fs::directory_entry& task :
         fs::directory_iterator(tasks, error)) {
        std::ifstream comm(task.path() / "comm");
        std::string line;
        if (std::getline(comm, line) && line == name) {
            return true;
        }
    }
    return false;
}

class IoProcess : public ScanProcess {
protected:
    IoProcess() {
        driver_command = "SCADA_IO_COMMAND";
        // scada-io takes the unit's command line only: the heartbeat is
        // the framework's default.
        driver_heartbeat_ms = false;
    }

    void SetUp() override {
        ScanProcess::SetUp();
        set_runtime_dir(temp_dir() / "run");
        ASSERT_TRUE(fs::create_directory(runtime_dir()));
        state_ = (temp_dir() / "io-sim-state").string();
        ASSERT_TRUE(sim({"create", "c1=3,4", "c2=7"}));
        // The child inherits it; set before any driver starts.
        // NOLINTNEXTLINE(concurrency-mt-unsafe): no driver runs yet
        ASSERT_EQ(::setenv("SCADA_IO_SIM_STATE", state_.c_str(), 1), 0);
    }

    void TearDown() override {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): every child has ended
        ::unsetenv("SCADA_IO_SIM_STATE");
        ScanProcess::TearDown();
    }

    // scada-io-sim on the state with `words`, exit 0.
    ::testing::AssertionResult sim(
        std::initializer_list<std::string_view> words) {
        return sim(
            std::span<const std::string_view>(words.begin(), words.size()));
    }
    ::testing::AssertionResult sim(const std::vector<std::string>& words) {
        const std::vector<std::string_view> views(words.begin(), words.end());
        return sim(std::span<const std::string_view>(views));
    }
    ::testing::AssertionResult sim(std::span<const std::string_view> words) {
        std::vector<std::string> command =
            command_words("SCADA_IO_SIM_COMMAND", {"--state", state_});
        command.insert(command.end(), words.begin(), words.end());
        std::optional<ChildProcess> tool = ChildProcess::start(command);
        if (!tool.has_value()) {
            return ::testing::AssertionFailure()
                   << "scada-io-sim did not start";
        }
        const std::optional<int> status =
            tool->wait_for_exit(std::chrono::seconds(10));
        if (status != 0) {
            return ::testing::AssertionFailure()
                   << "scada-io-sim failed: " << tool->err();
        }
        return ::testing::AssertionSuccess();
    }

    // Generation 1 of the simulator's inputs tree, scada-tagd on its tag
    // set, and scada-io, observed.
    bool start_io(std::string_view period = "10ms") {
        start_tagd({inputs_tags()});
        add_active(1, ID_A, SIM_INPUTS, period);
        if (HasFatalFailure() || !launch()) {
            return false;
        }
        observe();
        return true;
    }

    // SIGTERM ends scada-io with exit 0.
    ::testing::AssertionResult stops() {
        const std::optional<ChildEnding> ending = end_with(driver(), SIGTERM);
        if (!ending.has_value() || ending->by_signal ||
            ending->number != EXIT_OK) {
            return ::testing::AssertionFailure()
                   << "no clean stop: " << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    [[nodiscard]] const std::string& sim_state() const { return state_; }

private:
    std::string state_;
};

// h0. What the configuration disables is left alone (DI 3.5, 12; #517): the
// channel is never opened, the points stay BAD with NOT_INIT and without
// COMM_FAIL, and `sys.dev.<device>.state` reads 0. Beside it something
// enabled is scanned: once that reads GOOD, the opener has looked at every
// channel and the scan has run.
class IoDisabledProcess : public IoProcess {
protected:
    // scada-io on `yaml`, whose d1 is disabled, with `beside`, which is not.
    void start_beside(const std::vector<ChannelTags>& channels,
                      std::string_view yaml, const std::string& beside) {
        ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
        ASSERT_TRUE(sim({"set", "c1", "4", "1"}));
        ASSERT_TRUE(sim({"set", "c2", "7", "1"}));
        start_tagd(channels);
        add_active(1, ID_A, yaml);
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(launch());
        observe();
        ASSERT_TRUE(reads(beside, 1));
    }

    void expect_not_init(const std::string& tag) {
        const scada_value value = read(handle(tag));
        EXPECT_EQ(value.quality, SCADA_QUALITY_BAD) << tag;
        EXPECT_NE(value.quality_flags & SCADA_FLAG_NOT_INIT, 0) << tag;
        EXPECT_EQ(value.quality_flags & SCADA_FLAG_COMM_FAIL, 0) << tag;
    }

    void expect_state_0(const std::string& tag) {
        const scada_value value = read(handle(tag));
        EXPECT_EQ(value.quality, SCADA_QUALITY_GOOD) << tag;
        EXPECT_EQ(value.value, 0U) << tag;
    }

    // c1 with `channel` in its keys, beside c2, enabled, started.
    // `analog`: the points as IIO channels, for a channel of `iio`.
    void start_c1_beside_c2(std::string_view channel, bool analog) {
        std::string yaml(SIM_INPUTS);
        constexpr std::string_view BACKEND = "backend: simulator";
        yaml.replace(yaml.find(BACKEND), BACKEND.size(), channel);
        for (const auto& [line, iio] :
             {std::pair<std::string_view, std::string_view>{
                  "value_type: int64, address: { line: 3, direction: input",
                  "value_type: float64, address: { channel: in_voltage3"},
              {"value_type: int64, address: { line: 4, direction: input",
               "value_type: float64, address: { channel: in_voltage4"}}) {
            if (analog) {
                yaml.replace(yaml.find(line), line.size(), iio);
            }
        }
        yaml.append(
            "  - protocol: io\n"
            "    file: drivers/io/c2.yaml\n"
            "    channel: { name: c2, backend: simulator }\n"
            "    devices:\n"
            "      - name: d2\n"
            "        points:\n"
            "          - { name: sensor, value_type: int64, address: { line: "
            "7, direction: input } }\n");
        ChannelTags first = inputs_tags();
        if (analog) {
            first.tags.clear();
            first.typed_tags = {{"d1.button", "float64"},
                                {"d1.other", "float64"}};
        }
        start_beside({first, ChannelTags{.name = "c2",
                                         .tags = {"d2.sensor"},
                                         .owner = "io.scan"}},
                     yaml, "d2.sensor");
    }

    // c1 with `channel` in its keys is never opened, beside c2.
    void expect_channel_left_alone(std::string_view channel,
                                   bool analog = false) {
        start_c1_beside_c2(channel, analog);
        ASSERT_FALSE(HasFatalFailure());
        expect_not_init("d1.button");
        expect_not_init("d1.other");
        expect_state_0("sys.dev.d1.state");
        expect_state_0("sys.drv.c1.state");
        EXPECT_TRUE(stops());
        const std::string& err = driver().err();
        EXPECT_FALSE(has_record(
            err, {R"(MESSAGE_ID="io-channel-open")", R"(CHANNEL="c1")"}))
            << err;
        EXPECT_TRUE(has_record(
            err, {R"(MESSAGE_ID="io-channel-open")", R"(CHANNEL="c2")"}))
            << err;
    }
};

TEST_F(IoDisabledProcess, ADisabledChannelIsNeverOpened) {
    expect_channel_left_alone("backend: simulator, enabled: false");
}

// An `iio` channel is run (107-h1, D-403; it was not run before): one whose
// device is not on the unit opens ABSENT, with the backend's record, and the
// channel beside it is scanned. No unit has an IIO device of this name. The
// framework's "channel not run" (11.3), a disabled channel's path, is
// driver_integration_test's; scada-io gives it only where its build lacks
// the `gpio` backend.
TEST_F(IoDisabledProcess, AnIioChannelWithoutItsDeviceIsAbsent) {
    start_c1_beside_c2("backend: iio, device: scada-test-no-such-adc", true);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="absent")"));
    EXPECT_TRUE(logs(driver(), R"(MESSAGE_ID="io-iio-channel-not-opened")"));
    EXPECT_TRUE(stops());
    const std::string& err = driver().err();
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-channel-not-run")")) << err;
    EXPECT_TRUE(
        has_record(err, {R"(MESSAGE_ID="io-channel-open")", R"(CHANNEL="c2")"}))
        << err;
}

TEST_F(IoDisabledProcess, ADisabledDeviceOfAnOpenChannelIsNotRead) {
    start_beside(
        {ChannelTags{.name = "c1",
                     .tags = {"d1.button", "d2.other"},
                     .owner = "io.scan"}},
        "channels:\n"
        "  - protocol: io\n"
        "    file: drivers/io/c1.yaml\n"
        "    channel: { name: c1, backend: simulator }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        enabled: false\n"
        "        points:\n"
        "          - { name: button, value_type: int64, address: { line: 3, "
        "direction: input } }\n"
        "      - name: d2\n"
        "        points:\n"
        "          - { name: other, value_type: int64, address: { line: 4, "
        "direction: input } }\n",
        "d2.other");
    ASSERT_FALSE(HasFatalFailure());
    expect_not_init("d1.button");
    expect_state_0("sys.dev.d1.state");
    EXPECT_TRUE(stops());
}

// h. scada-io reads the simulator's input lines into their tags, GOOD, and
// stops with exit 0 at a stop signal.
TEST_F(IoProcess, ScadaIoReadsTheSimulatorsInputLines) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(sim({"set", "c1", "4", "0"}));
    ASSERT_TRUE(start_io());
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("d1.other", 0));
    // The scan thread is named, so that conformance test 29 finds it.
    EXPECT_TRUE(has_thread_named(driver().pid(), "io.scan"));
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    EXPECT_TRUE(reads("d1.button", 0));
    EXPECT_TRUE(stops());
}

// c1 with an output on line 4, where SIM_INPUTS reads one, and c2 without
// one. Its safe state is on.
constexpr std::string_view SIM_OUTPUT =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1, backend: simulator }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        points:\n"
    "          - { name: button, value_type: int64, address: { line: 3, "
    "direction: input } }\n"
    "          - { name: other, access: rw, storage: volatile, address: { "
    "line: 4, direction: output, at_start: hold } }\n"
    "outputs:\n"
    "  - { name: other_cmd, area: a, safe_state: on, kind: single, target: "
    "d1.other, no_feedback: true, on_shutdown: safe }\n";

// The stop step beside scada-io (13.4; D-354): scada-io-safe itself, on the
// record scada-io made or one the test puts in its place. scada-io serves
// no output yet, so what the step writes is of a configuration it did not
// run.
class IoStopStep : public IoProcess {
protected:
    struct Step {
        std::optional<int> status;
        std::string err;
    };

    // scada-io-safe, with the paths scada-io has.
    [[nodiscard]] std::optional<ChildProcess> start_step() {
        const std::vector<std::string> command = command_words(
            "SCADA_IO_SAFE_COMMAND",
            {"--store", store().string(), "--runtime-dir",
             runtime_dir().string(), "--base-dir", base().string(),
             "--tagd-uid", std::to_string(::geteuid())});
        return ChildProcess::start(command);
    }

    // The same, to its end.
    [[nodiscard]] Step stop_step() {
        std::optional<ChildProcess> step = start_step();
        if (!step.has_value()) {
            return {};
        }
        const std::optional<int> status =
            step->wait_for_exit(std::chrono::seconds(30));
        return {.status = status, .err = step->err()};
    }

    // The step to its end, started and awaited on the calling thread, whose
    // end would kill it; `normal`: its main thread was seen under
    // SCHED_OTHER.
    [[nodiscard]] Step step_seen_normal(bool& normal) {
        std::optional<ChildProcess> step = start_step();
        if (!step.has_value()) {
            return {};
        }
        normal = until([&step] {
            return ::sched_getscheduler(step->pid()) == SCHED_OTHER;
        });
        const std::optional<int> status =
            step->wait_for_exit(std::chrono::seconds(30));
        return {.status = status, .err = step->err()};
    }

    [[nodiscard]] std::string record() const {
        const std::ifstream file(runtime_dir() / "running");
        std::ostringstream text;
        text << file.rdbuf();
        return text.str();
    }
    // The record names `config_id` instead.
    void put_record(std::string_view config_id) {
        std::string text = record();
        const std::size_t place = text.find(ID_A);
        ASSERT_NE(place, std::string::npos) << text;
        text.replace(place, config_id.size(), config_id);
        std::ofstream(runtime_dir() / "running") << text;
    }

    // scada-io runs and holds its lines, and the record names a version
    // with an output on one of them.
    void hold_an_output_line() {
        start_tagd({inputs_tags()});
        add_active(2, ID_B, SIM_OUTPUT);
        add_active(1, ID_A, SIM_INPUTS);  // active again: scada-io runs it
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(launch());
        observe();
        ASSERT_TRUE(reads("sys.dev.d1.state", 3));
        put_record(ID_B);
    }

    void kill_driver() {
        const std::optional<ChildEnding> ending = end_with(driver(), SIGKILL);
        ASSERT_TRUE(ending.has_value() && ending->by_signal);
    }

    // `holds` within the wait's limit.
    static bool until(const std::function<bool()>& holds) {
        const auto end =
            std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!holds() && std::chrono::steady_clock::now() < end) {
            std::this_thread::yield();
        }
        return holds();
    }

    // The simulator's report of the writes to c1.
    [[nodiscard]] std::string writes() {
        std::vector<std::string> command = command_words(
            "SCADA_IO_SIM_COMMAND", {"--state", sim_state(), "report", "c1"});
        std::optional<ChildProcess> tool = ChildProcess::start(command);
        if (!tool.has_value() ||
            tool->wait_for_exit(std::chrono::seconds(10)) != 0) {
            ADD_FAILURE() << "scada-io-sim report failed";
            return {};
        }
        return tool->out();
    }
    [[nodiscard]] bool step_wrote() { return has(writes(), "scada-io-safe"); }
    // The simulator's opens of c1 answer REFUSED (#675).
    [[nodiscard]] bool sim_open_refused() {
        std::optional<ChildProcess> tool = ChildProcess::start(
            command_words("SCADA_IO_SIM_COMMAND",
                          {"--state", sim_state(), "open", "c1", "refused"}));
        return tool.has_value() &&
               tool->wait_for_exit(std::chrono::seconds(10)) == 0;
    }
};

// The configuration is recorded, with the generation, and follows a change;
// what a stop leaves is what ran last.
TEST_F(IoStopStep, TheConfigurationServedIsRecorded) {
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("sys.dev.d1.state", 3));
    EXPECT_TRUE(has(record(), "config_id " + std::string(ID_A) + "\n"));
    EXPECT_TRUE(has(record(), "\ngeneration 1\n")) << record();
    add_active(2, ID_B, SIM_INPUTS, "20ms");  // identical but the period
    EXPECT_TRUE(until([this] {
        return has(record(), "config_id " + std::string(ID_B) + "\n");
    })) << record();
    EXPECT_TRUE(stops());
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_TRUE(has_record(
        step.err, {R"(MESSAGE_ID="io-safe-loaded")", R"(SOURCE="running")"}))
        << step.err;
}

// 13.4: no line is opened while the record cannot be written; it is tried
// again, and the lines open once it can.
TEST_F(IoStopStep, NoLineOpensUntilTheConfigurationIsRecorded) {
    fs::remove(runtime_dir());
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-running-not-recorded")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="io-channel-open")"));
    EXPECT_TRUE(record().empty());
    ASSERT_TRUE(fs::create_directory(runtime_dir()));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_FALSE(record().empty());
    EXPECT_TRUE(stops());
}

// 13.4: a live reload applies nothing before its version is recorded. While
// the record cannot be written the running version and its period stay; once
// it can, the reload applies, and the record names it from then on.
TEST_F(IoStopStep, ALiveReloadAppliesOnlyOnceItIsRecorded) {
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("sys.dev.d1.state", 3));
    fs::remove_all(runtime_dir());
    add_active(2, ID_B, SIM_INPUTS, "20ms");  // identical but the period
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"));
    const std::string before = driver().err();
    EXPECT_TRUE(has(before, R"(MESSAGE_ID="io-running-not-recorded")"));
    EXPECT_FALSE(has(before, R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(before, R"(MESSAGE_ID="io-scan-retimed")"));
    ASSERT_TRUE(fs::create_directory(runtime_dir()));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-scan-retimed")"));
    kill_driver();
    EXPECT_TRUE(has(record(), "config_id " + std::string(ID_B) + "\n"))
        << record();
}

// A newer active version that scada-io refused, then a crash: the step uses
// the version that ran, and leaves the newer one's output alone. Both have
// the same config_hash, by which the newer would be chosen.
TEST_F(IoStopStep, AfterARefusedChangeAndACrashTheStepUsesWhatRan) {
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("sys.dev.d1.state", 3));
    add_active(2, ID_B, SIM_OUTPUT);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-refused")"));
    kill_driver();
    EXPECT_TRUE(has(record(), ID_A)) << record();
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_TRUE(has(step.err, R"(SOURCE="running")")) << step.err;
    EXPECT_FALSE(step_wrote());
}

// e2b. A live reload over the descriptor limit is refused, and the running
// configuration stays (#107 107-e2b; DI 0.75): no line written or released,
// the running record unchanged. c1 is SIM_OUTPUT's; c2 has ten analog
// inputs, on the simulator in A (no descriptor of its own) and on an IIO
// device in B (one attribute each): the same tags, so B is a live reload.
// The expanded files name no command source (the requester runs, as for
// any tree with an output, but nothing sends through it), so A needs at most
// 29 descriptors (28 and the simulator state), B after A 39.
std::string files_tree(std::string_view c2_channel, std::string_view prefix) {
    std::string text(SIM_OUTPUT.substr(0, SIM_OUTPUT.find("outputs:\n")));
    text +=
        "  - protocol: io\n"
        "    file: drivers/io/c2.yaml\n"
        "    channel: { name: c2, ";
    text += c2_channel;
    text +=
        " }\n"
        "    devices:\n"
        "      - name: d2\n"
        "        points:\n";
    for (int at = 0; at < 10; ++at) {
        text += "          - { name: a" + std::to_string(at) +
                ", value_type: float64, address: { channel: " +
                std::string(prefix) + std::to_string(at) + " } }\n";
    }
    text += SIM_OUTPUT.substr(SIM_OUTPUT.find("outputs:\n"));
    return text;
}

class IoFilesReload : public IoStopStep {
protected:
    // c1's tags, as the output tests have them, and c2's ten float64
    // inputs.
    static std::vector<ChannelTags> tags() {
        ChannelTags analog{.name = "c2", .tags = {}, .owner = "io.scan"};
        for (int at = 0; at < 10; ++at) {
            analog.typed_tags.emplace_back("d2.a" + std::to_string(at),
                                           "float64");
        }
        return {ChannelTags{.name = "c1",
                            .tags = {"d1.button"},
                            .owner = "io.scan",
                            .bool_tags = {"d1.other"},
                            .typed_tags = {{"other_cmd.failsafe", "int64"}}},
                analog};
    }
};

TEST_F(IoFilesReload, AReloadOverTheLimitIsRefusedAndTheRunningOneStays) {
    driver_nofile = 34;
    with_requester({.sources = {"cmd"}, .tags = {{"other_cmd.mode", "int64"}}});
    start_tagd(tags());
    add_active(1, ID_A, files_tree("backend: simulator", ""), "10ms");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(reads("sys.dev.d1.state", 3)) << driver().err();
    const std::string written = writes();
    const std::string recorded = record();
    add_active(2, ID_B, files_tree("backend: iio, device: adc", "in_voltage"),
               "10ms");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-refused")"));
    const std::string& err = driver().err();
    const std::string refusal(
        record_of(err, R"(MESSAGE_ID="driver-reload-refused")"));
    EXPECT_TRUE(has(refusal, "io-files-short")) << refusal;
    const std::string short_of(
        record_of(err, R"(MESSAGE_ID="io-files-short")"));
    EXPECT_TRUE(has(short_of, R"(ESTIMATE="39")")) << short_of;
    EXPECT_TRUE(has(short_of, R"(LIMIT="34")")) << short_of;
    EXPECT_TRUE(has(short_of, R"(FIRST="no")")) << short_of;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
    // Nothing was written or released, and the record still names A.
    EXPECT_EQ(writes(), written);
    EXPECT_EQ(record(), recorded);
    EXPECT_TRUE(has(record(), ID_A)) << record();
    EXPECT_TRUE(reads("sys.dev.d1.state", 3));
    EXPECT_TRUE(stops());
}

// The simulator's lines are locked by the process that opened them (D-307):
// while it lives the step writes nothing, says so and fails; the kernel
// frees them at its death, and the step then writes the safe state.
TEST_F(IoStopStep, LinesAreHeldUntilTheirHolderDiesAndThenWritten) {
    hold_an_output_line();
    ASSERT_FALSE(HasFatalFailure());
    Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_ERROR) << step.err;
    EXPECT_TRUE(has_record(step.err, {R"(MESSAGE_ID="io-safe-write-failed")",
                                      R"(OUTPUT="other_cmd")"}))
        << step.err;
    EXPECT_FALSE(step_wrote());
    kill_driver();
    step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_TRUE(has_record(step.err,
                           {R"(MESSAGE_ID="io-safe-done")", R"(WRITTEN="1")"}))
        << step.err;
    // The level too: the output's safe state is on.
    const std::string report = writes();
    EXPECT_TRUE(has(report, "safe 4 1 applied scada-io-safe")) << report;
}

// Whatever policy the service manager starts it under, the step's main
// thread goes back to the normal scheduler (D-349, #545). SCHED_BATCH stands
// for a real-time one. The held line keeps the step running meanwhile.
TEST_F(IoStopStep, RunsUnderTheNormalSchedulerWhateverItsStarters) {
    hold_an_output_line();
    ASSERT_FALSE(HasFatalFailure());
    bool normal = false;
    Step step;
    ASSERT_TRUE(scada::test::run_under(SCHED_BATCH, [this, &normal, &step] {
        step = step_seen_normal(normal);
    }));
    EXPECT_TRUE(normal);
    EXPECT_EQ(step.status, EXIT_ERROR) << step.err;
    EXPECT_FALSE(has(step.err, "driver-thread-policy-inherited")) << step.err;
}

// Nothing to load is a failure the service manager shows (13.4); a record
// that cannot be used is said at ERROR and the old rule holds.
TEST_F(IoStopStep, NothingToLoadFailsAndAnUnusableRecordFallsBack) {
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("sys.dev.d1.state", 3));
    kill_driver();
    std::ofstream(runtime_dir() / "running") << "not a record\n";
    Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_TRUE(has_record(
        step.err,
        {R"(MESSAGE_ID="io-safe-running-unusable")", R"(REASON="refused")"}))
        << step.err;
    EXPECT_TRUE(has(step.err, R"(SOURCE="generation")")) << step.err;
    fs::remove(store() / "active");
    step = stop_step();
    EXPECT_EQ(step.status, EXIT_ERROR) << step.err;
    EXPECT_TRUE(has(step.err, R"(MESSAGE_ID="io-safe-not-loaded")"))
        << step.err;
}

// One demotion and one return of d1 of c1 in `err`, each logged once
// (D-344).
void expect_one_episode(const std::string& err) {
    EXPECT_EQ(records_with(err, "io-device-demoted"), 1U) << err;
    EXPECT_EQ(records_with(err, "io-device-recovered"), 1U) << err;
    EXPECT_TRUE(
        has_record(err, {R"(MESSAGE_ID="io-device-demoted")", R"(CHANNEL="c1")",
                         R"(DEVICE="d1")", R"(EPISODES="1")"}))
        << err;
}

// The memory lock's one record in `err`: locked, or refused with its errno.
void expect_one_memory_lock_record(const std::string& err) {
    const std::size_t locked = records_with(err, "io-memory-locked");
    const std::size_t refused = records_with(err, "io-memory-lock-refused");
    EXPECT_EQ(locked + refused, 1U) << err;
    // With the lock held, the WARNING of D-357 where the setting reads 1;
    // never without it.
    const bool movable =
        locked == 1 && scada::test::unevictable_compaction_setting() == "1";
    EXPECT_EQ(records_with(err, "io-locked-pages-movable"), movable ? 1U : 0U)
        << scada::test::unevictable_compaction_note() << "\n"
        << err;
    if (refused == 1) {
        EXPECT_TRUE(has_record(
            err, {R"(MESSAGE_ID="io-memory-lock-refused")", "ERRNO="}))
            << err;
    }
}

// i. The memory lock (D-312) is asked for once at the start and its
// outcome logged once: locked, or refused with its errno, after which the
// scan runs in the fallback mode (DI 2.5) and the inputs still read.
TEST_F(IoProcess, TheMemoryLockIsLoggedOnceAndARefusalStopsNothing) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    EXPECT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(stops());
    expect_one_memory_lock_record(driver().err());
}

// j. A HAL read error (every simulator call FAILED) makes the inputs BAD
// with COMM_FAIL, and they read GOOD again once the calls answer.
TEST_F(IoProcess, AReadErrorMakesTheInputsBadUntilTheCallsAnswerAgain) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(sim({"calls", "c1", "failed"}));
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) != 0;
    }));
    ASSERT_TRUE(sim({"calls", "c1", "ok"}));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(stops());
}

// A read GOOD whose value `holds`.
std::function<bool(const scada_value&)> good_so(
    std::function<bool(std::uint64_t)> holds) {
    return [holds = std::move(holds)](const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD && holds(value.value);
    };
}

// A read of a process that is gone (BAD with OWNER_DOWN, TD 10.1) whose
// stored value is `expected`.
std::function<bool(const scada_value&)> stored(std::uint64_t expected) {
    return [expected](const scada_value& value) {
        return (value.quality_flags & SCADA_FLAG_OWNER_DOWN) != 0 &&
               value.value == expected;
    };
}

// The tests of IoProcess that must see the system tags' counters or
// averages written while scada-io runs, every 10 s (DI 11.1, D-389), and
// the 4 s helper call: a suite of their own, so that its part of the
// CTest tests has room for their waits (D-270; the C++ review of PR 627).
class IoCounters : public IoProcess {};

// j1. The system tags of a local channel and its device (DI 11.1; #518,
// D-344): GOOD with their values while scada-io runs, each counter within
// its period of 10 s or so of its change (D-389).
TEST_F(IoCounters, TheSystemTagsReadGoodWhileRunning) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("sys.drv.c1.state", 2));  // connected
    EXPECT_TRUE(reads("sys.drv.c1.connects", 1));
    EXPECT_TRUE(reads("sys.drv.c1.secured", 0));
    EXPECT_TRUE(reads("sys.dev.d1.state", 3));  // RUNNING
    EXPECT_TRUE(reads("sys.dev.d1.requests_per_scan", 1));
    EXPECT_TRUE(reads("sys.dev.d1.errors", 0));
    EXPECT_TRUE(reads("sys.dev.d1.pacing_limited", 0));
    EXPECT_TRUE(stops());
}

// j1a. The counters, times and averages move at most once a second: 10 ms
// reads, 1 s writes.
TEST_F(IoCounters, TheCountersMoveWhileRunning) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    EXPECT_TRUE(
        reads_so("sys.dev.d1.requests",
                 good_so([](std::uint64_t value) { return value > 10; })));
    EXPECT_TRUE(
        reads_so("sys.dev.d1.last_ok_time", good_so([](std::uint64_t value) {
                     return std::bit_cast<std::int64_t>(value) > 0;
                 })));
    EXPECT_TRUE(
        reads_so("sys.drv.c1.requests_per_s", good_so([](std::uint64_t value) {
                     return std::bit_cast<double>(value) > 0.0;
                 })));
    EXPECT_TRUE(
        reads_so("sys.drv.c1.period.fast", good_so([](std::uint64_t value) {
                     return std::bit_cast<double>(value) > 0.0;
                 })));
    EXPECT_TRUE(stops());
}

// A `period.<group>` read within tolerance of `period_ms`: the scan's
// achieved period over its last 10 reads (DI 11.1, 0.36; D-344). The scan
// sleeps to absolute deadlines, so a late wake does not lengthen the
// average; the tolerance is for a loaded runner.
std::function<bool(const scada_value&)> near_period(double period_ms) {
    return good_so([period_ms](std::uint64_t value) {
        const auto read = std::bit_cast<double>(value);
        return read >= 0.9 * period_ms && read <= 1.5 * period_ms;
    });
}

// j1a2. Every group's period is the scan period, and follows a live
// re-time (the committee's ruling on #518, condition (2)).
TEST_F(IoCounters, EachGroupsPeriodIsTheScanPeriodAcrossARetime) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io("50ms"));
    EXPECT_TRUE(reads_so("sys.drv.c1.period.fast", near_period(50.0)));
    EXPECT_TRUE(reads_so("sys.drv.c1.period.slow", near_period(50.0)));
    add_active(2, ID_B, SIM_INPUTS, "20ms");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(reads_so("sys.drv.c1.period.fast", near_period(20.0)));
    EXPECT_TRUE(reads_so("sys.drv.c1.period.slow", near_period(20.0)));
    EXPECT_TRUE(stops());
}

// j1b. After the stop: the channel not connected, the device CONNECTING
// and the counters' last values, stored under the OWNER_DOWN of a process
// that is gone.
TEST_F(IoProcess, TheStopLeavesTheChannelNotConnectedAndTheLastCounts) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    // Read while running: the button's value came from a read_inputs call.
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(stops());
    EXPECT_TRUE(reads_so("sys.drv.c1.state", stored(0)));  // disconnected
    EXPECT_TRUE(reads_so("sys.dev.d1.state", stored(1)));  // CONNECTING
    // Flushed at the stop, before the 10 s period (D-389): every call
    // counted, at least the one the button was read by.
    EXPECT_GE(read(handle("sys.dev.d1.requests")).value, 1U);
}

// j1c. A HAL error makes the device DEMOTED (DI 3.5, 0.36; D-344), logged
// once, with its errors counted; once the calls answer again it is RUNNING
// after RECOVERY_CYCLES OK reads, and that is logged once too.
TEST_F(IoProcess, AHalErrorDemotesTheDeviceUntilTheCallsAnswerAgain) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("sys.dev.d1.state", 3));
    ASSERT_TRUE(sim({"calls", "c1", "failed"}));
    EXPECT_TRUE(reads("sys.dev.d1.state", 4));  // DEMOTED
    EXPECT_TRUE(reads("sys.drv.c1.state", 2));  // the channel stays open
    EXPECT_TRUE(
        reads_so("sys.dev.d1.last_status",
                 good_so([](std::uint64_t value) { return value != 0; })));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-device-demoted")"));
    ASSERT_TRUE(sim({"calls", "c1", "ok"}));
    EXPECT_TRUE(reads("sys.dev.d1.state", 3));
    EXPECT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-device-recovered")"));
    ASSERT_TRUE(stops());
    // The errors counted, as the stop wrote them (D-389).
    EXPECT_GT(read(handle("sys.dev.d1.errors")).value, 0U);
    expect_one_episode(driver().err());
}

// j0. A simulator channel on a helper whose every read takes 4 s, the
// tool's longest delay, within the simulator's call bound of 4.01 s: no call
// passes its bound plus 1 s, so it is not a stall (the committee's ruling
// on 107-f1b, A and S2: the stall is measured per call). The inputs arrive
// late but GOOD, the device stays RUNNING through two whole delayed calls,
// and no `io-helper-stalled` is logged.
TEST_F(IoCounters, AFourSecondCallOnAHelperIsNotAStall) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    std::string yaml(SIM_INPUTS);
    const std::string backend = "backend: simulator";
    const std::size_t place = yaml.find(backend);
    ASSERT_NE(place, std::string::npos);
    yaml.insert(place + backend.size(), ", scan: helper");
    start_tagd({inputs_tags()});
    add_active(1, ID_A, yaml);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(reads("sys.dev.d1.state", 3));
    ASSERT_TRUE(logs(driver(), R"(PLACEMENT="helper")"));
    ASSERT_TRUE(sim({"delay", "c1", "read", "4000"}));
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    EXPECT_TRUE(reads("d1.button", 0));
    // Two more delayed calls, so that one ran whole while the scan watched.
    const std::uint64_t requests = read(handle("sys.dev.d1.requests")).value;
    EXPECT_TRUE(reads_so("sys.dev.d1.requests",
                         good_so([requests](std::uint64_t value) {
                             return value >= requests + 2;
                         })));
    EXPECT_TRUE(reads("sys.dev.d1.state", 3));
    EXPECT_TRUE(reads("d1.button", 0));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="io-helper-stalled")"))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="io-device-demoted")"))
        << driver().err();
    ASSERT_TRUE(sim({"delay", "c1", "read", "0"}));
    ASSERT_TRUE(stops());
}

// j0b. #687: a reload in place hands a channel on a helper over to the
// rebuilt scan, whose opener places it on a helper again. That helper is
// the new records' (their channel and mailbox), so the input followed after
// the reload, both ways, reaches its tag through it. Before the fix it was
// built from the old records and destroyed at the swap while it held the
// handed state.
TEST_F(IoProcess, AChannelOnAHelperFollowsItsInputAfterALocalReload) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    std::string yaml(SIM_INPUTS);
    const std::string backend = "backend: simulator";
    yaml.insert(yaml.find(backend) + backend.size(), ", scan: helper");
    start_tagd({inputs_tags()});
    add_active(1, ID_A, yaml);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(reads("d1.button", 1));
    constexpr std::string_view ON_HELPER = R"(CHANNEL="c1" PLACEMENT="helper")";
    ASSERT_TRUE(logs(driver(), ON_HELPER)) << driver().err();
    // A slower reconnect: a reload in place (D-404), the channel handed over.
    std::string slower(yaml);
    constexpr std::string_view KEY = "max: 2s";
    slower.replace(slower.find(KEY), KEY.size(), "max: 3s");
    add_active(2, ID_B, slower);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    EXPECT_TRUE(driver().wait_for_error(
        [&](std::string_view err) { return count_of(err, ON_HELPER) >= 2; },
        WAIT_LIMIT))
        << driver().err();
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    EXPECT_TRUE(reads("d1.button", 0)) << driver().err();
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    EXPECT_TRUE(reads("d1.button", 1)) << driver().err();
    EXPECT_TRUE(reads("sys.dev.d1.state", 3));
    EXPECT_TRUE(stops());
}

// j0c. #687, SCADA's test 3: a reload in place that reorders the handed
// channel's points (the same lines, new indexes) while the channel is on a
// helper. Each tag shows its own line's value, never its neighbour's:
// `button` follows line 3 and `other` line 4, both ways.
TEST_F(IoProcess, AReorderedChannelOnAHelperShowsEachLineOnItsOwnTag) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(sim({"set", "c1", "4", "0"}));
    std::string yaml(SIM_INPUTS);
    const std::string backend = "backend: simulator";
    yaml.insert(yaml.find(backend) + backend.size(), ", scan: helper");
    start_tagd({inputs_tags()});
    add_active(1, ID_A, yaml);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(reads("d1.other", 0));
    // `other` first, then `button`: the same points and lines, reindexed.
    const std::string button =
        "          - { name: button, value_type: int64, address: { line: 3, "
        "direction: input } }\n";
    std::string reordered(yaml);
    const std::size_t found = reordered.find(button);
    ASSERT_NE(found, std::string::npos);
    reordered.erase(found, button.size());
    reordered.append(button);
    add_active(2, ID_B, reordered);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    ASSERT_TRUE(sim({"set", "c1", "4", "1"}));
    EXPECT_TRUE(reads("d1.button", 0)) << driver().err();
    EXPECT_TRUE(reads("d1.other", 1)) << driver().err();
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(sim({"set", "c1", "4", "0"}));
    EXPECT_TRUE(reads("d1.button", 1)) << driver().err();
    EXPECT_TRUE(reads("d1.other", 0)) << driver().err();
    EXPECT_TRUE(stops());
}

// j1. Started under SCHED_BATCH (it needs no privilege, and stands for a
// real-time policy), scada-tagd and scada-io each put their main thread
// under the normal scheduler first, so no thread of theirs stays under the
// policy they were started with (#545, D-360). Every thread is checked:
// only scada-io's scan thread may run under SCHED_FIFO, where it is granted.
TEST_F(IoProcess, EveryThreadLeavesThePolicyTheProcessWasStartedWith) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    {
        const scada::test::UnderPolicy batch(SCHED_BATCH);
        ASSERT_TRUE(batch.set());
        ASSERT_TRUE(start_io());
    }
    ASSERT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(has_thread_named(driver().pid(), "io.scan"));
    EXPECT_EQ(scada::test::threads_off_the_normal_scheduler(tagd_pid()),
              std::vector<std::string>{});
    EXPECT_EQ(scada::test::threads_off_the_normal_scheduler(driver().pid(),
                                                            "io.scan"),
              std::vector<std::string>{});
    EXPECT_TRUE(stops());
    EXPECT_FALSE(has(driver().err(), "thread-policy-inherited"))
        << driver().err();
}

// j2. scada-io takes its period from its file (D-317): it runs at 50 ms, and
// a version that differs only in the period re-times it live.
TEST_F(IoProcess, ThePeriodComesFromTheFileAndIsRetimedLive) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io("50ms"));
    ASSERT_TRUE(reads("d1.button", 1));
    add_active(2, ID_B, SIM_INPUTS, "20ms");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(logs_record(driver(), {RETIMED, R"(OLD_PERIOD_NS="50000000")",
                                       R"(NEW_PERIOD_NS="20000000")"}));
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    EXPECT_TRUE(reads("d1.button", 0));
    EXPECT_TRUE(stops());
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
}

// j3. A file without `scan_period` at a start is refused (13.1, D-317): no
// channel runs, `config_state` is 2, and the process stays. A version that
// has the key then runs.
TEST_F(IoProcess, AFileWithoutAPeriodIsRefusedAtAStart) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io(""));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"));
    EXPECT_TRUE(
        eventually(handle("sys.proc.io.config_state"),
                   [](const scada_value& value) { return value.value == 2; }))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(STATE="open")")) << driver().err();
    add_active(2, ID_B, SIM_INPUTS, "50ms");
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(stops());
}

// j4. A file without `scan_period` at a reload is refused at its load
// (conformance test 31): `config_state` 2, one ERROR, and the running
// configuration stays, its scan and its lines with it.
TEST_F(IoProcess, AFileWithoutAPeriodAtAReloadLeavesTheScanRunning) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("d1.button", 1));
    add_active(2, ID_B, SIM_INPUTS, "");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-refused")"));
    EXPECT_TRUE(
        eventually(handle("sys.proc.io.config_state"),
                   [](const scada_value& value) { return value.value == 2; }))
        << driver().err();
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    EXPECT_TRUE(reads("d1.button", 0));
    EXPECT_TRUE(stops());
    const std::string err = driver().err();
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-fallback")")) << err;
    EXPECT_FALSE(has(err, RETIMED)) << err;
    EXPECT_EQ(records_with(err, R"(CHANNEL="c1" STATE="open")"), 1U) << err;
}

// An analog input's `clamp` and `filter` (CS B.2; DI 5.1 step 4, D-412),
// on the simulator's line 3: 150 is clamped to 100, UNCERTAIN with
// OUT_OF_RANGE, and is the filter's first value; at 0 the tag is GOOD
// again and falls through the values strictly between the bounds, which
// no unfiltered sample takes, until it is below 50.
constexpr std::string_view SIM_LEVEL =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1, backend: simulator }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        points:\n"
    "          - { name: level, value_type: float64, address: { channel: 3, "
    "clamp: [0, 100], filter: 500ms } }\n";

// A GOOD or UNCERTAIN float64 tag whose value `holds`, with OUT_OF_RANGE
// set exactly when `clamped`.
std::function<bool(const scada_value&)> level_so(
    bool clamped, std::function<bool(double)> holds) {
    return [clamped, holds = std::move(holds)](const scada_value& value) {
        const bool flagged =
            (value.quality_flags & SCADA_FLAG_OUT_OF_RANGE) != 0;
        const auto quality =
            clamped ? SCADA_QUALITY_UNCERTAIN : SCADA_QUALITY_GOOD;
        return value.quality == quality && flagged == clamped &&
               holds(std::bit_cast<double>(value.value));
    };
}

TEST_F(IoProcess, AnAnalogInputIsClampedThenFiltered) {
    ASSERT_TRUE(sim({"set", "c1", "3", "150"}));
    ChannelTags level{.name = "c1", .tags = {}, .owner = "io.scan"};
    level.typed_tags = {{"d1.level", "float64"}};
    start_tagd({level});
    add_active(1, ID_A, SIM_LEVEL, "10ms");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    observe();
    EXPECT_TRUE(reads_so(
        "d1.level", level_so(true, [](double read) { return read == 100.0; })));
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    EXPECT_TRUE(reads_so("d1.level", level_so(false, [](double read) {
                             return read > 0.0 && read < 100.0;
                         })));
    EXPECT_TRUE(reads_so(
        "d1.level", level_so(false, [](double read) { return read < 50.0; })));
    EXPECT_TRUE(stops());
}

// j5. A digital input with `debounce` in scada-io, debounced in the decode
// (the simulator has no kernel; D-350): a change set at t is never seen
// before t + 1 s, also when a live re-time (50 ms to 20 ms) comes while it
// is pending. A re-time ends no channel, so the debounce goes on; one that
// started it again would take the next sample at once (the committee's Q2)
// and the change would be seen too soon. Only this lower bound is checked,
// on the test's clock: it holds however slow the machine.
TEST_F(IoProcess, ADebouncedInputKeepsItsDurationAcrossALiveRetime) {
    constexpr std::int64_t DEBOUNCE_NS = 1'000'000'000;
    std::string yaml(SIM_INPUTS);
    constexpr std::string_view BUTTON = "line: 3, direction: input";
    yaml.insert(yaml.find(BUTTON) + BUTTON.size(), ", debounce: 1s");
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    start_tagd({inputs_tags()});
    add_active(1, ID_A, yaml, "50ms");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(reads("d1.button", 1));
    const std::int64_t set_ns = scada::monotonic_ns();
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    add_active(2, ID_B, yaml, "20ms");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(logs_record(driver(), {RETIMED}));
    EXPECT_TRUE(reads("d1.button", 0));
    EXPECT_GE(scada::monotonic_ns() - set_ns, DEBOUNCE_NS);
    EXPECT_TRUE(stops());
}

// e2b. scada-io's file descriptors against RLIMIT_NOFILE (#107 107-e2b; the
// committee's rulings on the e2b design; DI 0.75). The simulator's inputs
// tree needs at most 29: the 28 the process holds whatever its
// configuration, and the simulator state's file.
class IoFilesLimit : public IoProcess {
protected:
    static constexpr std::uint64_t INPUTS_ESTIMATE = 29;
    // The descriptors the process holds whatever its configuration.
    static constexpr std::uint64_t FIXED_DESCRIPTORS_HERE =
        scada::io::FIXED_DESCRIPTORS;

    // The descriptors process `pid` holds now (/proc/<pid>/fd).
    static std::uint64_t descriptors_of(pid_t pid) {
        std::error_code error;
        std::uint64_t count = 0;
        for (std::filesystem::directory_iterator each(
                 "/proc/" + std::to_string(pid) + "/fd", error);
             !error && each != std::filesystem::directory_iterator();
             each.increment(error)) {
            ++count;
        }
        return count;
    }
};

// A first configuration over the limit ends the start: EXIT_LIMIT (5), which
// the unit's RestartPreventExitStatus= names, after the ERROR io-files-short
// with the estimate and the limit; no channel is opened.
TEST_F(IoFilesLimit, AFirstConfigurationOverTheLimitEndsTheStartWithExitLimit) {
    driver_nofile = INPUTS_ESTIMATE - 1;
    start_tagd({inputs_tags()});
    add_active(1, ID_A, SIM_INPUTS, "10ms");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    EXPECT_EQ(driver().wait_for_exit(std::chrono::seconds(10)),
              std::optional<int>(5))
        << driver().err();
    const std::string& err = driver().err();
    EXPECT_TRUE(has(err, R"(MESSAGE_ID="io-files-short")")) << err;
    EXPECT_TRUE(has(err, R"(ESTIMATE="29")")) << err;
    EXPECT_TRUE(has(err, R"(LIMIT="28")")) << err;
    EXPECT_TRUE(has(err, R"(FIRST="yes")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-ready")")) << err;
}

// A channel placed on a helper thread adds no descriptor (its mailbox is
// atomic, D-359): the same tree with `scan: helper` stays under the same
// estimate while it runs (the C++ condition on the e2b estimate).
TEST_F(IoFilesLimit, AHelperChannelStaysUnderTheSameEstimate) {
    std::string helper(SIM_INPUTS);
    constexpr std::string_view BACKEND = "backend: simulator";
    helper.replace(helper.find(BACKEND), BACKEND.size(),
                   "backend: simulator, scan: helper");
    driver_nofile = INPUTS_ESTIMATE;
    start_tagd({inputs_tags()});
    add_active(1, ID_A, helper, "10ms");
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(reads("d1.button", 0));
    ASSERT_TRUE(has_thread_named(driver().pid(), "io.h0")) << driver().err();
    const std::uint64_t held = descriptors_of(driver().pid());
    EXPECT_LE(held, INPUTS_ESTIMATE);
    EXPECT_TRUE(stops());
}

// During a hand-over (D-404) the process holds the larger of a channel's old
// and new descriptors, and the set retired by the rebuild holds none: held
// with its rebuilt scan running (scada-io-held), a reload in place of the
// inputs tree stays under its estimate (the C++ condition on the e2b
// estimate).
class IoFilesHandOver : public IoFilesLimit {
protected:
    IoFilesHandOver() { driver_command = "SCADA_IO_HELD_COMMAND"; }

    void SetUp() override {
        IoFilesLimit::SetUp();
        // NOLINTNEXTLINE(concurrency-mt-unsafe): no driver runs yet
        ASSERT_EQ(::setenv("SCADA_IO_HOLD_REBUILT", gate().c_str(), 1), 0);
    }

    void TearDown() override {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): every child has ended
        ::unsetenv("SCADA_IO_HOLD_REBUILT");
        IoFilesLimit::TearDown();
    }

    [[nodiscard]] fs::path gate() const { return temp_dir() / "hold-rebuilt"; }

    // Version 2: SIM_INPUTS with a slower reconnect, a reload in place
    // (D-404).
    void add_slower_version() {
        std::string slower(SIM_INPUTS);
        constexpr std::string_view RECONNECT =
            "reconnect: { min: 1s, max: 2s }";
        slower.replace(slower.find(RECONNECT), RECONNECT.size(),
                       "reconnect: { min: 2s, max: 4s }");
        add_active(2, ID_B, slower, "10ms");
    }

    // The most of a few counts of the process's descriptors.
    [[nodiscard]] std::uint64_t most_descriptors() {
        std::uint64_t most = 0;
        for (int look = 0; look < 5; ++look) {
            most = std::max(most, descriptors_of(driver().pid()));
            std::this_thread::yield();
        }
        return most;
    }
};

TEST_F(IoFilesHandOver, AReloadInPlaceHeldRebuiltStaysUnderTheEstimate) {
    driver_nofile = INPUTS_ESTIMATE;
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("d1.button", 0));
    std::ofstream(gate()) << "held\n";
    add_slower_version();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-reload-rebuilt")"))
        << driver().err();
    // Held now with the rebuilt scan running, before the hand-over is
    // settled.
    EXPECT_LE(most_descriptors(), INPUTS_ESTIMATE);
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-handed")"));
    fs::remove(gate());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    EXPECT_LE(descriptors_of(driver().pid()), INPUTS_ESTIMATE);
    EXPECT_TRUE(stops());
}

// One estimate (D-414; the C++ ruling on D1): a tree over the limit this
// build installs (UNIT_FILES_LIMIT, the unit's LimitNOFILE) is CW-1015 in
// `scada-io --check`, which names its estimate; under RLIMIT_NOFILE at that
// limit the same version is refused at the start, io-files-short with the
// same estimate. An IIO channel's points hold one attribute each, so 100
// more points than the limit pass it whatever the fixed part.
// The tree of TheCheckAndTheStart...: `points` iio points in two devices
// (a YAML collection holds at most 65,536 entries), and its tags.
struct IioTree {
    std::string yaml;
    ChannelTags tags;
};

IioTree iio_tree(std::uint64_t points) {
    IioTree tree{.yaml =
                     "channels:\n"
                     "  - protocol: io\n"
                     "    file: drivers/io/c1.yaml\n"
                     "    channel: { name: c1, backend: iio, device: adc }\n"
                     "    devices:\n",
                 .tags = {.name = "c1", .tags = {}, .owner = "io.scan"}};
    for (const std::string device : {"d1", "d2"}) {
        tree.yaml += "      - name: ";
        tree.yaml += device;
        tree.yaml += "\n        points:\n";
        const std::uint64_t first = device == "d1" ? 0 : points / 2;
        const std::uint64_t last = device == "d1" ? points / 2 : points;
        for (std::uint64_t point = first; point < last; ++point) {
            const std::string name = "a" + std::to_string(point);
            tree.yaml += "          - { name: ";
            tree.yaml += name;
            tree.yaml +=
                ", value_type: float64, address: { channel: in_voltage";
            tree.yaml += std::to_string(point);
            tree.yaml += " } }\n";
            std::string tag = device;
            tag += ".";
            tag += name;
            tree.tags.typed_tags.emplace_back(std::move(tag), "float64");
        }
    }
    return tree;
}

// The estimate in a CW-1015 line of `out`; empty if none.
std::string cw1015_estimate(const std::string& out) {
    const std::size_t code = out.find("CW-1015");
    const std::size_t needs =
        code == std::string::npos ? code : out.find("needs ", code);
    if (needs == std::string::npos) {
        return {};
    }
    constexpr std::size_t NEEDS = 6;
    const std::size_t end = out.find(' ', needs + NEEDS);
    return out.substr(needs + NEEDS, end - (needs + NEEDS));
}

// The lower of the limit this build installs and this test's own hard
// limit, which an unprivileged test cannot raise a child above.
std::uint64_t start_limit() {
    rlimit own{};
    if (::getrlimit(RLIMIT_NOFILE, &own) != 0 ||
        own.rlim_max == ~rlim_t{0}) {  // RLIM_INFINITY, without its cast
        return scada::io::UNIT_FILES_LIMIT;
    }
    return std::min<std::uint64_t>(scada::io::UNIT_FILES_LIMIT, own.rlim_max);
}

class IoFilesParity : public IoFilesLimit {
protected:
    // `scada-io --check` of version 1's expanded file: its exit status and
    // output, or a failure.
    ::testing::AssertionResult check_version_1(std::string& out) {
        const fs::path file = temp_dir() / "store" / "versions" /
                              scada::confstore::version_name(1) / "expanded" /
                              "io.json";
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): no other form
        const scada::Fd source(::open(file.c_str(), O_RDONLY | O_CLOEXEC));
        if (!source.valid()) {
            return ::testing::AssertionFailure() << "cannot open " << file;
        }
        std::optional<ChildProcess> check = ChildProcess::start(
            command_words("SCADA_IO_COMMAND", {"--check"}),
            scada::test::ChildOptions{.working_directory = {},
                                      .descriptor_3 = source.get(),
                                      .nofile = 0});
        if (!check) {
            return ::testing::AssertionFailure() << "--check did not start";
        }
        const std::optional<int> status =
            check->wait_for_exit(std::chrono::seconds(60));
        out = check->out();
        if (status != std::optional<int>(scada::driver::CHECK_ACCEPTED)) {
            return ::testing::AssertionFailure()
                   << "--check: " << status.value_or(-1) << "\n"
                   << out.substr(0, 2000) << check->err().substr(0, 2000);
        }
        return ::testing::AssertionSuccess();
    }
};

TEST_F(IoFilesParity, TheCheckAndTheStartAgreeOnATreeOverTheUnitsLimit) {
    const std::uint64_t points = scada::io::UNIT_FILES_LIMIT + 100;
    const IioTree tree = iio_tree(points);
    start_tagd({tree.tags});
    add_active(1, ID_A, tree.yaml, "10ms");
    ASSERT_FALSE(HasFatalFailure());

    // The check: CW-1015, accepted, with the estimate.
    std::string out;
    ASSERT_TRUE(check_version_1(out));
    const std::string estimate = cw1015_estimate(out);
    EXPECT_EQ(estimate, std::to_string(FIXED_DESCRIPTORS_HERE + points))
        << out.substr(0, 2000);
    EXPECT_TRUE(has(out, "its unit allows " +
                             std::to_string(scada::io::UNIT_FILES_LIMIT) +
                             " (the limit this build installs)"))
        << out.substr(0, 2000);

    // The start under that limit (start_limit): refused, with the same
    // estimate.
    const std::uint64_t limit = start_limit();
    ASSERT_GT(points + FIXED_DESCRIPTORS_HERE, limit);
    driver_nofile = limit;
    ASSERT_TRUE(launch());
    EXPECT_EQ(driver().wait_for_exit(std::chrono::seconds(120)),
              std::optional<int>(5))
        << driver().err();
    const std::string& err = driver().err();
    EXPECT_TRUE(has(err, "ESTIMATE=\"" + estimate + "\"")) << err;
    EXPECT_TRUE(has(err, "LIMIT=\"" + std::to_string(limit) + "\"")) << err;
}

// At exactly its estimate the same configuration starts, runs and stops;
// the descriptors it holds while it runs are no more than the estimate.
TEST_F(IoFilesLimit, AFirstConfigurationAtTheLimitStartsAndStaysUnderIt) {
    driver_nofile = INPUTS_ESTIMATE;
    ASSERT_TRUE(start_io());
    EXPECT_TRUE(reads("d1.button", 0));
    const std::uint64_t held = descriptors_of(driver().pid());
    EXPECT_GT(held, 3U);
    EXPECT_LE(held, INPUTS_ESTIMATE);
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="io-files-short")"));
    EXPECT_TRUE(stops());
}

#ifdef SCADA_IO_TIMED
// A thread that waits on the changes of one owner and, for each change of
// one tag's value, records the time from its `update_mono_ns` to its own
// return from `scada_sub_next` (1 s cap). Stopped and joined at its end.
class ChangeGaps {
public:
    // `sub` is borrowed and outlives it; `last` is the tag's value now,
    // from which the first change is a change.
    ChangeGaps(scada_sub* sub, std::uint32_t tag, std::uint64_t last)
        : sub_(sub), tag_(tag), last_(last), thread_([this] { run(); }) {}
    ~ChangeGaps() {
        stop_.store(true);
        thread_.join();
    }
    ChangeGaps(const ChangeGaps&) = delete;
    ChangeGaps& operator=(const ChangeGaps&) = delete;
    ChangeGaps(ChangeGaps&&) = delete;
    ChangeGaps& operator=(ChangeGaps&&) = delete;

    [[nodiscard]] std::size_t count() {
        const std::scoped_lock lock(mutex_);
        return gaps_.size();
    }
    // Whether more than `before` gaps came within `limit`.
    [[nodiscard]] bool grows_beyond(std::size_t before,
                                    std::chrono::seconds limit) {
        std::unique_lock lock(mutex_);
        return grown_.wait_for(lock, limit,
                               [&] { return gaps_.size() > before; });
    }
    // The gaps so far, in ns, sorted.
    [[nodiscard]] std::vector<std::int64_t> sorted() {
        std::vector<std::int64_t> copy;
        {
            const std::scoped_lock lock(mutex_);
            copy = gaps_;
        }
        std::ranges::sort(copy);
        return copy;
    }

private:
    void run() {
        while (!stop_.load()) {
            scada_change change{};
            const int code = scada_sub_next(sub_, &change, 1'000);
            const std::int64_t now = scada::monotonic_ns();
            if (code != SCADA_OK || change.handle != tag_ ||
                change.value == last_) {
                continue;
            }
            last_ = change.value;
            {
                const std::scoped_lock lock(mutex_);
                gaps_.push_back(now - change.update_mono_ns);
            }
            grown_.notify_all();
        }
    }

    scada_sub* sub_;
    std::uint32_t tag_;
    std::uint64_t last_;
    std::mutex mutex_;
    std::condition_variable grown_;
    std::vector<std::int64_t> gaps_;
    std::atomic<bool> stop_{false};
    std::thread thread_;  // last: started once the rest is built
};

// An observer of the database under `base` and its subscription to `owner`,
// closed at its end.
class Observed {
public:
    Observed(const std::filesystem::path& base, const char* owner) {
        const std::string base_dir = base.string();
        const scada_attach_opts options{.base_dir = base_dir.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        EXPECT_EQ(scada_tag_observe_opts(&options, &ctx_), SCADA_OK);
        if (ctx_ != nullptr) {
            EXPECT_EQ(scada_sub_open(ctx_, owner, &sub_), SCADA_OK) << owner;
        }
    }
    ~Observed() {
        scada_sub_close(sub_);
        scada_tag_detach(ctx_);
    }
    Observed(const Observed&) = delete;
    Observed& operator=(const Observed&) = delete;
    Observed(Observed&&) = delete;
    Observed& operator=(Observed&&) = delete;

    [[nodiscard]] scada_ctx* ctx() const { return ctx_; }
    [[nodiscard]] scada_sub* sub() const { return sub_; }

private:
    scada_ctx* ctx_ = nullptr;
    scada_sub* sub_ = nullptr;
};

// l. A consumer of an io tag is woken within one scan period of the scan's
// write (DI 2.5, D-331): the scan thread's wake after every cycle. Without
// it a waiting consumer wakes only at its wait's slice, SCADA_WAIT_SLICE_MS
// (100 ms). An observer thread waits on `io.scan`'s changes with a 1 s cap
// while the test changes the simulator's input 50 times at a scan period
// of 20 ms; each gap is the time from the change's `update_mono_ns` to the
// return of the waiter's `scada_sub_next`. The median must be within one
// period, the check that tells the wake from the old slice; every gap
// within 80 ms, slack for a consumer that is itself preempted on a loaded
// runner, still under the 100 ms slice (the lead's limits, D-331).
// Not in the sanitizer builds, whose runtime makes the timing meaningless.
class IoTimedProcess : public IoProcess {
protected:
    // The button's gaps over `changes` changes of the simulator's line 3,
    // each seen within 5 s; empty on a failure, which is recorded.
    std::vector<std::int64_t> gaps_of_changes(const Observed& observed,
                                              int changes) {
        std::uint32_t button = SCADA_INVALID_HANDLE;
        scada_value current{};
        if (scada_tag_resolve(observed.ctx(), "d1.button", &button) !=
                SCADA_OK ||
            scada_tag_read(observed.ctx(), button, &current) != SCADA_OK) {
            ADD_FAILURE() << "d1.button cannot be read";
            return {};
        }
        ChangeGaps gaps(observed.sub(), button, current.value);
        for (int change = 1; change <= changes; ++change) {
            const std::size_t before = gaps.count();
            if (!sim({"set", "c1", "3", change % 2 == 1 ? "1" : "0"}) ||
                !gaps.grows_beyond(before, std::chrono::seconds(5))) {
                ADD_FAILURE() << "change " << change << " not seen";
                return {};
            }
        }
        return gaps.sorted();
    }
};

TEST_F(IoTimedProcess, AConsumerIsWokenWithinOneScanPeriodOfAWrite) {
    constexpr int CHANGES = 50;
    constexpr std::int64_t PERIOD_NS = 20'000'000;
    constexpr std::int64_t GAP_LIMIT_NS = 80'000'000;
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    ASSERT_TRUE(start_io("20ms"));
    ASSERT_TRUE(reads("d1.button", 0));
    const Observed observed(base(), "io.scan");
    const std::vector<std::int64_t> sorted = gaps_of_changes(observed, CHANGES);
    ASSERT_EQ(sorted.size(), static_cast<std::size_t>(CHANGES));
    const std::int64_t median = sorted[sorted.size() / 2];
    std::cout << "consumer wake gap, median/max in us: " << median / 1'000
              << "/" << sorted.back() / 1'000 << "\n";
    EXPECT_LE(median, PERIOD_NS);
    EXPECT_LE(sorted.back(), GAP_LIMIT_NS);
    EXPECT_TRUE(stops());
}
#endif

// m. Requests to local I/O (107-c2a, D-335), from the requester `cmd`.
constexpr int REASON_SHIFT = 16;
constexpr std::int32_t UNKNOWN_TARGET = 10 << REASON_SHIFT;
constexpr std::int32_t CONFIG_MISMATCH = 17 << REASON_SHIFT;
constexpr std::int32_t BUSY = 19 << REASON_SHIFT;
constexpr std::int32_t COMM_FAIL = 25 << REASON_SHIFT;
constexpr std::int32_t NOT_STARTED = 60 << REASON_SHIFT;
constexpr std::int32_t NO_RESPONSE = 40 << REASON_SHIFT;
constexpr std::int32_t WRONG_CONTROL_MODEL = 11 << REASON_SHIFT;
constexpr std::int32_t NOT_SELECTED = 13 << REASON_SHIFT;
constexpr std::int32_t SELECTION_MISMATCH = 15 << REASON_SHIFT;
constexpr std::int32_t DEVICE_UNAVAILABLE = 27 << REASON_SHIFT;
constexpr std::int32_t DEVICE_FAULT = 31 << REASON_SHIFT;
constexpr std::int32_t LOCAL_AUTHORITY = 70 << REASON_SHIFT;
constexpr std::string_view COMMANDS_RUNNING =
    R"(MESSAGE_ID="driver-commands-running")";

scada_write_request read_now(std::uint32_t target) {
    scada_write_request request{};
    request.target_handle = target;
    request.operation = SCADA_OP_READ_NOW;
    request.source = SCADA_SOURCE_OPERATOR;
    request.value_type = SCADA_TYPE_INT64;
    request.user_id = 1;
    return request;
}

scada_write_request direct(std::uint32_t target, std::uint64_t value) {
    scada_write_request request = read_now(target);
    request.operation = SCADA_OP_DIRECT;
    request.value = value;
    return request;
}

// The scheduling policy of the thread `name` of process `pid`; -1: none.
int policy_of(int pid, std::string_view name) {
    std::error_code error;
    const fs::path tasks = fs::path("/proc") / std::to_string(pid) / "task";
    for (const fs::directory_entry& task :
         fs::directory_iterator(tasks, error)) {
        std::ifstream comm(task.path() / "comm");
        std::string line;
        if (std::getline(comm, line) && line == name) {
            return ::sched_getscheduler(
                std::stoi(task.path().filename().string()));
        }
    }
    return -1;
}

// `Process` with the requester `cmd` attached before the driver starts, as
// scada-cmd is.
template <typename Process>
class WithCommands : public Process {
protected:
    // Generation 1 of `channels`, whose configuration is `yaml`, and the
    // driver with `extra`, observed, taking requests.
    void start_commands(const std::vector<ChannelTags>& channels,
                        std::string_view yaml,
                        const std::vector<std::string>& extra = {}) {
        this->sources = {"cmd"};
        this->with_requester({.sources = {"cmd"}});
        this->start_tagd(channels);
        this->add_active(1, ID_A, yaml);
        ASSERT_FALSE(this->HasFatalFailure());
        requester_ = Requester::attach(this->base().string(), {"cmd"}, "io");
        ASSERT_NE(requester_, nullptr);
        ASSERT_TRUE(this->launch(extra));
        this->observe();
        ASSERT_TRUE(logs(this->driver(), COMMANDS_RUNNING))
            << this->driver().err();
    }

    // The requester of another generation, once `io` runs in it.
    void attach_again() {
        requester_ = Requester::attach(this->base().string(), {"cmd"}, "io");
        ASSERT_NE(requester_, nullptr);
    }

    // `request` is answered `status` with `code`.
    ::testing::AssertionResult answers(const scada_write_request& request,
                                       std::uint8_t status, std::int32_t code) {
        if (const int posted = requester_->post(0, request);
            posted != SCADA_OK) {
            return ::testing::AssertionFailure() << "post: " << posted;
        }
        last_status_ = SCADA_RESULT_OK;
        last_code_ = 0;
        const std::optional<scada_write_result> got = requester_->result(0);
        if (!got.has_value()) {
            return ::testing::AssertionFailure()
                   << "no result: " << this->driver().err();
        }
        last_status_ = got->status;
        last_code_ = got->protocol_error;
        if (got->status != status || got->protocol_error != code) {
            return ::testing::AssertionFailure()
                   << "status " << int{got->status} << ", code "
                   << got->protocol_error;
        }
        return ::testing::AssertionSuccess();
    }
    // A READ_NOW of `tag` is answered OK.
    ::testing::AssertionResult reads_now(const std::string& tag) {
        return answers(read_now(requester_->handle(tag)), SCADA_RESULT_OK, 0);
    }

    // A READ_NOW of `tag` is answered OK once its channel is open: until
    // then the driver, which takes requests before the first open ends,
    // answers REJECTED COMM_FAIL (DI 8.2 check 11, D-335), and nothing else.
    // `sent`, if given, is set to how many READ_NOWs were answered, the OK
    // one included: a rejection of a device still CONNECTING is answered by
    // the worker at check 11, the scan thread for `io`, so each is a cycle
    // that answered (#658).
    ::testing::AssertionResult reads_now_once_open(
        const std::string& tag, std::size_t* sent = nullptr) {
        const auto end = std::chrono::steady_clock::now() + WAIT_LIMIT;
        while (std::chrono::steady_clock::now() < end) {
            const ::testing::AssertionResult read = reads_now(tag);
            if (sent != nullptr) {
                ++*sent;
            }
            if (read || last_code_ != COMM_FAIL ||
                last_status_ != SCADA_RESULT_REJECTED) {
                return read;
            }
        }
        return ::testing::AssertionFailure()
               << "never open: " << this->driver().err();
    }

    // A READ_NOW of `tag` is rejected with CONFIG_MISMATCH.
    ::testing::AssertionResult answers_mismatch(const std::string& tag) {
        return answers(read_now(requester_->handle(tag)), SCADA_RESULT_REJECTED,
                       CONFIG_MISMATCH);
    }
    // READ_NOWs of `tag`, one after the other, each answered OK until the
    // driver has logged `record`, within a minute: how many there were, or
    // nothing after a failure, which is recorded.
    std::optional<std::size_t> reads_now_until(const std::string& tag,
                                               std::string_view record) {
        const auto end =
            std::chrono::steady_clock::now() + std::chrono::minutes(1);
        std::size_t answered = 0;
        while (!has(this->driver().err(), record)) {
            const ::testing::AssertionResult read = reads_now(tag);
            if (!read || std::chrono::steady_clock::now() >= end) {
                ADD_FAILURE() << "after " << answered << ": " << read.message()
                              << this->driver().err();
                return std::nullopt;
            }
            ++answered;
        }
        return answered;
    }

    Requester& requester() { return *requester_; }
    // The process `cmd` ends: its tags read OWNER_DOWN.
    void requester_ends() { requester_.reset(); }

    void TearDown() override {
        requester_.reset();
        Process::TearDown();
    }

private:
    std::unique_ptr<Requester> requester_;
    // The last answer `answers` took.
    std::uint8_t last_status_ = SCADA_RESULT_OK;
    std::int32_t last_code_ = 0;
};

using IoCommands = WithCommands<IoProcess>;

// m1. The whole way: queue, checks, order, the scan's next read, outcome,
// result; and what no scan is asked for: a write to an input. The command
// thread is an ordinary thread, whatever the scan's scheduling (D-335).
TEST_F(IoCommands, AReadNowIsAnsweredAfterTheScansNextRead) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    start_commands({inputs_tags()}, SIM_INPUTS);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads_now("d1.button"));
    EXPECT_TRUE(answers(direct(requester().handle("d1.button"), 1),
                        SCADA_RESULT_REJECTED, UNKNOWN_TARGET));
    // The tag has the read's value by the time the OK is there (8.14).
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    ASSERT_TRUE(reads_now("d1.button"));
    EXPECT_TRUE(good(read(handle("d1.button")), 0));
    EXPECT_EQ(policy_of(driver().pid(), "commands"), SCHED_OTHER);
    EXPECT_TRUE(stops());
}

// m2. The HAL's read fails and the device is DEMOTED: check 8 lets the
// READ_NOW through, TIMEOUT (8.14, 13.2), and OK again once it answers.
TEST_F(IoCommands, AReadNowOfAFailedReadTimesOut) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    start_commands({inputs_tags()}, SIM_INPUTS);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(sim({"calls", "c1", "failed"}));
    ASSERT_TRUE(reads("sys.dev.d1.state", 4));  // DEMOTED
    EXPECT_TRUE(answers(read_now(requester().handle("d1.button")),
                        SCADA_RESULT_TIMEOUT, NO_RESPONSE));
    ASSERT_TRUE(sim({"calls", "c1", "ok"}));
    EXPECT_TRUE(reads_now("d1.button"));
    EXPECT_TRUE(stops());
}

// Two devices, `d1` disabled, and a disabled channel.
constexpr std::string_view SOME_DISABLED =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1, backend: simulator }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        enabled: false\n"
    "        points:\n"
    "          - { name: button, value_type: int64, address: { "
    "line: 3, direction: input } }\n"
    "      - name: d2\n"
    "        points:\n"
    "          - { name: other, value_type: int64, address: { "
    "line: 4, direction: input } }\n"
    "  - protocol: io\n"
    "    file: drivers/io/c2.yaml\n"
    "    channel: { name: c2, backend: simulator, enabled: "
    "false }\n"
    "    devices:\n"
    "      - name: d3\n"
    "        points:\n"
    "          - { name: sensor, value_type: int64, address: { "
    "line: 7, direction: input } }\n";

// m3. D-334's case across the order link: a disabled device beside an
// enabled one, and a disabled channel, are answered CONFIG_MISMATCH (8.2
// check 8), a READ_NOW as well.
TEST_F(IoCommands, WhatIsDisabledAnswersConfigMismatch) {
    ASSERT_TRUE(sim({"set", "c1", "4", "1"}));
    start_commands(
        {ChannelTags{.name = "c1",
                     .tags = {"d1.button", "d2.other"},
                     .owner = "io.scan"},
         ChannelTags{.name = "c2", .tags = {"d3.sensor"}, .owner = "io.scan"}},
        SOME_DISABLED);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("d2.other", 1));
    EXPECT_TRUE(answers_mismatch("d1.button"));
    EXPECT_TRUE(answers_mismatch("d3.sensor"));
    EXPECT_TRUE(reads_now("d2.other"));
    EXPECT_TRUE(stops());
}

// m4. DI 12, D-324: an identical and a period-only reload keep the command
// thread and its links; requests are answered before, across and after.
TEST_F(IoCommands, ALiveReloadKeepsTakingRequests) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    start_commands({inputs_tags()}, SIM_INPUTS);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    add_active(2, ID_B, SIM_INPUTS, "20ms");
    ASSERT_TRUE(reads_now_until("d1.button", RETIMED).has_value());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(reads_now("d1.button"));
    add_active(3, ID_C, SIM_INPUTS, "20ms");
    ASSERT_TRUE(eventually(handle("sys.proc.io.config_id"),
                           [](const scada_value& published) {
                               return published.value == ID_C_TAG;
                           }));
    EXPECT_TRUE(reads_now("d1.button"));
    EXPECT_TRUE(stops());
    EXPECT_EQ(records_with(driver().err(), COMMANDS_RUNNING), 1U)
        << driver().err();
}

// The test HAL's driver with each read held up to 300 ms, so that orders
// wait in the links when the driver ends or changes.
class ScanCommandsProcess : public WithCommands<ScanProcess> {
protected:
    static constexpr std::size_t PENDING = 4;
    // scada-drv-scan-test's hold of each read, in ms (--hold-reads-after).
    static constexpr const char* HOLD_MS = "300";

    // INPUTS with `max_pending_writes` PENDING, and `retry` its largest
    // back-off; after start_held, with c1 on the scan thread explicitly, in
    // every generation it loads.
    [[nodiscard]] std::string few_pending(
        const std::string& retry = "2s") const {
        std::string yaml(INPUTS);
        constexpr std::string_view KEY = "max: 2s }";
        yaml.replace(yaml.find(KEY), KEY.size(),
                     "max: " + retry +
                         " }, max_pending_writes: " + std::to_string(PENDING));
        return scan_explicit_ ? every_cycle(std::move(yaml)) : yaml;
    }

    // The scan thread, held, explicitly (D-421): the subject is the orders
    // held up by a read, not placement, so a run granted SCHED_FIFO must
    // not move the channel after three held reads (#710).
    void start_held() {
        scan_explicit_ = true;
        start_commands({inputs_tags()}, few_pending(),
                       {"--input-high", "3", "--hold-reads-after", "5"});
    }
    // start_held's placement held: c1 on the scan thread for its explicit
    // `scan`, never moved.
    void expect_placed_as_held() {
        EXPECT_TRUE(placed_explicitly(driver().err()));
    }
    // A clean stop, then start_held's placement held.
    void stop_placed_as_held() {
        (void)stop_cleanly();
        expect_placed_as_held();
    }
    // The same on a helper thread (D-359): the held read is one exchange
    // out while the orders after it wait behind it (#705, D-420). The test
    // HAL declares the call bound its hold needs, 300 ms, never more, so
    // that a held exchange is no stall (at 1.3 s) and its helper is never
    // given up at a stop (at 1.6 s) when the machine pauses it (#710,
    // D-421).
    void start_held_on_helper() {
        start_commands({inputs_tags()}, few_pending(),
                       {"--input-high", "3", "--hold-reads-after", "5",
                        "--helper", "--call-bound-ms", HOLD_MS});
    }

    // One more READ_NOW than the link holds, in one wake: once the BUSY
    // answer is there, the others are taken, and none is left in the queue.
    // Their ids, in `posted_`; the BUSY one is in `answered_`.
    void post_a_full_link() {
        ASSERT_TRUE(reads("d1.button", 1));
        // One round trip first: the requester, attached before the driver,
        // finds its result queue only at its next look, up to a second
        // later (TD 8.4), and the orders of the burst would be done by then.
        // And the channel is open: after a reload the value may be the one
        // read before it.
        ASSERT_TRUE(reads_now_once_open("d1.button"));
        const std::uint32_t button = requester().handle("d1.button");
        ASSERT_EQ(requester().post_all(0, std::vector<scada_write_request>(
                                              PENDING + 1, read_now(button))),
                  SCADA_OK);
        while (busy_ == 0) {
            ASSERT_TRUE(take_one());
        }
    }

    // Every request posted was answered once: OK, or ABORTED with nothing
    // started, or the one BUSY. Which of the first two depends on when the
    // driver was told to end; the counts are printed. That the stop answers
    // what is queued is shown with the scan held for sure in
    // ScanCommands.TheStopAnswersEveryQueuedOrderOnce.
    void expect_each_answered_once() {
        expect_answers(PENDING + 1);
        EXPECT_EQ(busy_, 1U);
        EXPECT_EQ(by_library_, 0U);  // the driver had taken every one
        EXPECT_EQ(not_open_, 0U);    // the channel was open
    }

    // `posted` requests were answered, each once: as above, or COMM_FAIL
    // by a driver that runs again and has not opened the channel yet.
    void expect_answers(std::size_t posted) {
        while (answered_.size() < posted) {
            ASSERT_TRUE(take_one()) << answered_.size() << " answers of "
                                    << posted << ": " << driver().err();
        }
        EXPECT_FALSE(
            requester().result(0, std::chrono::milliseconds(200)).has_value());
        const std::set<std::uint64_t> each(answered_.begin(), answered_.end());
        EXPECT_EQ(each.size(), posted) << "an id answered twice";
        EXPECT_EQ(strange_, "");
        std::cout << "answered: ok=" << ok_ << " aborted=" << aborted_
                  << " busy=" << busy_ << " by_library=" << by_library_
                  << " not_open=" << not_open_ << " timed_out=" << timed_out_
                  << "\n";
    }

    // Posts READ_NOWs, each a few ms after the one before, and takes the
    // answers that are there, until `done`; how many were posted. A refused
    // post is not one (the generation retired, or `io` is down).
    std::size_t keep_posting(const std::atomic<bool>& done) {
        const std::uint32_t button = requester().handle("d1.button");
        std::size_t posted = 0;
        while (!done.load(std::memory_order_acquire)) {
            if (requester().post(0, read_now(button)) == SCADA_OK) {
                ++posted;
            }
            (void)take_one(std::chrono::milliseconds(5));
        }
        return posted;
    }

    // The generation changes while requests go on: how many were posted, or
    // nothing if it did not change. The change goes on beside the posts: one
    // thread posts to a queue (TD 13.2), and it is this one.
    std::optional<std::size_t> post_across_a_change() {
        return post_across([this] {
            restart_tagd();
            return logs(driver(), R"(MESSAGE_ID="driver-generation-changed")");
        });
    }
    // The same across `changes`, which makes the change and says whether it
    // came.
    std::optional<std::size_t> post_across(
        const std::function<bool()>& changes) {
        std::atomic<bool> done{false};
        bool changed = false;
        std::thread change([&] {
            changed = changes();
            done.store(true, std::memory_order_release);
        });
        const std::size_t posted = keep_posting(done);
        change.join();
        return changed ? std::optional(posted) : std::nullopt;
    }

    // Requests that the command thread, its gate closed, leaves in the
    // queue.
    void post_untaken(std::size_t count) {
        ASSERT_EQ(requester().post_all(
                      0, std::vector<scada_write_request>(
                             count, read_now(requester().handle("d1.button")))),
                  SCADA_OK);
    }
    // The answers ABORTED by the driver, nothing started, and those the
    // library gave for it.
    [[nodiscard]] std::size_t aborted() const { return aborted_; }
    [[nodiscard]] std::size_t by_library() const { return by_library_; }

    // The driver has started its command thread `times` times.
    bool commands_ran(std::size_t times) {
        return driver().wait_for_error(
            [times](std::string_view err) {
                return records_with(err, COMMANDS_RUNNING) == times;
            },
            WAIT_LIMIT);
    }

    void forget_answers() {
        answered_.clear();
        busy_ = ok_ = aborted_ = by_library_ = not_open_ = timed_out_ = 0;
        strange_.clear();
    }

private:
    bool take_one(std::chrono::milliseconds limit = Requester::DEFAULT_WAIT) {
        const std::optional<scada_write_result> got =
            requester().result(0, limit);
        if (!got.has_value()) {
            return false;
        }
        answered_.push_back(got->request_id);
        if (got->status == SCADA_RESULT_OK) {
            ++ok_;
        } else if (got->status == SCADA_RESULT_REJECTED &&
                   got->protocol_error == BUSY) {
            ++busy_;
        } else if (got->status == SCADA_RESULT_ABORTED &&
                   got->protocol_error == NOT_STARTED) {
            ++aborted_;
        } else if (got->status == SCADA_RESULT_ABORTED &&
                   got->protocol_error == 0) {
            ++by_library_;  // never handed to the driver (TD 9.5)
        } else if (got->status == SCADA_RESULT_REJECTED &&
                   got->protocol_error == COMM_FAIL) {
            ++not_open_;  // before the channel's open (8.2 check 11, D-335)
        } else if (got->status == SCADA_RESULT_TIMEOUT &&
                   got->protocol_error == NO_RESPONSE) {
            // A helper's exchange out past the stall bound, or past a
            // reload's end bound (13.1, 13.5; D-359, D-420).
            ++timed_out_;
        } else {
            strange_ += "status " + std::to_string(got->status) + " code " +
                        std::to_string(got->protocol_error) + "; ";
        }
        return true;
    }

    std::vector<std::uint64_t> answered_;
    std::size_t busy_ = 0;
    std::size_t ok_ = 0;
    std::size_t aborted_ = 0;
    std::size_t by_library_ = 0;
    std::size_t not_open_ = 0;
    std::size_t timed_out_ = 0;
    std::string strange_;         // every other answer
    bool scan_explicit_ = false;  // set by start_held (D-421)
};

// m5. DI 10, Q5: SIGTERM with orders taken and waiting: each answered once,
// exit 0 within the stop's budget, every channel closed after the scan.
TEST_F(ScanCommandsProcess, AStopAnswersEveryRequestTakenOnce) {
    start_held();
    ASSERT_FALSE(HasFatalFailure());
    post_a_full_link();
    ASSERT_FALSE(HasFatalFailure());
    // The budget the driver runs with. A stop that left the queued orders to
    // the end of it would answer them too, but take all of it: the orders
    // are answered at its start, and the held read (300 ms at most) ends it.
    constexpr std::chrono::milliseconds BUDGET{2000};
    ASSERT_TRUE(has(driver().err(), R"(STOP_BUDGET_MS="2000")"))
        << driver().err();
    const auto asked = std::chrono::steady_clock::now();
    const HalCounts printed = stop_cleanly();
    EXPECT_LT(std::chrono::steady_clock::now() - asked, BUDGET);
    EXPECT_EQ(printed.closes, printed.opens);
    EXPECT_EQ(printed.calls_after_close, 0U);
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-stop-overrun")"))
        << driver().err();
    expect_each_answered_once();
    expect_placed_as_held();
}

// D-420 (#705): a stop of a helper channel with a read out and the
// orders after it waiting: each answered once, none left to the command
// thread's end, exit 0.
TEST_F(ScanCommandsProcess, AStopOfAHelperChannelAnswersEveryRequestTakenOnce) {
    start_held_on_helper();
    ASSERT_FALSE(HasFatalFailure());
    post_a_full_link();
    ASSERT_FALSE(HasFatalFailure());
    const HalCounts printed = stop_cleanly();
    EXPECT_EQ(printed.closes, printed.opens);
    expect_each_answered_once();
}

// D-420 (#705): a reload in place of a helper channel, with a read out and
// the orders after it waiting: the end refuses what waits and waits for the
// exchange, or the rebuild answers what is left; each answered once, and
// the link is whole after it (a full link is answered again).
TEST_F(ScanCommandsProcess,
       ALocalReloadOfAHelperChannelAnswersEveryRequestOnce) {
    start_held_on_helper();
    ASSERT_FALSE(HasFatalFailure());
    post_a_full_link();
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, few_pending("3s"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    expect_each_answered_once();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(commands_ran(1)) << driver().err();
    forget_answers();
    post_a_full_link();
    ASSERT_FALSE(HasFatalFailure());
    expect_each_answered_once();
    const HalCounts printed = stop_cleanly();
    EXPECT_EQ(printed.closes, printed.opens);
}

// m6. A reload in place (DI 12, D-404): the orders in flight are answered
// first, by the old scan's end, each once; the command thread runs on, and
// the requests after it are answered.
TEST_F(ScanCommandsProcess, ALocalReloadAnswersEveryRequestTakenOnce) {
    start_held();
    ASSERT_FALSE(HasFatalFailure());
    post_a_full_link();
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, few_pending("3s"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    expect_each_answered_once();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(commands_ran(1)) << driver().err();
    forget_answers();
    post_a_full_link();
    ASSERT_FALSE(HasFatalFailure());
    expect_each_answered_once();
    stop_placed_as_held();
}

// The same reload with requests still in the queue, the command thread held
// from taking them: a reload in place holds the queue, never drains it
// (DI 12), so none is aborted; once the thread takes them, each is
// answered once, by the driver, and none is left to the library.
TEST_F(ScanCommandsProcess, ALocalReloadLeavesEveryQueuedRequestToBeTaken) {
    const fs::path gate = temp_dir() / "gate-takes";
    std::ofstream(gate) << "held\n";
    start_commands({inputs_tags()}, few_pending(),
                   {"--input-high", "3", "--gate-takes", gate.string()});
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("d1.button", 1));
    post_untaken(PENDING);
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, few_pending("3s"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    ASSERT_TRUE(commands_ran(1)) << driver().err();
    fs::remove(gate);
    expect_answers(PENDING);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(aborted(), 0U);
    EXPECT_EQ(by_library(), 0U);
    EXPECT_TRUE(reads_now_once_open("d1.button"));
    (void)stop_cleanly();
}

// And with requests posted all through it: every one accepted is answered
// once, by the driver (DI 12): the reload in place drains nothing.
TEST_F(ScanCommandsProcess, RequestsPostedAcrossALocalReloadAreAnswered) {
    start_held();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    const std::optional<std::size_t> posted = post_across([this] {
        add_active(2, ID_B, few_pending("3s"));
        return logs(driver(), R"(MESSAGE_ID="driver-reload-applied")");
    });
    ASSERT_TRUE(posted.has_value()) << driver().err();
    EXPECT_GT(posted.value_or(0), 0U);
    expect_answers(posted.value_or(0));
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(reads_now_once_open("d1.button"));
    stop_placed_as_held();
}

// A channel whose open fails, and one not opened yet, answers a READ_NOW
// REJECTED COMM_FAIL (DI 8.2 check 11, D-335): the answer the reloads above
// may give between the start of the command thread and the channel's open.
TEST_F(ScanCommandsProcess, AReadNowOfAChannelNotOpenIsCommFail) {
    start_commands({inputs_tags()}, few_pending(),
                   {"--input-high", "3", "--fail-opens", "1000"});
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(answers(read_now(requester().handle("d1.button")),
                        SCADA_RESULT_REJECTED, COMM_FAIL));
    (void)stop_cleanly();
}

// m7. A generation change (DI 9.2) with the link full and requests going on:
// every one accepted is answered once, by the driver or, still in the queue, by
// the library (TD 9.5), and the new generation takes requests. The links
// and eventfds close only after both threads are joined (run under tsan
// too).
TEST_F(ScanCommandsProcess, AGenerationChangeAnswersEveryRequestOnce) {
    start_held();
    ASSERT_FALSE(HasFatalFailure());
    post_a_full_link();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({inputs_tags({"d1.extra"})});
    add_active(2, ID_B, few_pending());
    ASSERT_FALSE(HasFatalFailure());
    const std::optional<std::size_t> posted = post_across_a_change();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(posted.has_value());
    expect_answers(PENDING + 1 + posted.value_or(0));
    ASSERT_FALSE(HasFatalFailure());
    attach_again();
    ASSERT_FALSE(HasFatalFailure());
    observe();
    forget_answers();
    post_a_full_link();
    ASSERT_FALSE(HasFatalFailure());
    expect_each_answered_once();
    stop_placed_as_held();
}

// Outputs of scada-io itself on the simulator (107-c2b-3, D-355), with the
// requester `cmd`, which owns the output's mode tag as scada-cmd does. The
// line 4 of c1 has the output `other_cmd`, whose safe state is on; it is
// found, and requested `hold`, at 0.
class IoOutputs : public WithCommands<IoStopStep> {
protected:
    static constexpr std::int64_t MANUAL = 2;
    static constexpr std::uint32_t CONTROL_TIMEOUT_MS = 500;
    // The outputs beside `other_cmd` whose `mode` and `req_auto` the tag set
    // has too.
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a fixture's setting for the fixtures built on it
    std::vector<std::string> more_names;

    static ChannelTags output_tags() {
        return ChannelTags{.name = "c1",
                           .tags = {"d1.button"},
                           .owner = "io.scan",
                           .bool_tags = {"d1.other"},
                           .typed_tags = {{"other_cmd.failsafe", "int64"}}};
    }

    // scada-tagd with the output's tags, version 1 active, and the requester
    // in MANUAL: all but scada-io.
    void prepare_outputs(std::string_view yaml = SIM_OUTPUT,
                         const std::vector<ChannelTags>& tags = {
                             output_tags()}) {
        sources = {"cmd"};
        std::vector<std::pair<std::string, std::string>> tags_of_cmd{
            {"other_cmd.mode", "int64"}, {"area.panel", "bool"}};
        std::vector<std::pair<std::string, std::string>> tags_of_control{
            {"other_cmd.req_auto", "bool"}};
        for (const std::string& name : more_names) {
            tags_of_cmd.emplace_back(name + ".mode", "int64");
            tags_of_control.emplace_back(name + ".req_auto", "bool");
        }
        with_requester({.sources = {"cmd"},
                        .tags = std::move(tags_of_cmd),
                        .control_tags = std::move(tags_of_control),
                        .control_timeout_ms = CONTROL_TIMEOUT_MS});
        start_tagd(tags);
        add_active(1, ID_A, yaml);
        attach_again();
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(requester().write_bool("area.panel", false) &&
                    requester().write_int("other_cmd.mode", MANUAL));
    }
    void start_outputs(std::string_view yaml = SIM_OUTPUT,
                       const std::vector<ChannelTags>& tags = {output_tags()}) {
        prepare_outputs(yaml, tags);
        ASSERT_FALSE(HasFatalFailure());
        launch_serving();
    }

    // scada-io running, observed, taking requests, its channel open.
    void launch_serving() {
        ASSERT_TRUE(launch());
        observe();
        ASSERT_TRUE(logs(driver(), COMMANDS_RUNNING)) << driver().err();
        read_nows_to_open = 0;
        ASSERT_TRUE(reads_now_once_open("d1.button", &read_nows_to_open));
    }

    // How many READ_NOWs the last launch_serving sent until one was answered
    // OK, each answered by the scan thread (#658).
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): read by a test
    std::size_t read_nows_to_open = 0;

    // A DIRECT of `value` to the output's target is answered OK.
    ::testing::AssertionResult writes_line(std::uint64_t value) {
        scada_write_request request =
            direct(requester().handle("d1.other"), value);
        request.value_type = SCADA_TYPE_BOOL;
        return answers(request, SCADA_RESULT_OK, 0);
    }

    static constexpr std::string_view UNCONTROLLED =
        R"(MESSAGE_ID="io-output-uncontrolled")";
    static constexpr std::string_view OPENED =
        R"(MESSAGE_ID="io-channel-open")";

    // The two records of an output left without a writer by another life of
    // the process (Q3, G).
    void expect_left_at_an_unknown_level() {
        const std::string& err = driver().err();
        constexpr std::string_view OUTPUT = R"(OUTPUT="other_cmd")";
        constexpr std::string_view LEVEL = R"(LEVEL="unknown")";
        EXPECT_TRUE(has_record(err, {UNCONTROLLED, OUTPUT, LEVEL})) << err;
        EXPECT_TRUE(has_record(err, {R"(MESSAGE_ID="io-failsafe")",
                                     R"(EVENT="uncontrolled")", OUTPUT, LEVEL}))
            << err;
    }

    // scada-io started again, stopped once it logged `line`: how many
    // outputs it reported uncontrolled.
    [[nodiscard]] std::size_t uncontrolled_in_a_life(std::string_view line) {
        EXPECT_TRUE(launch());
        EXPECT_TRUE(logs(driver(), line));
        EXPECT_TRUE(stops());
        return records_with(driver().err(), UNCONTROLLED);
    }

    // The writes to c1 the simulator took, one `CALL VALUE WRITER` each.
    [[nodiscard]] std::vector<std::string> taken() {
        std::istringstream report(writes());
        std::vector<std::string> out;
        std::string line;
        while (std::getline(report, line)) {
            std::istringstream words(line);
            std::string number;
            std::string call;
            std::string key;
            std::string value;
            std::string state;
            std::string writer;
            words >> number >> call >> key >> value >> state >> writer;
            if (state == "applied") {
                call.append(" ").append(value).append(" ").append(writer);
                out.push_back(std::move(call));
            }
        }
        return out;
    }
};

// n1. A command drives the line. A stop writes the output's `on_shutdown`,
// journals it and exits 0; the line keeps the safe level, and the stop step
// after it finds the lines free (13.4; D-305's order).
TEST_F(IoOutputs, AStopWritesTheSafeStateBeforeTheLinesAreReleased) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(1));
    ASSERT_TRUE(writes_line(0));
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken(),
              (std::vector<std::string>{"write 1 scada-io", "write 0 scada-io",
                                        "safe 1 scada-io"}));
    EXPECT_TRUE(has_record(
        driver().err(), {R"(MESSAGE_ID="io-failsafe")", R"(OUTPUT="other_cmd")",
                         R"(TO="applied")"}))
        << driver().err();
    EXPECT_TRUE(has_record(
        driver().err(),
        {R"(MESSAGE_ID="driver-commands-stopped")", R"(UNANSWERED="0")"}))
        << driver().err();
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    ASSERT_FALSE(taken().empty());
    EXPECT_EQ(taken().back(), "safe 1 scada-io-safe");
}

// SIM_OUTPUT's output as a setpoint whose `on_shutdown` is `release`: its
// release value (1) is not its safe state (0), so the level the line ends
// at says which of the two was written (CS 7.2; DI 15, test 38).
constexpr std::string_view SIM_RELEASE_OUTPUT =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1, backend: simulator }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        points:\n"
    "          - { name: button, value_type: int64, address: { line: 3, "
    "direction: input } }\n"
    "          - { name: other, access: rw, storage: volatile, address: { "
    "line: 4, direction: output, at_start: hold } }\n"
    "outputs:\n"
    "  - { name: other_cmd, area: a, safe_state: { raw: 0 }, kind: setpoint, "
    "target: d1.other, no_feedback: true, on_shutdown: release, "
    "limits: { release: { raw: 1 } } }\n";

// n1r. As n1 with `on_shutdown: release`: the stop writes the release
// value, not the safe state, journals it and exits 0; the stop step after
// it writes the same value (13.4).
TEST_F(IoOutputs, AStopWritesTheReleaseValueOfAReleaseOutput) {
    start_outputs(SIM_RELEASE_OUTPUT);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io"}));
    EXPECT_TRUE(has_record(
        driver().err(), {R"(MESSAGE_ID="io-failsafe")", R"(OUTPUT="other_cmd")",
                         R"(TO="applied")"}))
        << driver().err();
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    ASSERT_FALSE(taken().empty());
    EXPECT_EQ(taken().back(), "safe 1 scada-io-safe");
}

// n1k. A kill of scada-io leaves the line where the command put it; the
// stop step then writes the release value of a `release` output, from the
// configuration that ran (13.4; DI 15, test 38).
TEST_F(IoOutputs, AfterAKillTheStopStepWritesTheReleaseValue) {
    start_outputs(SIM_RELEASE_OUTPUT);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    kill_driver();
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io"}));
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io-safe"}))
        << step.err;
}

// SIM_OUTPUT with `key` replaced by `with`.
std::string output_with(std::string_view key, std::string_view with) {
    std::string yaml(SIM_OUTPUT);
    yaml.replace(yaml.find(key), key.size(), with);
    return yaml;
}

// n2. A changed reload goes through the detach (D-324): the output ends
// once, at its `on_shutdown`, its line is opened again as it stands
// (`at_start: hold`), and it takes commands again.
TEST_F(IoOutputs, AChangedReloadEndsTheOutputOnceAndServesItAgain) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    // What the output's level means changes (`active_low`): REPLACE, so
    // the reload in place ends it (D-404).
    add_active(2, ID_B,
               output_with("direction: output, at_start: hold",
                           "direction: output, at_start: hold, "
                           "active_low: true"));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io"}));
    EXPECT_FALSE(has(driver().err(), "io-output-uncontrolled"))
        << driver().err();
    EXPECT_TRUE(writes_line(0));
    EXPECT_TRUE(stops());
}

// n3. A reload that disables the output's device: `on_shutdown` once, then
// nothing drives the line again (the owner's ruling on #528).
TEST_F(IoOutputs, ADeviceDisabledLiveEndsItsOutputAndIsNotDrivenAgain) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    std::string disabled(SIM_OUTPUT);
    constexpr std::string_view NAME = "      - name: d1\n";
    disabled.replace(disabled.find(NAME), NAME.size(),
                     "      - name: d1\n        enabled: false\n");
    add_active(2, ID_B, disabled);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    EXPECT_TRUE(answers_mismatch("d1.button"));
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io"}));
}

// n4. The same with `on_shutdown: hold`: nothing is written, and the output
// is named as no longer controlled, with its last level (Q3 on #528).
TEST_F(IoOutputs, ADisabledOutputThatHoldsIsReportedUncontrolled) {
    std::string holds(SIM_OUTPUT);
    constexpr std::string_view KEY = "on_shutdown: safe }";
    holds.replace(holds.find(KEY), KEY.size(), "on_shutdown: hold }");
    start_outputs(holds);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(1));
    constexpr std::string_view NAME = "      - name: d1\n";
    holds.replace(holds.find(NAME), NAME.size(),
                  "      - name: d1\n        enabled: false\n");
    add_active(2, ID_B, holds);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-output-uncontrolled")"))
        << driver().err();
    EXPECT_TRUE(
        has_record(driver().err(), {R"(MESSAGE_ID="io-output-uncontrolled")",
                                    R"(OUTPUT="other_cmd")", R"(LEVEL="1")"}))
        << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken(), std::vector<std::string>{"write 1 scada-io"});
}

// SIM_OUTPUT whose output holds its level at the stop.
std::string holding_output() {
    std::string yaml(SIM_OUTPUT);
    constexpr std::string_view KEY = "on_shutdown: safe";
    yaml.replace(yaml.find(KEY), KEY.size(), "on_shutdown: hold");
    return yaml;
}

// SIM_OUTPUT without its output and the output's point.
std::string without_output() {
    std::string yaml(SIM_OUTPUT);
    yaml.erase(yaml.find("          - { name: other"));
    return yaml;
}

// n5. D-355, G: an output with `on_shutdown: hold` that is gone when the
// process starts again was left at its level. It is reported once, its
// level unknown; one still served, or a second restart, reports nothing.
TEST_F(IoOutputs, AnOutputGoneAtARestartIsReportedUncontrolled) {
    start_outputs(holding_output());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    ASSERT_TRUE(stops());
    // The same configuration: nothing is gone.
    EXPECT_EQ(uncontrolled_in_a_life(OPENED), 0U) << driver().err();
    add_active(2, ID_B, without_output());
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(uncontrolled_in_a_life(OPENED), 1U) << driver().err();
    expect_left_at_an_unknown_level();
    EXPECT_EQ(uncontrolled_in_a_life(OPENED), 0U) << driver().err();
}

// The active version has no file of `io` at all: the process idles and
// serves nothing, so the output is reported at each start.
TEST_F(IoOutputs, AnOutputIsReportedAtEachStartOfAnIdleProcess) {
    start_outputs(holding_output());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(stops());
    add_active(2, ID_B, without_output());
    ASSERT_FALSE(HasFatalFailure());
    fs::remove(store() / "versions" / scada::confstore::version_name(2) /
               "expanded" / "io.json");
    for (int start = 0; start < 2; ++start) {
        EXPECT_EQ(uncontrolled_in_a_life(UNCONTROLLED), 1U) << driver().err();
        EXPECT_TRUE(has(driver().err(), "driver-idle-no-file"));
        expect_left_at_an_unknown_level();
    }
}

// One whose `on_shutdown` is `safe` was written at the stop, or by the stop
// step: it is not reported.
TEST_F(IoOutputs, AnOutputGoneAtARestartThatWentSafeIsNotReported) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(stops());
    add_active(2, ID_B, without_output());
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(uncontrolled_in_a_life(OPENED), 0U) << driver().err();
}

// A simulator channel with an input beside a `gpio` channel with an output
// and `scan: helper`, whose outputs no build serves: the `gpio` channel is not
// run, as a disabled one, with its record and the output's at ERROR; the
// simulator channel opens and is read; the process runs on and stops cleanly
// (D-305, amended by the committee's ruling on 107-e2 Q5). Stage 7 refuses such
// a tree (CF-671), so this is a tree active before an upgrade.
constexpr std::string_view SIM_BESIDE_HELPER_OUTPUT =
    "channels:\n"
    "  - protocol: io\n"
    "    file: drivers/io/c1.yaml\n"
    "    channel: { name: c1, backend: simulator }\n"
    "    devices:\n"
    "      - name: d1\n"
    "        points:\n"
    "          - { name: button, value_type: int64, address: { line: 3, "
    "direction: input } }\n"
    "  - protocol: io\n"
    "    file: drivers/io/c2.yaml\n"
    "    channel: { name: c2, backend: gpio, chip: board, scan: helper }\n"
    "    devices:\n"
    "      - name: d2\n"
    "        points:\n"
    "          - { name: lamp, access: rw, storage: volatile, address: { "
    "line: 5, direction: output, at_start: hold } }\n"
    "outputs:\n"
    "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, target: "
    "d2.lamp, no_feedback: true }\n";

TEST_F(IoOutputs, AGpioHelperChannelWithAnOutputIsNotRunAndTheOthersRun) {
    sources = {"cmd"};
    with_requester({.sources = {"cmd"}});
    start_tagd(
        {ChannelTags{.name = "c1", .tags = {"d1.button"}, .owner = "io.scan"},
         ChannelTags{.name = "c2",
                     .tags = {},
                     .owner = "io.scan",
                     .bool_tags = {"d2.lamp"},
                     .typed_tags = {{"lamp_cmd.failsafe", "int64"}}}});
    add_active(1, ID_A, SIM_BESIDE_HELPER_OUTPUT);
    attach_again();
    ASSERT_FALSE(HasFatalFailure());
    launch_serving();
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(logs_record(driver(), {R"(MESSAGE_ID="driver-channel-not-run")",
                                       R"(CHANNEL="c2")"}));
    EXPECT_TRUE(logs_record(
        driver(), {R"(MESSAGE_ID="io-outputs-not-served")",
                   "ERROR scada-io: an output of this channel is not served",
                   R"(CHANNEL="c2")", R"(OUTPUT="lamp_cmd")"}));
    const std::string& err = driver().err();
    EXPECT_FALSE(
        has_record(err, {R"(MESSAGE_ID="io-channel-open")", R"(CHANNEL="c2")"}))
        << err;
    EXPECT_TRUE(stops());
}

// The same for a simulator channel on a helper thread with an output, which
// is not run either: a helper's write in flight, and at the stop, has no
// rule yet (D-355, D-359). The process runs on and stops cleanly.
TEST_F(IoOutputs, AnOutputOnAHelperChannelIsNotRunAndTheProcessRuns) {
    std::string yaml(SIM_OUTPUT);
    constexpr std::string_view KEY = "backend: simulator";
    yaml.insert(yaml.find(KEY) + KEY.size(), ", scan: helper");
    start_tagd({output_tags()});
    add_active(1, ID_A, yaml);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-outputs-not-served")"))
        << driver().err();
    EXPECT_TRUE(has(driver().err(), "scan: helper")) << driver().err();
    EXPECT_TRUE(stops());
    EXPECT_FALSE(has(driver().err(), OPENED)) << driver().err();
}

// The version last served is not in the store any more: said once, and the
// process runs.
TEST_F(IoOutputs, AVersionLastServedThatIsGoneIsNotCompared) {
    start_outputs(holding_output());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(stops());
    add_active(2, ID_B, without_output());
    ASSERT_FALSE(HasFatalFailure());
    fs::remove_all(store() / "versions" / scada::confstore::version_name(1));
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-channel-open")"));
    ASSERT_TRUE(stops());
    EXPECT_EQ(
        records_with(driver().err(), R"(MESSAGE_ID="io-served-not-compared")"),
        1U)
        << driver().err();
    EXPECT_FALSE(has(driver().err(), "uncontrolled")) << driver().err();
}

// The outputs tree with its output `safe` at the open, and what a generation
// change does to it (13.5; D-355's merge conditions).
class IoOutputChange : public IoOutputs {
protected:
    static constexpr std::string_view CHANGED =
        R"(MESSAGE_ID="driver-generation-changed")";

    // SIM_OUTPUT with `at_start: safe`, whose safe state is on.
    static std::string at_start_safe() {
        std::string yaml(SIM_OUTPUT);
        constexpr std::string_view KEY = "at_start: hold";
        yaml.replace(yaml.find(KEY), KEY.size(), "at_start: safe");
        return yaml;
    }

    // The tag set of a new generation: one input tag more.
    static ChannelTags more_tags(bool with_output = true) {
        ChannelTags tags = output_tags();
        tags.tags.emplace_back("d1.extra");
        if (!with_output) {
            tags.bool_tags.clear();
            tags.typed_tags.clear();
        }
        return tags;
    }

    void write_low() {
        ASSERT_TRUE(writes_line(0));
        ASSERT_FALSE(taken().empty());
        ASSERT_EQ(taken().back(), "write 0 scada-io");
    }
    // The writes after the last command.
    [[nodiscard]] std::vector<std::string> taken_since() {
        std::vector<std::string> all = taken();
        const auto last =
            std::find(all.rbegin(), all.rend(), "write 0 scada-io");
        return {last.base(), all.end()};
    }
};

// p1. A kept output is not moved, although its `at_start` is `safe`: its
// line is held through the change and handed over (D-404): no open, and
// nothing written.
TEST_F(IoOutputChange, AKeptOutputIsNotMovedWhateverItsAtStart) {
    start_outputs(at_start_safe());
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags()});
    add_active(2, ID_B, at_start_safe());
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    attach_again();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    // Handed over: the simulator reports no write of the line.
    EXPECT_TRUE(taken_since().empty());
    // HANDED, not a REOPEN: no `reopen` record, since nothing set the line
    // (#640's rule is a REOPEN's; D-404).
    EXPECT_FALSE(has(driver().err(), R"(EVENT="reopen")")) << driver().err();
    // The placement of the state handed over is asked again (D-404): one
    // record per generation.
    EXPECT_EQ(
        records_with(driver().err(), R"(MESSAGE_ID="io-channel-placement")"),
        2U)
        << driver().err();
    // Its target keeps what it showed (D-404): the 0 written OK, UNCERTAIN
    // with LOCAL_TIME as a local output's OK write shows it, not BAD with
    // NOT_INIT as a target never written; as the new generation reads it.
    close_observer();
    observe();
    EXPECT_TRUE(reads_so("d1.other", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_UNCERTAIN &&
               (value.quality_flags & SCADA_FLAG_LOCAL_TIME) != 0 &&
               (value.quality_flags & SCADA_FLAG_NOT_INIT) == 0 &&
               value.value == 0;
    }));
    EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="io-generation-read")"))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(CONDITION="shutdown")"))
        << driver().err();
    EXPECT_TRUE(stops());
}

// p2. An output the new version removes ends once, before the change: one
// write and one journal record of it, and its line is not driven again.
TEST_F(IoOutputChange, ARemovedOutputEndsOnce) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags(false)});
    add_active(2, ID_B, without_output());
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_EQ(records_with(driver().err(), R"(TO="applied")"), 1U)
        << driver().err();
    // By the scan, before the lines are released: not later, by the main
    // thread's hold.
    EXPECT_FALSE(has(driver().err(), "while its line was held"))
        << driver().err();
}

// SIM_OUTPUT with the output's line address `address` instead.
std::string output_address(std::string_view address) {
    constexpr std::string_view LINE =
        "line: 4, direction: output, at_start: hold";
    std::string yaml(SIM_OUTPUT);
    yaml.replace(yaml.find(LINE), LINE.size(), address);
    return yaml;
}

// p6. A setting of the kept output's own line that does not change what its
// level means (D-404's RECONFIGURE; an output's `bias` is REPLACE since the
// review of PR 655, so its `debounce`, which a digital line takes): it is
// changed in place at its level, never released or written, and logged.
TEST_F(IoOutputChange, AReconfiguredOutputIsNotMovedAndIsLogged) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags()});
    add_active(2, ID_B,
               output_address("line: 4, direction: output, at_start: hold, "
                              "debounce: 20ms"));
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    attach_again();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_TRUE(taken_since().empty());
    const std::string& err = driver().err();
    EXPECT_TRUE(has_record(err, {R"(MESSAGE_ID="io-output-reconfigured")",
                                 R"(CHANNEL="c1")", R"(OUTPUT="other_cmd")"}))
        << err;
    EXPECT_FALSE(has(err, R"(CONDITION="shutdown")")) << err;
    EXPECT_TRUE(stops());
}

// p7. What the kept output's level means changes (`active_low`; D-404's
// REPLACE): a new output. The old line takes its `on_shutdown` once, under
// the old record and before the joins, by the scan; the new line is
// requested by its `at_start` (hold: as found).
TEST_F(IoOutputChange, AReplacedOutputEndsOnceUnderTheOldRecord) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags()});
    add_active(2, ID_B,
               output_address("line: 4, direction: output, at_start: hold, "
                              "active_low: true"));
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    attach_again();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    const std::string& err = driver().err();
    EXPECT_EQ(records_with(err, R"(TO="applied")"), 1U) << err;
    EXPECT_FALSE(has(err, "while its line was held")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="io-output-reconfigured")")) << err;
    EXPECT_TRUE(stops());
}

// p7b. The same with the new line's `at_start: safe`: the hand-over sets it
// to its safe value (on), so it is journalled by one `replaced` record at
// the take-over (DI 0.59; the SCADA review of PR 663), and its target shows
// that value as an OK write.
TEST_F(IoOutputChange, AReplacedOutputSetBySafeAtStartIsJournalled) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags()});
    add_active(2, ID_B,
               output_address("line: 4, direction: output, at_start: safe, "
                              "active_low: true"));
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    attach_again();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    ASSERT_TRUE(logs(driver(), R"(EVENT="replaced")")) << driver().err();
    const std::string& err = driver().err();
    EXPECT_EQ(records_with(err, R"(EVENT="replaced")"), 1U) << err;
    EXPECT_TRUE(
        has_record(err, {R"(EVENT="replaced")", R"(OUTPUT="other_cmd")"}))
        << err;
    EXPECT_EQ(records_with(err, R"(TO="applied")"), 1U) << err;  // the end
    EXPECT_FALSE(has(err, R"(EVENT="reopen")")) << err;
    close_observer();
    observe();
    EXPECT_TRUE(reads_so("d1.other", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_UNCERTAIN && value.value == 1;
    }));
    EXPECT_TRUE(stops());
}

// p8. Hazard 2 of D-404, the framework's half: the kept output's point
// moves from index 1 to 0 (the points swapped). It is the same line, so it
// is handed over, not written, and its target and level last written follow
// it through the correspondence to its new index.
TEST_F(IoOutputChange, AKeptOutputThatMovesIndexKeepsItsTarget) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags()});
    std::string swapped(SIM_OUTPUT);
    constexpr std::string_view BUTTON =
        "          - { name: button, value_type: int64, address: { line: 3, "
        "direction: input } }\n";
    swapped.erase(swapped.find(BUTTON), BUTTON.size());
    swapped.insert(swapped.find("outputs:\n"), BUTTON);
    ASSERT_NE(swapped, SIM_OUTPUT);
    add_active(2, ID_B, swapped);
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    attach_again();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_TRUE(taken_since().empty());
    EXPECT_FALSE(has(driver().err(), R"(CONDITION="shutdown")"))
        << driver().err();
    close_observer();
    observe();
    EXPECT_TRUE(reads_so("d1.other", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_UNCERTAIN &&
               (value.quality_flags & SCADA_FLAG_NOT_INIT) == 0 &&
               value.value == 0;
    }));
    EXPECT_TRUE(stops());
}

// The same for an output whose device the new version disables (the owner's
// ruling on #528).
TEST_F(IoOutputChange, AnOutputDisabledByAGenerationChangeEndsOnce) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags()});
    std::string disabled(SIM_OUTPUT);
    constexpr std::string_view POINTS = "        points:\n";
    disabled.insert(disabled.find(POINTS), "        enabled: false\n");
    add_active(2, ID_B, disabled);
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_FALSE(has(driver().err(), "while its line was held"))
        << driver().err();
}

// p3. The new version's file cannot be used: every output takes its
// `on_shutdown` once, before anything else moves it (Q5 on #528).
TEST_F(IoOutputChange, AnUnreadableVersionEndsEveryOutput) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags()});
    add_active(2, ID_B, SIM_OUTPUT);
    ASSERT_FALSE(HasFatalFailure());
    std::ofstream(store() / "versions" / scada::confstore::version_name(2) /
                  "expanded" / "io.json")
        << "{";
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-generation-unread")"))
        << driver().err();
    EXPECT_TRUE(has_record(
        driver().err(),
        {R"(MESSAGE_ID="io-generation-unread")", R"(REASON="unreadable")"}))
        << driver().err();
    EXPECT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"))
        << driver().err();
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_FALSE(has(driver().err(), "while its line was held"))
        << driver().err();
}

// e2b. A generation change to a version over the descriptor limit (#107
// 107-e2b; the SCADA ruling: G3 of DI 13.5, "cannot be used"). The new
// version's file is read and refused before anything moves: every output
// takes its on_shutdown, once, and the process stays up, refusing the
// version (driver-config-refused, io-files-short) and waiting for the next
// one; the running record keeps the version last served. B is A with `c2`,
// ten inputs of an IIO device, and a tag more: with the one source, A needs
// at most 51 descriptors (28, the state, 17 queue files, 4 of the command
// thread, 1 link), B after A 62 (2 links, 10 attributes).
std::string with_iio_channel(std::string yaml) {
    std::string channel =
        "  - protocol: io\n"
        "    file: drivers/io/c2.yaml\n"
        "    channel: { name: c2, backend: iio, device: adc }\n"
        "    devices:\n"
        "      - name: d2\n"
        "        points:\n";
    for (int point = 0; point < 10; ++point) {
        channel += "          - { name: a";
        channel += std::to_string(point);
        channel += ", value_type: float64, address: { channel: in_voltage";
        channel += std::to_string(point);
        channel += " } }\n";
    }
    yaml.insert(yaml.find("outputs:\n"), channel);
    return yaml;
}

class IoOutputFilesLimit : public IoOutputChange {
protected:
    // To a new generation of `yaml` with c2, over the limit.
    void to_a_generation_over_the_limit(const std::string& yaml) {
        ChannelTags analog{.name = "c2", .tags = {}, .owner = "io.scan"};
        for (int point = 0; point < 10; ++point) {
            analog.typed_tags.emplace_back("d2.a" + std::to_string(point),
                                           "float64");
        }
        prepare_tag_set({more_tags(), analog});
        ASSERT_FALSE(HasFatalFailure());
        add_active(2, ID_B, with_iio_channel(yaml));
        ASSERT_FALSE(HasFatalFailure());
        restart_tagd();
        ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-config-refused")"))
            << driver().err();
        expect_refused_and_up();
    }

    // The version refused for its descriptors, A kept as served, the
    // process up.
    void expect_refused_and_up() {
        const std::string& err = driver().err();
        EXPECT_TRUE(has_record(err, {R"(MESSAGE_ID="io-generation-unread")",
                                     R"(REASON="refused")"}))
            << err;
        EXPECT_TRUE(has(std::string(record_of(
                            err, R"(MESSAGE_ID="driver-config-refused")")),
                        "io-files-short"))
            << err;
        EXPECT_TRUE(has_record(
            err, {R"(MESSAGE_ID="io-files-short")", R"(ESTIMATE="62")",
                  R"(LIMIT="56")", R"(FIRST="no")"}))
            << err;
        // The record keeps the version last served; the process is up.
        EXPECT_TRUE(has(record(), ID_A)) << record();
        EXPECT_FALSE(driver().wait_for_exit(std::chrono::milliseconds(200)));
    }
};

// The output whose on_shutdown is safe: its safe value written once.
TEST_F(IoOutputFilesLimit, AGenerationOverTheLimitWritesASafeOutputSafe) {
    driver_nofile = 56;
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    to_a_generation_over_the_limit(std::string(SIM_OUTPUT));
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
}

// The output whose on_shutdown is hold: not written, and named no longer
// controlled (Q3 on #528).
TEST_F(IoOutputFilesLimit, AGenerationOverTheLimitLeavesAHeldOutputNamed) {
    driver_nofile = 56;
    start_outputs(holding_output());
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    to_a_generation_over_the_limit(holding_output());
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(has_record(
        driver().err(),
        {R"(MESSAGE_ID="io-output-uncontrolled")", R"(OUTPUT="other_cmd")"}))
        << driver().err();
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken_since(), std::vector<std::string>{});
}

// p4. G6 (CS 13.5): no version of the new generation can be run, so the
// limit passes: the kept output goes safe once, journalled, and stays there
// when a version runs again.
TEST_F(IoOutputChange, PastTheLimitAKeptOutputGoesSafeAndStaysSafe) {
    change_limit = "1s";
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    // Of the old tag set, so of no generation once the new one is built.
    add_active(2, ID_B, SIM_OUTPUT);
    prepare_tag_set({more_tags()});
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(CONDITION="generation")")) << driver().err();
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    add_active(3, ID_C, SIM_OUTPUT);
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    attach_again();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    // Handed over at the level the limit wrote (D-404): nothing more.
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_EQ(records_with(driver().err(), R"(CONDITION="generation")"), 1U)
        << driver().err();
    EXPECT_TRUE(stops());
}

// A generation change through the driver of local I/O on the test HAL with
// outputs (#636): KeptLines' reopen marking (D-351) and D-355's open at the
// level written last, end to end. The lamp (line 4) has a safe value, on;
// the horn (line 5) has none. Both are found at 0 and requested `hold`.
class ScanOutputChange : public WithCommands<ScanProcess> {
protected:
    static constexpr std::int64_t MANUAL = 2;
    static constexpr std::string_view CHANGED =
        R"(MESSAGE_ID="driver-generation-changed")";
    static constexpr std::string_view FAILSAFE = R"(MESSAGE_ID="io-failsafe")";
    static constexpr std::string_view UNCERTAIN =
        R"(MESSAGE_ID="io-output-level-uncertain")";
    static constexpr std::string_view LAMP = R"(OUTPUT="lamp_cmd")";
    static constexpr std::string_view HORN = R"(OUTPUT="horn_cmd")";
    static constexpr std::string_view REOPEN = R"(EVENT="reopen")";

    static constexpr std::string_view OUTPUTS =
        "channels:\n"
        "  - protocol: io\n"
        "    file: drivers/io/c1.yaml\n"
        "    channel: { name: c1, reconnect: { min: 1s, max: 2s } }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        points:\n"
        "          - { name: button, value_type: int64, address: { line: 3, "
        "direction: input } }\n"
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 4, direction: output, at_start: hold } }\n"
        "          - { name: horn, access: rw, storage: volatile, address: { "
        "line: 5, direction: output, at_start: hold } }\n"
        "outputs:\n"
        "  - { name: lamp_cmd, area: a, safe_state: on, kind: single, target: "
        "d1.lamp, no_feedback: true, on_shutdown: safe }\n"
        "  - { name: horn_cmd, area: a, safe_state: hold, kind: single, "
        "target: d1.horn, no_feedback: true, on_shutdown: hold }\n";

    // OUTPUTS with a slower reconnect: a reload in place (D-404).
    static std::string slower_reconnect() {
        std::string yaml(OUTPUTS);
        constexpr std::string_view KEY = "max: 2s";
        yaml.replace(yaml.find(KEY), KEY.size(), "max: 3s");
        return yaml;
    }
    // The tags of c1; `extra`, one input tag more: a new generation.
    static ChannelTags output_tags(bool extra = false) {
        ChannelTags tags{.name = "c1",
                         .tags = {"d1.button"},
                         .owner = "io.scan",
                         .bool_tags = {"d1.lamp", "d1.horn"},
                         .typed_tags = {{"lamp_cmd.failsafe", "int64"},
                                        {"horn_cmd.failsafe", "int64"}}};
        if (extra) {
            tags.tags.emplace_back("d1.extra");
        }
        return tags;
    }

    // Generation 1, the driver with `extra` taking requests and its channel
    // open, both outputs in MANUAL, and each written: the lamp 0 (its safe
    // value is 1), the horn 1.
    void start_written(const std::vector<std::string>& extra) {
        change_limit = "1s";
        sources = {"cmd"};
        with_requester({.sources = {"cmd"},
                        .tags = {{"lamp_cmd.mode", "int64"},
                                 {"horn_cmd.mode", "int64"},
                                 {"area.panel", "bool"}},
                        .control_tags = {{"lamp_cmd.req_auto", "bool"},
                                         {"horn_cmd.req_auto", "bool"}}});
        start_tagd({output_tags()});
        add_active(1, ID_A, OUTPUTS);
        ASSERT_FALSE(HasFatalFailure());
        in_manual();
        ASSERT_FALSE(HasFatalFailure());
        launch_and_write(extra);
    }

    // The driver with `extra`, observed, taking requests and its channel
    // open; then the lamp written 0 and the horn 1.
    void launch_and_write(const std::vector<std::string>& extra) {
        ASSERT_TRUE(launch(extra));
        observe();
        ASSERT_TRUE(logs(driver(), COMMANDS_RUNNING)) << driver().err();
        ASSERT_TRUE(reads_now_once_open("d1.button"));
        ASSERT_TRUE(writes("d1.lamp", 0));
        ASSERT_TRUE(writes("d1.horn", 1));
    }

    // The requester attached, the panel not local, both outputs in MANUAL.
    void in_manual() {
        attach_again();
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(requester().write_bool("area.panel", false) &&
                    requester().write_int("lamp_cmd.mode", MANUAL) &&
                    requester().write_int("horn_cmd.mode", MANUAL));
    }

    // A DIRECT of `value` to `target` is answered OK.
    ::testing::AssertionResult writes(const std::string& target,
                                      std::uint64_t value) {
        scada_write_request request = direct(requester().handle(target), value);
        request.value_type = SCADA_TYPE_BOOL;
        return answers(request, SCADA_RESULT_OK, 0);
    }

    // The generation changes and no version of it can run, so the held
    // lines reach the change limit (G6, 1 s): the lamp's held write is
    // journalled. Then version 3 runs, and its channel is open.
    void change_past_the_limit() {
        add_active(2, ID_B, OUTPUTS);  // of the old tag set: of no generation
        prepare_tag_set({output_tags(true)});
        ASSERT_FALSE(HasFatalFailure());
        restart_tagd();
        ASSERT_TRUE(logs_record(driver(),
                                {FAILSAFE, LAMP, R"(CONDITION="generation")"}));
        add_active(3, ID_C, OUTPUTS);
        changed_and_open();
    }

    // The generation changes and version 2 runs at once: the held lines
    // are opened again within the limit.
    void change_within_the_limit() {
        prepare_tag_set({output_tags(true)});
        ASSERT_FALSE(HasFatalFailure());
        add_active(2, ID_B, OUTPUTS);
        ASSERT_FALSE(HasFatalFailure());
        restart_tagd();
        changed_and_open();
    }

    void changed_and_open() {
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
        attach_again();
        ASSERT_FALSE(HasFatalFailure());
        // The observer of the new generation.
        close_observer();
        observe();
        ASSERT_TRUE(reads_now_once_open("d1.button"));
    }

    // The scan took the open over as a reopen (D-351): the lamp, opened at
    // its safe value, shows it as an OK write; the horn, requested as found,
    // at the level found, high (D-411), and logged uncertain once with it.
    // The rows of a new
    // generation have no condition, and the lamp has its one `reopen` record
    // all the same, since the open set its level (#640, D-399).
    void expect_taken_over_as_a_reopen() {
        ASSERT_TRUE(logs(driver(), UNCERTAIN)) << driver().err();
        ASSERT_TRUE(logs(driver(), REOPEN)) << driver().err();
        const std::string& err = driver().err();
        EXPECT_EQ(records_with(err, UNCERTAIN), 1U) << err;
        EXPECT_TRUE(has_record(err, {UNCERTAIN, HORN, R"(LEVEL="high")"}))
            << err;
        EXPECT_FALSE(has_record(err, {UNCERTAIN, LAMP})) << err;
        expect_one_reopen_record(err);
        expect_targets_after_a_reopen();
    }

    // One `reopen` record in `err`, the lamp's, from none to none.
    static void expect_one_reopen_record(const std::string& err) {
        EXPECT_EQ(records_with(err, REOPEN), 1U) << err;
        EXPECT_TRUE(
            has_record(err, {FAILSAFE, LAMP, REOPEN, R"(CONDITION="none")",
                             R"(FROM="none")", R"(TO="none")"}))
            << err;
    }

    // The horn at the level found, UNCERTAIN; the lamp its safe value, not
    // BAD.
    void expect_targets_after_a_reopen() {
        EXPECT_TRUE(reads_so("d1.horn", [](const scada_value& value) {
            return value.quality == SCADA_QUALITY_UNCERTAIN &&
                   value.quality_flags == SCADA_FLAG_LOCAL_TIME &&
                   value.value == 1;
        }));
        EXPECT_TRUE(reads_so("d1.lamp", [](const scada_value& value) {
            return value.quality != SCADA_QUALITY_BAD && value.value == 1;
        }));
    }
};

// C++'s condition 6 (d2d-2; D-404): the record of the new version fails
// after the reload's ends. The scan is rebuilt on the running configuration,
// every line handed back as it was (the HAL counts one open), the rollback
// logged at ERROR, and the reload passes; once the record can be written,
// the next try applies it.
TEST_F(ScanOutputChange, AFailedRecordRollsTheLocalReloadBack) {
    const fs::path fault = temp_dir() / "fail-record";
    std::ofstream(fault) << "failing\n";
    start_written(
        {"--reconfigure-same", "--fail-local-record", fault.string()});
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, slower_reconnect());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-reload-rolled-back")"))
        << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-load-retrying")"))
        << driver().err();
    {
        const std::string& err = driver().err();
        EXPECT_TRUE(has_record(err, {R"(MESSAGE_ID="io-reload-rolled-back")",
                                     "ERROR", R"(CHANNELS_REOPENED="0")"}))
            << err;
        EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
        EXPECT_FALSE(has(err, REOPEN)) << err;
    }
    EXPECT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_TRUE(writes("d1.lamp", 1));
    fs::remove(fault);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// SCADA's condition 2 on d2d-2, after the point of no return: the reload
// is held once its rebuilt scan runs, before the command thread is released,
// and SIGTERM comes. The stop adopts the reload and its end runs on the
// rebuilt engine: the lamp's `on_shutdown` (safe) is written and journalled
// once, the horn's (hold) line is not written, and every open is closed.
TEST_F(ScanOutputChange,
       AStopAfterALocalReloadsPointOfNoReturnWritesEveryOnShutdown) {
    const fs::path gate = temp_dir() / "hold-rebuilt";
    std::ofstream(gate) << "held\n";
    start_written(
        {"--reconfigure-same", "--hold-local-rebuilt", gate.string()});
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, slower_reconnect());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-reload-rebuilt")"))
        << driver().err();
    const HalCounts counts = stop_cleanly();
    const std::string& err = driver().err();
    EXPECT_EQ(records_with(
                  err, R"(CONDITION="shutdown" FROM="pending" TO="applied")"),
              1U)
        << err;
    EXPECT_TRUE(has_record(
        err, {FAILSAFE, LAMP, R"(CONDITION="shutdown")", R"(TO="applied")"}))
        << err;
    EXPECT_FALSE(has_record(err, {FAILSAFE, HORN, R"(EVENT="first_write")"}))
        << err;
    EXPECT_TRUE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-stop-overrun")")) << err;
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// SCADA's condition 2 on d2d-2, a failed rebuild: the scan thread ends as
// a failed build (C++ (f)), with no cycle to carry the end writes. The run
// ends failed, as any failed scan does, and what the outputs' ends were
// not written by scada-io is left to the stop step, which the record names
// (D-404): the lamp is not written by scada-io, the horn neither.
TEST_F(ScanOutputChange,
       AFailedLocalRebuildEndsTheRunAndLeavesTheEndsToTheStopStep) {
    const fs::path fault = temp_dir() / "fail-rebuild";
    std::ofstream(fault) << "failing\n";
    start_written(
        {"--reconfigure-same", "--fail-local-rebuild", fault.string()});
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, slower_reconnect());
    const std::optional<ChildEnding> ending =
        driver().wait_for_ending(WAIT_LIMIT);
    ASSERT_TRUE(ending.has_value()) << driver().err();
    EXPECT_NE(
        ending.value_or(ChildEnding{.by_signal = false, .number = EXIT_OK})
            .number,
        EXIT_OK)
        << driver().err();
    const std::string& err = driver().err();
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
    EXPECT_TRUE(
        has_record(err, {R"(MESSAGE_ID="io-reload-rebuild-failed")", "ERROR"}))
        << err;
    EXPECT_FALSE(has_record(err, {FAILSAFE, HORN, R"(EVENT="first_write")"}))
        << err;
}

// Whether an `io-slow-calls` record in `err` at or after `from` counts
// calls it did not see: each record a genuine new slow call makes has the
// rebuilt engine's slowest call over the 1 ms rule (MAX_US >= 1000) and at
// most three calls a cycle (read, write and safe write, D-410), so a count
// carried across a reload, repeated with no new slow call or wrapped
// around (PR 683's mutant gave 18446744073709551613), is caught while a
// real slow read on a loaded machine is not (#706).
bool recounts_slow_calls(std::string_view err, std::size_t from) {
    constexpr std::string_view SLOW = R"(MESSAGE_ID="io-slow-calls")";
    constexpr std::uint64_t SLOW_US = 1000;
    // A cycle's HAL calls on the scan thread (D-410): read_inputs,
    // write_outputs and set_safe_state.
    constexpr std::uint64_t CALLS_PER_CYCLE = 3;
    const auto field =
        [](std::string_view record,
           std::string_view name) -> std::optional<std::uint64_t> {
        const std::string key = std::string(name) + "=\"";
        const std::size_t where = record.find(key);
        if (where == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view rest = record.substr(where + key.size());
        std::uint64_t value = 0;
        const auto parsed =
            std::from_chars(rest.data(), rest.data() + rest.size(), value);
        if (parsed.ec != std::errc() || parsed.ptr == rest.data() ||
            *parsed.ptr != '"') {
            return std::nullopt;
        }
        return value;
    };
    for (std::size_t found = err.find(SLOW, from);
         found != std::string_view::npos; found = err.find(SLOW, found + 1)) {
        const std::size_t begin = err.rfind('\n', found);
        const std::size_t start =
            begin == std::string_view::npos ? 0 : begin + 1;
        const std::size_t end = err.find('\n', found);
        const std::string_view record = err.substr(
            start, end == std::string_view::npos ? std::string_view::npos
                                                 : end - start);
        const std::optional<std::uint64_t> calls = field(record, "SLOW_CALLS");
        const std::optional<std::uint64_t> cycles = field(record, "CYCLES");
        const std::optional<std::uint64_t> max_us = field(record, "MAX_US");
        if (!calls || !cycles || !max_us || *max_us < SLOW_US || *calls == 0 ||
            *cycles >
                std::numeric_limits<std::uint64_t>::max() / CALLS_PER_CYCLE ||
            *calls > *cycles * CALLS_PER_CYCLE) {
            return true;
        }
    }
    return false;
}

// The slow calls of the scan before a reload in place are not counted
// again after it (d2d-2; C++'s ruling on PR 683). A channel with outputs is
// never moved, so its slow calls are logged, `io-slow-calls` (D-411). The
// rebuilt scan's counts and the runner's baselines start at 0 together: no
// record after the reload repeats them or shows a count wrapped around. A
// record of a genuine new slow call (a real read over 1 ms on a loaded
// machine) may come; `recounts_slow_calls` tells the two apart (#706).
TEST_F(ScanOutputChange, SlowCallsBeforeALocalReloadAreNotCountedAgain) {
    start_written({"--reconfigure-same", "--assume-realtime",
                   "--slow-read-after", "2", "--slow-read-ms", "5",
                   "--slow-read-count", "3"});
    ASSERT_FALSE(HasFatalFailure());
    constexpr std::string_view SLOW = R"(MESSAGE_ID="io-slow-calls")";
    ASSERT_TRUE(logs(driver(), SLOW)) << driver().err();
    // The record just read started the channel's log-limit period: a count
    // carried across the reload is held until that period ends and then
    // logged in its summary (driver interface 11.3, 10 s), at the runner's
    // next look, a step of the main thread (well under the 1 s margin).
    const auto summaries_due = std::chrono::steady_clock::now() +
                               std::chrono::seconds(10) +
                               std::chrono::seconds(1);
    add_active(2, ID_B, slower_reconnect());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    // From the reload's start: a wrapped or repeated count would be logged
    // at the runner's first looks after the swap, or, held by the limit,
    // in the summary at the end of the period; none comes by then. A record
    // of a genuine new slow call may. The check runs for 1 s at least,
    // however slow the reload was. The pre-reload records must read as
    // genuine, so that the check is not vacuous.
    const std::size_t began =
        driver().err().find(R"(MESSAGE_ID="driver-reload-loading")");
    ASSERT_NE(began, std::string::npos);
    ASSERT_FALSE(recounts_slow_calls(driver().err().substr(0, began), 0))
        << "the injected calls' own records must read as genuine: "
        << driver().err();
    EXPECT_FALSE(driver().wait_for_error(
        [&](std::string_view err) { return recounts_slow_calls(err, began); },
        std::max(std::chrono::duration_cast<std::chrono::milliseconds>(
                     summaries_due - std::chrono::steady_clock::now()),
                 std::chrono::milliseconds(std::chrono::seconds(1)))))
        << driver().err();
    EXPECT_TRUE(reads_now_once_open("d1.button"));
    (void)stop_cleanly();
}

// A stop during a local reload in place (d2d-2; D-404) skips no fail-safe
// path (the lead's condition). The reload, a change of the channel's
// reconnect bound, is held in its ends: the old engine still runs, the stop
// takes the end over, and the lamp's `on_shutdown` (safe) is written and
// journalled; the reload is never applied, and every open is closed.
TEST_F(ScanOutputChange, AStopDuringALocalReloadsEndsWritesEveryOnShutdown) {
    const fs::path gate = temp_dir() / "hold-ending";
    std::ofstream(gate) << "held\n";
    start_written({"--reconfigure-same", "--hold-local-ending", gate.string()});
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, slower_reconnect());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-reload-ending")"))
        << driver().err();
    const HalCounts counts = stop_cleanly();
    const std::string& err = driver().err();
    EXPECT_TRUE(has_record(
        err, {FAILSAFE, LAMP, R"(CONDITION="shutdown")", R"(TO="applied")"}))
        << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-stop-overrun")")) << err;
    // The horn's `on_shutdown` is hold: its line is not written by the end.
    EXPECT_FALSE(has_record(err, {FAILSAFE, HORN, R"(EVENT="first_write")"}))
        << err;
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// The same with the reload held once its scan paused: the stop drives it to
// its rebuilt engine, which the record already names, and adopts it; the
// stop's end then writes the lamp's `on_shutdown` from it.
TEST_F(ScanOutputChange, AStopDuringALocalReloadsRebuildWritesEveryOnShutdown) {
    const fs::path gate = temp_dir() / "hold-paused";
    std::ofstream(gate) << "held\n";
    start_written({"--reconfigure-same", "--hold-local-paused", gate.string()});
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, slower_reconnect());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-reload-paused")"))
        << driver().err();
    const HalCounts counts = stop_cleanly();
    const std::string& err = driver().err();
    EXPECT_TRUE(has_record(
        err, {FAILSAFE, LAMP, R"(CONDITION="shutdown")", R"(TO="applied")"}))
        << err;
    EXPECT_TRUE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-stop-overrun")")) << err;
    // The horn's `on_shutdown` is hold: its line is not written by the end.
    EXPECT_FALSE(has_record(err, {FAILSAFE, HORN, R"(EVENT="first_write")"}))
        << err;
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// t1. A channel whose device answers GONE while its lines are held (the
// lamp's write at the limit) is opened as a REOPEN after the change, never
// at the level written last, and the scan takes it over as one: the
// driver's marking through the runner and the opener (D-351), with
// the lamp's `reopen` record (D-399).
TEST_F(ScanOutputChange, AChannelGoneWhileHeldOpensAsAReopen) {
    start_written({"--gone-at-held-write"});
    ASSERT_FALSE(HasFatalFailure());
    change_past_the_limit();
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(logs_record(
        driver(),
        {FAILSAFE, LAMP, R"(CONDITION="generation")", R"(TO="failed")"}));
    expect_taken_over_as_a_reopen();
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.start, 1U);  // the first open
    EXPECT_EQ(counts.reopen, 1U);
    EXPECT_EQ(counts.level, 0U);
}

// t2. The fallback (D-404): the scripted HAL cannot hand its lines over
// (`reconfigure_channel` answers FAILED), so the kept channel is closed
// once and opened as a REOPEN, never at the level written last; the scan
// takes it over as one, and the fallback is counted and logged.
TEST_F(ScanOutputChange, AFailedHandOverOpensAsAReopen) {
    start_written({});
    ASSERT_FALSE(HasFatalFailure());
    change_within_the_limit();
    ASSERT_FALSE(HasFatalFailure());
    expect_taken_over_as_a_reopen();
    const std::string& err = driver().err();
    EXPECT_TRUE(has_record(err, {R"(MESSAGE_ID="io-channel-handover-failed")",
                                 R"(CHANNEL="c1")", R"(COUNT="1")"}))
        << err;
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.start, 1U);  // the first open
    EXPECT_EQ(counts.reopen, 1U);
    EXPECT_EQ(counts.level, 0U);
    EXPECT_EQ(counts.reconfigures, 1U);
}

// t3. 13.1's rule with the tests' assumption on a channel that serves
// outputs (D-411; the committee's ruling on g3d's Q2): three slow reads hold
// the rule, and the channel stays on the scan thread. The refusal is logged
// once, the slow calls are `io-slow-calls`', and nothing is moved.
TEST_F(ScanOutputChange, AChannelWithOutputsIsNeverMovedToAHelper) {
    start_written({"--assume-realtime", "--slow-read-after", "2",
                   "--slow-read-ms", "5", "--slow-read-count", "3"});
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-slow-call-move-refused")"))
        << driver().err();
    EXPECT_TRUE(
        has_record(driver().err(), {R"(MESSAGE_ID="io-slow-call-move-refused")",
                                    R"(CHANNEL="c1")", R"(REASON="outputs")"}))
        << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-slow-calls")"))
        << driver().err();
    EXPECT_TRUE(writes("d1.lamp", 1));
    const std::string& err = driver().err();
    EXPECT_EQ(count_of(err, R"(MESSAGE_ID="io-slow-call-move-refused")"), 1U)
        << err;
    EXPECT_EQ(count_of(err, R"(MESSAGE_ID="io-channel-moved")"), 0U) << err;
    EXPECT_EQ(count_of(err, R"(PLACEMENT="helper")"), 0U) << err;
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// D-410's rule under a real SCHED_FIFO (D-421), without the tests'
// assumption: as root, where the fixture's io_priority 2 is granted, three
// slow reads on automatic placement move the channel to a helper, and a
// channel that serves an output is never moved. Their own CTest test,
// labelled `root`; where SCHED_FIFO cannot be had, the program ends with
// status 77 before any test runs (D-294).
void require_fifo() {
    skip_program_if(!scada::test::fifo_allowed(2),
                    "SCHED_FIFO at priority 2 is not granted here: the "
                    "root preset runs this test");
}

class ScanRealtime : public ScanProcess {
protected:
    static void SetUpTestSuite() { require_fifo(); }
};

TEST_F(ScanRealtime, SlowCallsOnAutomaticPlacementMoveTheChannel) {
    ASSERT_TRUE(
        start_inputs({"--input-high", "3", "--slow-read-after", "2",
                      "--slow-read-ms", "5", "--slow-read-count", "3"}));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-channel-moved")"))
        << driver().err();
    const std::string& err = driver().err();
    EXPECT_TRUE(has_record(
        err, {R"(MESSAGE_ID="io-scan-realtime")", R"(APPLIED="true")"}))
        << err;
    EXPECT_TRUE(has_record(
        err, {R"(MESSAGE_ID="io-channel-placement")", R"(CHANNEL="c1")",
              R"(PLACEMENT="scan")", R"(WHY="auto_platform")"}))
        << err;
    EXPECT_TRUE(
        has_record(err, {R"(MESSAGE_ID="io-channel-moved")", R"(CHANNEL="c1")",
                         R"(SLOW_CALLS="3")", R"(THREAD="io.h0")"}))
        << err;
    EXPECT_EQ(count_of(err, R"(MESSAGE_ID="io-realtime-assumed")"), 0U) << err;
    EXPECT_TRUE(reads("d1.button", 1));
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.closes, counts.opens);
    EXPECT_EQ(counts.calls_after_close, 0U);
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="io-channel-moved")"), 1U)
        << driver().err();
}

class ScanRealtimeOutputs : public ScanOutputChange {
protected:
    static void SetUpTestSuite() { require_fifo(); }
};

TEST_F(ScanRealtimeOutputs, AChannelWithOutputsIsNeverMoved) {
    start_written({"--slow-read-after", "2", "--slow-read-ms", "5",
                   "--slow-read-count", "3"});
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-slow-call-move-refused")"))
        << driver().err();
    const std::string& err = driver().err();
    EXPECT_TRUE(has_record(
        err, {R"(MESSAGE_ID="io-scan-realtime")", R"(APPLIED="true")"}))
        << err;
    EXPECT_TRUE(has_record(err, {R"(MESSAGE_ID="io-slow-call-move-refused")",
                                 R"(CHANNEL="c1")", R"(REASON="outputs")"}))
        << err;
    EXPECT_EQ(count_of(err, R"(MESSAGE_ID="io-realtime-assumed")"), 0U) << err;
    EXPECT_TRUE(writes("d1.lamp", 1));
    EXPECT_EQ(count_of(driver().err(), R"(MESSAGE_ID="io-channel-moved")"), 0U)
        << driver().err();
    EXPECT_EQ(count_of(driver().err(), R"(PLACEMENT="helper")"), 0U)
        << driver().err();
    const HalCounts counts = stop_cleanly();
    EXPECT_EQ(counts.opens, 1U);
    EXPECT_EQ(counts.calls_after_close, 0U);
}

// D-335's merge conditions: the commands of 8.2 and 8.6 on scada-io with a
// real output. The line 4 is found at 0, and the output's safe state is on.
class IoOutputCommands : public IoOutputs {
protected:
    static constexpr std::int64_t AUTO = 1;

    // The outputs of `yaml` served, its authority under `area.panel`.
    void start_under_panel() {
        panel_input = "area.panel";
        start_outputs();
    }

    [[nodiscard]] scada_write_request command(
        std::uint8_t operation, std::uint64_t value,
        std::uint8_t source = SCADA_SOURCE_OPERATOR) {
        scada_write_request made =
            direct(requester().handle("d1.other"), value);
        made.operation = operation;
        made.value_type = SCADA_TYPE_BOOL;
        made.source = source;
        made.user_id = source == SCADA_SOURCE_OPERATOR ? 1 : 0;
        return made;
    }
    // The same, naming the selection `selection`.
    [[nodiscard]] scada_write_request naming(std::uint8_t operation,
                                             std::uint64_t value,
                                             std::uint64_t selection) {
        scada_write_request made = command(operation, value);
        made.select_request_id = selection;
        return made;
    }
    // An AUTO order is refused with the panel at `local` and `quality`.
    ::testing::AssertionResult refused_under(bool local, std::uint8_t quality) {
        if (!requester().write_bool("area.panel", local, quality)) {
            return ::testing::AssertionFailure() << "panel not written";
        }
        return answers(command(SCADA_OP_DIRECT, 1, SCADA_SOURCE_AUTO),
                       SCADA_RESULT_NOT_AUTHORISED, LOCAL_AUTHORITY);
    }
    // The id of a SELECT of `value` answered OK; 0 for none.
    [[nodiscard]] std::uint64_t select(std::uint64_t value) {
        if (requester().post(0, command(SCADA_OP_SELECT, value)) != SCADA_OK) {
            return 0;
        }
        const scada_write_result got =
            requester().result(0).value_or(scada_write_result{});
        return got.status == SCADA_RESULT_OK ? got.request_id : 0;
    }
};

// A SELECT writes nothing, its CANCEL ends it, and its OPERATE writes once;
// an OPERATE of another value or of no selection, and a DIRECT, are refused.
TEST_F(IoOutputCommands, ASelectionGuardsItsOperate) {
    start_outputs(output_with("kind: single,", "kind: single, sbo: true,"));
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(answers(command(SCADA_OP_DIRECT, 1), SCADA_RESULT_REJECTED,
                        WRONG_CONTROL_MODEL));
    const std::uint64_t first = select(1);
    ASSERT_NE(first, 0U);
    EXPECT_TRUE(answers(naming(SCADA_OP_OPERATE, 0, first),
                        SCADA_RESULT_REJECTED, SELECTION_MISMATCH));
    EXPECT_TRUE(answers(naming(SCADA_OP_CANCEL, 0, first), SCADA_RESULT_OK, 0));
    EXPECT_TRUE(answers(naming(SCADA_OP_OPERATE, 1, first),
                        SCADA_RESULT_REJECTED, NOT_SELECTED));
    EXPECT_TRUE(taken().empty());
    const std::uint64_t second = select(1);
    ASSERT_NE(second, 0U);
    EXPECT_TRUE(
        answers(naming(SCADA_OP_OPERATE, 1, second), SCADA_RESULT_OK, 0));
    EXPECT_EQ(taken(), std::vector<std::string>{"write 1 scada-io"});
    EXPECT_TRUE(stops());
}

// D-324: an identical file is taken live, and a selection made before it is
// operated after it (DI 12).
TEST_F(IoOutputCommands, ASelectionLivesThroughAnIdenticalReload) {
    const std::string yaml =
        output_with("kind: single,", "kind: single, sbo: true,");
    start_outputs(yaml);
    ASSERT_FALSE(HasFatalFailure());
    const std::uint64_t selection = select(1);
    ASSERT_NE(selection, 0U);
    add_active(2, ID_B, yaml);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(
        answers(naming(SCADA_OP_OPERATE, 1, selection), SCADA_RESULT_OK, 0));
    EXPECT_EQ(taken(), std::vector<std::string>{"write 1 scada-io"});
    EXPECT_TRUE(stops());
}

// DI 12 at a reload in place (d2d-2; D-404): a selection on an output the
// reload does not change is kept across the hand-over, and its OPERATE
// writes once after it.
TEST_F(IoOutputCommands, ASelectionLivesThroughALocalReloadThatKeepsItsOutput) {
    const std::string yaml =
        output_with("kind: single,", "kind: single, sbo: true,");
    start_outputs(yaml);
    ASSERT_FALSE(HasFatalFailure());
    const std::uint64_t selection = select(1);
    ASSERT_NE(selection, 0U);
    std::string slower(yaml);
    constexpr std::string_view KEY = "backend: simulator }";
    slower.replace(slower.find(KEY), KEY.size(),
                   "backend: simulator, reconnect: { min: 1s, max: 3s } }");
    add_active(2, ID_B, slower);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
        << driver().err();
    EXPECT_TRUE(
        answers(naming(SCADA_OP_OPERATE, 1, selection), SCADA_RESULT_OK, 0));
    EXPECT_EQ(taken(), std::vector<std::string>{"write 1 scada-io"});
    EXPECT_TRUE(stops());
}

// The same with the output's fail-safe key changed: DI 12's row of an
// output's keys ends its selection, so the OPERATE finds none, and nothing
// is written.
TEST_F(IoOutputCommands, ASelectionEndsAtALocalReloadThatChangesItsOutput) {
    const std::string yaml =
        output_with("kind: single,", "kind: single, sbo: true,");
    start_outputs(yaml);
    ASSERT_FALSE(HasFatalFailure());
    const std::uint64_t selection = select(1);
    ASSERT_NE(selection, 0U);
    std::string changed(yaml);
    constexpr std::string_view KEY = "on_shutdown: safe }";
    changed.replace(changed.find(KEY), KEY.size(),
                    "on_shutdown: safe, failsafe_retry: 6s }");
    add_active(2, ID_B, changed);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    EXPECT_TRUE(answers(naming(SCADA_OP_OPERATE, 1, selection),
                        SCADA_RESULT_REJECTED, NOT_SELECTED));
    EXPECT_TRUE(taken().empty());
    EXPECT_TRUE(stops());
}

// Check 5: AUTO writes in AUTO only, the operator only outside it.
TEST_F(IoOutputCommands, TheModeDecidesWhoMayWrite) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(answers(command(SCADA_OP_DIRECT, 1, SCADA_SOURCE_AUTO),
                        SCADA_RESULT_NOT_AUTHORISED, 0));
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    EXPECT_TRUE(
        answers(command(SCADA_OP_DIRECT, 1), SCADA_RESULT_NOT_AUTHORISED, 0));
    EXPECT_TRUE(taken().empty());
    EXPECT_TRUE(answers(command(SCADA_OP_DIRECT, 1, SCADA_SOURCE_AUTO),
                        SCADA_RESULT_OK, 0));
    EXPECT_EQ(taken(), std::vector<std::string>{"write 1 scada-io"});
    EXPECT_TRUE(stops());
}

// Check 6: an AUTO order is refused while the panel is local, not GOOD, or
// not known; the operator is not asked for it.
TEST_F(IoOutputCommands, AnAutoOrderUnderLocalControlIsRefused) {
    start_under_panel();
    ASSERT_FALSE(HasFatalFailure());
    const scada_write_request order =
        command(SCADA_OP_DIRECT, 1, SCADA_SOURCE_AUTO);
    ASSERT_TRUE(requester().write_bool("area.panel", true));
    EXPECT_TRUE(writes_line(1));
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    EXPECT_TRUE(refused_under(true, SCADA_QUALITY_GOOD));
    EXPECT_TRUE(refused_under(false, SCADA_QUALITY_BAD));
    EXPECT_TRUE(refused_under(false, SCADA_QUALITY_UNCERTAIN));
    ASSERT_TRUE(requester().write_bool("area.panel", false));
    EXPECT_TRUE(answers(order, SCADA_RESULT_OK, 0));
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 1 scada-io",
                                                 "write 1 scada-io"}));
    EXPECT_TRUE(stops());
}

// R-21: the panel goes local after the order passed the command thread and
// while it waits for the scan, which a slow read holds: refused at the scan.
TEST_F(IoOutputCommands, APanelGoneLocalAfterQueueingRefusesTheOrder) {
    start_under_panel();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    // Each read takes far longer than the command thread needs, so the order
    // is with the scan, or still before its check, when the panel moves.
    ASSERT_TRUE(sim({"delay", "c1", "read", "1000"}));
    ASSERT_TRUE(reads_now("d1.button"));  // the slow reads are under way
    ASSERT_EQ(
        requester().post(0, command(SCADA_OP_DIRECT, 1, SCADA_SOURCE_AUTO)),
        SCADA_OK);
    ASSERT_TRUE(requester().write_bool("area.panel", true));
    const std::optional<scada_write_result> got = requester().result(0);
    ASSERT_TRUE(got.has_value());
    const scada_write_result result = got.value_or(scada_write_result{});
    EXPECT_EQ(int{result.status}, SCADA_RESULT_NOT_AUTHORISED);
    EXPECT_EQ(result.protocol_error, LOCAL_AUTHORITY);
    EXPECT_TRUE(taken().empty());
    ASSERT_TRUE(sim({"delay", "c1", "read", "0"}));
    EXPECT_TRUE(stops());
}

// 3.5, D-344: a write the backend cannot make demotes the channel's devices
// as a failed read does; check 8 then refuses the next write, and the call
// counts as a request and an error (11.1).
TEST_F(IoOutputCommands, AWriteToADemotedDeviceIsRefused) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(1));
    ASSERT_TRUE(sim({"calls", "c1", "failed"}));
    ASSERT_TRUE(reads("sys.dev.d1.state", 4));  // DEMOTED
    EXPECT_TRUE(answers(command(SCADA_OP_DIRECT, 0), SCADA_RESULT_REJECTED,
                        DEVICE_UNAVAILABLE));
    ASSERT_TRUE(sim({"calls", "c1", "ok"}));
    ASSERT_TRUE(reads("sys.dev.d1.state", 3));
    EXPECT_TRUE(writes_line(0));
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 1 scada-io",
                                                 "write 0 scada-io"}));
    EXPECT_TRUE(stops());
}

// 11.1: a write counts as a request of its device, and a refused one as an
// error (D-344, D-355).
TEST_F(IoOutputCommands, WritesAreCountedInTheSystemTags) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("sys.dev.d1.errors", 0));
    ASSERT_TRUE(sim({"writes", "c1", "4", "refuse"}));
    ASSERT_TRUE(answers(command(SCADA_OP_DIRECT, 1), SCADA_RESULT_DEVICE_ERROR,
                        DEVICE_FAULT));
    ASSERT_TRUE(sim({"writes", "c1", "4", "apply"}));
    EXPECT_TRUE(writes_line(1));
    EXPECT_TRUE(stops());
    // The refused write's error, as the stop wrote it (D-389).
    EXPECT_EQ(read(handle("sys.dev.d1.errors")).value, 1U);
}

// A line that refuses the write: the command is answered DEVICE_FAULT.
TEST_F(IoOutputCommands, ARefusedWriteIsADeviceFault) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(sim({"writes", "c1", "4", "refuse"}));
    EXPECT_TRUE(answers(command(SCADA_OP_DIRECT, 1), SCADA_RESULT_DEVICE_ERROR,
                        DEVICE_FAULT));
    EXPECT_TRUE(taken().empty());
    ASSERT_TRUE(sim({"writes", "c1", "4", "apply"}));
    EXPECT_TRUE(stops());
}

// C++'s condition 6 with an output that ended (d2d-2; D-404): its line is
// REPLACE (`active_low`), so the reload's ends write its `on_shutdown`
// (safe, 1) under the old record; then the record cannot be written (the
// runtime directory is gone). The scan is rebuilt on the running
// configuration, the output's channel opened again as a reopen (journalled
// `reopen`), logged at ERROR, and the reload passes; once the directory is
// back, the next try applies it.
TEST_F(IoOutputCommands, AFailedRecordReopensTheOutputsThatEnded) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    fs::remove_all(runtime_dir());
    add_active(2, ID_B,
               output_with("direction: output, at_start: hold",
                           "direction: output, at_start: hold, "
                           "active_low: true"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-reload-rolled-back")"))
        << driver().err();
    {
        const std::string& err = driver().err();
        EXPECT_TRUE(has_record(err, {R"(MESSAGE_ID="io-reload-rolled-back")",
                                     "ERROR", R"(CHANNELS_REOPENED="1")"}))
            << err;
        EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-reload-applied")")) << err;
        // No line opens while no record can be written (13.4).
        EXPECT_EQ(records_with(err, OPENED), 1U) << err;
    }
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io"}));
    // The record can be written again: the running configuration's, and
    // the output's channel reopens; then the next try applies the reload.
    ASSERT_TRUE(fs::create_directory(runtime_dir()));
    ASSERT_TRUE(logs(driver(), R"(EVENT="reopen")")) << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    EXPECT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_TRUE(stops());
}

// D-335, item 2: a safe write that fails at the end of an output is tried
// once, recorded at ERROR, and the line is released all the same. The end
// is a reload's whose output line is REPLACE (`active_low`; D-404): the new
// version requests the line again.
TEST_F(IoOutputCommands, AFailedSafeWriteAtAnEndReleasesTheLines) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    ASSERT_TRUE(sim({"writes", "c1", "4", "refuse"}));
    add_active(2, ID_B,
               output_with("direction: output, at_start: hold",
                           "direction: output, at_start: hold, "
                           "active_low: true"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    EXPECT_EQ(
        records_with(driver().err(), R"(MESSAGE_ID="io-failsafe-end-failed")"),
        1U)
        << driver().err();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_EQ(taken(), std::vector<std::string>{"write 0 scada-io"});
    EXPECT_TRUE(stops());
    EXPECT_EQ(records_with(driver().err(), OPENED), 2U) << driver().err();
}

// A line that refuses its safe write until the stop's writes have run out of
// time: the scan still has time to return, so the stop is a clean one that
// closes the lines, and the stop step tries them again (13.4).
TEST_F(IoOutputCommands, ARefusedSafeWriteLeavesTimeForACleanStop) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    ASSERT_TRUE(sim({"writes", "c1", "4", "refuse"}));
    EXPECT_TRUE(stops());
    const std::string& err = driver().err();
    EXPECT_FALSE(has(err, R"(MESSAGE_ID="driver-stop-overrun")")) << err;
    EXPECT_TRUE(has(err, R"(MESSAGE_ID="io-failsafe-not-applied")") ||
                has(err, R"(MESSAGE_ID="io-failsafe-stop-failed")"))
        << err;
    ASSERT_TRUE(sim({"writes", "c1", "4", "apply"}));
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io-safe"}));
}

// D-335, item 2: a channel disabled live ends its output as a device does,
// and its line is not driven after the attach.
TEST_F(IoOutputCommands, AChannelDisabledLiveEndsItsOutput) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    add_active(2, ID_B,
               output_with("backend: simulator",
                           "backend: simulator, enabled: false"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io"}));
}

// D-334: `at_start: safe` of a disabled device's output is not driven, at
// the start or by the stop step.
TEST_F(IoOutputCommands, ADisabledDevicesOutputIsNeverDriven) {
    std::string yaml = output_with("at_start: hold", "at_start: safe");
    constexpr std::string_view POINTS = "        points:\n";
    yaml.insert(yaml.find(POINTS), "        enabled: false\n");
    with_requester({.sources = {"cmd"}, .tags = {{"other_cmd.mode", "int64"}}});
    sources = {"cmd"};
    start_tagd({output_tags()});
    add_active(1, ID_A, yaml);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-running")"));
    EXPECT_TRUE(stops());
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_TRUE(taken().empty());
}

// Conformance test 38, `at_start` (13.4): `safe` requests the line at the
// safe state, and `hold` at the level it was found at, here 0.
TEST_F(IoOutputCommands, AtStartSafeDrivesTheLineAndHoldLeavesIt) {
    start_outputs(output_with("at_start: hold", "at_start: safe"));
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(taken(), std::vector<std::string>{"safe 1 scada-io"});
    ASSERT_TRUE(writes_line(0));
    kill_driver();  // no `on_shutdown`: the line is left at 0
    add_active(2, ID_B, SIM_OUTPUT);
    launch_serving();
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(taken(), (std::vector<std::string>{"safe 1 scada-io",
                                                 "write 0 scada-io"}));
    EXPECT_TRUE(stops());
}

// D-335, item 2: a crash after a version was made active and before it is
// applied: the stop step uses the version that ran, whose safe state is on.
TEST_F(IoOutputCommands, ACrashBeforeTheApplyUsesTheVersionThatRan) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    ASSERT_EQ(::kill(driver().pid(), SIGSTOP), 0);  // it never sees version 2
    add_active(2, ID_B, output_with("safe_state: on", "safe_state: off"));
    kill_driver();
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io-safe"}));
}

// The number that follows the first `word` in `text`; 0 without one.
std::int64_t number_after(const std::string& text, std::string_view word) {
    const std::size_t found = text.find(word);
    if (found == std::string::npos) {
        return 0;
    }
    std::istringstream rest(text.substr(found + word.size()));
    std::int64_t number = 0;
    return rest >> number ? number : 0;
}

// Conformance test 37's process rows (8.13.2 to 8.13.4) on scada-io, with a
// process `control` that is killed. No audit consumer runs in any of them:
// the journal goes to the log, best-effort (8.13.5).
class IoControlLost : public IoOutputCommands {
protected:
    // `<output>.failsafe` (8.13.3).
    static constexpr std::int64_t NONE = 0;
    static constexpr std::int64_t APPLIED = 1;
    static constexpr std::int64_t PENDING = 2;
    static constexpr std::int64_t FAILED = 3;

    // `control` up, before scada-io starts or while it runs.
    void control_starts() {
        std::optional<ChildProcess> made = ChildProcess::start(
            command_words("SCADA_CONTROL_STAND_IN_COMMAND",
                          {base().string(), std::to_string(::geteuid())}));
        if (!made.has_value()) {
            FAIL() << "the control stand-in did not start";
        }
        ChildProcess& control = control_.emplace(std::move(*made));
        ASSERT_TRUE(control.wait_for_output(
            [](std::string_view out) {
                return out.find("up") != std::string_view::npos;
            },
            WAIT_LIMIT))
            << control.err();
    }
    // scada-io has read `control` UP, which ends the grace (8.13.2, rule 3).
    // It looks for the region of a process that was missing once a second,
    // so one that starts and dies in between was never up to it.
    ::testing::AssertionResult control_seen_up() {
        const std::string maps =
            "/proc/" + std::to_string(driver().pid()) + "/maps";
        if (!until([&maps] {
                std::ifstream file(maps);
                for (std::string line; std::getline(file, line);) {
                    if (line.find("proc.control") != std::string::npos) {
                        return true;
                    }
                }
                return false;
            })) {
            return ::testing::AssertionFailure()
                   << "scada-io never mapped control's region: "
                   << driver().err();
        }
        return reads_now("d1.button");  // a whole scan later
    }
    // The test's own observer reads `control` down, or up.
    bool control_reads_down(bool down) {
        return eventually(
            handle("other_cmd.req_auto"), [down](const scada_value& value) {
                return ((value.quality_flags & SCADA_FLAG_OWNER_DOWN) != 0) ==
                       down;
            });
    }
    void control_dies() {
        if (!control_.has_value()) {
            FAIL() << "no control to kill";
        }
        ASSERT_TRUE(control_->send_signal(SIGKILL));
        ASSERT_TRUE(control_->wait_for_ending(WAIT_LIMIT).has_value());
        control_.reset();
    }
    // One life of a crash loop: control starts, one AUTO request is written,
    // control dies, and the output goes safe.
    void control_lives_once() {
        control_starts();
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(answers(command(SCADA_OP_DIRECT, 0, SCADA_SOURCE_AUTO),
                            SCADA_RESULT_OK, 0));
        control_dies();
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    }
    // SIM_OUTPUT with the local default of `on_control_loss` (8.13.1), which
    // scada-conf writes out and the test's expansion does not, and `more`.
    static std::string lost_goes_safe(const std::string& more = "") {
        return output_with("on_shutdown: safe",
                           "on_shutdown: safe, on_control_loss: { action: "
                           "safe, after: 0s }" +
                               more);
    }
    // The output driven to 0 by AUTO, control up.
    void start_in_auto(const std::string& yaml = lost_goes_safe()) {
        start_outputs(yaml);
        ASSERT_FALSE(HasFatalFailure());
        control_starts();
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(control_seen_up());
        ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
        ASSERT_TRUE(answers(command(SCADA_OP_DIRECT, 0, SCADA_SOURCE_AUTO),
                            SCADA_RESULT_OK, 0));
        ASSERT_TRUE(reads("other_cmd.failsafe", NONE));
    }
    // What the simulator took after the first write.
    [[nodiscard]] std::vector<std::string> taken_after_first() {
        std::vector<std::string> all = taken();
        EXPECT_FALSE(all.empty());
        if (!all.empty()) {
            all.erase(all.begin());
        }
        return all;
    }

    // A new generation of the same output (one input tag more), with no
    // control in it: scada-io attaches to it and serves it again, and the
    // requester attaches to it.
    void new_generation(const std::string& yaml = lost_goes_safe()) {
        ChannelTags tags = output_tags();
        tags.tags.emplace_back("d1.extra");
        prepare_tag_set({tags});
        add_active(2, ID_B, yaml);
        ASSERT_FALSE(HasFatalFailure());
        restart_tagd();
        ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"))
            << driver().err();
        attach_again();
        observe();
    }

private:
    std::optional<ChildProcess> control_;
};

// Control seen up once and killed: the output goes safe at once, once, well
// within the grace of 60 s. The operator then takes it over: MANUAL ends the
// condition, and the command is not undone.
TEST_F(IoControlLost, AKilledControlSendsAnAutoOutputSafeAndManualTakesOver) {
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(taken_after_first(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_TRUE(logs(driver(), R"(CONDITION="control_lost")"));
    ASSERT_TRUE(requester().write_int("other_cmd.mode", MANUAL));
    ASSERT_TRUE(reads("other_cmd.failsafe", NONE));
    ASSERT_TRUE(writes_line(0));
    ASSERT_TRUE(reads_now("d1.button"));  // a whole scan later
    EXPECT_EQ(taken_after_first(), (std::vector<std::string>{
                                       "safe 1 scada-io", "write 0 scada-io"}));
    EXPECT_TRUE(stops());
}

// A reload in place carries the row (DI 12; D-404, SCADA): control is
// lost and the output APPLIED at its safe value; a reload that changes a
// fail-safe key but not the action (its retry) keeps the row APPLIED, its
// condition still control lost, and writes nothing.
TEST_F(IoControlLost, AReloadCarriesAnAppliedRowAndWritesNothing) {
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    add_active(2, ID_B, lost_goes_safe(", failsafe_retry: 6s"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    ASSERT_TRUE(reads_now("d1.button"));  // a whole scan later
    EXPECT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(taken_after_first(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_EQ(records_with(driver().err(), R"(TO="applied")"), 1U)
        << driver().err();
    EXPECT_TRUE(stops());
}

// A live reload neither ends the grace nor starts it again (DI 8.13.2, rule
// 3; D-404, #688): no control was ever up and no request was made, so the
// output keeps its level across the reload and goes safe once the grace has
// passed since the attach, which came after `before`. `after` is 0 s, so a
// grace lost at the reload would write the safe value in its first cycle. The
// reload comes once 3 s of the grace have gone, so at most 7 s are left; one
// started again would end 10 s after the reload, less the load's share. The
// bound lies between the two.
TEST_F(IoControlLost, AReloadKeepsTheRestOfTheGrace) {
    constexpr std::chrono::seconds GRACE{10};
    constexpr std::chrono::seconds GONE{3};
    attach_grace = "10s";
    const std::int64_t before = scada::monotonic_ns();
    start_outputs(lost_goes_safe());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    ASSERT_TRUE(reads_now("d1.button"));  // a whole scan later
    const std::int64_t serving = scada::monotonic_ns();
    ASSERT_TRUE(until([&serving, &GONE] {
        return scada::monotonic_ns() - serving >
               std::chrono::nanoseconds(GONE).count();
    }));
    ASSERT_EQ(taken(), std::vector<std::string>{});
    const std::int64_t asked = scada::monotonic_ns();
    add_active(2, ID_B, lost_goes_safe(", failsafe_retry: 6s"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    ASSERT_TRUE(logs(driver(), R"(EVENT="first_write")")) << driver().err();
    const std::string& err = driver().err();
    const std::size_t written = err.find(R"(EVENT="first_write")");
    ASSERT_NE(written, std::string::npos) << err;
    const std::int64_t wrote = number_after(err.substr(written), "MONO_NS=\"");
    EXPECT_GE(wrote - before, std::chrono::nanoseconds(GRACE).count()) << err;
    EXPECT_LT(wrote - asked, std::chrono::nanoseconds(GRACE - GONE).count() +
                                 std::chrono::nanoseconds(GONE).count() / 2)
        << err;
    EXPECT_LT(err.find(R"(MESSAGE_ID="driver-reload-applied")"), written)
        << err;
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(taken(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_TRUE(stops());
}

// A grace that ended before the reload stays ended (SCADA on #688): control
// was seen up, so its death after the reload is lost at once, far within the
// 600 s that a grace started again would give.
TEST_F(IoControlLost, AReloadAfterTheGraceEndedStartsNoNewOne) {
    attach_grace = "600s";
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, lost_goes_safe(", failsafe_retry: 6s"));
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    ASSERT_TRUE(reads_now("d1.button"));  // a whole scan later
    EXPECT_TRUE(reads("other_cmd.failsafe", NONE));
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(taken_after_first(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_TRUE(stops());
}

// The same with the safe value changed (on to off): the row goes back to
// PENDING, journalled, and the new value is written once, under the
// condition still in force.
TEST_F(IoControlLost, AReloadThatChangesTheSafeValueWritesItOnce) {
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    std::string off = lost_goes_safe();
    constexpr std::string_view SAFE_ON = "safe_state: on";
    off.replace(off.find(SAFE_ON), SAFE_ON.size(), "safe_state: off");
    add_active(2, ID_B, off);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    ASSERT_TRUE(reads_now("d1.button"));
    ASSERT_TRUE(reads_now("d1.button"));  // the write's cycle is over
    EXPECT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(taken_after_first(),
              (std::vector<std::string>{"safe 1 scada-io", "safe 0 scada-io"}));
    // The journal is posted by the main thread after the write: waited for.
    EXPECT_TRUE(driver().wait_for_error(
        [](std::string_view err) {
            return records_with(err, R"(TO="applied")") >= 2;
        },
        WAIT_LIMIT))
        << driver().err();
    const std::string& err = driver().err();
    EXPECT_EQ(records_with(err, R"(TO="applied")"), 2U) << err;
    EXPECT_TRUE(
        has_record(err, {R"(OUTPUT="other_cmd")", R"(CONDITION="control_lost")",
                         R"(FROM="applied")", R"(TO="pending")"}))
        << err;
    EXPECT_TRUE(stops());
}

// The same with scada-cmd gone too: the mode reads OWNER_DOWN with a stored
// AUTO (rule 1, O-2).
TEST_F(IoControlLost, AStoredAutoWithItsOwnerDownGoesSafeToo) {
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    requester_ends();
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(taken_after_first(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_TRUE(stops());
}

// In MANUAL nothing happens. That control did read down is shown by the mode
// going AUTO afterwards: the output then goes safe.
TEST_F(IoControlLost, AManualOutputIsLeftAlone) {
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", MANUAL));
    ASSERT_TRUE(reads_now("d1.button"));
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(control_reads_down(true));
    ASSERT_TRUE(reads_now("d1.button"));
    EXPECT_TRUE(taken_after_first().empty());
    EXPECT_TRUE(reads("other_cmd.failsafe", NONE));
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_TRUE(stops());
}

// Rule 3: a control that never comes up is lost once the grace has passed
// since the writer's attach, and not before. After a restart of scada-io
// with control still lost it is judged afresh: after the grace, once.
TEST_F(IoControlLost, AControlNeverUpIsLostOnceTheGraceHasPassed) {
    constexpr std::chrono::milliseconds GRACE{2000};
    attach_grace = "2s";
    start_outputs(lost_goes_safe());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    ASSERT_TRUE(stops());
    // In AUTO from its start, so that nothing but the grace holds it back.
    const auto started = std::chrono::steady_clock::now();
    launch_serving();
    ASSERT_FALSE(HasFatalFailure());
    const std::size_t before = taken().size();
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_GE(std::chrono::steady_clock::now() - started, GRACE);
    EXPECT_EQ(taken().size(), before + 1);
    EXPECT_TRUE(stops());
}

// D-380 (#612): scada-io never reads this control up, as when it starts and
// dies between two looks for its region; one AUTO request of it was written.
// The output goes safe once the request's hold has passed: the grace is
// 600 s here, far past every wait, so nothing else can end it.
TEST_F(IoControlLost, AnAutoRequestOfAControlNeverSeenUpEndsTheGrace) {
    attach_grace = "600s";
    start_outputs(lost_goes_safe());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    ASSERT_TRUE(answers(command(SCADA_OP_DIRECT, 0, SCADA_SOURCE_AUTO),
                        SCADA_RESULT_OK, 0));
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io"}));
    EXPECT_TRUE(stops());
}

// The same across a live reload (SCADA on PR 626; D-380, D-404): the reload
// starts no new grace for an output whose AUTO request ended it. The hold,
// `after` here, still counts from the request, and it is long enough for the
// reload to be applied, and seen to have moved nothing, within it.
TEST_F(IoControlLost, AReloadStartsNoNewGraceAfterAnAutoRequest) {
    constexpr std::chrono::seconds HOLD{8};
    constexpr std::string_view AT_ONCE = "after: 0s";
    attach_grace = "600s";
    std::string held = lost_goes_safe();
    held.replace(held.find(AT_ONCE), AT_ONCE.size(), "after: 8s");
    std::string reloaded = lost_goes_safe(", failsafe_retry: 6s");
    reloaded.replace(reloaded.find(AT_ONCE), AT_ONCE.size(), "after: 8s");
    start_outputs(held);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    const auto requested = std::chrono::steady_clock::now();
    ASSERT_TRUE(answers(command(SCADA_OP_DIRECT, 0, SCADA_SOURCE_AUTO),
                        SCADA_RESULT_OK, 0));
    add_active(2, ID_B, reloaded);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    ASSERT_TRUE(reads_now("d1.button"));  // a whole scan later
    EXPECT_EQ(taken(), std::vector<std::string>{"write 0 scada-io"});
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_GE(std::chrono::steady_clock::now() - requested, HOLD);
    EXPECT_EQ(taken(), (std::vector<std::string>{"write 0 scada-io",
                                                 "safe 1 scada-io"}));
    EXPECT_TRUE(stops());
}

// #612, test 2: a control that was up and died before scada-io started, and
// never moved the output: the line is left alone for the whole grace.
TEST_F(IoControlLost, AControlThatNeverWroteLeavesTheFullGrace) {
    constexpr std::chrono::milliseconds GRACE{2000};
    attach_grace = "2s";
    start_outputs(lost_goes_safe());
    ASSERT_FALSE(HasFatalFailure());
    // Up and then down by its heartbeat, so that the scada-io started below
    // finds its region and never reads it up.
    control_starts();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(control_reads_down(false));
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(control_reads_down(true));
    ASSERT_TRUE(stops());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    const std::size_t before = taken().size();
    const auto started = std::chrono::steady_clock::now();
    launch_serving();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_GE(std::chrono::steady_clock::now() - started, GRACE);
    EXPECT_EQ(taken().size(), before + 1);
    EXPECT_TRUE(stops());
}

// #612, test 3: a crash loop with one AUTO request in each life. Whether or
// not scada-io read a life up, each request is written once and followed by
// one safe write: the state does not flap within a life.
TEST_F(IoControlLost, ACrashLoopGivesOneSafeWriteForEachLife) {
    attach_grace = "600s";
    start_outputs(lost_goes_safe());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    std::vector<std::string> expected;
    for (int life = 0; life < 3; ++life) {
        control_lives_once();
        ASSERT_FALSE(HasFatalFailure());
        expected.emplace_back("write 0 scada-io");
        expected.emplace_back("safe 1 scada-io");
        EXPECT_EQ(taken(), expected);
    }
    EXPECT_TRUE(stops());
}

// Conformance 37, the grace row in a new generation (DI 8.13.2, rule 3;
// #107 107-d2e). `scada-io` attaches to the new generation before
// `scada-control` does: its grace runs again from that attach, so a control
// that never comes up in it is lost once the grace has passed since the
// attach, and not before, and the output is written once.
TEST_F(IoControlLost, ANewGenerationWithoutControlIsLostOnceItsGraceHasPassed) {
    constexpr std::chrono::milliseconds GRACE{3000};
    attach_grace = "3s";
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    // Generation 2: scada-io attaches, and no control ever starts in it.
    const auto changing = std::chrono::steady_clock::now();
    new_generation();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    // The kept line's open at its level is the simulator's one report of
    // it (D-355): counted from here.
    const std::size_t before = taken().size();
    // Within the grace: nothing done, although no control is up.
    EXPECT_TRUE(reads("other_cmd.failsafe", NONE));
    EXPECT_EQ(taken().size(), before);
    // Then lost, once, no sooner than the grace from the change.
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_GE(std::chrono::steady_clock::now() - changing, GRACE);
    EXPECT_EQ(taken().size(), before + 1);
    EXPECT_TRUE(stops());
}

// Conformance 37, the grace row: a control that comes up in the new
// generation within the grace ends it, and nothing is done past it. The
// control lost after that is acted on at once.
TEST_F(IoControlLost, ANewGenerationsControlSeenUpWithinTheGraceEndsIt) {
    constexpr std::chrono::milliseconds GRACE{3000};
    attach_grace = "3s";
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    new_generation();
    ASSERT_FALSE(HasFatalFailure());
    const auto attached = std::chrono::steady_clock::now();
    ASSERT_TRUE(requester().write_int("other_cmd.mode", AUTO));
    control_starts();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(control_seen_up());
    ASSERT_LT(std::chrono::steady_clock::now() - attached, GRACE)
        << "control came up only after the grace";
    const std::size_t before = taken().size();
    // Past the grace: control is up, so nothing is done.
    ASSERT_TRUE(until([&attached, &GRACE] {
        return std::chrono::steady_clock::now() - attached > 2 * GRACE;
    }));
    EXPECT_TRUE(reads("other_cmd.failsafe", NONE));
    EXPECT_EQ(taken().size(), before);
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(taken().size(), before + 1);
    EXPECT_TRUE(stops());
}

// 8.13.4: a line that refuses is written again after `failsafe_retry`, the
// action PENDING, and FAILED after `failsafe_max_refusals`.
TEST_F(IoControlLost, ARefusedSafeWriteIsRepeatedAndThenFailed) {
    start_in_auto(
        lost_goes_safe(", failsafe_retry: 1s, failsafe_max_refusals: 2"));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(sim({"writes", "c1", "4", "refuse"}));
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", PENDING));
    ASSERT_TRUE(reads("other_cmd.failsafe", FAILED));
    EXPECT_TRUE(taken_after_first().empty());
    ASSERT_TRUE(sim({"writes", "c1", "4", "apply"}));
    EXPECT_TRUE(stops());
}

// D-354's condition: an `on_shutdown` changed by a reload, then a crash
// right after it applied: the step applies the new value.
TEST_F(IoStopStep, AChangedOnShutdownThenACrashAppliesTheNewValue) {
    sources = {"cmd"};
    with_requester({.sources = {"cmd"}, .tags = {{"other_cmd.mode", "int64"}}});
    start_tagd({ChannelTags{.name = "c1",
                            .tags = {"d1.button"},
                            .owner = "io.scan",
                            .bool_tags = {"d1.other"},
                            .typed_tags = {{"other_cmd.failsafe", "int64"}}}});
    add_active(1, ID_A, holding_output());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-channel-open")"));
    add_active(2, ID_B, SIM_OUTPUT);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    ASSERT_TRUE(until([this] { return has(record(), ID_B); })) << record();
    kill_driver();
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_TRUE(step_wrote()) << writes();
    EXPECT_TRUE(has(writes(), "safe 4 1 applied scada-io-safe")) << writes();
}

// A channel its configuration asks what the unit cannot serve (REFUSED,
// #675): the step tries it once and fails at once, with the output's record,
// instead of trying it again for its whole 5 s bound (D-411's cost).
TEST_F(IoStopStep, ARefusedChannelEndsTheStepAtOnce) {
    sources = {"cmd"};
    with_requester({.sources = {"cmd"}, .tags = {{"other_cmd.mode", "int64"}}});
    start_tagd({ChannelTags{.name = "c1",
                            .tags = {"d1.button"},
                            .owner = "io.scan",
                            .bool_tags = {"d1.other"},
                            .typed_tags = {{"other_cmd.failsafe", "int64"}}}});
    add_active(1, ID_A, SIM_OUTPUT);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-channel-open")"));
    kill_driver();
    ASSERT_TRUE(sim_open_refused());
    const auto begun = std::chrono::steady_clock::now();
    const Step step = stop_step();
    const auto took = std::chrono::steady_clock::now() - begun;
    EXPECT_EQ(step.status, EXIT_ERROR) << step.err;
    EXPECT_TRUE(has_record(
        step.err, {R"(MESSAGE_ID="io-safe-channel")", R"(STATE="refused")"}))
        << step.err;
    EXPECT_TRUE(has_record(step.err, {R"(MESSAGE_ID="io-safe-write-failed")",
                                      R"(OUTPUT="other_cmd")"}))
        << step.err;
    EXPECT_TRUE(has_record(
        step.err, {R"(MESSAGE_ID="io-safe-done")", R"(CHANNELS_REFUSED="1")"}))
        << step.err;
    EXPECT_FALSE(step_wrote());
    // Well under the bound the tries of a FAILED open would take.
    EXPECT_LT(took, std::chrono::seconds(4));
}

// D-404's order, D-354's condition at a generation change: the output's
// line is handed over to version 2, whose safe value differs; then a crash.
// The running record names version 2 before the hand-over, so the step
// applies version 2's safe value to the line handed over.
TEST_F(IoStopStep, AHandedOverOutputThenACrashAppliesTheNewSafeValue) {
    sources = {"cmd"};
    with_requester({.sources = {"cmd"}, .tags = {{"other_cmd.mode", "int64"}}});
    const std::vector<ChannelTags> tags{
        ChannelTags{.name = "c1",
                    .tags = {"d1.button"},
                    .owner = "io.scan",
                    .bool_tags = {"d1.other"},
                    .typed_tags = {{"other_cmd.failsafe", "int64"}}}};
    start_tagd(tags);
    add_active(1, ID_A, SIM_OUTPUT);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-channel-open")"));
    std::string off(SIM_OUTPUT);
    constexpr std::string_view SAFE_ON = "safe_state: on";
    off.replace(off.find(SAFE_ON), SAFE_ON.size(), "safe_state: off");
    // A tag more: a new generation, not a reload of this one.
    std::vector<ChannelTags> more = tags;
    more.front().tags.emplace_back("d1.extra");
    prepare_tag_set(more);
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, off);
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"))
        << driver().err();
    ASSERT_TRUE(until([this] { return has(record(), ID_B); })) << record();
    EXPECT_FALSE(has(driver().err(), R"(CONDITION="shutdown")"))
        << driver().err();
    kill_driver();
    const Step step = stop_step();
    EXPECT_EQ(step.status, EXIT_OK) << step.err;
    EXPECT_TRUE(step_wrote()) << writes();
    EXPECT_TRUE(has(writes(), "safe 4 0 applied scada-io-safe")) << writes();
}

// D-404's order (step 5 after step 4): while the new version cannot be
// recorded, no line is handed over to it; the placement of the state handed
// over, asked only at the hand-over, comes once the record is written.
TEST_F(IoStopStep, NoLineIsHandedOverUntilTheNewVersionIsRecorded) {
    sources = {"cmd"};
    with_requester({.sources = {"cmd"}, .tags = {{"other_cmd.mode", "int64"}}});
    const std::vector<ChannelTags> tags{
        ChannelTags{.name = "c1",
                    .tags = {"d1.button"},
                    .owner = "io.scan",
                    .bool_tags = {"d1.other"},
                    .typed_tags = {{"other_cmd.failsafe", "int64"}}}};
    start_tagd(tags);
    add_active(1, ID_A, SIM_OUTPUT);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-channel-open")"));
    constexpr std::string_view PLACED = R"(MESSAGE_ID="io-channel-placement")";
    ASSERT_EQ(records_with(driver().err(), PLACED), 1U) << driver().err();
    fs::remove_all(runtime_dir());
    std::vector<ChannelTags> more = tags;
    more.front().tags.emplace_back("d1.extra");
    prepare_tag_set(more);
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, SIM_OUTPUT);
    ASSERT_FALSE(HasFatalFailure());
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-generation-changed")"))
        << driver().err();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-running-not-recorded")"))
        << driver().err();
    EXPECT_EQ(records_with(driver().err(), PLACED), 1U) << driver().err();
    ASSERT_TRUE(fs::create_directory(runtime_dir()));
    EXPECT_TRUE(until([this, PLACED] {
        return records_with(driver().err(), PLACED) == 2;
    })) << driver().err();
    EXPECT_TRUE(has(record(), ID_B)) << record();
    EXPECT_FALSE(has(driver().err(), R"(CONDITION="shutdown")"))
        << driver().err();
    EXPECT_TRUE(stops());
}

// The same with scada-io-held, whose loads the test holds back or starves.
class IoOutputHeldChange : public IoOutputChange {
protected:
    IoOutputHeldChange() { driver_command = "SCADA_IO_HELD_COMMAND"; }

    void SetUp() override {
        IoOutputChange::SetUp();
        // The child inherits them; set before any driver starts.
        // NOLINTBEGIN(concurrency-mt-unsafe): no driver runs yet
        ASSERT_EQ(::setenv("SCADA_IO_HOLD_LOADS", hold().c_str(), 1), 0);
        ASSERT_EQ(::setenv("SCADA_IO_HOLD_TAKES", hold_takes().c_str(), 1), 0);
        // NOLINTEND(concurrency-mt-unsafe)
    }

    void TearDown() override {
        // NOLINTBEGIN(concurrency-mt-unsafe): every child has ended
        ::unsetenv("SCADA_IO_HOLD_LOADS");
        ::unsetenv("SCADA_IO_HOLD_TAKES");
        ::unsetenv("SCADA_IO_STARVE_LOADS");
        // NOLINTEND(concurrency-mt-unsafe)
        IoOutputChange::TearDown();
    }

    // SIM_OUTPUT with a disabled device, never opened, whose points make the
    // file larger than any block the heap still has free; their tags are
    // added to `tags`.
    static std::string padded_output(ChannelTags& tags) {
        constexpr int POINTS = 500;
        constexpr int FIRST_LINE = 100;
        std::string device =
            "      - name: spare\n"
            "        enabled: false\n"
            "        points:\n";
        for (int point = 0; point < POINTS; ++point) {
            const std::string name = "p" + std::to_string(point);
            device.append("          - { name: ")
                .append(name)
                .append(", value_type: int64, address: { line: ")
                .append(std::to_string(FIRST_LINE + point))
                .append(", direction: input } }\n");
            tags.tags.push_back("spare." + name);
        }
        std::string yaml(SIM_OUTPUT);
        yaml.insert(yaml.find("outputs:\n"), device);
        return yaml;
    }

    [[nodiscard]] fs::path hold() { return temp_dir() / "hold-loads"; }
    [[nodiscard]] fs::path hold_takes() { return temp_dir() / "hold-takes"; }
    [[nodiscard]] fs::path starve() { return temp_dir() / "starve-loads"; }
};

// D-305's order at a stop: the command thread is joined before any
// `on_shutdown` is written. It stands here right before it takes a request,
// past the stop's wait for its drain, and takes the request when it goes on:
// the safe write comes after that, and the late command is not written.
TEST_F(IoOutputHeldChange, ACommandThreadLateToTheStopIsJoinedBeforeTheEnds) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    std::ofstream(hold_takes()) << "held\n";
    ASSERT_TRUE(logs(driver(), "scada-io-held: take held"));
    scada_write_request late = direct(requester().handle("d1.other"), 0);
    late.value_type = SCADA_TYPE_BOOL;
    ASSERT_EQ(requester().post(0, late), SCADA_OK);
    EXPECT_TRUE(stops());
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    const std::string& err = driver().err();
    const std::int64_t went_on = number_after(err, "take goes on at=");
    const std::size_t written = err.find(R"(EVENT="first_write")");
    ASSERT_NE(written, std::string::npos) << err;
    EXPECT_GT(went_on, 0) << err;
    EXPECT_GT(number_after(err.substr(written), "MONO_NS=\""), went_on) << err;
}

// p5. The new version is not read in time (DI 13.5's bound): every output
// takes its `on_shutdown` once, nothing that would have stayed is moved
// before it, and the change ends once the load does.
TEST_F(IoOutputHeldChange, AVersionNotReadInTimeEndsEveryOutput) {
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({more_tags()});
    add_active(2, ID_B, SIM_OUTPUT);
    ASSERT_FALSE(HasFatalFailure());
    std::ofstream(hold()) << "held\n";
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="io-generation-unread")"))
        << driver().err();
    EXPECT_TRUE(has_record(
        driver().err(),
        {R"(MESSAGE_ID="io-generation-unread")", R"(REASON="timeout")"}))
        << driver().err();
    ASSERT_TRUE(logs(driver(), R"(CONDITION="shutdown")")) << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="io-generation-read")"))
        << driver().err();
    fs::remove(hold());
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    attach_again();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_TRUE(stops());
    // Once at the change; the second is the stop's, of the output served
    // again since.
    EXPECT_EQ(taken_since(),
              (std::vector<std::string>{"safe 1 scada-io", "safe 1 scada-io"}));
    EXPECT_FALSE(has(driver().err(), "while its line was held"))
        << driver().err();
}

// 8.13.2, rule 3: the grace runs from the attach of scada-io, not from its
// scan's first cycle. The load is held past the grace: a control that never
// came up is then lost as soon as the output is served.
TEST_F(IoOutputHeldChange, TheGraceRunsFromTheAttach) {
    constexpr std::chrono::seconds GRACE{3};
    attach_grace = "3s";
    std::ofstream(hold()) << "held\n";
    prepare_outputs(output_with(
        "on_shutdown: safe",
        "on_shutdown: safe, on_control_loss: { action: safe, after: 0s }"));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", 1));  // AUTO
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-loading")"));
    const std::int64_t loading = scada::monotonic_ns();
    ASSERT_TRUE(until([&loading, &GRACE] {
        return scada::monotonic_ns() - loading >
               std::chrono::nanoseconds(GRACE).count();
    }));
    const std::int64_t released = scada::monotonic_ns();
    fs::remove(hold());
    ASSERT_TRUE(logs(driver(), R"(EVENT="first_write")"));
    const std::string& err = driver().err();
    const std::size_t written = err.find(R"(EVENT="first_write")");
    ASSERT_NE(written, std::string::npos) << err;
    EXPECT_LT(number_after(err.substr(written), "MONO_NS=\"") - released,
              std::chrono::nanoseconds(GRACE).count())
        << err;
    EXPECT_TRUE(stops());
}

// The grace counts from the attach with the value of the configuration in
// force (DI 8.13.2, rule 3; #688). The first load is held for longer than the
// 4 s that the reload then sets, the one key it changes: that grace has
// passed, so the output goes safe in the reloaded scan's first cycles, not
// when another 4 s are over.
TEST_F(IoOutputHeldChange, AReloadToAShorterGraceThatHasPassedEndsIt) {
    constexpr std::chrono::seconds NEW_GRACE{4};
    const std::string yaml = output_with(
        "on_shutdown: safe",
        "on_shutdown: safe, on_control_loss: { action: safe, after: 0s }");
    attach_grace = "600s";
    std::ofstream(hold()) << "held\n";
    prepare_outputs(yaml);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("other_cmd.mode", 1));  // AUTO
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-loading")"));
    const std::int64_t loading = scada::monotonic_ns();
    ASSERT_TRUE(until([&loading, &NEW_GRACE] {
        return scada::monotonic_ns() - loading >
               std::chrono::nanoseconds(NEW_GRACE).count();
    }));
    fs::remove(hold());
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    ASSERT_EQ(taken(), std::vector<std::string>{});
    attach_grace = "4s";
    add_active(2, ID_B, yaml);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"))
        << driver().err();
    ASSERT_TRUE(reads_now("d1.button"));
    ASSERT_TRUE(reads_now("d1.button"));  // the write's cycle is over
    EXPECT_EQ(taken(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_TRUE(stops());
}

#ifdef SCADA_IO_COUNTED
// p6. No locked memory left for the load of the new generation (D-312's
// LimitMEMLOCK): the load fails and is tried again, the kept output goes
// safe at the limit of the change, once, and is served again at that level
// when memory is back. Not under a sanitizer, whose runtime ends the
// process when a mapping is refused.
TEST_F(IoOutputHeldChange, ALoadShortOfLockedMemoryLeavesTheKeptOutputSafe) {
    ChannelTags tags = more_tags();
    const std::string padded = padded_output(tags);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): no driver runs yet
    ASSERT_EQ(::setenv("SCADA_IO_STARVE_LOADS", starve().c_str(), 1), 0);
    change_limit = "2s";
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    write_low();
    ASSERT_FALSE(HasFatalFailure());
    prepare_tag_set({tags});
    add_active(2, ID_B, padded);
    ASSERT_FALSE(HasFatalFailure());
    std::ofstream(starve()) << "starved\n";
    restart_tagd();
    ASSERT_TRUE(logs(driver(), R"(CONDITION="generation")")) << driver().err();
    EXPECT_TRUE(has(driver().err(), "scada-io-held: starved"))
        << driver().err();
    EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="driver-load-retrying")"))
        << driver().err();
    EXPECT_FALSE(has(driver().err(), R"(MESSAGE_ID="io-generation-unread")"))
        << driver().err();
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    fs::remove(starve());
    ASSERT_TRUE(logs(driver(), CHANGED)) << driver().err();
    attach_again();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    // Handed over at the level the limit wrote (D-404): nothing more.
    EXPECT_EQ(taken_since(), std::vector<std::string>{"safe 1 scada-io"});
    EXPECT_TRUE(stops());
}
#endif

#ifdef SCADA_IT_MEMORY_PERF
// The memory of scada-io across a generation change at the size limit of
// B.5 (CF-667; D-355): the old configuration is held beside the new one while
// an output's line is held, amending D-213. Measured only: printed for
// `LimitMEMLOCK` (D-312, 107-e2). A CTest test of its own, labelled `perf`
// and `perf-root`: without root the lock may be refused, and nothing is
// locked.
class IoMemoryPerf : public IoOutputChange {
protected:
    // SIM_OUTPUT with disabled channels, never opened, up to `points` points
    // in all; the tags of each are added to `tags`.
    static std::string output_among(std::size_t points,
                                    std::vector<ChannelTags>& tags) {
        constexpr std::size_t PER_CHANNEL = 1'000;
        std::string channels;
        for (std::size_t point = 2; point < points; ++point) {
            const std::size_t line = (point - 2) % PER_CHANNEL;
            const std::string name =
                "s" + std::to_string((point - 2) / PER_CHANNEL);
            if (line == 0) {
                channels.append("  - protocol: io\n    file: drivers/io/")
                    .append(name)
                    .append(".yaml\n    channel: { name: ")
                    .append(name)
                    .append(", backend: simulator, enabled: false }\n")
                    .append("    devices:\n      - name: ")
                    .append(name)
                    .append("d\n        points:\n");
                tags.push_back(
                    ChannelTags{.name = name, .tags = {}, .owner = "io.scan"});
            }
            const std::string number = std::to_string(line);
            channels.append("          - { name: p")
                .append(number)
                .append(", value_type: int64, address: { line: ")
                .append(number)
                .append(", direction: input } }\n");
            std::string tag = name;
            tag.append("d.p").append(number);
            tags.back().tags.push_back(std::move(tag));
        }
        std::string yaml(SIM_OUTPUT);
        yaml.insert(yaml.find("outputs:\n"), channels);
        return yaml;
    }

    // `field` of the driver's /proc status, in KiB; 0 if it is not there.
    [[nodiscard]] std::uint64_t memory_kib(const std::string& field) {
        std::ifstream status("/proc/" + std::to_string(driver().pid()) +
                             "/status");
        for (std::string line; std::getline(status, line);) {
            if (line.starts_with(field)) {
                std::istringstream words(line.substr(field.size()));
                std::uint64_t kib = 0;
                return words >> kib ? kib : 0;
            }
        }
        return 0;
    }
    void print_memory(std::string_view when) {
        std::cout << "scada-io " << when;
        for (const char* const field : {"VmLck:", "VmHWM:", "VmPeak:"}) {
            std::cout << " " << field << memory_kib(field) << "KiB";
        }
        std::cout << "\n";
    }
    // The figure that `LimitMEMLOCK` is sized from, with what it depends on.
    void print_locked(std::uint64_t locked) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): this process has no other thread
        const char* const arenas = std::getenv("MALLOC_ARENA_MAX");
        std::cout << "scada-io most locked during the change: " << locked
                  << "KiB, with MALLOC_ARENA_MAX="
                  << (arenas == nullptr ? "unset" : arenas) << " and pages of "
                  << ::sysconf(_SC_PAGESIZE) << " bytes\n";
        if (::geteuid() == 0) {
            // The perf jobs' root step: a figure of 0 would size nothing.
            EXPECT_GT(locked, 0U);
            // The gate of D-312's rule (the Linux systems ruling on d2d-2):
            // every event that holds two copies peaks at half of scada-io's
            // LimitMEMLOCK at most, the unit's own number.
            constexpr std::uint64_t LIMIT_KIB =
                std::uint64_t{SCADA_IO_LIMIT_MEMLOCK_BYTES} / 1024;
            EXPECT_LE(locked, LIMIT_KIB / 2)
                << "KiB locked at most, above half of LimitMEMLOCK ("
                << LIMIT_KIB << " KiB): D-312's rule sizes it anew";
            EXPECT_TRUE(has(driver().err(), R"(MESSAGE_ID="io-memory-locked")"))
                << driver().err();
        }
    }

    static constexpr std::size_t POINTS = 18'000;  // MAX_POINTS_WITH_OUTPUTS
    static constexpr std::size_t MAPPINGS_SHOWN = 6;

    // The MAPPINGS_SHOWN mappings of the driver with the most locked KiB,
    // one line each: KiB locked, KiB in all, and the mapping's name (empty
    // for an anonymous one, such as a block malloc mapped on its own).
    [[nodiscard]] std::string largest_locked_mappings() {
        std::ifstream smaps("/proc/" + std::to_string(driver().pid()) +
                            "/smaps");
        struct Mapping {
            std::uint64_t locked = 0;
            std::uint64_t size = 0;
            std::string name;
        };
        std::vector<Mapping> all;
        for (std::string line; std::getline(smaps, line);) {
            std::istringstream words(line);
            std::string first;
            words >> first;
            if (!first.empty() && first.find('-') != std::string::npos &&
                first.find(':') == std::string::npos) {
                // A mapping's header: range, perms, offset, dev, inode, path.
                std::string skip;
                for (int field = 0; field < 4; ++field) {
                    words >> skip;
                }
                std::string name;
                std::getline(words >> std::ws, name);
                all.push_back(Mapping{.name = name});
            } else if (!all.empty() && first == "Size:") {
                words >> all.back().size;
            } else if (!all.empty() && first == "Locked:") {
                words >> all.back().locked;
            }
        }
        std::ranges::sort(all, [](const Mapping& one, const Mapping& other) {
            return one.locked > other.locked;
        });
        std::ostringstream out;
        for (std::size_t index = 0;
             index < std::min(all.size(), MAPPINGS_SHOWN); ++index) {
            out << "  " << all[index].locked << " KiB locked of "
                << all[index].size << " KiB "
                << (all[index].name.empty() ? "[anonymous]" : all[index].name)
                << "\n";
        }
        return out.str();
    }
    // Outputs beside `other`, on channels of their own: a channel has the
    // lines 0 to 1,023, the simulator's state 4,096 in all.
    static constexpr std::size_t MORE_CHANNELS = 4;
    static constexpr std::size_t OUTPUTS_PER_CHANNEL = 1'000;
    static constexpr std::size_t MORE_OUTPUTS =
        MORE_CHANNELS * OUTPUTS_PER_CHANNEL;

    // OUTPUTS_PER_CHANNEL outputs on each of `count` channels (at most
    // MORE_CHANNELS) added to `yaml`, their tags to `tags`, and a simulator
    // state with their lines.
    void more_outputs(std::string& yaml, std::vector<ChannelTags>& tags,
                      std::size_t count = MORE_CHANNELS) {
        ASSERT_LE(count, MORE_CHANNELS);
        std::vector<std::string> lines(count);
        std::string channels;
        std::string outputs;
        for (std::size_t index = 0; index < count; ++index) {
            const std::string name = "m" + std::to_string(index);
            channels.append("  - protocol: io\n    file: drivers/io/")
                .append(name)
                .append(".yaml\n    channel: { name: ")
                .append(name)
                .append(", backend: simulator }\n    devices:\n      - name: ")
                .append(name)
                .append("d\n        points:\n");
            tags.push_back(
                ChannelTags{.name = name, .tags = {}, .owner = "io.scan"});
            lines.at(index) = name + "=";
            for (std::size_t line = 0; line < OUTPUTS_PER_CHANNEL; ++line) {
                const std::string number = std::to_string(line);
                lines.at(index).append(line == 0 ? "" : ",").append(number);
                channels.append("          - { name: p")
                    .append(number)
                    .append(", access: rw, storage: volatile, address: { ")
                    .append("line: ")
                    .append(number)
                    .append(", direction: output, at_start: hold } }\n");
                std::string target = name;
                target.append("d.p").append(number);
                std::string output = name;
                output.append("p").append(number).append("_cmd");
                outputs.append("  - { name: ")
                    .append(output)
                    .append(", area: a, safe_state: on, kind: single, target: ")
                    .append(target)
                    .append(", no_feedback: true, on_shutdown: safe }\n");
                tags.back().bool_tags.push_back(target);
                more_names.push_back(output);
                tags.back().typed_tags.emplace_back(output + ".failsafe",
                                                    "int64");
            }
        }
        yaml.insert(yaml.find("outputs:\n"), channels);
        yaml.append(outputs);
        fs::remove(sim_state());
        std::vector<std::string> create{"create", "c1=3,4", "c2=7"};
        create.insert(create.end(), lines.begin(), lines.end());
        ASSERT_TRUE(sim(create));
    }

    // scada-io on `yaml` and `tags`, and its memory across a generation
    // change with an output's line held.
    void measure_a_change(const std::string& yaml,
                          std::vector<ChannelTags> tags) {
        start_outputs(yaml, tags);
        ASSERT_FALSE(HasFatalFailure());
        write_low();
        ASSERT_FALSE(HasFatalFailure());
        print_memory("at the size limit, started:");
        tags.front().tags.emplace_back("d1.extra");
        prepare_tag_set(tags);
        add_active(2, ID_B, yaml);
        ASSERT_FALSE(HasFatalFailure());
        restart_tagd();
        // The most locked at once: the kernel keeps no peak of VmLck. The
        // largest locked mappings are read at that peak, to show what
        // holds it (the systems review's question of 2026-12-27).
        std::uint64_t locked = 0;
        std::string mappings_at_peak;
        const auto end = std::chrono::steady_clock::now() + WAIT_LIMIT;
        while (!has(driver().err(), CHANGED) &&
               std::chrono::steady_clock::now() < end) {
            const std::uint64_t now = memory_kib("VmLck:");
            if (now > locked) {
                locked = now;
                mappings_at_peak = largest_locked_mappings();
            }
        }
        ASSERT_TRUE(has(driver().err(), CHANGED)) << driver().err();
        print_memory("after the change:");
        print_locked(locked);
        std::cout << "scada-io largest locked mappings at the peak:\n"
                  << mappings_at_peak;
        // At the limit the file may not be read within the 500 ms, and then no
        // line is held and the old configuration is freed first: the figure of
        // both at once is the one of a run that held it.
        std::cout << "scada-io held both configurations: "
                  << (has(driver().err(),
                          R"(MESSAGE_ID="io-generation-unread")")
                          ? "no"
                          : "yes")
                  << "\n";
        EXPECT_TRUE(stops());
    }

    // A live reload of `yaml` to `changed`, the same tag set (d2d-2; D-404):
    // the scan rebuilt in place holds both engines and both configurations
    // until the old ones are freed, which the generation change never does.
    // The most locked at once, read as `measure_a_change` reads it.
    // The most locked at once until `err` holds `record`, and the largest
    // locked mappings at that peak.
    std::uint64_t most_locked_until(std::string_view record,
                                    std::string& mappings_at_peak) {
        std::uint64_t locked = 0;
        const auto end = std::chrono::steady_clock::now() + WAIT_LIMIT;
        while (!has(driver().err(), record) &&
               std::chrono::steady_clock::now() < end) {
            const std::uint64_t now = memory_kib("VmLck:");
            if (now > locked) {
                locked = now;
                mappings_at_peak = largest_locked_mappings();
            }
        }
        return locked;
    }

    // A live reload of `yaml` to `changed`, the same tag set (d2d-2; D-404):
    // the scan rebuilt in place holds both engines and both configurations
    // until the old ones are freed, which the generation change never does.
    void measure_a_reload(const std::string& yaml, const std::string& changed,
                          const std::vector<ChannelTags>& tags) {
        start_outputs(yaml, tags);
        ASSERT_FALSE(HasFatalFailure());
        write_low();
        ASSERT_FALSE(HasFatalFailure());
        print_memory("at the size limit, started:");
        add_active(2, ID_B, changed);
        ASSERT_FALSE(HasFatalFailure());
        constexpr std::string_view APPLIED =
            R"(MESSAGE_ID="driver-reload-applied")";
        std::string mappings_at_peak;
        const std::uint64_t locked =
            most_locked_until(APPLIED, mappings_at_peak);
        ASSERT_TRUE(has(driver().err(), APPLIED)) << driver().err();
        EXPECT_FALSE(
            has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"))
            << driver().err();
        print_memory("after the reload:");
        print_locked(locked);
        std::cout << "scada-io largest locked mappings at the peak:\n"
                  << mappings_at_peak;
        EXPECT_TRUE(stops());
    }
};

TEST_F(IoMemoryPerf, AGenerationChangeAtTheSizeLimitIsMeasured) {
    std::vector<ChannelTags> tags{output_tags()};
    const std::string yaml = output_among(POINTS, tags);
    measure_a_change(yaml, tags);
}

// The same file reloaded live, a fail-safe key of its output changed (the
// lead's (f) on d2d-1): the scan's rebuild in place holds two engines at
// once, which the figure above does not bound.
TEST_F(IoMemoryPerf, ALiveReloadAtTheSizeLimitIsMeasured) {
    std::vector<ChannelTags> tags{output_tags()};
    const std::string yaml = output_among(POINTS, tags);
    std::string changed(yaml);
    constexpr std::string_view KEY = "on_shutdown: safe }";
    changed.replace(changed.find(KEY), KEY.size(),
                    "on_shutdown: safe, failsafe_retry: 6s }");
    measure_a_reload(yaml, changed, tags);
}

// The slope of the most locked in the number of outputs (the systems review
// of 2026-12-27, for 107-e2's LimitMEMLOCK; D-312): the same 18,000 points
// with 1,001 and 2,001 outputs, between the 1 and the 4,001 of the tests
// around these.
TEST_F(IoMemoryPerf, AGenerationChangeWith1001OutputsIsMeasured) {
    std::vector<ChannelTags> tags{output_tags()};
    std::string yaml = output_among(POINTS - OUTPUTS_PER_CHANNEL, tags);
    more_outputs(yaml, tags, 1);
    ASSERT_FALSE(HasFatalFailure());
    measure_a_change(yaml, tags);
}

TEST_F(IoMemoryPerf, AGenerationChangeWith2001OutputsIsMeasured) {
    std::vector<ChannelTags> tags{output_tags()};
    std::string yaml = output_among(POINTS - 2 * OUTPUTS_PER_CHANNEL, tags);
    more_outputs(yaml, tags, 2);
    ASSERT_FALSE(HasFatalFailure());
    measure_a_change(yaml, tags);
}

// The same with 4,001 outputs, near the most the simulator's state has lines
// for: the fail-safe journal holds four records for each (#640, D-399), and
// each output has its row, its tags and its record.
TEST_F(IoMemoryPerf, AGenerationChangeWithTheMostOutputsIsMeasured) {
    std::vector<ChannelTags> tags{output_tags()};
    std::string yaml = output_among(POINTS - MORE_OUTPUTS, tags);
    more_outputs(yaml, tags);
    ASSERT_FALSE(HasFatalFailure());
    measure_a_change(yaml, tags);
}

// The live reload with the same 4,001 outputs (Linux systems' ruling on
// d2d-2): LimitMEMLOCK is sized from the larger of the two events.
TEST_F(IoMemoryPerf, ALiveReloadWithTheMostOutputsIsMeasured) {
    std::vector<ChannelTags> tags{output_tags()};
    std::string yaml = output_among(POINTS - MORE_OUTPUTS, tags);
    more_outputs(yaml, tags);
    ASSERT_FALSE(HasFatalFailure());
    std::string changed(yaml);
    constexpr std::string_view KEY = "on_shutdown: safe }";
    changed.replace(changed.find(KEY), KEY.size(),
                    "on_shutdown: safe, failsafe_retry: 6s }");
    measure_a_reload(yaml, changed, tags);
}
// Compiled only where scada-io-memory-perf-test runs it (outside the
// sanitizer builds), so that every test case of this executable runs in
// one CTest test (D-413).
#endif  // SCADA_IT_MEMORY_PERF

#ifdef SCADA_IO_COUNTED
// k. Conformance test 3's process row (DI 2.5, 15; D-312): the scan thread
// of scada-io allocates nothing over 10,000 cycles, through a HAL read
// error and its recovery, through two re-times of its period (D-323) and
// through the stop. scada-io-counted is
// scada-io with a period of 1 ms compiled in and the allocations of its
// `io.scan` thread counted from SIGUSR1, sent once the scan runs (its
// sinks are built, outside the cycle, before its first read is GOOD). Not
// in the sanitizer builds, whose runtime allocates on every thread. Its
// files are on tmpfs, as the tag database is in production: on a disk
// file system, writeback of the database adds minor faults (D-332).
class IoCountedProcess : public IoProcess {
protected:
    IoCountedProcess() {
        driver_command = "SCADA_IO_COUNTED_COMMAND";
        on_tmpfs = true;
    }

    // Where the pipeline requires it, the kernel setting under which the
    // bound of 0 minor faults holds, checked before anything starts
    // (D-357). Elsewhere the bound stays and the test runs.
    void SetUp() override {
        IoProcess::SetUp();
        const std::string refusal =
            scada::test::unevictable_compaction_refusal();
        if (!refusal.empty()) {
            FAIL() << refusal;
        }
    }

    // scada-io-counted stops, having run its 10,000 counted cycles without
    // an allocation or a minor fault of the scan thread, and re-timed twice
    // within them.
    void expect_nothing_counted();
};

TEST_F(IoCountedProcess, TheScanThreadAllocatesNothingIn10000Cycles) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(driver().send_signal(SIGUSR1));
    // A HAL read error and its recovery, inside the counted cycles.
    ASSERT_TRUE(sim({"calls", "c1", "failed"}));
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) != 0;
    }));
    ASSERT_TRUE(sim({"calls", "c1", "ok"}));
    EXPECT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(driver().wait_for_error(
        [](std::string_view err) {
            return err.find("alloc: cycles-reached") != std::string_view::npos;
        },
        std::chrono::seconds(60)))
        << driver().err();
    expect_nothing_counted();
}

// The value of `NAME=value` in the count's line of `err`; empty without it.
std::string counted_word(const std::string& err, const std::string& name) {
    constexpr std::string_view LABEL = "alloc: ";
    const std::size_t found = err.find("alloc: cycles=");
    if (found == std::string::npos) {
        return {};
    }
    std::string text;
    std::istringstream lines(err.substr(found + LABEL.size()));
    std::getline(lines, text);
    std::istringstream words(text);
    for (std::string word; words >> word;) {
        if (word.starts_with(name + "=")) {
            return word.substr(name.size() + 1);
        }
    }
    return {};
}

// The same as a number; 0 for anything else.
std::uint64_t counted(const std::string& err, const std::string& name) {
    std::istringstream word(counted_word(err, name));
    std::uint64_t number = 0;
    return word >> number ? number : 0;
}

// The lateness of the scan's sleeps, measured only (D-331): printed for the
// record of each architecture's run, never judged.
void print_lateness(const std::string& err) {
    const std::string late = counted_word(err, "late_us");
    EXPECT_FALSE(late.empty()) << err;
    std::cout << "scan sleep lateness, p50/p99/max in us: " << late << "\n";
}

// The work of each cycle, and of the cycles that wrote the system tags'
// counters (#518, D-344): every 10 s (D-389), all channels in one cycle, so
// one or two in the 10,000 cycles of about 10 s here: at least one, and at
// most one more than the whole periods of the run's measured time, so that
// counters written every second again fail here too (the C++ review of
// PR 627). The times are measured only: printed for the record.
void print_cycle_work(const std::string& err) {
    const std::string cycle = counted_word(err, "cycle_us");
    const std::string counter = counted_word(err, "counter_us");
    EXPECT_FALSE(cycle.empty()) << err;
    EXPECT_FALSE(counter.empty()) << err;
    constexpr std::uint64_t COUNTER_PERIOD_MS = 10'000;
    const std::uint64_t counters = counted(err, "counter_cycles");
    EXPECT_GE(counters, 1U) << err;
    EXPECT_LE(counters, 1 + (counted(err, "armed_ms") / COUNTER_PERIOD_MS))
        << err;
    std::cout << "scan cycle work, p50/p99/max in us: " << cycle << "; the "
              << counted_word(err, "counter_cycles")
              << " cycles that wrote counters, p50/p99/max in us: " << counter
              << "\n";
}

// The kernel settings the counted run read (#557, D-357): whether a locked
// page can be migrated or collapsed under the process. Printed for the
// record of each run, never judged.
void print_kernel_settings(const std::string& err) {
    constexpr std::string_view LABEL = "minflt-env: ";
    const std::size_t found = err.find(LABEL);
    EXPECT_NE(found, std::string::npos) << err;
    if (found != std::string::npos) {
        const std::size_t begin = found + LABEL.size();
        std::cout << "kernel settings: "
                  << err.substr(begin, err.find('\n', begin) - begin) << "\n";
    }
}

void expect_counted_nothing(const std::string& err) {
    EXPECT_GE(counted(err, "cycles"), 10'000U) << err;
    EXPECT_EQ(counted_word(err, "allocations"), "0") << err;
    // The scan thread's own minor faults over the armed cycles: its stack
    // prefaulted and its memory locked, nothing it touches is new.
    EXPECT_EQ(counted_word(err, "minflt"), "0")
        << scada::test::unevictable_compaction_note() << "\n"
        << err;
    // Two re-times inside the counted cycles, 1 ms to 2 ms and back
    // (D-323): about 500 sleeps 2 ms apart, so at least 100 of them.
    EXPECT_GE(counted(err, "retimed"), 100U) << err;
    // The wake-only notify once per cycle (DI 2.5, D-331), with the tag
    // library's clock check due throughout: the allocations above are 0
    // with it. Every counted cycle wakes, so at least 10,000 wakes.
    EXPECT_GE(counted(err, "wakes"), 10'000U) << err;
    print_lateness(err);
    print_cycle_work(err);
    print_kernel_settings(err);
}

void IoCountedProcess::expect_nothing_counted() {
    ASSERT_TRUE(stops());
    expect_counted_nothing(driver().err());
}

// The page `fault-test: touched=` names in `err`, as the capture writes
// addresses; empty without it.
std::string touched_page(const std::string& err) {
    constexpr std::string_view TOUCHED = "fault-test: touched=";
    const std::size_t found = err.find(TOUCHED);
    if (found == std::string::npos) {
        return {};
    }
    const std::size_t begin = found + TOUCHED.size();
    return err.substr(begin, err.find('\n', begin) - begin);
}

// The capture's lines of `err`, for the record of a run.
void print_capture(const std::string& err) {
    std::istringstream lines(err);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.starts_with("minflt-source: ")) {
            std::cout << line << "\n";
        }
    }
}

// k1. The capture of a fault's source (#557, D-357) names a fault it is shown:
// with SCADA_IO_COUNTED_TOUCH set, the scan thread of scada-io-counted (a
// test program; nothing of the product's scan path) writes, at its 5,000th
// counted sleep, one page that nothing touched before. The count must see
// the fault, and the capture must list that page as new.
TEST_F(IoCountedProcess, TheCaptureNamesAFaultOfTheScanThread) {
    // In scada-io-counted's environment only, never in the test's.
    driver_env = {"SCADA_IO_COUNTED_TOUCH=1"};
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(driver().send_signal(SIGUSR1));
    ASSERT_TRUE(driver().wait_for_error(
        [](std::string_view err) {
            return err.find("alloc: cycles-reached") != std::string_view::npos;
        },
        std::chrono::seconds(60)))
        << driver().err();
    ASSERT_TRUE(stops());
    const std::string& err = driver().err();
    EXPECT_GE(counted(err, "minflt"), 1U) << err;
    const std::string page = touched_page(err);
    ASSERT_FALSE(page.empty()) << err;
    EXPECT_TRUE(has(err, "minflt-source: page new: " + page + " ")) << err;
    print_capture(err);
}

// k2. The same with a command source and requests flowing over the whole
// count (107-c2a, D-335): taking an order, keeping it for the read and
// posting its outcome allocate nothing and touch no new page either.
class IoCountedCommands : public WithCommands<IoCountedProcess> {};

TEST_F(IoCountedCommands, TheScanThreadAllocatesNothingWithRequestsFlowing) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    start_commands({inputs_tags()}, SIM_INPUTS);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("d1.button", 1));
    // The result queue is found (TD 8.4) before the count starts.
    ASSERT_TRUE(reads_now("d1.button"));
    ASSERT_TRUE(driver().send_signal(SIGUSR1));
    const std::size_t answered =
        reads_now_until("d1.button", "alloc: cycles-reached").value_or(0);
    EXPECT_GT(answered, 100U);
    std::cout << "io.scan: requests answered while counted: " << answered
              << "\n";
    expect_nothing_counted();
}

// k3. The same with an output (107-c2b-3, D-355): writes, and a write of its
// safe value when control is lost, allocate nothing and touch no new page.
class IoCountedOutputs : public IoControlLost {
protected:
    IoCountedOutputs() {
        driver_command = "SCADA_IO_COUNTED_COMMAND";
        on_tmpfs = true;
    }
    // Writes 1 and 0 in turn until the cycles are counted; how many.
    [[nodiscard]] std::size_t writes_until_counted() {
        std::size_t count = 0;
        const auto end = std::chrono::steady_clock::now() + WAIT_LIMIT;
        while (!has(driver().err(), "alloc: cycles-reached") &&
               std::chrono::steady_clock::now() < end) {
            if (const auto wrote = writes_line(count % 2); !wrote) {
                ADD_FAILURE() << wrote.message();
                return count;
            }
            ++count;
        }
        return count;
    }
};

TEST_F(IoCountedOutputs, TheScanThreadAllocatesNothingWhileItWrites) {
    start_in_auto();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(driver().send_signal(SIGUSR1));
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    ASSERT_TRUE(requester().write_int("other_cmd.mode", MANUAL));
    ASSERT_TRUE(reads("other_cmd.failsafe", NONE));
    const std::size_t written = writes_until_counted();
    EXPECT_GT(written, 100U);
    std::cout << "io.scan: writes answered while counted: " << written << "\n";
    ASSERT_TRUE(stops());
    expect_counted_nothing(driver().err());
}
#endif

#ifdef SCADA_IO_TRACED
// l. Conformance test 29's process row (DI 2.5, 13.3, 15; D-329): the scan
// thread of scada-io on the simulator makes no system call in its cycle but
// the sleep to the next one, over polls, a HAL read error and its recovery,
// a live re-time and a generation change. scada-io runs under
// scada-trace-threads, which records the calls of each thread named
// `io.scan`: one per generation. The cycle is what lies between a thread's
// first and last clock_nanosleep; what comes before and after is outside it
// (13.3).
//
// The wake of consumers that DI 2.5 asks of each cycle is
// scada_tag_notify_wake (#509, D-331): its futex wakes are a required call,
// at least one between any two sleeps, and the only one this adds. Writes
// come with local outputs (107-c2b).

// How often each generation's input changes its level, seen at the tag.
constexpr std::size_t LEVEL_CHANGES = 10;

// The calls of each thread, of what scada-trace-threads printed: the
// numbers alone.
std::vector<std::vector<long>> traced_threads(const std::string& out) {
    std::vector<std::vector<long>> threads;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        if (line == "thread") {
            threads.emplace_back();
            continue;
        }
        std::istringstream words(line);
        long number = 0;
        if (threads.empty() || !(words >> number)) {
            ADD_FAILURE() << "not a line of the trace: " << line;
            return {};
        }
        threads.back().push_back(number);
    }
    return threads;
}

// What a cycle's calls hold, between the first and the last sleep.
struct CycleCalls {
    std::size_t sleeps = 0;
    std::size_t wakes = 0;           // futex calls
    std::size_t sleeps_unwoken = 0;  // sleeps with no wake since the last
    std::size_t writes = 0;          // write calls: the command thread's wake
    std::string outside;             // the numbers of calls outside 13.3
};

// The calls from the first sleep to the last, `first` and `last` bounding
// them: sleeps, the futex wakes of scada_tag_notify_wake (D-331), the
// writes that wake the command thread (D-335), and the two calls that stand
// for none: restart_syscall, the kernel resuming a clock_nanosleep that a
// stop of the tracer interrupted, and clock_gettime where the vDSO does not
// serve it (TD 13.1).
// The two calls that stand for none, in a cycle and in a rebuild (R) alike
// (C++ on d2d-2's traced test: one list, so the two cannot drift).
constexpr std::array<long, 2> STAND_FOR_NO_CALL = {SYS_restart_syscall,
                                                   SYS_clock_gettime};

CycleCalls cycle_calls(std::span<const long> calls) {
    CycleCalls counted;
    bool woken = true;  // the first sleep ends the cycle before the trace's
    for (const long call : calls) {
        if (call == SYS_clock_nanosleep) {
            ++counted.sleeps;
            counted.sleeps_unwoken += woken ? 0 : 1;
            woken = false;
        } else if (call == SYS_futex) {
            ++counted.wakes;
            woken = true;
        } else if (call == SYS_write) {
            ++counted.writes;
        } else if (std::ranges::find(STAND_FOR_NO_CALL, call) ==
                   STAND_FOR_NO_CALL.end()) {
            counted.outside += std::to_string(call) + " ";
        }
    }
    return counted;
}

// `writes` from `low` to `high`, both included.
::testing::AssertionResult writes_within(std::size_t writes, std::size_t low,
                                         std::size_t high) {
    if (writes >= low && writes <= high) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << writes << " writes, not " << low
           << (high > low ? " to " + std::to_string(high) : std::string());
}

// One generation's scan thread: between its first and its last sleep only
// the calls of 13.3, with a futex wake between any two sleeps; and, where
// `answered` requests were answered one after the other, one `write` for
// each, its cycle's one wake of the command thread: no more, so a cycle
// without an outcome made none (13.3). With `answered_up_to` above
// `answered`, from `answered` to that many: answers the thread may have
// given before its first sleep, outside the cycles counted (#658).
void expect_only_the_calls_of_13_3(const std::vector<long>& calls,
                                   std::size_t answered = 0,
                                   std::size_t answered_up_to = 0) {
    const auto first =
        std::find(calls.begin(), calls.end(), SYS_clock_nanosleep);
    const auto last =
        std::find(calls.rbegin(), calls.rend(), SYS_clock_nanosleep).base();
    ASSERT_NE(first, calls.end()) << "no cycle";
    const CycleCalls counted = cycle_calls(std::span<const long>(first, last));
    const std::size_t sleeps = counted.sleeps;
    EXPECT_TRUE(counted.outside.empty())
        << "calls outside 13.3, by number: " << counted.outside;
    // The wake is required: every cycle wakes before it sleeps (DI 2.5).
    EXPECT_EQ(counted.sleeps_unwoken, 0U)
        << "sleeps with no wake before them, of " << sleeps;
    EXPECT_GE(counted.wakes + 1, sleeps);
    EXPECT_TRUE(writes_within(counted.writes, answered,
                              std::max(answered, answered_up_to)));
    // The floor rests on the levels the test sets, not on the time the run
    // took: it sets each one only after it has read the one before, so
    // LEVEL_CHANGES + 1 cycles read a different level each, with a sleep
    // between any two. A slow machine makes the run longer, not the count
    // smaller.
    EXPECT_GE(sleeps, LEVEL_CHANGES);
    // The first line is one the pipeline looks for, whole (D-347).
    std::cout << "io.scan: cycles=" << sleeps << " wakes=" << counted.wakes
              << "\n"
              << "io.scan: writes=" << counted.writes << "\n";
}

class IoTracedProcess : public IoProcess {
protected:
    IoTracedProcess() { driver_command = "SCADA_IO_TRACED_COMMAND"; }

    // A HAL read error: the input goes BAD, and reads `value` again once the
    // calls answer.
    ::testing::AssertionResult fails_and_recovers(std::int64_t value) {
        if (!sim({"calls", "c1", "failed"}) ||
            !reads_so("d1.button", [](const scada_value& read) {
                return read.quality == SCADA_QUALITY_BAD &&
                       (read.quality_flags & SCADA_FLAG_COMM_FAIL) != 0;
            })) {
            return ::testing::AssertionFailure()
                   << "no COMM_FAIL: " << driver().err();
        }
        if (!sim({"calls", "c1", "ok"})) {
            return ::testing::AssertionFailure() << "scada-io-sim failed";
        }
        return reads("d1.button", value);
    }

    // Line 3 set to `level` reaches its tag.
    ::testing::AssertionResult follows(std::string_view level,
                                       std::int64_t value) {
        const ::testing::AssertionResult set = sim({"set", "c1", "3", level});
        return set ? reads("d1.button", value) : set;
    }

    // The input, at 0, changes LEVEL_CHANGES times and is at 0 again.
    ::testing::AssertionResult follows_level_changes() {
        static_assert(LEVEL_CHANGES % 2 == 0);
        for (std::size_t change = 0; change < LEVEL_CHANGES; ++change) {
            const bool rises = change % 2 == 0;
            const ::testing::AssertionResult followed =
                follows(rises ? "1" : "0", rises ? 1 : 0);
            if (!followed) {
                return followed;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // Another tag set: a generation change, which ends the scan thread and
    // starts another.
    ::testing::AssertionResult changes_generation() {
        prepare_tag_set({inputs_tags({"d1.extra"})});
        add_active(3, ID_C, SIM_INPUTS);
        restart_tagd();
        if (!logs(driver(), R"(MESSAGE_ID="driver-generation-changed")")) {
            return ::testing::AssertionFailure()
                   << "no generation change: " << driver().err();
        }
        observe();
        return ::testing::AssertionSuccess();
    }
};

TEST_F(IoTracedProcess, TheScanThreadMakesOnlyTheCallsOf13_3) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(fails_and_recovers(1));
    // A live re-time (D-323), on the same thread.
    add_active(2, ID_B, SIM_INPUTS, "20ms");
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    ASSERT_TRUE(follows("0", 0));
    ASSERT_TRUE(follows_level_changes());
    ASSERT_TRUE(changes_generation());
    ASSERT_TRUE(reads("d1.button", 0));
    ASSERT_TRUE(follows_level_changes());
    ASSERT_TRUE(stops());
    const std::vector<std::vector<long>> threads =
        traced_threads(driver().out());
    ASSERT_EQ(threads.size(), 2U) << driver().err();
    expect_only_the_calls_of_13_3(threads.front());
    expect_only_the_calls_of_13_3(threads.back());
}

// l1. The same of a scan thread rebuilt in place (d2d-2; D-404; C++'s seven
// conditions on the 13.3 split). A reload whose file changes (a slower
// reconnect) is handed over by a rebuild on the same thread. Its calls are
// cut in three: A, from the first sleep to the first sched_setscheduler; R,
// strictly between the two; B, from the second to the last sleep. A and B
// are cycles, held to 13.3 as any (`expect_only_the_calls_of_13_3`); A's
// tail after its last sleep and B's head before its first get no allowance
// either. The bracket is two sched_setscheduler calls, the first to
// SCHED_OTHER (the rebuild runs under the normal scheduler, C++ (g)), the
// second to SCHED_FIFO (the new worker's, at priority 2; a refused one is a
// call all the same). R is the rebuild itself, with a closed list of what it
// may call: ppoll and the read of the begin eventfd (its wait), mmap,
// munmap, brk and madvise (its allocations), futex and write (the notify of
// the first states). restart_syscall and clock_gettime stand for no call,
// as in a cycle. No HAL call in R: no ioctl, no pread64.

// A traced call: its number and first two arguments.
struct TracedCall {
    long number = 0;
    long first = 0;
    std::uint64_t second = 0;
};

// The calls of each thread, of what scada-trace-threads printed, whole.
std::vector<std::vector<TracedCall>> traced_calls(const std::string& out) {
    std::vector<std::vector<TracedCall>> threads;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        if (line == "thread") {
            threads.emplace_back();
            continue;
        }
        std::istringstream words(line);
        TracedCall call;
        if (threads.empty() ||
            !(words >> call.number >> call.first >> call.second)) {
            ADD_FAILURE() << "not a line of the trace: " << line;
            return {};
        }
        threads.back().push_back(call);
    }
    return threads;
}

// The numbers of `calls` from `begin` to `end`.
std::vector<long> numbers_of(std::span<const TracedCall> calls) {
    std::vector<long> numbers;
    numbers.reserve(calls.size());
    for (const TracedCall& call : calls) {
        numbers.push_back(call.number);
    }
    return numbers;
}

// R: what the rebuild may call (condition 3), and no HAL call (4).
::testing::AssertionResult only_the_rebuilds_calls(
    std::span<const TracedCall> rebuild) {
    // Its own calls, and those that stand for none (STAND_FOR_NO_CALL).
    static const std::set<long> ALLOWED = [] {
        std::set<long> allowed = {SYS_ppoll, SYS_read,    SYS_mmap,  SYS_munmap,
                                  SYS_brk,   SYS_madvise, SYS_futex, SYS_write};
        allowed.insert(STAND_FOR_NO_CALL.begin(), STAND_FOR_NO_CALL.end());
        return allowed;
    }();
    std::set<long> read_from;
    std::size_t reads = 0;
    std::size_t waits = 0;
    std::string outside;
    for (const TracedCall& call : rebuild) {
        if (call.number == SYS_ioctl || call.number == SYS_pread64) {
            return ::testing::AssertionFailure()
                   << "a HAL call in the rebuild: " << call.number
                   << " request " << call.second;
        }
        if (!ALLOWED.contains(call.number)) {
            outside += std::to_string(call.number) + " ";
        }
        if (call.number == SYS_read) {
            ++reads;
            read_from.insert(call.first);
        }
        waits += call.number == SYS_ppoll ? 1 : 0;
    }
    if (!outside.empty()) {
        return ::testing::AssertionFailure()
               << "calls outside the rebuild's list: " << outside;
    }
    // Each read drains the begin eventfd after a wake: one descriptor, and
    // no more reads than waits and the first look.
    if (read_from.size() > 1 || reads > waits + 1) {
        return ::testing::AssertionFailure()
               << reads << " reads of " << read_from.size() << " descriptors, "
               << waits << " waits";
    }
    return ::testing::AssertionSuccess();
}

// The positions in `calls` of the bracket's sched_setscheduler calls,
// those after the first sleep (condition 2), and that first sleep's.
struct Bracket {
    std::size_t first_sleep = 0;
    std::vector<std::size_t> calls;
};
Bracket bracket_of(const std::vector<TracedCall>& calls) {
    Bracket bracket;
    const auto first =
        std::ranges::find(calls, SYS_clock_nanosleep, &TracedCall::number);
    bracket.first_sleep = static_cast<std::size_t>(first - calls.begin());
    for (std::size_t index = bracket.first_sleep; index < calls.size();
         ++index) {
        if (calls[index].number == SYS_sched_setscheduler) {
            bracket.calls.push_back(index);
        }
    }
    return bracket;
}

// A or B (condition 1), with cycles (5), held to 13.3 as any generation's;
// A's tail, after its last sleep, and B's head, before its first, make no
// call outside 13.3 either. A's head is its first sleep; B's tail is the
// thread's end, outside every cycle as in any generation.
enum class Edge : std::uint8_t { TAIL, HEAD };
void expect_cycles_held_to_13_3(std::span<const TracedCall> segment,
                                std::string_view name, Edge edge) {
    const std::vector<long> numbers = numbers_of(segment);
    EXPECT_GE(std::ranges::count(numbers, SYS_clock_nanosleep), 2) << name;
    expect_only_the_calls_of_13_3(numbers);
    const auto first =
        std::find(numbers.begin(), numbers.end(), SYS_clock_nanosleep);
    const auto last =
        std::find(numbers.rbegin(), numbers.rend(), SYS_clock_nanosleep).base();
    const std::span<const long> edge_calls =
        edge == Edge::HEAD ? std::span<const long>(numbers.begin(), first)
                           : std::span<const long>(last, numbers.end());
    EXPECT_EQ(cycle_calls(edge_calls).outside, "")
        << name << (edge == Edge::HEAD ? "'s head" : "'s tail");
}

// The scan thread's calls across one rebuild: the bracket, A, R and B.
void expect_one_rebuild_held_to_13_3(const std::vector<TracedCall>& calls) {
    const Bracket bracket = bracket_of(calls);
    ASSERT_LT(bracket.first_sleep, calls.size()) << "no cycle";
    ASSERT_EQ(bracket.calls.size(), 2U) << "sched_setscheduler calls";
    const std::size_t drop = bracket.calls[0];
    const std::size_t back = bracket.calls[1];
    EXPECT_EQ(calls[drop].second, static_cast<std::uint64_t>(SCHED_OTHER));
    EXPECT_EQ(calls[back].second, static_cast<std::uint64_t>(SCHED_FIFO));
    const std::span<const TracedCall> all(calls);
    expect_cycles_held_to_13_3(
        all.subspan(bracket.first_sleep, drop - bracket.first_sleep), "A",
        Edge::TAIL);
    expect_cycles_held_to_13_3(all.subspan(back + 1), "B", Edge::HEAD);
    EXPECT_TRUE(
        only_the_rebuilds_calls(all.subspan(drop + 1, back - drop - 1)));
}

TEST_F(IoTracedProcess, TheRebuiltScanThreadMakesOnlyTheCallsOf13_3) {
    ASSERT_TRUE(sim({"set", "c1", "3", "1"}));
    ASSERT_TRUE(start_io());
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(follows("0", 0));
    ASSERT_TRUE(follows_level_changes());  // cycles before the rebuild
    std::string slower(SIM_INPUTS);
    constexpr std::string_view KEY = "max: 2s";
    slower.replace(slower.find(KEY), KEY.size(), "max: 3s");
    add_active(2, ID_B, slower);
    ASSERT_TRUE(logs(driver(), R"(MESSAGE_ID="driver-reload-applied")"));
    ASSERT_FALSE(has(driver().err(), R"(MESSAGE_ID="driver-reload-fallback")"));
    // Applied only once the rebuild ran (C++): one rebuild seen, before the
    // reload is applied, so that B's cycles are the rebuilt scan's.
    {
        const std::string& err = driver().err();
        ASSERT_EQ(records_with(err, R"(MESSAGE_ID="io-reload-rebuilt")"), 1U)
            << err;
        ASSERT_LT(err.find(R"(MESSAGE_ID="io-reload-rebuilt")"),
                  err.find(R"(MESSAGE_ID="driver-reload-applied")"))
            << err;
    }
    ASSERT_TRUE(follows_level_changes());  // cycles after it
    ASSERT_TRUE(stops());
    const std::vector<std::vector<TracedCall>> threads =
        traced_calls(driver().out());
    ASSERT_EQ(threads.size(), 1U) << driver().err();  // the same thread
    expect_one_rebuild_held_to_13_3(threads.front());
}

// l2. The same with a command source (107-c2a, D-335): an idle cycle makes
// no call to look for an order, and one that answers a request makes one
// `write`. The last request of each generation is answered well before its
// thread's last sleep, since inputs are followed after it.
class IoTracedCommands : public WithCommands<IoTracedProcess> {
protected:
    // `count` READ_NOWs, each answered before the next.
    ::testing::AssertionResult reads_now_times(std::size_t count) {
        for (std::size_t each = 0; each < count; ++each) {
            if (const auto read = reads_now("d1.button"); !read) {
                return read;
            }
        }
        return ::testing::AssertionSuccess();
    }
};

TEST_F(IoTracedCommands, OrdersAddOneWakeForEachCycleThatAnswered) {
    constexpr std::size_t REQUESTS = 25;
    ASSERT_TRUE(sim({"set", "c1", "3", "0"}));
    start_commands({inputs_tags()}, SIM_INPUTS);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("d1.button", 0));
    ASSERT_TRUE(reads_now_times(REQUESTS));
    ASSERT_TRUE(follows_level_changes());
    ASSERT_TRUE(changes_generation());
    attach_again();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("d1.button", 0));
    ASSERT_TRUE(reads_now_times(REQUESTS));
    ASSERT_TRUE(follows_level_changes());
    ASSERT_TRUE(stops());
    const std::vector<std::vector<long>> threads =
        traced_threads(driver().out());
    ASSERT_EQ(threads.size(), 2U) << driver().err();
    expect_only_the_calls_of_13_3(threads.front(), REQUESTS);
    expect_only_the_calls_of_13_3(threads.back(), REQUESTS);
}

// l3. The same with an output (107-c2b-3): a write to the simulator's line
// makes no call of its own, only the wake of each answer.
class IoTracedOutputs : public IoOutputs {
protected:
    IoTracedOutputs() { driver_command = "SCADA_IO_TRACED_COMMAND"; }

    // The input changes LEVEL_CHANGES times, each seen at its tag.
    ::testing::AssertionResult follows_level_changes() {
        for (std::size_t change = 0; change < LEVEL_CHANGES; ++change) {
            const bool rises = change % 2 == 0;
            if (const auto set = sim({"set", "c1", "3", rises ? "1" : "0"});
                !set) {
                return set;
            }
            if (const auto read = reads("d1.button", rises ? 1 : 0); !read) {
                return read;
            }
        }
        return ::testing::AssertionSuccess();
    }
};

TEST_F(IoTracedOutputs, WritesAddOnlyTheWakeOfTheirAnswers) {
    constexpr std::size_t WRITES = 24;
    start_outputs();
    ASSERT_FALSE(HasFatalFailure());
    for (std::size_t each = 0; each < WRITES; ++each) {
        ASSERT_TRUE(writes_line(each % 2));
    }
    // The last answer is well before the thread's last sleep: levels are
    // followed after it.
    ASSERT_TRUE(follows_level_changes());
    ASSERT_TRUE(stops());
    const std::vector<std::vector<long>> threads =
        traced_threads(driver().out());
    ASSERT_EQ(threads.size(), 1U) << driver().err();
    std::cout << "io.scan: outputs written while traced: " << WRITES << "\n";
    // And the READ_NOWs that waited for the channel to open, the last of them
    // the one that showed it open: each was answered by the scan thread, a
    // rejection of a device still CONNECTING too (check 11; #658). The OK
    // one comes after the open, so within the cycles counted; a rejection
    // may come in the thread's first cycle, before its first sleep, which is
    // not counted.
    std::cout << "io.scan: READ_NOWs until open: " << read_nows_to_open << "\n";
    expect_only_the_calls_of_13_3(threads.front(), WRITES + 1,
                                  WRITES + read_nows_to_open);
}
#endif

#if SCADA_IT_GPIO_SIM
// Ends the program with status 77 where gpio-sim cannot be used (D-294), or
// fails with SCADA_REQUIRE_GPIO_SIM=1 (D-348).
void require_gpio_sim() {
    // The runner's kernel, for the record of the run.
    utsname about{};
    if (::uname(&about) == 0) {
        std::cout << "gpio-sim test kernel: " << std::data(about.release) << " "
                  << std::data(about.machine) << "\n";
    }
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

// scada-io against the kernel's GPIO simulator (#107 slice 107-g, D-345): a
// chip of gpio-sim, made through configfs for each test, its lines pulled
// through sysfs. Its own CTest test, labelled `root` and `board`: where
// gpio-sim or configfs is missing, or not root, the program ends with
// status 77 before any test runs (D-294), and is reported as not run;
// with SCADA_REQUIRE_GPIO_SIM=1 (the pipeline, which loads the module,
// D-348) that fails instead. It never loads a module or mounts anything.
class IoGpioSim : public ScanProcess {
protected:
    IoGpioSim() {
        driver_command = "SCADA_IO_COMMAND";
        driver_heartbeat_ms = false;
    }

    static void SetUpTestSuite() { require_gpio_sim(); }

    void SetUp() override {
        ScanProcess::SetUp();
        // Without it scada-io opens no line (D-354).
        set_runtime_dir(temp_dir() / "run");
        ASSERT_TRUE(fs::create_directory(runtime_dir()));
        std::string why;
        // Bank 0, the channel's chip, 8 lines, line 5 named `door`; bank 1,
        // a second chip, so that the label decides.
        std::optional<GpioSim> made =
            GpioSim::create({GpioSimBank{.lines = 8, .names = {{5, "door"}}},
                             GpioSimBank{.lines = 4, .names = {}}},
                            why);
        if (!made.has_value()) {
            FAIL() << why;
        }
        sim_.emplace(std::move(*made));
    }

    void TearDown() override {
        ScanProcess::TearDown();
        // scada-io has released its lines. A device left behind fails the
        // test (D-348): its directory stays in configfs.
        if (sim_.has_value()) {
            EXPECT_TRUE(sim_->remove()) << "the gpio-sim device was left";
        }
        sim_.reset();
    }

    // The chips; only after a SetUp that made them.
    [[nodiscard]] const GpioSim& sim() const {
        if (!sim_.has_value()) {
            std::abort();
        }
        return *sim_;
    }

    // The device's `live`, set as GpioSim::live does.
    [[nodiscard]] bool set_live(bool plugged) {
        return sim_.has_value() && sim_->live(plugged);
    }

    // scada-io on channel c1 of bank 0's chip, with `points` of device d1,
    // named `tags`, against scada-tagd.
    bool start_io(const std::vector<std::string>& tags,
                  std::string_view points) {
        std::vector<std::string> named;
        named.reserve(tags.size());
        for (const std::string& tag : tags) {
            named.push_back("d1." + tag);
        }
        start_tagd({ChannelTags{
            .name = "c1", .tags = std::move(named), .owner = "io.scan"}});
        const std::string yaml =
            "channels:\n"
            "  - protocol: io\n"
            "    file: drivers/io/c1.yaml\n"
            "    channel: { name: c1, backend: gpio, chip: " +
            sim().label(0) +
            ", reconnect: { min: 1s, max: 2s } }\n"
            "    devices:\n"
            "      - name: d1\n"
            "        points:\n" +
            std::string(points);
        add_active(1, ID_A, yaml);
        if (HasFatalFailure() || !launch()) {
            return false;
        }
        observe();
        return true;
    }

    // SIGTERM ends scada-io with exit 0.
    ::testing::AssertionResult stops() {
        const std::optional<ChildEnding> ending = end_with(driver(), SIGTERM);
        if (!ending.has_value() || ending->by_signal ||
            ending->number != EXIT_OK) {
            return ::testing::AssertionFailure()
                   << "no clean stop: " << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // For the bounce test (below).
    ::testing::AssertionResult start_bounce_lines();
    ::testing::AssertionResult bounce_within(std::chrono::milliseconds period);

private:
    std::optional<GpioSim> sim_;
};

// The changes of one tag's value, seen by an observer of the database
// under `base` subscribed to `io.scan`, counted from when it is made.
class ValueChanges {
public:
    ValueChanges(const std::filesystem::path& base, const std::string& tag) {
        const std::string directory = base.string();
        const scada_attach_opts options{.base_dir = directory.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        scada_value now{};
        if (scada_tag_observe_opts(&options, &ctx_) != SCADA_OK ||
            scada_sub_open(ctx_, "io.scan", &sub_) != SCADA_OK ||
            scada_tag_resolve(ctx_, tag.c_str(), &tag_) != SCADA_OK ||
            scada_tag_read(ctx_, tag_, &now) != SCADA_OK) {
            return;
        }
        last_ = now.value;
        thread_ = std::thread([this] { run(); });
    }
    ~ValueChanges() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
        scada_sub_close(sub_);
        scada_tag_detach(ctx_);
    }
    ValueChanges(const ValueChanges&) = delete;
    ValueChanges& operator=(const ValueChanges&) = delete;
    ValueChanges(ValueChanges&&) = delete;
    ValueChanges& operator=(ValueChanges&&) = delete;

    // Whether it watches: the tag was found and read.
    [[nodiscard]] bool watching() const { return thread_.joinable(); }

    [[nodiscard]] std::size_t count() {
        const std::scoped_lock lock(mutex_);
        return count_;
    }

    // Whether `count` changes have been seen within WAIT_LIMIT.
    [[nodiscard]] bool reaches(std::size_t count) {
        std::unique_lock lock(mutex_);
        return seen_.wait_for(lock, WAIT_LIMIT,
                              [&] { return count_ >= count; });
    }

private:
    void run() {
        while (!stop_.load()) {
            scada_change change{};
            if (scada_sub_next(sub_, &change, 100) != SCADA_OK ||
                change.handle != tag_ || change.value == last_) {
                continue;
            }
            last_ = change.value;
            {
                const std::scoped_lock lock(mutex_);
                ++count_;
            }
            seen_.notify_all();
        }
    }

    scada_ctx* ctx_ = nullptr;
    scada_sub* sub_ = nullptr;
    std::uint32_t tag_ = SCADA_INVALID_HANDLE;
    std::uint64_t last_ = 0;
    std::mutex mutex_;
    std::condition_variable seen_;
    std::size_t count_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;  // last: started once the rest is built
};

// An int64 input point `name` on `line`, with `more` in its address.
std::string gpio_input(std::string_view name, std::string_view line,
                       std::string_view more = {}) {
    return "          - { name: " + std::string(name) +
           ", value_type: int64, address: { line: " + std::string(line) +
           ", direction: input" + std::string(more) + " } }\n";
}

// Holds line `offset` of the chip at `device` as an input for the test,
// as another program would; released when the result is destroyed.
// Invalid if the kernel refused.
Fd hold_line(const std::string& device, unsigned offset) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): open is variadic
    const Fd chip(::open(device.c_str(), O_RDONLY | O_CLOEXEC));
    if (!chip.valid()) {
        return {};
    }
    gpio_v2_line_request request{};
    request.offsets[0] = offset;
    request.num_lines = 1;
    request.config.flags = GPIO_V2_LINE_FLAG_INPUT;
    constexpr std::string_view CONSUMER = "scada-it-holder";
    std::copy(CONSUMER.begin(), CONSUMER.end(), std::begin(request.consumer));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): ioctl is variadic
    if (::ioctl(chip.get(), GPIO_V2_GET_LINE_IOCTL, &request) != 0) {
        return {};
    }
    return Fd(request.fd);
}

// The inputs of a gpio-sim chip, by offset and by name, reach their tags
// GOOD and follow the lines, on the scan thread: gpio-sim is a platform
// device, so no helper thread is needed (DI 13.1).
TEST_F(IoGpioSim, TheInputsOfAGpioSimChipReachTheirTags) {
    ASSERT_TRUE(sim().pull(0, 3, true));
    ASSERT_TRUE(sim().pull(0, 5, false));
    ASSERT_TRUE(start_io({"button", "door"}, gpio_input("button", "3") +
                                                 gpio_input("door", "door")));
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(reads("d1.door", 0));
    EXPECT_TRUE(has_thread_named(driver().pid(), "io.scan"));
    ASSERT_TRUE(sim().pull(0, 3, false));
    ASSERT_TRUE(sim().pull(0, 5, true));
    EXPECT_TRUE(reads("d1.button", 0));
    EXPECT_TRUE(reads("d1.door", 1));
    EXPECT_TRUE(stops());
}

// `active_low` and `bias` are the kernel's: a line pulled down reads 1
// active low, and a line requested with a pull-up reads 1 with nothing
// else pulling it (gpio-sim applies a requested bias as its pull).
TEST_F(IoGpioSim, ActiveLowAndBiasAreAppliedByTheKernel) {
    ASSERT_TRUE(sim().pull(0, 1, false));
    ASSERT_TRUE(sim().pull(0, 2, false));
    ASSERT_TRUE(
        start_io({"low", "up"}, gpio_input("low", "1", ", active_low: true") +
                                    gpio_input("up", "2", ", bias: pull_up")));
    EXPECT_TRUE(reads("d1.low", 1));
    EXPECT_TRUE(reads("d1.up", 1));
    ASSERT_TRUE(sim().pull(0, 1, true));
    EXPECT_TRUE(reads("d1.low", 0));
    EXPECT_TRUE(stops());
}

// A chip unplugged under the running backend, and plugged in again (#525
// part A, DI 13.5, D-346), on the runner's own kernel: with `live` at 0
// the line request answers ENODEV, so the read is GONE and the channel is
// ended; its reopen finds no chip of the label, ABSENT. With `live` at 1
// the chip is back with the same label, maybe under another number, and
// the channel is opened again and reads, with no restart of scada-io.
TEST_F(IoGpioSim, AChipUnpluggedIsGoneThenAbsentThenReadAgainWithoutARestart) {
    ASSERT_TRUE(sim().pull(0, 3, true));
    ASSERT_TRUE(start_io({"button"}, gpio_input("button", "3")));
    ASSERT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(set_live(false));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="gone" WAS="open")"));
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) == 0;
    }));
    // The reopen while unplugged: no chip of the label (ABSENT).
    const std::string absent = "no GPIO chip is labelled " + sim().label(0);
    ASSERT_TRUE(driver().wait_for_error(
        [&absent](std::string_view err) {
            return has_record(err, {"io-gpio-channel-not-opened", absent});
        },
        WAIT_LIMIT))
        << driver().err();
    ASSERT_TRUE(set_live(true));
    ASSERT_TRUE(sim().pull(0, 3, true));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="open" WAS="gone")"));
    EXPECT_TRUE(reads("d1.button", 1));
    ASSERT_TRUE(sim().pull(0, 3, false));
    EXPECT_TRUE(reads("d1.button", 0));
    // The same process throughout: it stops cleanly, from SIGTERM.
    EXPECT_TRUE(stops());
    EXPECT_FALSE(has_record(driver().err(), {R"(STATE="failed")"}))
        << driver().err();
}

// Whether the kernel did the debounce: the open was not refused, and the
// backend did not fall back to a debounce in the decode (#524's record).
// On gpio-sim the kernel's software debounce is granted, so either record
// is a failure here (D-348).
bool kernel_debounced(std::string_view err) {
    return !has_record(err, {"io-gpio-channel-not-opened"}) &&
           !has_record(err, {"io-gpio-debounce-in-decode"});
}

// A debounced line: gpio-sim has no debounce of its own, so the kernel
// debounces in software, on the line's interrupt (D-345). The request is
// granted, and the level the read gives follows a held level, once the
// period has passed; with `active_low` beside it in one request.
TEST_F(IoGpioSim, ADebouncedLineIsReadThroughTheKernelsSoftwareDebounce) {
    ASSERT_TRUE(sim().pull(0, 6, false));
    ASSERT_TRUE(sim().pull(0, 7, false));
    ASSERT_TRUE(start_io(
        {"bounce", "inverted"},
        gpio_input("bounce", "6", ", debounce: 20ms") +
            gpio_input("inverted", "7", ", active_low: true, debounce: 20ms")));
    EXPECT_TRUE(reads("d1.bounce", 0));
    EXPECT_TRUE(reads("d1.inverted", 1));
    ASSERT_TRUE(sim().pull(0, 6, true));
    ASSERT_TRUE(sim().pull(0, 7, true));
    EXPECT_TRUE(reads("d1.bounce", 1));
    EXPECT_TRUE(reads("d1.inverted", 0));
    ASSERT_TRUE(sim().pull(0, 6, false));
    EXPECT_TRUE(reads("d1.bounce", 0));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(kernel_debounced(driver().err())) << driver().err();
}

// The kernel's software debounce filters a bounce: line 6 is high for
// less than its 1 s period and its tag never changes; held longer, it
// changes once. No sleep: the witness, line 4 in the same request without
// a debounce, reads 1 only once a scan has read line 6 high in the same
// call; and the timer, line 7 with the same period pulled up after the
// bounce, reads 1 only a whole period after line 6 went down again, by
// when a debounce would have let the bounce through. In the pipeline a
// refused debounce fails the open, and so the test.
// The three lines of the bounce test, all pulled down, under scada-io,
// read 0: the witness (line 4), the bounced line (6) and the timer (7),
// the last two debounced by 1 s.
::testing::AssertionResult IoGpioSim::start_bounce_lines() {
    for (const unsigned line : {4U, 6U, 7U}) {
        if (!sim().pull(0, line, false)) {
            return ::testing::AssertionFailure() << "line " << line;
        }
    }
    if (!start_io({"witness", "bounce", "timer"},
                  gpio_input("witness", "4") +
                      gpio_input("bounce", "6", ", debounce: 1s") +
                      gpio_input("timer", "7", ", debounce: 1s"))) {
        return ::testing::AssertionFailure() << "scada-io did not start";
    }
    for (const char* const tag : {"d1.witness", "d1.bounce", "d1.timer"}) {
        if (const ::testing::AssertionResult zero = reads(tag, 0); !zero) {
            return zero;
        }
    }
    return ::testing::AssertionSuccess();
}

// Line 6 high until a scan has read it high (the witness reads 1), then
// low again, all within `period`; then the timer's edge, and its tag read
// 1 a period later.
::testing::AssertionResult IoGpioSim::bounce_within(
    std::chrono::milliseconds period) {
    const auto start = SteadyClock::now();
    if (!sim().pull(0, 6, true) || !sim().pull(0, 4, true)) {
        return ::testing::AssertionFailure() << "a pull up was refused";
    }
    if (const ::testing::AssertionResult seen = reads("d1.witness", 1); !seen) {
        return seen;
    }
    if (!sim().pull(0, 6, false)) {
        return ::testing::AssertionFailure() << "the pull down was refused";
    }
    if (SteadyClock::now() - start >= period) {
        return ::testing::AssertionFailure()
               << "the bounce outlasted the period: this run cannot tell";
    }
    if (!sim().pull(0, 7, true)) {
        return ::testing::AssertionFailure() << "the timer was refused";
    }
    return reads("d1.timer", 1);
}

TEST_F(IoGpioSim, ABounceShorterThanTheDebouncePeriodIsNotSeen) {
    ASSERT_TRUE(start_bounce_lines());
    ValueChanges bounce(base(), "d1.bounce");
    ASSERT_TRUE(bounce.watching());
    ASSERT_TRUE(bounce_within(std::chrono::milliseconds{1'000}));
    EXPECT_EQ(bounce.count(), 0U) << "the bounce reached the tag";
    EXPECT_TRUE(reads("d1.bounce", 0));

    ASSERT_TRUE(sim().pull(0, 6, true));
    EXPECT_TRUE(reads("d1.bounce", 1));
    EXPECT_TRUE(bounce.reaches(1));
    EXPECT_EQ(bounce.count(), 1U);
    EXPECT_TRUE(stops());
    EXPECT_TRUE(kernel_debounced(driver().err())) << driver().err();
}

// A line another program holds: the channel does not open, its record
// says why, and its inputs stay BAD; once the line is free, a retry opens
// it and the input reads GOOD.
TEST_F(IoGpioSim, ALineInUseIsRetriedUntilItIsFree) {
    ASSERT_TRUE(sim().pull(0, 3, true));
    Fd held = hold_line(sim().device(0), 3);
    ASSERT_TRUE(held.valid()) << "the test could not hold line 3";
    ASSERT_TRUE(start_io({"button"}, gpio_input("button", "3")));
    EXPECT_TRUE(driver().wait_for_error(
        [](std::string_view err) {
            return has_record(err, {"io-gpio-channel-not-opened",
                                    "in use by another consumer"});
        },
        WAIT_LIMIT))
        << driver().err();
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD;
    }));
    held.reset();
    EXPECT_TRUE(reads("d1.button", 1));
    EXPECT_TRUE(stops());
}

// scada-io and its stop step driving outputs on gpio-sim (#107 slice
// 107-g3d-2, D-411; DI 13.4, 13.5): the tree of the simulator's tests, its
// channel c1 on a chip of the kernel's. A released line falls back to its
// pull, so each test pulls the lamp opposite to the level it expects: the
// level shows that the line is held. A test of its own, as IoGpioSim is.
class IoGpioSimOutputs : public IoControlLost {
protected:
    static constexpr unsigned LAMP = 4;  // the line of `other_cmd`
    static constexpr unsigned HORN = 5;

    static void SetUpTestSuite() { require_gpio_sim(); }

    void SetUp() override {
        IoControlLost::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        std::string why;
        std::optional<GpioSim> made =
            GpioSim::create({GpioSimBank{.lines = 8, .names = {}}}, why);
        if (!made.has_value()) {
            FAIL() << why;
        }
        sim_chip_.emplace(std::move(*made));
        // For scada-trace-lines; the child inherits it.
        // NOLINTNEXTLINE(concurrency-mt-unsafe): no driver runs yet
        ASSERT_EQ(
            ::setenv("SCADA_TRACE_LINES_DIR", chip().directory(0).c_str(), 1),
            0);
    }

    void TearDown() override {
        IoControlLost::TearDown();
        // NOLINTNEXTLINE(concurrency-mt-unsafe): every child has ended
        ::unsetenv("SCADA_TRACE_LINES_DIR");
        if (sim_chip_.has_value()) {
            EXPECT_TRUE(sim_chip_->remove()) << "the gpio-sim device was left";
        }
        sim_chip_.reset();
    }

    [[nodiscard]] const GpioSim& chip() const {
        if (!sim_chip_.has_value()) {
            std::abort();
        }
        return *sim_chip_;
    }
    [[nodiscard]] bool plugged(bool there) {
        return sim_chip_.has_value() && sim_chip_->live(there);
    }

    // `yaml` with every simulator channel on the chip.
    [[nodiscard]] std::string on_chip(std::string yaml) const {
        constexpr std::string_view SIMULATED = "backend: simulator";
        const std::string gpio = "backend: gpio, chip: " + chip().label(0) +
                                 ", reconnect: { min: 1s, max: 2s }";
        for (std::size_t at = yaml.find(SIMULATED); at != std::string::npos;
             at = yaml.find(SIMULATED, at + gpio.size())) {
            yaml.replace(at, SIMULATED.size(), gpio);
        }
        return yaml;
    }

    [[nodiscard]] std::optional<bool> lamp() const {
        return chip().level(0, LAMP);
    }
    [[nodiscard]] bool pull_lamp(bool high) const {
        return chip().pull(0, LAMP, high);
    }

    // What scada-trace-lines, having ended with `out`, saw done to the lamp's
    // line: its records with the line's number left out.
    static std::vector<std::string> done_to_lamp(const std::string& out) {
        std::vector<std::string> done;
        std::istringstream lines(out);
        for (std::string line; std::getline(lines, line);) {
            std::istringstream words(line);
            std::string what;
            unsigned offset = 0;
            std::string how;
            words >> what >> offset;
            if (words && offset == LAMP) {
                if (words >> how) {
                    what.append(" ").append(how);
                }
                done.push_back(what);
            }
        }
        return done;
    }

    // Nothing done to the rule's line against the order (D-411), by the
    // checker and the rule that gpio_sim_order_test.cpp shows to report a
    // wrong one.
    static void expect_in_order(const std::string& out,
                                LineRule rule = safe_when_on(LAMP)) {
        EXPECT_EQ(order_violations(records_of(out), rule),
                  std::vector<std::string>{})
            << out;
    }

    // The requests and the closes of `lines`, in the order of the records.
    static std::vector<std::string> taken_and_given_up(
        const std::vector<std::string>& records,
        std::initializer_list<unsigned> lines) {
        std::vector<std::string> done;
        for (const std::string& each : records) {
            std::istringstream words(each);
            std::string what;
            unsigned offset = 0;
            if (words >> what >> offset &&
                std::ranges::find(lines, offset) != lines.end() &&
                (what == "request" || what == "close")) {
                done.push_back(what);
            }
        }
        return done;
    }

    // The tags of channel c2 of `two_channels`.
    static ChannelTags horn_tags() {
        return ChannelTags{.name = "c2",
                           .tags = {},
                           .owner = "io.scan",
                           .bool_tags = {"d2.horn"},
                           .typed_tags = {{"horn_cmd.failsafe", "int64"}}};
    }

    // The tag of the lamp reads `value`, UNCERTAIN as every local output's.
    ::testing::AssertionResult shows_uncertain(std::uint64_t value) {
        return reads_so("d1.other", [value](const scada_value& read) {
            return read.quality == SCADA_QUALITY_UNCERTAIN &&
                   read.value == value;
        });
    }

    ::testing::AssertionResult reload_applied() {
        if (!logs(driver(), R"(MESSAGE_ID="driver-reload-applied")")) {
            return ::testing::AssertionFailure() << driver().err();
        }
        return reads_now_once_open("d1.button");
    }

private:
    std::optional<GpioSim> sim_chip_;
};

// An order moves the line, both ways, and its tag shows the value UNCERTAIN:
// the kernel took it, and nothing says that the line has it (D-411).
TEST_F(IoGpioSimOutputs, AnOrderMovesTheLine) {
    start_outputs(on_chip(std::string(SIM_OUTPUT)));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(pull_lamp(false));
    ASSERT_TRUE(writes_line(1));
    EXPECT_EQ(lamp(), true);
    EXPECT_TRUE(shows_uncertain(1));
    ASSERT_TRUE(pull_lamp(true));
    ASSERT_TRUE(writes_line(0));
    EXPECT_EQ(lamp(), false);
    EXPECT_TRUE(shows_uncertain(0));
    EXPECT_TRUE(stops());
}

// A SELECT does not touch the line; its OPERATE moves it.
TEST_F(IoGpioSimOutputs, ASelectionsOperateMovesTheLine) {
    ASSERT_TRUE(pull_lamp(false));  // held at the level found: low
    start_outputs(
        on_chip(output_with("kind: single,", "kind: single, sbo: true,")));
    ASSERT_FALSE(HasFatalFailure());
    const std::uint64_t selection = select(1);
    ASSERT_NE(selection, 0U);
    EXPECT_EQ(lamp(), false);
    ASSERT_TRUE(
        answers(naming(SCADA_OP_OPERATE, 1, selection), SCADA_RESULT_OK, 0));
    EXPECT_EQ(lamp(), true);
    EXPECT_TRUE(stops());
}

// Control lost sends the line of an AUTO output to its safe level.
TEST_F(IoGpioSimOutputs, ControlLostTakesTheLineToItsSafeLevel) {
    start_in_auto(on_chip(lost_goes_safe()));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(pull_lamp(false));
    ASSERT_EQ(lamp(), false);
    control_dies();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads("other_cmd.failsafe", APPLIED));
    EXPECT_EQ(lamp(), true);
    EXPECT_TRUE(stops());
}

// The chip goes and comes back: the output is opened again at its safe
// value, `at_start: hold` notwithstanding, with its `reopen` record (D-351,
// #640), and takes orders again.
TEST_F(IoGpioSimOutputs, AChipPluggedInAgainReopensTheLineAtItsSafeLevel) {
    start_outputs(on_chip(std::string(SIM_OUTPUT)));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    ASSERT_TRUE(plugged(false));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="gone" WAS="open")"))
        << driver().err();
    ASSERT_TRUE(plugged(true));
    ASSERT_TRUE(pull_lamp(false));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="open" WAS="gone")"))
        << driver().err();
    ASSERT_TRUE(logs_record(
        driver(), {R"(MESSAGE_ID="io-failsafe")", R"(EVENT="reopen")"}));
    EXPECT_EQ(lamp(), true);
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    ASSERT_TRUE(pull_lamp(true));
    ASSERT_TRUE(writes_line(0));
    EXPECT_EQ(lamp(), false);
    EXPECT_TRUE(stops());
}

// A generation change hands the line over: the kernel notes nothing done to
// it, and its level stays (D-404).
TEST_F(IoGpioSimOutputs, AGenerationChangeDoesNotTouchAKeptLine) {
    const std::string yaml = on_chip(std::string(SIM_OUTPUT));
    start_outputs(yaml);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    ASSERT_TRUE(pull_lamp(true));
    const LineWatch watch(chip().device(0), LAMP);
    ASSERT_TRUE(watch.watching());
    new_generation(yaml);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_TRUE(watch.nothing());
    EXPECT_EQ(lamp(), false);
    ASSERT_TRUE(pull_lamp(false));
    // The new generation's tags are new: the operator sets the mode again.
    ASSERT_TRUE(requester().write_int("other_cmd.mode", MANUAL));
    ASSERT_TRUE(writes_line(1));
    EXPECT_EQ(lamp(), true);
    EXPECT_TRUE(stops());
}

// So does a live reload that changes a key of the output but not its line.
TEST_F(IoGpioSimOutputs, AReloadDoesNotTouchAKeptLine) {
    start_outputs(on_chip(std::string(SIM_OUTPUT)));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    ASSERT_TRUE(pull_lamp(true));
    const LineWatch watch(chip().device(0), LAMP);
    ASSERT_TRUE(watch.watching());
    add_active(2, ID_B,
               on_chip(output_with("on_shutdown: safe", "on_shutdown: hold")));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reload_applied());
    EXPECT_TRUE(watch.nothing());
    EXPECT_EQ(lamp(), false);
    EXPECT_TRUE(stops());
}

// c1 with the lamp's output on `lamp` and c2 with the horn's on `horn`, two
// channels of one chip.
std::string two_channels(unsigned d1_line, unsigned d2_line) {
    return "channels:\n"
           "  - protocol: io\n"
           "    file: drivers/io/c1.yaml\n"
           "    channel: { name: c1, backend: simulator }\n"
           "    devices:\n"
           "      - name: d1\n"
           "        points:\n" +
           gpio_input("button", "3") +
           "          - { name: other, access: rw, storage: volatile, "
           "address: { line: " +
           std::to_string(d1_line) +
           ", direction: output, at_start: hold } }\n"
           "  - protocol: io\n"
           "    file: drivers/io/c2.yaml\n"
           "    channel: { name: c2, backend: simulator }\n"
           "    devices:\n"
           "      - name: d2\n"
           "        points:\n"
           "          - { name: horn, access: rw, storage: volatile, "
           "address: { line: " +
           std::to_string(d2_line) +
           ", direction: output, at_start: hold } }\n"
           "outputs:\n"
           "  - { name: other_cmd, area: a, safe_state: on, kind: single, "
           "target: d1.other, no_feedback: true, on_shutdown: safe }\n"
           "  - { name: horn_cmd, area: a, safe_state: on, kind: single, "
           "target: d2.horn, no_feedback: true, on_shutdown: safe }\n";
}

// Two channels of one chip swap their lines at a reload: each gives up
// before either requests (D-404), so neither falls back, and each order then
// moves its new line.
TEST_F(IoGpioSimOutputs, TwoChannelsSwapTheirLinesWithoutAFallback) {
    more_names = {"horn_cmd"};
    start_outputs(on_chip(two_channels(LAMP, HORN)),
                  {output_tags(), horn_tags()});
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(requester().write_int("horn_cmd.mode", MANUAL));
    add_active(2, ID_B, on_chip(two_channels(HORN, LAMP)));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reload_applied());
    ASSERT_TRUE(pull_lamp(true));
    ASSERT_TRUE(chip().pull(0, HORN, false));
    ASSERT_TRUE(writes_line(1));  // d1.other, on the horn's old line
    scada_write_request horn = direct(requester().handle("d2.horn"), 0);
    horn.value_type = SCADA_TYPE_BOOL;
    ASSERT_TRUE(answers(horn, SCADA_RESULT_OK, 0));
    EXPECT_EQ(chip().level(0, HORN), true);
    EXPECT_EQ(lamp(), false);
    EXPECT_FALSE(has(driver().err(), "io-channel-handover-failed"))
        << driver().err();
    EXPECT_TRUE(stops());
}

// A line another process holds fails the open, before any level is driven,
// and is served once it is free.
TEST_F(IoGpioSimOutputs, ALineInUseIsServedOnceItIsFree) {
    Fd held = hold_line(chip().device(0), LAMP);
    ASSERT_TRUE(held.valid());
    prepare_outputs(on_chip(output_with("at_start: hold", "at_start: safe")));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(launch());
    observe();
    ASSERT_TRUE(logs_record(driver(), {"io-gpio-channel-not-opened",
                                       "in use by another consumer"}));
    ASSERT_TRUE(pull_lamp(false));
    EXPECT_EQ(lamp(), false);
    held.reset();
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_EQ(lamp(), true);  // its safe level, by `at_start`
    EXPECT_TRUE(stops());
}

#ifdef SCADA_IO_TRACED
// The product's own programs under scada-trace-lines: every request, write
// and close of the lamp's line, in order, and its level as the process gives
// it up. `hold`: the line is requested as it is, and configured once as an
// output at the level found, in the open; the first order is one write and
// no configuration; a stop writes nothing.
TEST_F(IoGpioSimOutputs, AHeldLineIsConfiguredOnceAndLeftAtItsLevel) {
    driver_command = "SCADA_IO_LINES_COMMAND";
    ASSERT_TRUE(pull_lamp(true));  // an input that reads high
    start_outputs(
        on_chip(output_with("on_shutdown: safe", "on_shutdown: hold")));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(pull_lamp(false));
    EXPECT_EQ(lamp(), true);  // held at the level found
    EXPECT_TRUE(shows_uncertain(1));
    ASSERT_TRUE(writes_line(0));
    ASSERT_TRUE(pull_lamp(true));
    EXPECT_TRUE(stops());
    EXPECT_EQ(done_to_lamp(driver().out()),
              (std::vector<std::string>{"request as-is", "config out=1",
                                        "set 0", "close 0"}))
        << driver().out();
    expect_in_order(driver().out(), LineRule{.offset = LAMP, .safe = {}});
}

// A stop writes `on_shutdown`, the safe state or the release value, before
// it releases the line: the level is there when the request is closed. The
// kernel then notes the release.
TEST_F(IoGpioSimOutputs, AStopWritesTheLineBeforeItIsReleased) {
    driver_command = "SCADA_IO_LINES_COMMAND";
    ASSERT_TRUE(pull_lamp(false));
    start_outputs(on_chip(std::string(SIM_OUTPUT)));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    const LineWatch watch(chip().device(0), LAMP);
    ASSERT_TRUE(watch.watching());
    EXPECT_TRUE(stops());
    EXPECT_EQ(done_to_lamp(driver().out()),
              (std::vector<std::string>{"request as-is", "config out=0",
                                        "set 0", "set 1", "close 1"}))
        << driver().out();
    expect_in_order(driver().out());
    EXPECT_EQ(watch.wait(1),
              std::vector<std::uint32_t>{GPIO_V2_LINE_CHANGED_RELEASED});
    EXPECT_EQ(lamp(), false);  // its pull
}

TEST_F(IoGpioSimOutputs, AStopWritesTheReleaseValueBeforeTheLineIsReleased) {
    driver_command = "SCADA_IO_LINES_COMMAND";
    ASSERT_TRUE(pull_lamp(false));
    start_outputs(on_chip(std::string(SIM_RELEASE_OUTPUT)));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(writes_line(0));
    EXPECT_TRUE(stops());
    EXPECT_EQ(done_to_lamp(driver().out()),
              (std::vector<std::string>{"request as-is", "config out=0",
                                        "set 0", "set 1", "close 1"}))
        << driver().out();
    expect_in_order(driver().out());
}

// `at_start: safe` with `active_low`: the line is requested at its safe
// level at once, `on` being low, with no other level on the way; writes and
// the stop are turned by the kernel alone.
TEST_F(IoGpioSimOutputs, AnActiveLowLineIsRequestedAtItsSafeLevel) {
    driver_command = "SCADA_IO_LINES_COMMAND";
    ASSERT_TRUE(pull_lamp(true));
    start_outputs(on_chip(
        output_with("at_start: hold", "at_start: safe, active_low: true")));
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(lamp(), false);
    ASSERT_TRUE(pull_lamp(false));
    ASSERT_TRUE(writes_line(0));
    EXPECT_EQ(lamp(), true);
    ASSERT_TRUE(pull_lamp(true));
    EXPECT_TRUE(stops());
    EXPECT_EQ(done_to_lamp(driver().out()),
              (std::vector<std::string>{"request output", "set 0", "set 1",
                                        "close 0"}))
        << driver().out();
    expect_in_order(driver().out());
}

// The lamp's line with `active_low` turned on: a REPLACE (D-404), since its
// level means the opposite. The old output ends at its `on_shutdown` before
// its line is released, and the new one is requested by its `at_start`.
class IoGpioSimReplace : public IoGpioSimOutputs {
protected:
    // The tree serving the lamp, written off, under the tracer.
    void start_written_off() {
        driver_command = "SCADA_IO_LINES_COMMAND";
        ASSERT_TRUE(pull_lamp(false));
        start_outputs(on_chip(std::string(SIM_OUTPUT)));
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(writes_line(0));
    }

    [[nodiscard]] std::string turned() const {
        return on_chip(
            output_with("at_start: hold", "at_start: hold, active_low: true"));
    }

    static void expect_ended_then_requested(const std::string& out) {
        EXPECT_EQ(
            done_to_lamp(out),
            (std::vector<std::string>{"request as-is", "config out=0", "set 0",
                                      "set 1", "close 1", "request as-is",
                                      "config out=1", "set 1", "close 0"}))
            << out;
        expect_in_order(out);
    }
};

TEST_F(IoGpioSimReplace, AReloadEndsTheOldLineBeforeItRequestsItAgain) {
    start_written_off();
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, turned());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reload_applied());
    EXPECT_TRUE(stops());
    expect_ended_then_requested(driver().out());
}

TEST_F(IoGpioSimReplace, SoDoesAGenerationChange) {
    start_written_off();
    ASSERT_FALSE(HasFatalFailure());
    new_generation(turned());
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reads_now_once_open("d1.button"));
    EXPECT_TRUE(stops());
    expect_ended_then_requested(driver().out());
}

// Two lines that change channels at a reload: both are written safe and given
// up before either is requested again (D-404). A request made too early would
// be refused, and recorded as `busy`.
TEST_F(IoGpioSimReplace, LinesThatChangeChannelsAreGivenUpBeforeTheyAreTaken) {
    driver_command = "SCADA_IO_LINES_COMMAND";
    more_names = {"horn_cmd"};
    start_outputs(on_chip(two_channels(LAMP, HORN)),
                  {output_tags(), horn_tags()});
    ASSERT_FALSE(HasFatalFailure());
    add_active(2, ID_B, on_chip(two_channels(HORN, LAMP)));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(reload_applied());
    EXPECT_TRUE(stops());
    const std::vector<std::string> records = records_of(driver().out());
    expect_in_order(driver().out());
    expect_in_order(driver().out(), safe_when_on(HORN));
    EXPECT_EQ(
        taken_and_given_up(records, {LAMP, HORN}),
        (std::vector<std::string>{"request", "request", "close", "close",
                                  "request", "request", "close", "close"}))
        << driver().out();
}

// After a crash the kernel has released the line, and it is at its pull.
// The stop step takes it to its safe level and still holds it there when it
// lets it go (13.4). It does not touch the line of an `on_shutdown: hold`.
class IoGpioSimCrash : public IoGpioSimOutputs {
protected:
    // scada-io-safe under scada-trace-lines, to its end.
    [[nodiscard]] std::vector<std::string> step_done_to_lamp() {
        std::optional<ChildProcess> step = ChildProcess::start(command_words(
            "SCADA_IO_SAFE_LINES_COMMAND",
            {"--store", store().string(), "--runtime-dir",
             runtime_dir().string(), "--base-dir", base().string(),
             "--tagd-uid", std::to_string(::geteuid())}));
        if (!step.has_value()) {
            ADD_FAILURE() << "the stop step did not start";
            return {};
        }
        EXPECT_EQ(step->wait_for_exit(std::chrono::seconds(30)), EXIT_OK)
            << step->err();
        expect_in_order(step->out());
        return done_to_lamp(step->out());
    }
    // `yaml` served, the lamp written 0, and scada-io killed.
    void crash(const std::string& yaml) {
        ASSERT_TRUE(pull_lamp(false));
        start_outputs(on_chip(yaml));
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(writes_line(0));
        kill_driver();
        ASSERT_FALSE(HasFatalFailure());
    }
};

TEST_F(IoGpioSimCrash, TheStopStepTakesTheLineToItsSafeLevel) {
    crash(std::string(SIM_OUTPUT));
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(lamp(), false);
    EXPECT_EQ(step_done_to_lamp(),
              (std::vector<std::string>{"request as-is", "config out=0",
                                        "set 1", "close 1"}));
}

TEST_F(IoGpioSimCrash, TheStopStepDoesNotTouchTheLineOfAHold) {
    crash(output_with("on_shutdown: safe", "on_shutdown: hold"));
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(step_done_to_lamp(), std::vector<std::string>{});
}

// What the traced scan thread called, of scada-trace's output.
struct LineCalls {
    std::size_t threads = 0;
    std::size_t written = 0;  // ioctl calls that write the lines' values
    std::size_t read = 0;     // and those that read them
    std::string others;       // the request codes of any other ioctl
    std::vector<long> without_ioctls;
    std::string unread;  // the first line that is not a call's
};

void add_call(LineCalls& calls, long number, std::uint64_t request) {
    if (number != SYS_ioctl) {
        calls.without_ioctls.push_back(number);
    } else if (request == GPIO_V2_LINE_SET_VALUES_IOCTL) {
        ++calls.written;
    } else if (request == GPIO_V2_LINE_GET_VALUES_IOCTL) {
        ++calls.read;
    } else {
        calls.others += std::to_string(request) + " ";
    }
}

LineCalls line_calls(const std::string& out) {
    LineCalls calls;
    std::istringstream lines(out);
    for (std::string line; std::getline(lines, line);) {
        if (line == "thread") {
            ++calls.threads;
            continue;
        }
        std::istringstream words(line);
        long number = 0;
        int first = 0;
        std::uint64_t second = 0;
        if (!(words >> number >> first >> second)) {
            calls.unread = line;
            return calls;
        }
        add_call(calls, number, second);
    }
    return calls;
}

// One scan thread, whose ioctl calls read the lines or write them, a write
// for each of `orders`.
void expect_lines_read_and_written(const LineCalls& calls, std::size_t orders) {
    EXPECT_EQ(calls.unread, "");
    EXPECT_EQ(calls.threads, 1U);
    EXPECT_EQ(calls.others, "");
    EXPECT_GE(calls.read, orders);
    // Each order's, and the stop's `on_shutdown` where the scan made it.
    EXPECT_GE(calls.written, orders);
    EXPECT_LE(calls.written, orders + 1);
}

// The scan thread on gpio while it writes (13.3): between its first and its
// last sleep it makes no ioctl but the reads and the writes of the lines'
// values, one write for each order, beside the calls 13.3 has for every
// backend. The full request code is compared, which x86-64 and ARM64 share.
TEST_F(IoGpioSimOutputs, TheScanThreadReadsAndWritesLinesOnly) {
    constexpr std::size_t WRITES = 24;
    driver_command = "SCADA_IO_TRACED_COMMAND";
    start_outputs(on_chip(std::string(SIM_OUTPUT)));
    ASSERT_FALSE(HasFatalFailure());
    for (std::size_t each = 0; each < WRITES; ++each) {
        ASSERT_TRUE(writes_line(each % 2));
    }
    ASSERT_TRUE(reads_now("d1.button"));
    EXPECT_TRUE(stops());
    const LineCalls calls = line_calls(driver().out());
    expect_lines_read_and_written(calls, WRITES);
    ASSERT_FALSE(HasFailure()) << driver().out() << driver().err();
    expect_only_the_calls_of_13_3(calls.without_ioctls, WRITES + 1,
                                  WRITES + 1 + read_nows_to_open);
}
#endif  // SCADA_IO_TRACED

// scada-io on a board's GPIO chip off the platform bus (#107 slice 107-f3,
// D-407): gpio-sim's chips are platform devices, so only a real expander
// (I2C, SPI, USB) shows `auto` placing a chip on a helper thread. The
// board names its chip and one input line in the configure step's
// environment, SCADA_IO_OFF_PLATFORM_CHIP (the label) and
// SCADA_IO_OFF_PLATFORM_LINE (an offset or a line name). Its own CTest
// test, labelled `root` and `board`: without such a chip the program ends
// with status 77 before any test runs (D-294), and CTest reports it as not
// run with the reason; with SCADA_REQUIRE_OFF_PLATFORM_GPIO=1 that fails
// instead, as D-348's switch does for gpio-sim.
class IoGpioBoard : public ScanProcess {
protected:
    IoGpioBoard() {
        driver_command = "SCADA_IO_COMMAND";
        driver_heartbeat_ms = false;
    }

    // The board's chip label and line, from the environment; empty if not
    // set.
    static std::string setting(const char* name) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): read before any thread runs
        const char* const value = std::getenv(name);
        return value == nullptr ? std::string{} : std::string(value);
    }

    // Why the board's chip cannot be used, or empty; prints where it sits.
    static std::string unavailable() {
        const std::string label = setting("SCADA_IO_OFF_PLATFORM_CHIP");
        if (label.empty() || setting("SCADA_IO_OFF_PLATFORM_LINE").empty()) {
            return "no chip off the platform bus is named "
                   "(SCADA_IO_OFF_PLATFORM_CHIP, SCADA_IO_OFF_PLATFORM_LINE)";
        }
        const io::gpio::Kernel& kernel = io::gpio::system_kernel();
        if (kernel.support() != io::gpio::Support::OK) {
            return "the kernel has no GPIO character device";
        }
        std::vector<std::string> names;
        if (kernel.chips(names) != 0) {
            return "the GPIO chips could not be listed";
        }
        for (const std::string& name : names) {
            int chip = -1;
            if (kernel.open_chip(name, chip) != 0) {
                continue;
            }
            gpiochip_info info{};
            const int read = kernel.chip_info(chip, info);
            kernel.close(chip);
            if (read != 0 || std::string_view(std::data(info.label)) != label) {
                continue;
            }
            std::error_code error;
            std::cout << "gpio board chip " << label << ": " << name << " at "
                      << fs::canonical(fs::path("/sys/bus/gpio/devices") / name,
                                       error)
                             .string()
                      << "\n";
            const io::gpio::Bus bus = io::gpio::chip_bus("/sys", name);
            if (bus == io::gpio::Bus::PLATFORM ||
                bus == io::gpio::Bus::UNKNOWN) {
                std::string why = "the chip ";
                why.append(label).append(" (").append(name).append(
                    ") is not on a bus off the platform that can be read");
                return why;
            }
            return {};
        }
        return "no GPIO chip labelled " + label + " could be opened";
    }

    // The record's name of the board chip's bus (11.3 BUS; D-407).
    static std::string board_bus() {
        const io::gpio::Kernel& kernel = io::gpio::system_kernel();
        std::vector<std::string> names;
        (void)kernel.chips(names);
        for (const std::string& name : names) {
            int chip = -1;
            if (kernel.open_chip(name, chip) != 0) {
                continue;
            }
            gpiochip_info info{};
            const int read = kernel.chip_info(chip, info);
            kernel.close(chip);
            if (read != 0 || std::string_view(std::data(info.label)) !=
                                 setting("SCADA_IO_OFF_PLATFORM_CHIP")) {
                continue;
            }
            switch (io::gpio::chip_bus("/sys", name)) {
                case io::gpio::Bus::I2C:
                    return "i2c";
                case io::gpio::Bus::SPI:
                    return "spi";
                case io::gpio::Bus::USB:
                    return "usb";
                case io::gpio::Bus::OTHER:
                    return "other";
                default:
                    break;
            }
        }
        return "unknown";
    }

    static void SetUpTestSuite() {
        utsname about{};
        if (::uname(&about) == 0) {
            std::cout << "gpio board test kernel: " << std::data(about.release)
                      << " " << std::data(about.machine) << "\n";
        }
        const std::string why = unavailable();
        if (setting("SCADA_REQUIRE_OFF_PLATFORM_GPIO") == "1") {
            if (!why.empty()) {
                ADD_FAILURE() << why << " (SCADA_REQUIRE_OFF_PLATFORM_GPIO=1)";
            }
            return;
        }
        skip_program_if(!why.empty(), why);
    }

    void SetUp() override {
        ScanProcess::SetUp();
        // Without it scada-io opens no line (D-354).
        set_runtime_dir(temp_dir() / "run");
        ASSERT_TRUE(fs::create_directory(runtime_dir()));
    }

    // scada-io on channel c1 of the board's chip, `scan: auto`, with the
    // board's line as the input d1.button, or as the output d1.other,
    // against scada-tagd.
    bool start_io(bool output = false) {
        ChannelTags tags{
            .name = "c1", .tags = {"d1.button"}, .owner = "io.scan"};
        std::string points =
            gpio_input("button", setting("SCADA_IO_OFF_PLATFORM_LINE"));
        if (output) {
            tags = ChannelTags{.name = "c1",
                               .tags = {},
                               .owner = "io.scan",
                               .bool_tags = {"d1.other"},
                               .typed_tags = {{"other_cmd.failsafe", "int64"}}};
            points =
                "          - { name: other, access: rw, storage: volatile, "
                "address: { line: " +
                setting("SCADA_IO_OFF_PLATFORM_LINE") +
                ", direction: output, at_start: hold } }\n"
                "outputs:\n"
                "  - { name: other_cmd, area: a, safe_state: on, kind: "
                "single, target: d1.other, no_feedback: true, on_shutdown: "
                "hold }\n";
        }
        start_tagd({tags});
        const std::string yaml =
            "channels:\n"
            "  - protocol: io\n"
            "    file: drivers/io/c1.yaml\n"
            "    channel: { name: c1, backend: gpio, chip: " +
            setting("SCADA_IO_OFF_PLATFORM_CHIP") +
            ", reconnect: { min: 1s, max: 2s } }\n"
            "    devices:\n"
            "      - name: d1\n"
            "        points:\n" +
            points;
        add_active(1, ID_A, yaml);
        if (HasFatalFailure() || !launch()) {
            return false;
        }
        observe();
        return true;
    }

    ::testing::AssertionResult stops() {
        const std::optional<ChildEnding> ending = end_with(driver(), SIGTERM);
        if (!ending.has_value() || ending->by_signal ||
            ending->number != EXIT_OK) {
            return ::testing::AssertionFailure()
                   << "no clean stop: " << driver().err();
        }
        return ::testing::AssertionSuccess();
    }
};

// `scan: auto` on a chip off the platform bus: the channel is placed on a
// helper with its reason and the off-platform call bound (DI 13.1, 13.5;
// D-407), the helper runs, and the line's input reads GOOD through it.
TEST_F(IoGpioBoard, AnAutoChipOffThePlatformBusRunsOnAHelper) {
    ASSERT_TRUE(start_io());
    EXPECT_TRUE(reads_so("d1.button", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD;
    }));
    const std::string bound =
        "CALL_BOUND_NS=\"" +
        std::to_string(io::GPIO_OFF_PLATFORM_CALL_BOUND_NS) + "\"";
    const std::string bus = "BUS=\"" + board_bus() + "\"";
    EXPECT_TRUE(logs_record(
        driver(),
        {R"(MESSAGE_ID="io-channel-placement")", R"(CHANNEL="c1")",
         R"(PLACEMENT="helper")", R"(WHY="auto_off_platform")", bound, bus}));
    EXPECT_TRUE(
        logs_record(driver(), {R"(MESSAGE_ID="io-helper-started")",
                               R"(CHANNEL="c1")", R"(THREAD="io.h0")"}));
    EXPECT_TRUE(has_thread_named(driver().pid(), "io.h0"));
    EXPECT_TRUE(stops());
}

// The same chip with an output (D-411): the channel is refused at every
// open, before its line is requested, and recorded once; the process runs
// on and stops cleanly.
TEST_F(IoGpioBoard, AnOutputOnAnAutoChipOffThePlatformBusIsRefusedOnce) {
    constexpr std::string_view NOT_SERVED =
        R"(MESSAGE_ID="io-outputs-not-served")";
    ASSERT_TRUE(start_io(true));
    ASSERT_TRUE(logs_record(
        driver(), {NOT_SERVED, R"(CHANNEL="c1")", R"(OUTPUT="other_cmd")"}));
    // Past two retries: REFUSED (#675, D-416) is retried at the maximum
    // back-off, 2 s here, as ABSENT.
    const std::int64_t refused = scada::monotonic_ns();
    constexpr std::chrono::seconds RETRIES{5};
    while (scada::monotonic_ns() - refused <
           std::chrono::nanoseconds(RETRIES).count()) {
        std::this_thread::yield();
    }
    EXPECT_TRUE(stops());
    EXPECT_EQ(records_with(driver().err(), NOT_SERVED), 1U) << driver().err();
    EXPECT_EQ(records_with(driver().err(), R"(STATE="refused")"), 1U)
        << driver().err();
    EXPECT_FALSE(has_record(driver().err(), {R"(STATE="open")"}))
        << driver().err();
}
#endif  // SCADA_IT_GPIO_SIM

// scada-io against the kernel's IIO dummy driver (#107 slice 107-h2, D-403):
// a device of iio_dummy, made through configfs for each test. Its own CTest
// test, labelled `root` and `board`: where iio_dummy or configfs is missing,
// or not root, the program ends with status 77 before any test runs
// (D-294), and is reported as not run; with SCADA_REQUIRE_IIO_DUMMY=1 (the
// pipeline, which loads the module, D-403) that fails instead. It never
// loads a module or mounts anything. The dummy's inputs are fixed values
// the driver sets, so a value is checked against the device's own `_raw`.
// Whether `text` is one decimal integer and nothing else, into `integer`.
bool from_chars_whole(const std::string& text, std::int64_t& integer) {
    const std::span<const char> chars(text);
    const char* const end = std::to_address(chars.end());
    const std::from_chars_result read =
        std::from_chars(chars.data(), end, integer);
    return read.ec == std::errc{} && read.ptr == end;
}

class IoIioDummy : public ScanProcess {
protected:
    IoIioDummy() {
        driver_command = "SCADA_IO_COMMAND";
        driver_heartbeat_ms = false;
    }

    static void SetUpTestSuite() {
        utsname about{};
        if (::uname(&about) == 0) {
            std::cout << "iio_dummy test kernel: " << std::data(about.release)
                      << " " << std::data(about.machine) << "\n";
        }
        const std::string why = IioDummy::unavailable();
        // NOLINTNEXTLINE(concurrency-mt-unsafe): no thread runs yet
        const char* const required = std::getenv("SCADA_REQUIRE_IIO_DUMMY");
        if (required != nullptr && std::string_view(required) == "1") {
            if (!why.empty()) {
                ADD_FAILURE() << why << " (SCADA_REQUIRE_IIO_DUMMY=1)";
            }
            return;
        }
        skip_program_if(!why.empty(), why);
    }

    void SetUp() override {
        ScanProcess::SetUp();
        set_runtime_dir(temp_dir() / "run");
        ASSERT_TRUE(fs::create_directory(runtime_dir()));
        std::string why;
        std::optional<IioDummy> made = IioDummy::create(why);
        if (!made.has_value()) {
            FAIL() << why;
        }
        dummy_.emplace(std::move(*made));
    }

    void TearDown() override {
        ScanProcess::TearDown();
        // A device left behind fails the test (D-403): its directory stays
        // in configfs.
        if (dummy_.has_value()) {
            EXPECT_TRUE(dummy_->remove()) << "the iio_dummy device was left";
        }
        dummy_.reset();
    }

    // The device; only after a SetUp that made it.
    [[nodiscard]] IioDummy& dummy() {
        if (!dummy_.has_value()) {
            std::abort();
        }
        return *dummy_;
    }

    // scada-io on channel c1 of the dummy device, with `points` of device
    // d1, each a FLOAT64 tag named in `tags`, against scada-tagd.
    bool start_io(const std::vector<std::string>& tags,
                  std::string_view points) {
        std::vector<std::pair<std::string, std::string>> typed;
        typed.reserve(tags.size());
        for (const std::string& tag : tags) {
            typed.emplace_back("d1." + tag, "float64");
        }
        start_tagd({ChannelTags{.name = "c1",
                                .tags = {},
                                .owner = "io.scan",
                                .typed_tags = std::move(typed)}});
        const std::string yaml =
            "channels:\n"
            "  - protocol: io\n"
            "    file: drivers/io/c1.yaml\n"
            "    channel: { name: c1, backend: iio, device: " +
            dummy().name() +
            ", reconnect: { min: 1s, max: 2s } }\n"
            "    devices:\n"
            "      - name: d1\n"
            "        points:\n" +
            std::string(points);
        add_active(1, ID_A, yaml);
        if (HasFatalFailure() || !launch()) {
            return false;
        }
        observe();
        return true;
    }

    // `tag` reads, GOOD, the value of the dummy's `channel`, as the device
    // gives it now.
    ::testing::AssertionResult reads_raw(const std::string& tag,
                                         std::string_view channel) {
        const std::optional<std::string> text = dummy().raw(channel);
        std::int64_t integer = 0;
        const bool parsed =
            text.has_value() && from_chars_whole(*text, integer);
        if (!parsed) {
            return ::testing::AssertionFailure()
                   << "the dummy gives no integer for " << channel << "_raw";
        }
        const auto want = static_cast<double>(integer);
        return reads_so(tag, good_so([want](std::uint64_t value) {
                            return std::bit_cast<double>(value) == want;
                        }));
    }

    // SIGTERM ends scada-io with exit 0.
    ::testing::AssertionResult stops() {
        const std::optional<ChildEnding> ending = end_with(driver(), SIGTERM);
        if (!ending.has_value() || ending->by_signal ||
            ending->number != EXIT_OK) {
            return ::testing::AssertionFailure()
                   << "no clean stop: " << driver().err();
        }
        return ::testing::AssertionSuccess();
    }

    // The record of the channel's failed open, with `reason` in it.
    ::testing::AssertionResult not_opened(const std::string& reason) {
        if (driver().wait_for_error(
                [&reason](std::string_view err) {
                    return has_record(err,
                                      {"io-iio-channel-not-opened", reason});
                },
                WAIT_LIMIT)) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << "no io-iio-channel-not-opened with " << reason << ": "
               << driver().err();
    }

private:
    std::optional<IioDummy> dummy_;
};

// A FLOAT64 input point `name` on IIO channel `channel`.
std::string iio_input(std::string_view name, std::string_view channel) {
    return "          - { name: " + std::string(name) +
           ", value_type: float64, address: { channel: " +
           std::string(channel) + " } }\n";
}

// A single-ended and a differential channel of the dummy reach their tags
// GOOD, each the integer its `_raw` gives, through a helper thread with the
// backend's fixed bound of 1 s (DI 13.1; D-403).
TEST_F(IoIioDummy, TheInputsOfADummyDeviceReachTheirTags) {
    ASSERT_TRUE(start_io({"single", "difference"},
                         iio_input("single", "in_voltage0") +
                             iio_input("difference", "in_voltage1-voltage2")));
    EXPECT_TRUE(reads_raw("d1.single", "in_voltage0"));
    EXPECT_TRUE(reads_raw("d1.difference", "in_voltage1-voltage2"));
    EXPECT_TRUE(logs_record(
        driver(), {R"(MESSAGE_ID="io-channel-placement")", R"(CHANNEL="c1")",
                   R"(PLACEMENT="helper")", R"(WHY="iio")",
                   R"(CALL_BOUND_NS="1000000000")"}));
    EXPECT_TRUE(stops());
}

// An analog input's clamp on the dummy (CS B.2; DI 5.1 step 4, D-412): an
// upper bound 1 below the integer its `_raw` gives is the tag's value,
// UNCERTAIN with OUT_OF_RANGE.
TEST_F(IoIioDummy, AClampBelowTheDummysValueReadsTheBound) {
    std::int64_t raw = 0;
    const std::optional<std::string> text = dummy().raw("in_voltage0");
    ASSERT_TRUE(text.has_value() && from_chars_whole(*text, raw))
        << "the dummy gives no integer for in_voltage0_raw";
    const std::int64_t high = raw - 1;
    constexpr std::int64_t SPAN = 10;
    ASSERT_TRUE(
        start_io({"single"},
                 "          - { name: single, value_type: float64, address: "
                 "{ channel: in_voltage0, clamp: [" +
                     std::to_string(high - SPAN) + ", " + std::to_string(high) +
                     "] } }\n"));
    const auto bound = static_cast<double>(high);
    EXPECT_TRUE(reads_so("d1.single", [bound](const scada_value& value) {
        return value.quality == SCADA_QUALITY_UNCERTAIN &&
               (value.quality_flags & SCADA_FLAG_OUT_OF_RANGE) != 0 &&
               std::bit_cast<double>(value.value) == bound;
    }));
    EXPECT_TRUE(stops());
}

// A device not on the unit at the start: the channel is ABSENT, with its
// record, and is opened and read when the device appears, without a
// restart (DI 13.5: an ABSENT open is retried at the maximum back-off).
TEST_F(IoIioDummy, ADeviceThatAppearsLaterIsFoundWithoutARestart) {
    ASSERT_TRUE(dummy().unplug());
    ASSERT_TRUE(start_io({"single"}, iio_input("single", "in_voltage0")));
    // The record's REASON escapes the quotes around the name (11.3).
    ASSERT_TRUE(
        not_opened(R"(no IIO device named \")" + dummy().name() + R"(\")"));
    ASSERT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="absent")"));
    ASSERT_TRUE(dummy().plug());
    EXPECT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="open")"));
    EXPECT_TRUE(reads_raw("d1.single", "in_voltage0"));
    EXPECT_TRUE(stops());
}

// A channel the device does not have is ABSENT, naming its point.
TEST_F(IoIioDummy, AChannelNotOnTheDeviceIsAbsent) {
    ASSERT_TRUE(start_io({"missing"}, iio_input("missing", "in_voltage9")));
    EXPECT_TRUE(not_opened("no channel in_voltage9 on the IIO device"));
    EXPECT_TRUE(has_record(
        driver().err(), {"io-iio-channel-not-opened", R"(POINTS="missing")"}))
        << driver().err();
    EXPECT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="absent")"));
    EXPECT_TRUE(stops());
}

// A channel the device gives only processed (`in_steps_input`) is FAILED,
// as the SCADA reviewer ruled (Q2 of the 107-h1 plan, D-403).
TEST_F(IoIioDummy, AProcessedOnlyChannelIsFailed) {
    ASSERT_TRUE(start_io({"steps"}, iio_input("steps", "in_steps")));
    EXPECT_TRUE(not_opened(
        "channel in_steps has no `_raw` (only `_input`); not supported"));
    EXPECT_TRUE(logs(driver(), R"(CHANNEL="c1" STATE="failed")"));
    EXPECT_TRUE(stops());
}

// The device removed under the running backend: the held descriptors answer
// ENODEV, and the points go BAD within the wait, with scada-io neither
// crashing nor wedged, so it stops cleanly. What follows (the channel ended,
// ABSENT, and read again when the device is back, as IoGpioSim's unplug
// test has it) is 107-f2's: on a helper GONE is a failed call until then
// (DI 13.5), so this test asserts only what holds either way, and 107-f2
// extends it (D-403).
TEST_F(IoIioDummy, ADeviceRemovedMakesItsPointsBadAndTheProcessStops) {
    ASSERT_TRUE(start_io({"single"}, iio_input("single", "in_voltage0")));
    ASSERT_TRUE(reads_raw("d1.single", "in_voltage0"));
    ASSERT_TRUE(dummy().unplug());
    EXPECT_TRUE(reads_so("d1.single", [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD;
    }));
    EXPECT_TRUE(stops());
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

}  // namespace
}  // namespace scada::test::driver_it
