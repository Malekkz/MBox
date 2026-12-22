// Integration test of scada-tagd on the version store (configuration
// schemas 13.5; decision D-227): it builds from the version `active`
// names, reports that version's config_id with config_state 1, reports a
// reload at once, logs a new tag set, waits for a first `active` without
// reporting readiness, and records a refused tag set for scada-conf while
// the services keep waiting for a generation.

#include "tagd_fixture.h"

#include "start_wait.h"

#include "scada/common/result.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/refused.h"
#include "scada/confcommit/tag_reports.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/tagd/tagd.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal numbers are declared here, not in <csignal>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace scada::test::tagd {
namespace {

namespace fs = std::filesystem;
using confstore::VersionNumber;

constexpr mode_t BASE_DIR_MODE = 02750;
// Short enough that the wait for `active` feeds it within the test.
constexpr std::chrono::milliseconds FAST_WATCHDOG{200};
constexpr std::int64_t SOME_TIME_MS = 1000;
// Watchdog feeds that span more than the 5 s look: the wait for a version
// feeds once per round of 250 ms (FAST_WATCHDOG's feed period is shorter).
constexpr int PAST_A_LOOK_FEEDS = 25;

// How often `text` holds `part`.
std::size_t occurrences(std::string_view text, std::string_view part) {
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string_view::npos;
         at = text.find(part, at + part.size())) {
        ++count;
    }
    return count;
}
// Waits until the log of `tagd` holds `line` at least `count` times.
::testing::AssertionResult logs_times(RunningTagd& tagd, std::string_view line,
                                      std::size_t count) {
    const bool found = tagd.child.wait_for_error(
        [&](std::string_view err) { return occurrences(err, line) >= count; },
        WAIT_LIMIT);
    if (found) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "not " << count << " times '" << line << "' in the log:\n"
           << tagd.child.err();
}

// Waits for a status message that starts with `start`, past watchdog
// feeds and other status messages; fails on any other message (a second
// readiness among them).
::testing::AssertionResult receives_status(NotifyListener& listener,
                                           std::string_view start) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + WAIT_LIMIT;
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
        const std::optional<std::string> message = listener.receive(left);
        if (!message.has_value()) {
            return ::testing::AssertionFailure()
                   << "no status starting '" << start
                   << "' within the time limit";
        }
        if (message->starts_with(start)) {
            return ::testing::AssertionSuccess();
        }
        if (*message != "WATCHDOG=1" && !message->starts_with("STATUS=")) {
            return ::testing::AssertionFailure()
                   << "got '" << *message << "' while waiting for a status "
                   << "starting '" << start << "'";
        }
    }
}

// Two `config_id`s that differ in their first 64 bits, as two versions'
// do.
constexpr std::string_view FIRST_ID =
    "1111111111111111000000000000000000000000000000000000000000000000";
constexpr std::string_view SECOND_ID =
    "2222222222222222000000000000000000000000000000000000000000000000";

// The text of a config hash, as meta.json carries it.
std::string hex_of(const scada::tag::ConfigHash& hash) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned NIBBLE = 4;
    constexpr unsigned LOW = 0x0FU;
    std::string text;
    for (const std::uint8_t byte : hash) {
        text.push_back(DIGITS[byte >> NIBBLE]);
        text.push_back(DIGITS[byte & LOW]);
    }
    return text;
}

class TagdStore : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<TempDirectory> temp =
            TempDirectory::create("scada-tagd-store-it-");
        ASSERT_TRUE(temp.has_value());
        if (!temp) {
            return;
        }
        root_ = temp->path();
        temp_.emplace(std::move(*temp));
        fs::create_directories(store() / "versions");
        fs::create_directory(run_dir());
        fs::create_directory(base());
        ASSERT_EQ(::chmod(base().c_str(), BASE_DIR_MODE), 0);
    }

    // A test that failed before stopping scada-tagd leaves no process.
    void TearDown() override {
        // False, harmlessly, when it was stopped already.
        if (tagd_.has_value()) {
            static_cast<void>(tagd_->child.send_signal(SIGKILL));
        }
    }

    [[nodiscard]] const fs::path& root() const { return root_; }
    [[nodiscard]] fs::path store() const { return root_ / "conf"; }
    [[nodiscard]] fs::path run_dir() const { return root_ / "run"; }
    [[nodiscard]] fs::path base() const { return root_ / "base"; }
    [[nodiscard]] fs::path refused() const {
        return run_dir() / "refused.json";
    }

    // A tag set with scada-tagd, its owner and its two tags (12.5), and
    // the process `io`; with `spare`, one more process, so another
    // config_hash.
    static std::string tag_set_text(bool spare) {
        const std::string uid = std::to_string(::geteuid());
        std::string text = R"({"format": 1, "processes": [{"name": "tagd", )"
                           R"("uid": )" +
                           uid + R"(}, {"name": "io", "uid": )" + uid + "}";
        if (spare) {
            text += R"(, {"name": "spare", "uid": )" + uid + "}";
        }
        text += R"(], "owners": [{"name": "tagd", "process": "tagd"}], )"
                R"("queues": [], "tags": [)"
                R"({"name": "sys.proc.tagd.config_id", "owner": "tagd", )"
                R"("type": "uint64"}, )"
                R"({"name": "sys.proc.tagd.config_state", "owner": "tagd", )"
                R"("type": "int64"}]})"
                "\n";
        return text;
    }

    // The tag set of `tag_set_text(false)` with scada-tagd's loop timed by
    // `check_ms` (heartbeat_check_ms) and `tagd_timeout_ms` (its
    // heartbeat_timeout_ms): the loop period is the smaller of `check_ms`
    // and a third of `tagd_timeout_ms`.
    static std::string timed_tag_set_text(std::uint32_t check_ms,
                                          std::uint32_t tagd_timeout_ms) {
        const std::string uid = std::to_string(::geteuid());
        return R"({"format": 1, "heartbeat_check_ms": )" +
               std::to_string(check_ms) +
               R"(, "processes": [{"name": "tagd", "uid": )" + uid +
               R"(, "heartbeat_timeout_ms": )" +
               std::to_string(tagd_timeout_ms) +
               R"(}, {"name": "io", "uid": )" + uid +
               R"(}], "owners": [{"name": "tagd", "process": "tagd"}], )"
               R"("queues": [], "tags": [)"
               R"({"name": "sys.proc.tagd.config_id", "owner": "tagd", )"
               R"("type": "uint64"}, )"
               R"({"name": "sys.proc.tagd.config_state", "owner": "tagd", )"
               R"("type": "int64"}]})"
               "\n";
    }

    static std::string config_hash_of(const std::string& text) {
        std::string detail;
        const Result<scada::tag::TagSet> parsed =
            scada::tag::parse_tag_set_json(text, detail);
        EXPECT_TRUE(parsed.ok()) << detail;
        const Result<scada::tag::ConfigHash> hash =
            scada::tag::config_hash(parsed.value(), detail);
        EXPECT_TRUE(hash.ok()) << detail;
        return hex_of(hash.value());
    }

    // `versions/<n>` with `tag_set` and a meta.json that carries
    // `config_hash` (by default the tag set's own) and `config_id`.
    void add_version(
        VersionNumber number, const std::string& tag_set,
        std::string_view config_id,
        const std::optional<std::string>& config_hash = std::nullopt) {
        const fs::path dir =
            store() / "versions" / confstore::version_name(number);
        fs::create_directory(dir);
        confstore::Meta meta;
        meta.version = number;
        meta.author = {0, "root"};
        meta.time_ms = SOME_TIME_MS;
        meta.config_id = std::string(config_id);
        meta.config_hash = config_hash.value_or(config_hash_of(tag_set));
        meta.expanded_format = "1";
        const Result<std::string> meta_text = confstore::write_meta(meta);
        ASSERT_TRUE(meta_text.ok());
        std::ofstream(dir / "meta.json", std::ios::binary) << meta_text.value();
        std::ofstream(dir / "tag-set.json", std::ios::binary) << tag_set;
    }

    // Switches `active` as scada-conf does: a new link renamed over it.
    void set_active(VersionNumber number) {
        const fs::path temporary = store() / "active.tmp";
        fs::create_symlink(confstore::link_target(number), temporary);
        fs::rename(temporary, store() / "active");
    }

    RunningTagd& start(std::chrono::milliseconds watchdog = QUIET_WATCHDOG,
                       const char* command_variable = "SCADA_TAGD_COMMAND") {
        std::optional<RunningTagd> started = start_tagd_on_store(
            store().string(), run_dir().string(), base().string(), watchdog, {},
            command_variable);
        if (!started.has_value()) {
            ADD_FAILURE() << "scada-tagd did not start";
            std::abort();
        }
        // RunningTagd moves but does not move-assign.
        tagd_.reset();
        tagd_.emplace(std::move(*started));
        return *tagd_;
    }

    // Where `current` points in the tag database.
    [[nodiscard]] std::string current_target() const {
        std::error_code error;
        return fs::read_symlink(base() / "current", error).string();
    }

    // The process `io` attached to `current`, as a service attaches; null
    // if it cannot attach.
    [[nodiscard]] scada_ctx* attach_io() const {
        scada_ctx* ctx = nullptr;
        const std::string base_dir = base().string();
        const scada_attach_opts options{.base_dir = base_dir.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = ::geteuid()};
        static_cast<void>(scada_tag_attach_opts("io", &options, &ctx));
        return ctx;
    }

    // scada-tagd's report, read as scada-conf reads it.
    [[nodiscard]] confcommit::ProcessReading report() const {
        confcommit::TagReportSource source(
            {.base_dir = base().string(), .tagd_uid = ::geteuid()});
        return source.read("tagd");
    }

    // Waits until scada-tagd has logged `line` past what it logged so far
    // when `from` was taken.
    static ::testing::AssertionResult logs_after(RunningTagd& tagd,
                                                 std::string_view line,
                                                 std::size_t from) {
        return logs(tagd, line, from);
    }

private:
    std::optional<TempDirectory> temp_;
    fs::path root_;
    std::optional<RunningTagd> tagd_;
};

TEST_F(TagdStore, BuildsFromActiveAndReportsItsConfigId) {
    add_version(1, tag_set_text(false), FIRST_ID);
    set_active(1);
    RunningTagd& tagd = start();
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    const confcommit::ProcessReading reading = report();
    EXPECT_EQ(reading.config_id, confcommit::config_id_tag(FIRST_ID));
    EXPECT_EQ(reading.config_state, 1);
    EXPECT_FALSE(fs::exists(refused()));
    stop(tagd);
}

TEST_F(TagdStore, AReloadAndASwitchBackAreReportedAtOnce) {
    const std::string tag_set = tag_set_text(false);
    add_version(1, tag_set, FIRST_ID);
    add_version(2, tag_set, SECOND_ID);
    set_active(1);
    RunningTagd& tagd = start();
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "configuration reported"));

    // R1 and R2 in one report: scada-tagd has nothing to apply (D-227).
    std::size_t from = tagd.child.err().size();
    set_active(2);
    ASSERT_TRUE(logs_after(tagd, "configuration reported", from));
    confcommit::ProcessReading reading = report();
    EXPECT_EQ(reading.config_id, confcommit::config_id_tag(SECOND_ID));
    EXPECT_EQ(reading.config_state, 1);

    // A switch back to the version it ran is the same path (13.5).
    from = tagd.child.err().size();
    set_active(1);
    ASSERT_TRUE(logs_after(tagd, "configuration reported", from));
    reading = report();
    EXPECT_EQ(reading.config_id, confcommit::config_id_tag(FIRST_ID));
    EXPECT_EQ(reading.config_state, 1);
    stop(tagd);
}

// G2 while a generation runs (13.5, D-228): another tag set builds the next
// generation, `current` names it, and scada-tagd reports the version there.
// A process attached to the old generation sees RETIRING and attaches to
// the new one.
TEST_F(TagdStore, AnotherTagSetIsBuiltAndReported) {
    add_version(1, tag_set_text(false), FIRST_ID);
    add_version(2, tag_set_text(true), SECOND_ID);
    set_active(1);
    RunningTagd& tagd = start();
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    scada_ctx* ctx = attach_io();
    ASSERT_NE(ctx, nullptr);
    const std::size_t from = tagd.child.err().size();
    set_active(2);
    ASSERT_TRUE(logs_after(tagd, "generation changed", from));
    ASSERT_TRUE(logs_after(tagd, "configuration reported", from));
    EXPECT_EQ(current_target(), "gen-2");
    const confcommit::ProcessReading reading = report();
    EXPECT_EQ(reading.config_id, confcommit::config_id_tag(SECOND_ID));
    EXPECT_EQ(reading.config_state, 1);
    EXPECT_EQ(scada_tag_heartbeat(ctx), SCADA_E_RETIRING);
    scada_tag_detach(ctx);
    ctx = attach_io();
    EXPECT_NE(ctx, nullptr);
    scada_tag_detach(ctx);
    stop(tagd);
}

// The heartbeat count of scada-tagd as `ctx` sees it; 0 if it cannot be
// read.
std::uint64_t tagd_heartbeat(scada_ctx* ctx) {
    std::uint16_t index = 0;
    scada_proc_status_t status{};
    if (scada_proc_resolve(ctx, "tagd", &index) != SCADA_OK ||
        scada_proc_status(ctx, index, &status) != SCADA_OK) {
        return 0;
    }
    return status.heartbeat;
}

// After a change, scada-tagd's loop takes the period of the new tag set
// (D-62, D-228): from one heartbeat every 6 s to one every 20 ms. Ten
// heartbeats within 2 s are seen only with the new period.
TEST_F(TagdStore, AChangeTakesTheLoopPeriodOfTheNewTagSet) {
    constexpr std::uint32_t SLOW_CHECK_MS = 6000;
    constexpr std::uint32_t SLOW_TIMEOUT_MS = 30000;
    constexpr std::uint32_t FAST_CHECK_MS = 20;
    constexpr std::uint32_t FAST_TIMEOUT_MS = 3000;
    constexpr std::uint64_t BEATS = 10;
    constexpr std::chrono::seconds WITHIN{2};
    add_version(1, timed_tag_set_text(SLOW_CHECK_MS, SLOW_TIMEOUT_MS),
                FIRST_ID);
    add_version(2, timed_tag_set_text(FAST_CHECK_MS, FAST_TIMEOUT_MS),
                SECOND_ID);
    set_active(1);
    RunningTagd& tagd = start();
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    const std::size_t from = tagd.child.err().size();
    set_active(2);
    ASSERT_TRUE(logs_after(tagd, "configuration reported", from));
    scada_ctx* ctx = attach_io();
    ASSERT_NE(ctx, nullptr);
    const std::uint64_t first = tagd_heartbeat(ctx);
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + WITHIN;
    while (tagd_heartbeat(ctx) < first + BEATS && Clock::now() < deadline) {
        std::this_thread::yield();
    }
    EXPECT_GE(tagd_heartbeat(ctx), first + BEATS);
    scada_tag_detach(ctx);
    stop(tagd);
}

// G2 refused while a generation runs (13.5): the old generation stays
// current, the new version's config_id is reported with state 2, and no
// refusal record is written (a generation exists). The switch back is then
// a version of the running tag set: its config_id with state 1.
TEST_F(TagdStore, ARefusedTagSetKeepsTheGenerationAndTheSwitchBackIsReported) {
    add_version(1, tag_set_text(false), FIRST_ID);
    const std::string other_hash(confstore::DIGEST_TEXT_BYTES, 'e');
    add_version(2, tag_set_text(true), SECOND_ID, other_hash);
    set_active(1);
    RunningTagd& tagd = start();
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    std::size_t from = tagd.child.err().size();
    set_active(2);
    ASSERT_TRUE(logs_after(tagd, "is refused; the generation is kept", from));
    EXPECT_EQ(current_target(), "gen-1");
    confcommit::ProcessReading reading = report();
    EXPECT_EQ(reading.config_id, confcommit::config_id_tag(SECOND_ID));
    EXPECT_EQ(reading.config_state, 2);
    EXPECT_FALSE(fs::exists(refused()));

    from = tagd.child.err().size();
    set_active(1);
    ASSERT_TRUE(logs_after(tagd, "configuration reported", from));
    reading = report();
    EXPECT_EQ(reading.config_id, confcommit::config_id_tag(FIRST_ID));
    EXPECT_EQ(reading.config_state, 1);
    stop(tagd);
}

// A fault of the unit at the change (here the link `current` cannot be
// made) keeps the running generation, as a refusal does (the lead's ruling
// on D-228): logged, state 2 for the new version, and scada-tagd runs on.
TEST_F(TagdStore, AChangeThatFailsMidwayKeepsTheGenerationAndRunsOn) {
    add_version(1, tag_set_text(false), FIRST_ID);
    add_version(2, tag_set_text(true), SECOND_ID);
    set_active(1);
    RunningTagd& tagd = start();
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    fs::create_directory(base() /
                         (".tmp.current." + std::to_string(tagd.child.pid())));
    const std::size_t from = tagd.child.err().size();
    set_active(2);
    ASSERT_TRUE(logs_after(
        tagd, "the generation change failed; the generation is kept", from));
    EXPECT_EQ(current_target(), "gen-1");
    EXPECT_FALSE(fs::exists(base() / "gen-2"));
    const confcommit::ProcessReading reading = report();
    EXPECT_EQ(reading.config_id, confcommit::config_id_tag(SECOND_ID));
    EXPECT_EQ(reading.config_state, 2);
    // Still running and serving gen-1: a process attaches there.
    scada_ctx* ctx = attach_io();
    EXPECT_NE(ctx, nullptr);
    scada_tag_detach(ctx);
    stop(tagd);
}

// D-321 (revises D-227): with no `active`, scada-tagd reports readiness
// with the reason as its status and waits in-process, so that its unit's
// start limit is never reached by the wait.
TEST_F(TagdStore, WithoutActiveItIsReadyAndWaitsThenBuilds) {
    add_version(1, tag_set_text(false), FIRST_ID);
    RunningTagd& tagd = start(FAST_WATCHDOG);
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(receives(tagd.listener,
                         "STATUS=No active configuration; waiting for one"))
        << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "no active configuration; waiting"));
    EXPECT_NE(tagd.child.err().find(store().string()), std::string::npos)
        << tagd.child.err();
    // It feeds the watchdog while it waits; readiness is reported once
    // (`receives` fails on any message but a feed or a status).
    EXPECT_TRUE(feeds_watchdog(tagd, 2));
    set_active(1);
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    EXPECT_EQ(report().config_id, confcommit::config_id_tag(FIRST_ID));
    EXPECT_EQ(occurrences(tagd.child.err(), "no longer fails"), 0U)
        << tagd.child.err();
    stop(tagd);
}

TEST_F(TagdStore, ARefusedTagSetIsRecordedAndTheServicesStillWait) {
    // A tag set whose hash is not the version's config_hash (G2's check).
    const std::string other_hash(confstore::DIGEST_TEXT_BYTES, 'e');
    add_version(1, tag_set_text(false), FIRST_ID, other_hash);
    add_version(2, tag_set_text(false), SECOND_ID);
    set_active(1);
    RunningTagd& tagd = start();
    // 13.5: readiness once the refusal is recorded.
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "refusal recorded"));

    // The record, read as scada-conf's --observe reads it.
    const confcommit::RefusalReading reading = confcommit::read_tagd_refusal(
        {.path = refused().string(), .tagd_uid = ::geteuid()}, other_hash);
    ASSERT_TRUE(reading.record.has_value()) << reading.ignored;
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    EXPECT_NE(reading.record->reason.find("config_hash"), std::string::npos)
        << reading.record->reason;
    // NOLINTEND(bugprone-unchecked-optional-access)

    // READY does not make scada-tagd a generation: a service's attach finds
    // none and waits for one (D-227), as a driver's start does.
    scada_ctx* ctx = nullptr;
    const std::string base_dir = base().string();
    const scada_attach_opts options{.base_dir = base_dir.c_str(),
                                    .retain_dir = nullptr,
                                    .tagd_uid = ::geteuid()};
    errno = 0;
    const int code = scada_tag_attach_opts("io", &options, &ctx);
    const int error_number = errno;
    EXPECT_EQ(ctx, nullptr);
    EXPECT_EQ(scada::driver::detail::attach_verdict(code, error_number),
              scada::driver::detail::AttachVerdict::WAIT)
        << "code " << code << ", errno " << error_number;

    // The next version builds; the record goes before the build.
    const std::size_t from = tagd.child.err().size();
    set_active(2);
    ASSERT_TRUE(logs_after(tagd, "configuration reported", from));
    EXPECT_FALSE(fs::exists(refused()));
    EXPECT_EQ(report().config_id, confcommit::config_id_tag(SECOND_ID));
    stop(tagd);
}

// A refused version is built once: neither the same link renamed in again
// nor the 5 s look builds it again or rewrites the record, until `active`
// names another version (the committee on PR 310).
TEST_F(TagdStore, ARefusedVersionIsBuiltOnceUntilActiveMoves) {
    const std::string other_hash(confstore::DIGEST_TEXT_BYTES, 'e');
    add_version(1, tag_set_text(false), FIRST_ID, other_hash);
    add_version(2, tag_set_text(false), SECOND_ID);
    set_active(1);
    RunningTagd& tagd = start(FAST_WATCHDOG);
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "refusal recorded"));
    set_active(1);  // an event, for the same version
    // Past the event and past the next 5 s look.
    EXPECT_TRUE(feeds_watchdog(tagd, PAST_A_LOOK_FEEDS));
    EXPECT_EQ(occurrences(tagd.child.err(), "refusal recorded"), 1U)
        << tagd.child.err();
    set_active(2);
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    stop(tagd);
}

// A tag-set.json that cannot be read is no refusal (13.5): logged once and
// no record, but readiness with the problem as the status, read again at
// each look, a WARNING every period while it lasts and a NOTICE when it
// ends (D-321; the committee on PR 310, as #301). A directory in its place
// cannot be read, even by root. The test program's period is 100 ms, so
// each failed look after the first is due one.
TEST_F(TagdStore, AnUnreadableTagSetIsNoRefusalAndIsWaitedOnUntilItCanBeRead) {
    add_version(1, tag_set_text(false), FIRST_ID);
    const fs::path tag_set = store() / "versions" / "1" / "tag-set.json";
    const fs::path kept = root() / "tag-set.json.kept";
    fs::rename(tag_set, kept);
    fs::create_directory(tag_set);
    set_active(1);
    RunningTagd& tagd = start(FAST_WATCHDOG, "SCADA_TAGD_FAILING_WAIT_COMMAND");
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(receives_status(tagd.listener,
                                "STATUS=The tag set of version 1 cannot be "
                                "read: "))
        << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "cannot be read; looking again in 5 s"));
    // Two looks later: the WARNING twice, the first record still once.
    ASSERT_TRUE(
        logs_times(tagd, "the wait for a usable version keeps failing", 2));
    EXPECT_FALSE(fs::exists(refused()));
    EXPECT_EQ(occurrences(tagd.child.err(), "looking again in 5 s"), 1U)
        << tagd.child.err();
    EXPECT_NE(tagd.child.err().find(
                  "MESSAGE_ID=\"99d2384f23364e82ae6d33159def3a0e\""),
              std::string::npos)
        << tagd.child.err();
    EXPECT_NE(tagd.child.err().find("FIRST_TIME_US="), std::string::npos)
        << tagd.child.err();
    EXPECT_EQ(occurrences(tagd.child.err(), "no active configuration"), 0U)
        << tagd.child.err();
    fs::remove(tag_set);
    fs::rename(kept, tag_set);
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    ASSERT_TRUE(logs(tagd, "the wait for a usable version no longer fails"));
    EXPECT_NE(tagd.child.err().find("OUTCOME=\"built\""), std::string::npos)
        << tagd.child.err();
    EXPECT_EQ(report().config_id, confcommit::config_id_tag(FIRST_ID));
    stop(tagd);
}

// A version store whose active version cannot be read (its meta.json
// damaged) is waited on in the same way (D-321): readiness with the problem
// as the status, the WARNING while it lasts, and the NOTICE once the
// version builds.
TEST_F(TagdStore, AStoreThatCannotBeReadIsWaitedOnUntilItCanBe) {
    add_version(1, tag_set_text(false), FIRST_ID);
    const fs::path meta = store() / "versions" / "1" / "meta.json";
    const fs::path kept = root() / "meta.json.kept";
    fs::rename(meta, kept);
    std::ofstream(meta, std::ios::binary) << "{";
    set_active(1);
    RunningTagd& tagd = start(FAST_WATCHDOG, "SCADA_TAGD_FAILING_WAIT_COMMAND");
    ASSERT_TRUE(receives(tagd.listener, "READY=1")) << tagd.child.err();
    ASSERT_TRUE(receives_status(tagd.listener,
                                "STATUS=The version store cannot be read: "))
        << tagd.child.err();
    ASSERT_TRUE(logs(tagd, "cannot read the version that active names"));
    ASSERT_TRUE(
        logs_times(tagd, "the wait for a usable version keeps failing", 2));
    EXPECT_EQ(occurrences(tagd.child.err(),
                          "cannot read the version that active names"),
              1U)
        << tagd.child.err();
    fs::remove(meta);
    fs::rename(kept, meta);
    ASSERT_TRUE(logs(tagd, "configuration reported"));
    ASSERT_TRUE(logs(tagd, "the wait for a usable version no longer fails"));
    EXPECT_NE(tagd.child.err().find("OUTCOME=\"built\""), std::string::npos)
        << tagd.child.err();
    stop(tagd);
}

// The run directory is never reached through a link (the committee on
// PR 310): scada-tagd stops with an error instead of writing elsewhere.
TEST_F(TagdStore, ARunDirectoryThatIsALinkIsRefused) {
    add_version(1, tag_set_text(false), FIRST_ID);
    set_active(1);
    const fs::path real = root() / "elsewhere";
    fs::rename(run_dir(), real);
    fs::create_directory_symlink(real, run_dir());
    RunningTagd& tagd = start();
    EXPECT_EQ(tagd.child.wait_for_exit(WAIT_LIMIT), scada::tagd::EXIT_ERROR)
        << tagd.child.err();
    EXPECT_NE(tagd.child.err().find("cannot open the run directory"),
              std::string::npos)
        << tagd.child.err();
}

}  // namespace
}  // namespace scada::test::tagd
