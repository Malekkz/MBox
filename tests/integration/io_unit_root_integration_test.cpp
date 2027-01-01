// scada-io under systemd, in its installed unit (#107, slice 107-e2c;
// D-417). The rendered unit and drop-ins of the staged install tree go into
// /run/systemd/system/ under a name of the run's own, with one test drop-in
// that runs them as nobody (65534) on a store, a tag database and a
// simulator of the test's. This proves the chain of systemd and the stop
// step on the simulator: the start, an orderly stop, a kill -9 and its
// restart, and a first configuration over the descriptor limit. Real lines
// are the gpio-sim tests' and the board's (#41).
//
// It must run as root (label `root`, `sudo ctest --preset root`) with
// systemd as the service manager. Without systemd the program ends with
// status 77, reported as skipped (D-348's rule), unless
// SCADA_REQUIRE_SYSTEMD=1, which the pipeline's hosted runners set: there it
// fails.
//
// Why /dev/shm: the unit's PrivateTmp=yes gives it a /tmp of its own, and
// ProtectSystem=strict leaves /dev writable, so the test's directory on
// /dev/shm is the same for the test and for the unit, and the test drop-in
// weakens none of the unit's sandboxing.

#include "compile_fixture.h"
#include "driver_fixture.h"
#include "tagd_fixture.h"

#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/test/child_process.h"
#include "scada/test/skip.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace scada::test::driver_it;
using scada::test::ChildProcess;

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers): the test data

// nobody, by number (the ruling on e2c): the unit's user and group, and
// scada-tagd's.
constexpr uid_t NOBODY = 65534;
constexpr gid_t NOBODY_GROUP = 65534;
constexpr mode_t TRAVERSABLE = 0711;
constexpr mode_t TAGD_DIRECTORY_MODE = 02750;
constexpr mode_t RUNNABLE = 0755;
constexpr mode_t SHARED_FILE = 0660;
// The unit's stop window (stop.conf, TimeoutStopSec=20s) and the margin a
// measured stop keeps below it (the ruling on e2c).
constexpr std::chrono::seconds STOP_WINDOW{20};
constexpr std::chrono::seconds STOP_MARGIN{5};
// The limits of the rendered unit (cmake/ScadaUnitLimits.cmake, D-414).
constexpr std::string_view MEMLOCK_BYTES = "301989888";
constexpr std::string_view NOFILE_LIMIT = "65536";
constexpr std::string_view RTPRIO_LIMIT = "98";
// SIM_TREE's descriptor estimate (scada/io/files_estimate.h): 28 fixed, the
// simulator's state, and for its one command source 17 queue files, 4 of
// the command thread and one link; and one below it, a limit that lets the
// load read the store but refuses the configuration. A far lower limit
// (20) fails the load's own opens instead, which a load retries (the
// pipeline's second run).
constexpr int SIM_TREE_ESTIMATE = 51;
constexpr int SHORT_NOFILE = SIM_TREE_ESTIMATE - 1;
// How long a unit's state may take to change, and how often it is read.
constexpr std::chrono::seconds UNIT_WAIT{40};
constexpr std::chrono::milliseconds POLL{50};
constexpr std::chrono::seconds TOOL_WAIT{20};
constexpr std::int64_t NS_PER_US = 1000;
// systemd's catalog ids of a unit's stop job begun and done (sd-messages.h,
// SD_MESSAGE_UNIT_STOPPING and SD_MESSAGE_UNIT_STOPPED).
constexpr std::string_view UNIT_STOPPING = "de5b426a63be47a7b6ac3eaac82e2f6f";
constexpr std::string_view UNIT_STOPPED = "9d1aaa27d60140bd96365438aad20286";
// The journal fields the test reads (journal(); the pipeline's third run).
constexpr std::string_view JOURNAL_FIELDS =
    "SYSLOG_IDENTIFIER,MESSAGE,MESSAGE_ID,CHANNEL,SOURCE,EXIT_CODE,EXIT_STATUS,"
    "FIRST,LIMIT,ESTIMATE,REASON,CASE";
constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t SOME_TIME_MS = 1'700'000'000'000;
constexpr std::string_view CONFIG_ID =
    "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";

// Channel c1 of the simulator: an input on line 3; `other` on line 4, whose
// output goes safe (on) at a stop; `horn` on line 5, whose output holds.
// Both are requested as they are at a start (`at_start: hold`), so a start
// writes neither.
constexpr std::string_view LINE_SAFE = "4";
constexpr std::string_view LINE_HOLD = "5";
constexpr std::string_view SIM_TREE =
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
    "          - { name: horn, access: rw, storage: volatile, address: { "
    "line: 5, direction: output, at_start: hold } }\n"
    "outputs:\n"
    "  - { name: other_cmd, area: a, safe_state: on, kind: single, target: "
    "d1.other, no_feedback: true, on_shutdown: safe }\n"
    "  - { name: horn_cmd, area: a, safe_state: hold, kind: single, target: "
    "d1.horn, no_feedback: true, on_shutdown: hold }\n";

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

// `text` as a number; nullopt if it is not one whole.
std::optional<std::int64_t> number_of(std::string_view text) {
    std::int64_t value = 0;
    const auto result =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc() || result.ptr != text.data() + text.size() ||
        text.empty()) {
        return std::nullopt;
    }
    return value;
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

// A run's own name part: the test's pid and 32 random bits.
std::string run_id() {
    std::random_device device;
    std::ostringstream name;
    name << ::getpid() << '-' << std::hex << device();
    return name.str();
}

// One attempt in the simulator's ring: `N write|safe KEY VALUE
// applied|refused WRITER TIME_NS`.
struct RingEntry {
    std::string call;
    std::string key;
    std::string value;
    std::string result;
    std::string writer;
    std::int64_t time_ns = 0;
};

std::vector<RingEntry> ring_of(const std::string& report) {
    std::vector<RingEntry> entries;
    std::istringstream lines(report);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string number;
        RingEntry entry;
        std::string time;
        words >> number >> entry.call >> entry.key >> entry.value >>
            entry.result >> entry.writer >> time;
        const std::optional<std::int64_t> stamp = number_of(time);
        if (stamp.has_value()) {
            entry.time_ns = *stamp;
            entries.push_back(std::move(entry));
        }
    }
    return entries;
}

// The result of a command: its exit status (nullopt if it did not start or
// end in time) and its output.
struct Ran {
    std::optional<int> status;
    std::string out;
    std::string err;
};

Ran run(const std::vector<std::string>& command,
        std::chrono::seconds limit = TOOL_WAIT) {
    std::optional<ChildProcess> child = ChildProcess::start(command);
    if (!child.has_value()) {
        return {};
    }
    Ran ran;
    ran.status = child->wait_for_exit(limit);
    ran.out = child->out();
    ran.err = child->err();
    return ran;
}

// What the test drop-in names.
struct DropIn {
    std::string runtime;  // RuntimeDirectory=, under /run
    std::string state;    // the simulator's state
    std::string process;  // scada-io
    std::string safe;     // scada-io-safe
    std::string store;    // --store
    std::string base;     // --base-dir
    std::string retain;   // --retain-dir
};

// The test drop-in `zz-test.conf`, sorted after the unit's own. Each list
// setting it changes is reset with an empty line first (the ruling on
// e2c), so nothing of the installed value is left: the unit's own
// /run/scada-io is never made, and no group the host lacks is asked for.
// `extra` is appended as it is.
std::string test_drop_in(const DropIn& paths, std::string_view extra) {
    const std::string runtime = "/run/" + paths.runtime;
    std::ostringstream text;
    text << "# #107 107-e2c (D-417): the installed unit as nobody on the\n"
            "# test's store, tag database and simulator.\n"
            "[Service]\n"
            "User=65534\n"
            "Group=65534\n"
            "SupplementaryGroups=\n"
            "RuntimeDirectory=\n"
            "RuntimeDirectory="
         << paths.runtime << "\n"
         << "Environment=SCADA_IO_SIM_STATE=" << paths.state << "\n"
         << "ExecStart=\n"
            "ExecStart="
         << paths.process << " --store " << paths.store << " --base-dir "
         << paths.base << " --retain-dir " << paths.retain << " --tagd-uid "
         << NOBODY << " --runtime-dir " << runtime << "\n"
         << "ExecStopPost=\n"
            "ExecStopPost="
         << paths.safe << " --store " << paths.store << " --base-dir "
         << paths.base << " --retain-dir " << paths.retain << " --tagd-uid "
         << NOBODY << " --runtime-dir " << runtime << "\n"
         << extra;
    return text.str();
}

// The whole of `path`; empty if it cannot be read.
std::string text_of(const fs::path& path) {
    const std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

// How many times `needle` is in `text`.
std::size_t count_of(std::string_view text, std::string_view needle) {
    std::size_t count = 0;
    for (std::size_t found = text.find(needle); found != std::string::npos;
         found = text.find(needle, found + 1)) {
        ++count;
    }
    return count;
}

// In `text`, the line `KEY` with nothing after it (the reset), then one
// line `KEY` with a value after it, and no other.
::testing::AssertionResult reset_then_set_once(std::string_view text,
                                               std::string_view key) {
    const std::string line = "\n" + std::string(key);
    const std::size_t reset = text.find(line + "\n");
    if (reset == std::string::npos) {
        return ::testing::AssertionFailure() << key << " is not reset";
    }
    const std::size_t set = text.find(line, reset + 1);
    if (set == std::string::npos || text[set + line.size()] == '\n') {
        return ::testing::AssertionFailure() << key << " is not set after it";
    }
    if (count_of(text, line) != 2) {
        return ::testing::AssertionFailure() << key << " is set twice";
    }
    return ::testing::AssertionSuccess();
}

std::string sample_drop_in() {
    return test_drop_in(DropIn{.runtime = "scada-io-e2c-1",
                               .state = "/dev/shm/t/io-sim-state",
                               .process = "/dev/shm/t/bin/scada-io",
                               .safe = "/dev/shm/t/bin/scada-io-safe",
                               .store = "/dev/shm/t/store",
                               .base = "/dev/shm/t/base",
                               .retain = "/dev/shm/t/retain"},
                        {});
}

// The drop-in resets every list setting before it sets it, and sets each
// once: tests of its text, that run without root or systemd.
TEST(IoUnitDropIn, ResetsEachListSettingBeforeItSetsIt) {
    const std::string text = sample_drop_in();
    EXPECT_TRUE(reset_then_set_once(text, "RuntimeDirectory=")) << text;
    EXPECT_TRUE(reset_then_set_once(text, "ExecStart=")) << text;
    EXPECT_TRUE(reset_then_set_once(text, "ExecStopPost=")) << text;
    EXPECT_TRUE(has(text, "\nSupplementaryGroups=\n")) << text;
}

TEST(IoUnitDropIn, RunsAsNobodyInTheRunsOwnDirectories) {
    const std::string text = sample_drop_in();
    EXPECT_TRUE(has(text, "\nUser=65534\nGroup=65534\n")) << text;
    EXPECT_TRUE(has(text, "RuntimeDirectory=scada-io-e2c-1\n")) << text;
    // Both the process and the stop step on the run's own directory.
    EXPECT_EQ(count_of(text, "--runtime-dir /run/scada-io-e2c-1\n"), 2U)
        << text;
    // Both on the test's tag database: the stop step looks at the current
    // generation when nothing was served (the pipeline's fourth run found
    // it on the platform's default, refused with SCADA_E_PERMISSION).
    EXPECT_EQ(count_of(text,
                       " --base-dir /dev/shm/t/base --retain-dir "
                       "/dev/shm/t/retain --tagd-uid 65534 "),
              2U)
        << text;
    EXPECT_FALSE(has(text, "/run/scada-io ")) << text;
    EXPECT_FALSE(has(text, "/var/lib/scada")) << text;
}

class IoUnit : public DriverProcess {
public:
    static void SetUpTestSuite() {
        const bool systemd = fs::is_directory("/run/systemd/system");
        const std::string why =
            systemd ? std::string()
                    : "systemd is not the service manager here "
                      "(/run/systemd/system is missing): this test runs "
                      "scada-io in its installed unit";
        // NOLINTNEXTLINE(concurrency-mt-unsafe): no thread runs yet
        const char* const required = std::getenv("SCADA_REQUIRE_SYSTEMD");
        if (required != nullptr && std::string_view(required) == "1") {
            if (!why.empty()) {
                ADD_FAILURE() << why << " (SCADA_REQUIRE_SYSTEMD=1)";
                return;
            }
        } else {
            scada::test::skip_program_if(!why.empty(), why);
        }
        // Staged whether or not systemd was required: the pipeline requires
        // it, and its first run found the tree left unstaged.
        if (why.empty()) {
            stage_tree();
        }
    }

    static void TearDownTestSuite() { stage().reset(); }

protected:
    // The install tree of this build, staged once for the suite with
    // `cmake --install`: the real rendered unit and drop-ins (the systems
    // review's condition). In a directory of the suite's own, not the
    // install tests' staged tree, so that this root test leaves nothing of
    // root's there; the install manifest it writes into the build tree is
    // given back to the build tree's owner.
    static std::optional<scada::test::TempDirectory>& stage() {
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): the suite's one staged tree
        static std::optional<scada::test::TempDirectory> tree;
        return tree;
    }
    static fs::path unit_directory() {
        const std::optional<scada::test::TempDirectory>& tree = stage();
        if (!tree.has_value()) {
            return {};
        }
        return tree->path() / "usr/lib/systemd/system";
    }

    static void stage_tree() {
        // NOLINTBEGIN(concurrency-mt-unsafe): no thread runs yet
        const char* const cmake = std::getenv("SCADA_CMAKE_COMMAND");
        const char* const build = std::getenv("SCADA_BUILD_DIR");
        // NOLINTEND(concurrency-mt-unsafe)
        ASSERT_NE(cmake, nullptr) << "SCADA_CMAKE_COMMAND is not set";
        ASSERT_NE(build, nullptr) << "SCADA_BUILD_DIR is not set";
        std::optional<scada::test::TempDirectory> made =
            scada::test::TempDirectory::create("scada-io-unit-stage-");
        if (!made.has_value()) {
            FAIL() << "no directory for the staged tree";
        }
        const std::string prefix = made->path().string();
        stage().emplace(std::move(*made));
        const Ran installed =
            run({cmake, "--install", build, "--prefix", prefix}, UNIT_WAIT);
        struct stat owner {};
        const fs::path manifest = fs::path(build) / "install_manifest.txt";
        if (::stat(build, &owner) == 0 && fs::exists(manifest)) {
            EXPECT_EQ(::chown(manifest.c_str(), owner.st_uid, owner.st_gid), 0)
                << manifest;
        }
        ASSERT_EQ(installed.status, 0) << installed.err;
    }

    IoUnit() {
        process_name = "io";
        driver_command = "SCADA_IO_COMMAND";
        driver_heartbeat_ms = false;
        // The unit's /tmp is its own (PrivateTmp=yes); /dev/shm is shared.
        on_tmpfs = true;
    }

    void SetUp() override {
        ASSERT_FALSE(HasFailure()) << "no systemd";
        ASSERT_EQ(::geteuid(), 0U)
            << "this test installs a unit and runs it as nobody and must "
               "run as root: sudo ctest --preset root";
        DriverProcess::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        runtime_ = "scada-io-e2c-" + run_id();
        unit_ = runtime_ + ".service";
        ASSERT_TRUE(prepared());
    }

    void TearDown() override {
        remove_unit();
        DriverProcess::TearDown();
    }

    // Version 1 of SIM_TREE active in the store, scada-tagd (as nobody) on
    // its tag set, and the unit installed with `extra` in its test drop-in:
    // everything but the start.
    void prepare(std::string_view extra = {}) {
        with_requester({.sources = {"cmd"},
                        .tags = {{"other_cmd.mode", "int64"},
                                 {"horn_cmd.mode", "int64"}}});
        start_tagd(
            {ChannelTags{.name = "c1",
                         .tags = {"d1.button"},
                         .owner = "io.scan",
                         .bool_tags = {"d1.other", "d1.horn"},
                         .typed_tags = {{"other_cmd.failsafe", "int64"},
                                        {"horn_cmd.failsafe", "int64"}}}});
        ASSERT_FALSE(HasFatalFailure());
        write_version();
        ASSERT_FALSE(HasFatalFailure());
        install_unit(extra);
        ASSERT_FALSE(HasFatalFailure());
    }

    // `systemctl ARGS...`, exit 0.
    static ::testing::AssertionResult systemctl(std::vector<std::string> args) {
        args.insert(args.begin(), "systemctl");
        const Ran ran = run(args, UNIT_WAIT);
        if (ran.status != 0) {
            return ::testing::AssertionFailure()
                   << "systemctl " << args[1] << " failed: " << ran.err;
        }
        return ::testing::AssertionSuccess();
    }

    // The unit's property `name`, as `systemctl show` gives it.
    std::string property(std::string_view name) {
        const Ran ran = run(
            {"systemctl", "show", "--value", "-p", std::string(name), unit_});
        std::string value = ran.out;
        while (!value.empty() && value.back() == '\n') {
            value.pop_back();
        }
        return value;
    }

    // A *Monotonic property in ns; 0 if unset.
    std::int64_t stamp_ns(std::string_view name) {
        return number_of(property(name)).value_or(0) * NS_PER_US;
    }

    // Waits, bounded, until `holds()`.
    template <typename Condition>
    static bool until(Condition holds, std::chrono::seconds limit = UNIT_WAIT) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!holds()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(POLL);
        }
        return true;
    }

    // Waits until ActiveState is `state`.
    ::testing::AssertionResult reaches(std::string_view state) {
        if (until([&] { return property("ActiveState") == state; })) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << unit_ << " is " << property("ActiveState") << ", not "
               << state << "\n"
               << journal();
    }

    // The unit's journal, systemd's own lines included, in export form.
    // Only the fields the test reads, besides the journal's own `__` ones:
    // a binary field such as _SELINUX_CONTEXT carries a length whose bytes
    // can hold a newline, which would split an entry where the test looks
    // for the blank line between two (the pipeline's third run).
    std::string journal() {
        return run({"journalctl", "--no-pager", "-o", "export",
                    "--output-fields=" + std::string(JOURNAL_FIELDS), "-u",
                    unit_})
            .out;
    }

    // What the stop step logged, one record a line, to say why it did
    // what it did.
    std::string step_records() {
        std::istringstream all(journal());
        std::string line;
        std::string out;
        bool step = false;
        std::string record;
        while (std::getline(all, line)) {
            if (line.empty()) {
                if (step) {
                    out += record;
                    out += '\n';
                }
                step = false;
                record.clear();
            } else if (line == "SYSLOG_IDENTIFIER=scada-io-safe") {
                step = true;
            } else if (!line.starts_with("__")) {
                record += line;
                record += "  ";
            }
        }
        return out;
    }

    // Waits until the journal has an entry with every one of `fields`
    // (`NAME=value`); returns that entry, empty if none came.
    std::string journal_entry(const std::vector<std::string>& fields) {
        std::string found;
        until([&] {
            const std::string all = journal();
            std::size_t begin = 0;
            while (begin < all.size()) {
                std::size_t end = all.find("\n\n", begin);
                if (end == std::string::npos) {
                    end = all.size();
                }
                const std::string entry = all.substr(begin, end - begin);
                const std::string lines = "\n" + entry + "\n";
                const bool every = std::all_of(fields.begin(), fields.end(),
                                               [&](const std::string& field) {
                                                   std::string line = "\n";
                                                   line += field;
                                                   line += '\n';
                                                   return lines.find(line) !=
                                                          std::string::npos;
                                               });
                if (every) {
                    found = entry;
                    return true;
                }
                begin = end + 2;
            }
            return false;
        });
        return found;
    }

    // An entry's __MONOTONIC_TIMESTAMP in ns.
    static std::int64_t monotonic_of(const std::string& entry) {
        constexpr std::string_view KEY = "__MONOTONIC_TIMESTAMP=";
        const std::size_t key = entry.find(KEY);
        if (key == std::string::npos) {
            return 0;
        }
        const std::size_t begin = key + KEY.size();
        const std::size_t end = entry.find('\n', begin);
        return number_of(std::string_view(entry).substr(begin, end - begin))
                   .value_or(0) *
               NS_PER_US;
    }

    // scada-io-sim on the state with `words`.
    Ran sim(std::vector<std::string> words) {
        std::vector<std::string> command = scada::test::tagd::command_from(
            "SCADA_IO_SIM_COMMAND", {"--state", state_.string()});
        command.insert(command.end(), words.begin(), words.end());
        return run(command);
    }
    std::vector<RingEntry> ring() { return ring_of(sim({"report", "c1"}).out); }
    // The level of `line` now: 0, 1 or unset.
    std::string level(std::string_view line) {
        std::istringstream lines(sim({"levels", "c1"}).out);
        std::string key;
        std::string value;
        while (lines >> key >> value) {
            if (key == line) {
                return value;
            }
        }
        return {};
    }

    // The soft and hard limit `name` in /proc/<pid>/limits, as "soft hard".
    static std::string limit_of(const std::string& pid, std::string_view name) {
        std::ifstream limits("/proc/" + pid + "/limits");
        std::string line;
        while (std::getline(limits, line)) {
            if (line.starts_with(name)) {
                std::istringstream rest(line.substr(name.size()));
                std::string soft;
                std::string hard;
                rest >> soft >> hard;
                soft += ' ';
                soft += hard;
                return soft;
            }
        }
        return {};
    }

    // Started, active, and its channel open.
    ::testing::AssertionResult started() {
        if (const ::testing::AssertionResult ran = systemctl({"start", unit_});
            !ran) {
            return ran;
        }
        if (const ::testing::AssertionResult active = reaches("active");
            !active) {
            return active;
        }
        if (journal_entry({"MESSAGE_ID=io-channel-open", "CHANNEL=c1"})
                .empty()) {
            return ::testing::AssertionFailure() << "no io-channel-open\n"
                                                 << journal();
        }
        return ::testing::AssertionSuccess();
    }

    // The held output's line never written (`levels` reads `unset` until a
    // write); the safe output's line at `safe`, `unset` before any write.
    ::testing::AssertionResult lines_are(std::string_view safe) {
        for (const RingEntry& entry : ring()) {
            if (entry.key == LINE_HOLD) {
                return ::testing::AssertionFailure()
                       << "the held output was written: " << entry.call << " "
                       << entry.value << " by " << entry.writer;
            }
        }
        if (level(LINE_HOLD) != "unset" || level(LINE_SAFE) != safe) {
            return ::testing::AssertionFailure()
                   << "levels: " << sim({"levels", "c1"}).out;
        }
        return ::testing::AssertionSuccess();
    }

    // The soft and hard limit `name` of the main process are `value`.
    ::testing::AssertionResult limited(std::string_view name,
                                       std::string_view value) {
        std::string both(value);
        both += ' ';
        both += value;
        const std::string found = limit_of(property("MainPID"), name);
        if (found != both) {
            return ::testing::AssertionFailure()
                   << name << ": " << found << ", not " << both;
        }
        return ::testing::AssertionSuccess();
    }

    // Restarted once, active, under another main process than `killed`,
    // whose channel is open again (the second io-channel-open).
    ::testing::AssertionResult restarted_after(const std::string& killed) {
        const bool again = until([&] {
            return property("NRestarts") == "1" &&
                   property("ActiveState") == "active" &&
                   property("MainPID") != killed &&
                   count_of(journal(), "\nMESSAGE_ID=io-channel-open\n") >= 2;
        });
        if (!again) {
            return ::testing::AssertionFailure()
                   << "not restarted: NRestarts " << property("NRestarts")
                   << "\n"
                   << journal();
        }
        return ::testing::AssertionSuccess();
    }

    // Every write of the stop step after `exit_ns` and before `start_ns`,
    // the safe value among them; no write of scada-io after `exit_ns`.
    // Prints the stop step's last write after the exit and the restart's
    // delay (case 5).
    ::testing::AssertionResult step_between(std::int64_t exit_ns,
                                            std::int64_t start_ns) {
        std::int64_t last_ns = exit_ns;
        bool safe = false;
        for (const RingEntry& entry : ring()) {
            const bool step = entry.writer == "scada-io-safe";
            if (step &&
                (entry.time_ns <= exit_ns || entry.time_ns >= start_ns)) {
                return ::testing::AssertionFailure()
                       << "the stop step wrote outside its window: "
                       << entry.time_ns;
            }
            if (!step && entry.time_ns >= exit_ns) {
                return ::testing::AssertionFailure()
                       << "scada-io wrote after the kill: " << entry.call << " "
                       << entry.key;
            }
            last_ns = step ? std::max(last_ns, entry.time_ns) : last_ns;
            safe = safe || (step && entry.key == LINE_SAFE &&
                            entry.value == "1" && entry.result == "applied");
        }
        std::cout << "e2c kill: stop_post_last_write_ms="
                  << (last_ns - exit_ns) / NS_PER_MS
                  << " restart_after_ms=" << (start_ns - exit_ns) / NS_PER_MS
                  << '\n';
        if (!safe) {
            return ::testing::AssertionFailure()
                   << "no safe value written: " << sim({"report", "c1"}).out;
        }
        return ::testing::AssertionSuccess();
    }

    // The stop step's writes of the safe output's line.
    std::size_t step_writes() {
        const std::vector<RingEntry> entries = ring();
        return static_cast<std::size_t>(std::count_if(
            entries.begin(), entries.end(), [](const RingEntry& entry) {
                return entry.writer == "scada-io-safe" &&
                       entry.key == LINE_SAFE;
            }));
    }

    [[nodiscard]] const std::string& unit() const { return unit_; }
    [[nodiscard]] fs::path runtime_path() const {
        return fs::path("/run") / runtime_;
    }

private:
    // The test's directory traversable, nobody's directories, the copies of
    // the programs and the simulator's state.
    ::testing::AssertionResult prepared() {
        if (::chmod(temp_dir().c_str(), TRAVERSABLE) != 0) {
            return ::testing::AssertionFailure() << temp_dir();
        }
        if (const ::testing::AssertionResult made = users_directories();
            !made) {
            return made;
        }
        if (const ::testing::AssertionResult copied = copy_programs();
            !copied) {
            return copied;
        }
        return make_sim_state();
    }

    // The base and retain directories nobody's, as the platform gives
    // scada-tagd's; the test's directory traversable.
    ::testing::AssertionResult users_directories() {
        for (const fs::path& dir :
             {base(),
              fs::path(scada::test::tagd::retain_dir_for(base().string()))}) {
            std::error_code ignored;
            fs::create_directories(dir, ignored);
            if (::chown(dir.c_str(), NOBODY, NOBODY_GROUP) != 0 ||
                ::chmod(dir.c_str(), TAGD_DIRECTORY_MODE) != 0) {
                return ::testing::AssertionFailure() << dir;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // nobody may not reach the build tree: copies of the programs in the
    // test's directory; scada-tagd runs as nobody as a plain child
    // (scada-test-as-user, with its parent-death signal), not as a unit.
    ::testing::AssertionResult copy_programs() {
        bin_ = temp_dir() / "bin";
        fs::create_directory(bin_);
        if (::chmod(bin_.c_str(), RUNNABLE) != 0) {
            return ::testing::AssertionFailure() << bin_;
        }
        std::optional<std::vector<std::string>> tagd =
            scada::test::tagd::with_copies_in(
                bin_, scada::test::tagd::command_from(
                          "SCADA_TAGD_AS_USER_COMMAND", {}));
        if (!tagd.has_value()) {
            return ::testing::AssertionFailure() << "scada-tagd in " << bin_;
        }
        std::optional<std::string> process = copied("SCADA_IO_COMMAND");
        std::optional<std::string> safe = copied("SCADA_IO_SAFE_COMMAND");
        if (!process.has_value() || !safe.has_value()) {
            return ::testing::AssertionFailure() << "scada-io in " << bin_;
        }
        io_program_ = std::move(*process);
        safe_program_ = std::move(*safe);
        run_tagd_as(NOBODY, std::move(*tagd));
        // The tag set names nobody as process io's user; the unit, not the
        // fixture, starts it.
        run_driver_as(NOBODY, NOBODY_GROUP, {}, {});
        return ::testing::AssertionSuccess();
    }

    // The copy in bin_ of the one program `variable` names.
    std::optional<std::string> copied(const char* variable) {
        std::optional<std::vector<std::string>> command =
            scada::test::tagd::with_copies_in(
                bin_, scada::test::tagd::command_from(variable, {}));
        if (!command.has_value() || command->size() != 1) {
            return std::nullopt;
        }
        return command->front();
    }

    // The simulator's state, c1 with lines 3 to 5, no output written yet.
    // Made by root and kept root's: the state records its maker's uid and
    // refuses a file another user owns (REASON owner, the pipeline's second
    // run). nobody reads and writes it through its group, never through
    // "others", which the state also refuses.
    ::testing::AssertionResult make_sim_state() {
        state_ = temp_dir() / "io-sim-state";
        const Ran made = sim({"create", "c1=3,4,5"});
        if (made.status != 0) {
            return ::testing::AssertionFailure()
                   << "scada-io-sim create: " << made.err;
        }
        if (::chown(state_.c_str(), static_cast<uid_t>(-1), NOBODY_GROUP) !=
                0 ||
            ::chmod(state_.c_str(), SHARED_FILE) != 0) {
            return ::testing::AssertionFailure() << state_;
        }
        return ::testing::AssertionSuccess();
    }

    // versions/1 with its meta.json and process io's expanded file, as
    // scada-conf writes them, made active.
    void write_version() {
        store_ = temp_dir() / "store";
        const fs::path dir =
            store_ / "versions" / scada::confstore::version_name(1);
        fs::create_directories(dir / "expanded");
        const std::string set_text = text_of(tag_set_file());
        std::string detail;
        const scada::Result<scada::tag::TagSet> set =
            scada::tag::parse_tag_set_json(set_text, detail);
        ASSERT_TRUE(set.ok()) << detail;
        const scada::Result<scada::tag::ConfigHash> hash =
            scada::tag::config_hash(set.value(), detail);
        ASSERT_TRUE(hash.ok()) << detail;
        scada::confstore::Meta meta;
        meta.version = 1;
        meta.author = {0, "root"};
        meta.time_ms = SOME_TIME_MS;
        meta.config_id = std::string(CONFIG_ID);
        meta.config_hash = hex(hash.value());
        meta.expanded_format = "1";
        const scada::Result<std::string> meta_text =
            scada::confstore::write_meta(meta);
        ASSERT_TRUE(meta_text.ok());
        std::ofstream(dir / "meta.json") << meta_text.value();
        std::optional<scada::conf::ExpandedConfig> expanded_tree =
            scada::driver::test::expanded_of(SIM_TREE);
        if (!expanded_tree.has_value()) {
            FAIL() << "the tree did not expand";
        }
        scada::conf::ExpandedConfig* const file = &*expanded_tree;
        file->process = "io";
        file->config_id = std::string(CONFIG_ID);
        file->config_hash = meta.config_hash;
        file->sources = {"cmd"};
        for (scada::conf::OutputAuthority& authority : file->authority) {
            // The file expanded_of parsed the tree as, as the scan fixture
            // names it.
            authority.at.file = "drivers/modbus/c1.yaml";
            authority.at.line = 1;
            authority.at.column = 1;
        }
        // The settings scada-conf resolves for every process, as the scan
        // fixture gives them (CS 13.5; DI 8.13.2, rule 3).
        file->process_settings.generation_change_limit = "5s";
        file->process_settings.control_attach_grace = "60s";
        file->process_settings.io_priority = "2";
        file->process_settings.scan_period = "10ms";
        ASSERT_TRUE(scada::conf::resolve_process_settings(
            file->process_settings, file->process));
        const scada::Result<std::string> expanded =
            scada::conf::write_expanded_config(*file);
        ASSERT_TRUE(expanded.ok()) << expanded.status().message();
        std::ofstream(dir / "expanded" / "io.json") << expanded.value();
        fs::create_symlink(scada::confstore::link_target(1), store_ / "active");
    }

    // The staged unit and its drop-ins under the run's name, and the test
    // drop-in `zz-test.conf` last. Each list setting it changes is reset
    // with an empty line first (the ruling on e2c), so nothing of the
    // installed value is left: the unit's own /run/scada-io is never made.
    void install_unit(std::string_view extra) {
        const fs::path system = unit_directory();
        ASSERT_FALSE(system.empty()) << "no staged tree";
        unit_file_ = fs::path("/run/systemd/system") / unit_;
        drop_ins_ = fs::path("/run/systemd/system") / (unit_ + ".d");
        fs::copy_file(system / "scada-io.service", unit_file_);
        fs::create_directory(drop_ins_);
        for (const fs::directory_entry& each :
             fs::directory_iterator(system / "scada-io.service.d")) {
            fs::copy_file(each.path(), drop_ins_ / each.path().filename());
        }
        std::ofstream(drop_ins_ / "zz-test.conf") << test_drop_in(
            DropIn{
                .runtime = runtime_,
                .state = state_.string(),
                .process = io_program_,
                .safe = safe_program_,
                .store = store_.string(),
                .base = base().string(),
                .retain = scada::test::tagd::retain_dir_for(base().string())},
            extra);
        ASSERT_TRUE(systemctl({"daemon-reload"}));
    }

    // Stops the unit and removes every file of it, then checks that systemd
    // no longer knows it and its runtime directory is gone. Every step runs
    // whatever the one before gave; the pipeline's cleanup step does the
    // same for a run that ended before this.
    void remove_unit() {
        if (unit_file_.empty()) {
            return;
        }
        static_cast<void>(run({"systemctl", "stop", unit_}, UNIT_WAIT));
        static_cast<void>(run({"systemctl", "reset-failed", unit_}));
        std::error_code ignored;
        fs::remove_all(drop_ins_, ignored);
        fs::remove(unit_file_, ignored);
        static_cast<void>(run({"systemctl", "daemon-reload"}));
        EXPECT_EQ(property("LoadState"), "not-found") << unit_;
        EXPECT_FALSE(fs::exists(runtime_path())) << runtime_path();
        unit_file_.clear();
    }

    std::string unit_;
    std::string runtime_;
    fs::path bin_;
    fs::path state_;
    fs::path store_;
    fs::path unit_file_;
    fs::path drop_ins_;
    std::string io_program_;
    std::string safe_program_;
};

// The installed unit with RestartPreventExitStatus=5 (e2b's), which case 4
// relies on.
TEST_F(IoUnit, TheRenderedUnitPreventsARestartAfterExitLimit) {
    const std::string text =
        text_of(unit_directory() / "scada-io.service.d" / "stop.conf");
    EXPECT_TRUE(has(text, "\nRestartPreventExitStatus=5\n")) << text;
}

// Case 1: the start. The unit is active and says "running"; the lines are
// opened by the START rules (`at_start: hold`: nothing written); the
// process runs under the unit's limits; the run's runtime directory is
// made and the installed one is not.
TEST_F(IoUnit, TheUnitStartsUnderItsLimits) {
    prepare();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(started());
    EXPECT_TRUE(until([this] { return property("StatusText") == "running"; }))
        << property("StatusText");
    EXPECT_TRUE(ring().empty()) << sim({"report", "c1"}).out;
    EXPECT_TRUE(lines_are("unset"));
    EXPECT_TRUE(limited("Max locked memory", MEMLOCK_BYTES));
    EXPECT_TRUE(limited("Max open files", NOFILE_LIMIT));
    EXPECT_TRUE(limited("Max realtime priority", RTPRIO_LIMIT));
    EXPECT_TRUE(fs::is_directory(runtime_path())) << runtime_path();
    EXPECT_FALSE(fs::exists("/run/scada-io"))
        << "the installed RuntimeDirectory was not reset";
}

// Case 2 and the first window of case 5: an orderly stop. It ends with
// Result=success; the main process's stop and the stop step's each stay
// below TimeoutStopSec less the margin; the safe output reads its safe
// value, and the held output keeps its level and is never written.
TEST_F(IoUnit, AnOrderlyStopWritesTheSafeOutputWithinItsWindow) {
    prepare();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(started());
    const auto before = std::chrono::steady_clock::now();
    ASSERT_TRUE(systemctl({"stop", unit()}));
    const auto whole = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - before);
    EXPECT_EQ(property("Result"), "success") << journal();
    // The windows from the journal's CLOCK_MONOTONIC stamps, not from the
    // unit's properties: once stopped and unreferenced, systemd unloads the
    // unit, and `systemctl show` reads a fresh one whose stamps are 0 (the
    // pipeline's third run printed 0 and 0). From systemd's "Stopping" to
    // the stop step's first record: the main process's stop (an upper
    // bound); from there to systemd's "Stopped": the stop step's.
    const std::int64_t stopping_ns = monotonic_of(
        journal_entry({"MESSAGE_ID=" + std::string(UNIT_STOPPING)}));
    const std::int64_t step_ns =
        monotonic_of(journal_entry({"SYSLOG_IDENTIFIER=scada-io-safe"}));
    const std::int64_t stopped_ns = monotonic_of(
        journal_entry({"MESSAGE_ID=" + std::string(UNIT_STOPPED)}));
    ASSERT_TRUE(stopping_ns > 0 && step_ns > stopping_ns &&
                stopped_ns > step_ns)
        << stopping_ns << " " << step_ns << " " << stopped_ns << "\n"
        << journal();
    const std::chrono::milliseconds main((step_ns - stopping_ns) / NS_PER_MS);
    const std::chrono::milliseconds post((stopped_ns - step_ns) / NS_PER_MS);
    // The figures D-417 records (case 5).
    std::cout << "e2c stop: whole_ms=" << whole.count()
              << " main_ms=" << main.count() << " stop_post_ms=" << post.count()
              << '\n';
    EXPECT_LT(whole, STOP_WINDOW - STOP_MARGIN);
    EXPECT_LT(main, STOP_WINDOW - STOP_MARGIN);
    EXPECT_LT(post, STOP_WINDOW - STOP_MARGIN);
    EXPECT_TRUE(lines_are("1"));
}

// Case 3 and the second window of case 5: kill -9. systemd says the main
// process was killed, runs the stop step (ExecStopPost) on the record of
// the configuration that ran (io-safe-loaded SOURCE=running, D-354), then
// starts the process again (NRestarts 1). By the ring's CLOCK_MONOTONIC
// times against systemd's: every write of scada-io-safe lies between the
// killed process's exit and the new process's start, the safe value among
// them; scada-io wrote nothing after the exit, since the new process opens
// by the START rules; the held output is untouched across the crash and
// the restart.
TEST_F(IoUnit, AKillRunsTheStopStepBeforeTheRestart) {
    prepare();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(started());
    const std::string killed = property("MainPID");
    ASSERT_TRUE(systemctl({"kill", "--signal=KILL", unit()}));
    const std::string exited =
        journal_entry({"EXIT_CODE=killed", "EXIT_STATUS=9"});
    ASSERT_FALSE(exited.empty()) << journal();
    ASSERT_TRUE(restarted_after(killed));
    EXPECT_FALSE(
        journal_entry({"MESSAGE_ID=io-safe-loaded", "SOURCE=running"}).empty())
        << journal();
    const std::int64_t exit_ns = monotonic_of(exited);
    const std::int64_t start_ns = stamp_ns("ExecMainStartTimestampMonotonic");
    ASSERT_GT(exit_ns, 0);
    ASSERT_GT(start_ns, exit_ns);
    EXPECT_TRUE(step_between(exit_ns, start_ns)) << "the stop step's records:\n"
                                                 << step_records();
    EXPECT_TRUE(lines_are("1"));
}

// Case 4: a first configuration over the descriptor limit (e2b, D-415).
// scada-io exits 5 with io-files-short; the stop step runs once and leaves
// the safe output safe; RestartPreventExitStatus=5 keeps systemd from
// starting it again: the unit fails with Result=exit-code and NRestarts 0.
TEST_F(IoUnit, AFirstConfigurationOverTheLimitIsNotRestarted) {
    prepare("LimitNOFILE=" + std::to_string(SHORT_NOFILE) + "\n");
    ASSERT_FALSE(HasFatalFailure());
    static_cast<void>(systemctl({"start", unit()}));
    ASSERT_TRUE(until([this] {
        return property("ActiveState") == "failed" &&
               property("Result") == "exit-code";
    })) << property("ActiveState")
        << " " << property("Result") << "\n"
        << journal();
    EXPECT_EQ(property("ExecMainStatus"), "5");
    EXPECT_EQ(property("NRestarts"), "0");
    EXPECT_FALSE(
        journal_entry({"MESSAGE_ID=io-files-short", "FIRST=yes",
                       "LIMIT=" + std::to_string(SHORT_NOFILE),
                       "ESTIMATE=" + std::to_string(SIM_TREE_ESTIMATE)})
            .empty())
        << journal();
    EXPECT_EQ(step_writes(), 1U)
        << "the stop step did not write once; its records:\n"
        << step_records();
    EXPECT_TRUE(lines_are("1"));
}

}  // namespace
