// The driver process through real tags (driver interface contract 2.4,
// 9.1, 5.2; conformance tests 1, 16, 17; decision D-142): the writes after
// attach, a kill and a restart, retained values, the owners of the tags,
// the wake of the consumers, lost and refused connections, staleness, and a
// configured substitute (#154).
// The stop, the watchdog and the service manager are in
// driver_stop_integration_test.cpp.

#include "driver_fixture.h"

#include "scada/tag/scada_tag.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal numbers are declared here, not in <csignal>

#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers): the test data

// Kills `process` and waits for its end.
::testing::AssertionResult killed(ChildProcess& process) {
    if (!process.send_signal(SIGKILL) ||
        !process.wait_for_ending(WAIT_LIMIT).has_value()) {
        return ::testing::AssertionFailure() << "did not end on SIGKILL";
    }
    return ::testing::AssertionSuccess();
}

std::vector<std::string> disabled_device(const std::string& name, int unit) {
    std::vector<std::string> args = device(name, unit, "0");
    args.emplace_back("--disabled");
    return args;
}

// --- 9.1, conformance test 1 ------------------------------------------------

TEST_F(DriverProcess, EveryTagIsNotInitialisedBeforeTheFirstRequest) {
    // 9.1: the value as stored, BAD with NOT_INIT, no source time. A
    // disabled device's tag gets only that write, so it shows what the
    // worker wrote before its first request; the first run gives it a value.
    // Every call of the protocol runs on its thread (conformance test 1):
    // `run_until` fails on the driver's thread check.
    start_tagd({{.name = "line1", .tags = {"d1.v", "d2.v"}}});
    auto sim =
        start_sim({"--set", "1", "0", "0", "11", "--set", "2", "0", "0", "22"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    const std::vector<std::string> channel =
        tcp_channel("line1", port_of(*sim));
    ASSERT_TRUE(run_until(
        joined(channel, device("d1", 1, "0"), device("d2", 2, "0")), "d2.v",
        [](const scada_value& value) { return good_with(value, 22); }));
    ASSERT_TRUE(run_until(
        joined(channel, device("d1", 1, "0"), disabled_device("d2", 2)), "d1.v",
        [](const scada_value& value) { return good_with(value, 11); }));

    const scada_value stored = read(handle("d2.v"));
    // Source time 0 is "no device time": the library stores its own update
    // time with LOCAL_TIME (TD 13, scada_tag_write). The driver has stopped,
    // and the read says so with OWNER_DOWN.
    EXPECT_TRUE(holds(
        stored, SCADA_QUALITY_BAD,
        SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME | SCADA_FLAG_OWNER_DOWN,
        22));
    EXPECT_EQ(stored.source_time_ns, stored.update_time_ns);
}

TEST_F(DriverProcess, TheWritesOf91ComeFirstAndBeforeReady) {
    // Review M6: after a restart the first write of the tag is that of 9.1
    // (NOT_INIT, the value of the previous life), before the first request
    // and before READY; at READY the tag never reads GOOD with the old
    // value.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto first = start_sim({"--set", "1", "0", "0", "22"});
    if (!first.has_value()) {
        FAIL() << "no simulator";
    }
    ASSERT_TRUE(run_until(
        joined(tcp_channel("line1", port_of(*first)), device("d1", 1, "0")),
        "d1.v", [](const scada_value& value) { return good_with(value, 22); }));
    // The second life: the device does not answer within its 2 s
    // time-out, so at READY the tag can only show what 9.1 wrote.
    auto silent = start_sim({"--silent", "1"});
    if (!silent.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(joined(tcp_channel("line1", port_of(*silent)),
                                      device("d1", 1, "0", "2000")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    // Exactly these flags: neither OWNER_DOWN nor COMM_FAIL.
    EXPECT_TRUE(holds(read(handle("d1.v")), SCADA_QUALITY_BAD,
                      SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME, 22));
    EXPECT_TRUE(stops_cleanly(*driver));
}

// Issue #186: a read that finds the owner mid-write (SCADA_E_BUSY) is
// transient (TD, the read section): the fixture reads again, both in
// `eventually` and in `read`, instead of failing the test. Here the first
// reads say BUSY, as under load a preempted owner's do.
TEST_F(DriverProcess, ABusyReadIsReadAgain) {
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "11"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    int busy = 2;
    int reads = 0;
    set_tag_read([&](scada_ctx* ctx, std::uint32_t tag, scada_value* value) {
        ++reads;
        if (busy > 0) {
            --busy;
            return static_cast<int>(SCADA_E_BUSY);
        }
        return scada_tag_read(ctx, tag, value);
    });
    const std::uint32_t tag = handle("d1.v");
    EXPECT_TRUE(eventually(
        tag, [](const scada_value& value) { return good_with(value, 11); }));
    busy = 3;
    EXPECT_TRUE(good_with(read(tag), 11));
    EXPECT_GE(reads, 2 + 3 + 2);
    EXPECT_TRUE(stops_cleanly(*driver));
}

// A predicate of `eventually`: a GOOD BOOL value `expected`.
std::function<bool(const scada_value&)> good_bool(bool expected) {
    return [expected](const scada_value& value) {
        return value.type == SCADA_TYPE_BOOL &&
               value.quality == SCADA_QUALITY_GOOD &&
               value.value == (expected ? 1U : 0U);
    };
}

// CS 5.4 (D-185): each named bit of a point writes its own BOOL tag
// `<device>.<name>` from the one read of the word, with the word's
// quality; a point with `tag: false` writes its bits only.
TEST_F(DriverProcess, EachNamedBitWritesItsOwnTag) {
    start_tagd({{.name = "line1",
                 .tags = {"d1.v"},
                 .bool_tags = {"d1.low", "d1.second", "d1.high"}}});
    // Register 0 holds 0b1000'0000'0000'0101 = 32773: bits 0, 2 and 15.
    auto sim = start_sim({"--set", "1", "0", "0", "32773"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    std::vector<std::string> args =
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0"));
    args.insert(args.end(), {"--bit", "0", "low", "--bit", "1", "second",
                             "--bit", "15", "high", "--tag-false"});
    auto driver = start_driver(args);
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(eventually(handle("d1.low"), good_bool(true)));
    EXPECT_TRUE(eventually(handle("d1.second"), good_bool(false)));
    EXPECT_TRUE(eventually(handle("d1.high"), good_bool(true)));
    // `tag: false`: the word's own tag keeps the writes of 9.1.
    EXPECT_EQ(read(handle("d1.v")).quality, SCADA_QUALITY_BAD);
    EXPECT_TRUE(stops_cleanly(*driver));
}

// A bit carries the word's quality, flags and source time (D-185): with
// the word substituted (UNCERTAIN, SUBSTITUTED), so is each bit, and its
// source time is the word's own.
bool substituted(const scada_value& value) {
    return value.quality == SCADA_QUALITY_UNCERTAIN &&
           (value.quality_flags & SCADA_FLAG_SUBSTITUTED) != 0;
}

// A BOOL with the word's source time and its LOCAL_TIME flag.
::testing::AssertionResult has_the_words_time(const scada_value& bit,
                                              const scada_value& word) {
    if (bit.type != SCADA_TYPE_BOOL) {
        return ::testing::AssertionFailure() << "the bit is not a BOOL";
    }
    if (bit.source_time_ns != word.source_time_ns) {
        return ::testing::AssertionFailure()
               << "source time " << bit.source_time_ns << ", the word's "
               << word.source_time_ns;
    }
    if ((bit.quality_flags & SCADA_FLAG_LOCAL_TIME) !=
        (word.quality_flags & SCADA_FLAG_LOCAL_TIME)) {
        return ::testing::AssertionFailure() << "LOCAL_TIME differs";
    }
    return ::testing::AssertionSuccess();
}

TEST_F(DriverProcess, ABitHasItsWordsQualityAndTime) {
    start_tagd({{.name = "line1", .tags = {"d1.v"}, .bool_tags = {"d1.low"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "32773"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    std::vector<std::string> args =
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0"));
    args.insert(args.end(),
                {"--bit", "0", "low", "--substitute", "32773", "7"});
    auto driver = start_driver(args);
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    const std::uint32_t word = handle("d1.v");
    const std::uint32_t bit = handle("d1.low");
    EXPECT_TRUE(eventually(word, substituted));
    EXPECT_TRUE(eventually(bit, substituted));
    const scada_value word_value = read(word);
    const scada_value bit_value = read(bit);
    EXPECT_TRUE(has_the_words_time(bit_value, word_value));
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(DriverProcess, AKilledDriverIsOwnerDownAndItsRestartKeepsTheValue) {
    // Review M4 and M6: a kill leaves the tag with its value and OWNER_DOWN
    // (asserted, not masked out); a restart with the peer gone writes it
    // BAD with COMM_FAIL and keeps the value as stored (5.2 "keeps its last
    // value", 9.1 "value as stored"), never 0.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "11"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    const std::uint32_t tag = handle("d1.v");
    ASSERT_TRUE(eventually(
        tag, [](const scada_value& value) { return good_with(value, 11); }));
    ASSERT_TRUE(killed(*driver));
    EXPECT_TRUE(eventually(tag, [](const scada_value& value) {
        return owner_down(value) && holds_value(value, SCADA_QUALITY_BAD, 11);
    }));
    const LocalPort gone(false);
    auto again = start_driver(
        joined(tcp_channel("line1", gone.port()), device("d1", 1, "0")));
    if (!again.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(eventually(tag, [](const scada_value& value) {
        return comm_fail(value) &&
               holds_value(value, SCADA_QUALITY_BAD, 11, SCADA_FLAG_OWNER_DOWN);
    })) << again->err();
    EXPECT_TRUE(stops_cleanly(*again));
}

// A tag restored from a retain file (UNCERTAIN with RESTORED, TD 6.3):
// d1.v read as 11 and retained, then a changed tag set, a new generation in
// which the driver's attach restores it (TD 12).
class RestoredTag : public DriverProcess {
protected:
    void SetUp() override {
        DriverProcess::SetUp();
        start_tagd(tags_);
        std::optional<ChildProcess> sim =
            start_sim({"--set", "1", "0", "0", "11"});
        if (!sim.has_value()) {
            FAIL() << "no simulator";
        }
        sim_.emplace(std::move(*sim));
        channel_ = tcp_channel("line1", port_of(*sim_));
        ASSERT_TRUE(run_until(
            joined(channel_, device("d1", 1, "0")), "d1.v",
            [](const scada_value& value) { return good_with(value, 11); }));
        restart_tagd(&tags_, {"spare.v"});
    }

    static bool restored_11(const scada_value& value) {
        return (value.quality_flags & SCADA_FLAG_RESTORED) != 0 &&
               holds_value(value, SCADA_QUALITY_UNCERTAIN, 11);
    }

    [[nodiscard]] const std::vector<std::string>& channel() const {
        return channel_;
    }

private:
    const std::vector<ChannelTags> tags_{
        {.name = "line1", .tags = {"d1.v"}, .retain = true}};
    std::optional<ChildProcess> sim_;
    std::vector<std::string> channel_;
};

TEST_F(RestoredTag, TheWritesAfterAttachLeaveItAlone) {
    // 9.1: a disabled device gets only the writes of 9.1, which keep a
    // restored value until the device is read.
    auto off = start_driver(joined(channel(), disabled_device("d1", 1)));
    if (!off.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << off->err();
    observe();
    EXPECT_TRUE(restored_11(read(handle("d1.v"))));
    EXPECT_TRUE(stops_cleanly(*off));
}

TEST_F(RestoredTag, ACommFailKeepsItsValue) {
    const LocalPort gone(false);
    auto failing = start_driver(
        joined(tcp_channel("line1", gone.port()), device("d1", 1, "0")));
    if (!failing.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(eventually(handle("d1.v"), [](const scada_value& value) {
        return comm_fail(value) && holds_value(value, SCADA_QUALITY_BAD, 11);
    })) << failing->err();
    EXPECT_TRUE(stops_cleanly(*failing));
}

TEST_F(DriverProcess, ADisabledChannelOwnsAndWritesItsTags) {
    // Review M2: a disabled channel's worker writes 9.1 for its tags, so
    // that the value of the previous life never reads GOOD; it never
    // connects (CS 4.6).
    start_tagd(
        {{.name = "on", .tags = {"d1.v"}}, {.name = "off", .tags = {"d2.v"}}});
    // One simulator per channel: a simulator serves one connection at a
    // time.
    auto sim = start_sim({"--set", "1", "0", "0", "5"});
    auto other = start_sim({"--set", "2", "0", "0", "6"});
    if (!sim.has_value() || !other.has_value()) {
        FAIL() << "no simulator";
    }
    const std::vector<std::string> enabled =
        joined(tcp_channel("on", port_of(*sim)), device("d1", 1, "0"));
    const std::vector<std::string> off_channel =
        tcp_channel("off", port_of(*other));
    auto both =
        start_driver(joined(enabled, off_channel, device("d2", 2, "0")));
    if (!both.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    const std::uint32_t tag = handle("d2.v");
    ASSERT_TRUE(eventually(
        tag, [](const scada_value& value) { return good_with(value, 6); }));
    ASSERT_TRUE(stops_cleanly(*both));
    std::vector<std::string> disabled = off_channel;
    disabled.emplace_back("--disabled");
    auto driver = start_driver(joined(enabled, disabled, device("d2", 2, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(eventually(tag, [](const scada_value& value) {
        return holds(value, SCADA_QUALITY_BAD,
                     SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME, 6);
    })) << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
}

// Exactly one line of `text` holds `what`, and it also holds `also`.
::testing::AssertionResult one_line_with(std::string_view text,
                                         std::string_view what,
                                         std::string_view also) {
    std::size_t lines = 0;
    std::size_t with_also = 0;
    std::size_t begin = 0;
    while (begin < text.size()) {
        std::size_t end = text.find('\n', begin);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const std::string_view line = text.substr(begin, end - begin);
        if (line.find(what) != std::string_view::npos) {
            ++lines;
            if (line.find(also) != std::string_view::npos) {
                ++with_also;
            }
        }
        begin = end + 1;
    }
    if (lines == 1 && with_also == 1) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << lines << " lines with " << what << ", " << with_also
           << " of them with " << also;
}

// A channel its protocol cannot run (CompiledChannel::not_run, D-244) is
// a disabled one: its tags are written BAD with NOT_INIT and it never
// connects, while the other channel runs; the start logs one record with
// the reason (DI 11.3).
TEST_F(DriverProcess, AChannelNotRunIsDisabledAndLoggedWithItsReason) {
    start_tagd(
        {{.name = "on", .tags = {"d1.v"}}, {.name = "off", .tags = {"d2.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "5"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    const LocalPort unused(false);  // nothing listens: it must not connect
    std::vector<std::string> not_run = tcp_channel("off", unused.port());
    not_run.emplace_back("--not-run");
    not_run.emplace_back("rtu framing is not supported until #106");
    auto driver = start_driver(
        joined(joined(tcp_channel("on", port_of(*sim)), device("d1", 1, "0")),
               not_run, device("d2", 2, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(eventually(handle("d1.v"), [](const scada_value& value) {
        return good_with(value, 5);
    })) << driver->err();
    EXPECT_TRUE(eventually(handle("d2.v"), [](const scada_value& value) {
        return holds(value, SCADA_QUALITY_BAD,
                     SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME, 0);
    })) << driver->err();
    // The channel says it is not connected, and it never was: nothing
    // listens on its port, so only its counters show a connect tried
    // (the systems review of PR 318).
    EXPECT_TRUE(never_connected("off")) << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
    // One record at the start, at WARNING, with the channel and its reason
    // (DI 11.3).
    EXPECT_TRUE(
        one_line_with(driver->err(),
                      R"(MESSAGE_ID="driver-channel-not-run" CHANNEL="off" )"
                      R"(REASON="rtu framing is not supported until #106")",
                      " WARNING "))
        << driver->err();
}

TEST_F(DriverProcess, The91WritesComeBeforeTheResolve) {
    // Review M6: 9.1 is written by the owner's thread before the main
    // thread resolves the names. A start that then fails on a point
    // without a tag has already written the channel's tags NOT_INIT.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "22"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    const std::vector<std::string> channel =
        tcp_channel("line1", port_of(*sim));
    ASSERT_TRUE(run_until(
        joined(channel, device("d1", 1, "0")), "d1.v",
        [](const scada_value& value) { return good_with(value, 22); }));
    auto failing = start_driver(
        joined(channel, device("d1", 1, "0"), device("d9", 1, "0")));
    if (!failing.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(*failing, "the tag set has no tag d9.v"));
    EXPECT_TRUE(holds(
        read(handle("d1.v")), SCADA_QUALITY_BAD,
        SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME | SCADA_FLAG_OWNER_DOWN,
        22));
}

// --- The owners of the tags (review M3) -------------------------------------

TEST_F(DriverProcess, AnOwnerNoChannelWritesFailsTheStart) {
    // Delta 3: the tag set has owners drv-test.a and drv-test.b; a driver
    // with channel b only would leave a's tags as the previous life left
    // them. The start fails, naming the owner.
    start_tagd(
        {{.name = "a", .tags = {"d1.v"}}, {.name = "b", .tags = {"d2.v"}}});
    const LocalPort port(false);
    auto driver = start_driver(
        joined(tcp_channel("b", port.port()), device("d2", 2, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(
        *driver, "owner drv-test.a of this process is written by no channel"));
}

TEST_F(DriverProcess, TwoChannelsOnOneOwnerFailTheStart) {
    start_tagd({{.name = "a", .tags = {"d1.v"}, .owner = "drv-test.ab"},
                {.name = "b", .tags = {"d2.v"}, .owner = "drv-test.ab"}});
    const LocalPort port(false);
    auto driver = start_driver(
        joined(tcp_channel("a", port.port()), device("d1", 1, "0"),
               tcp_channel("b", port.port()), device("d2", 2, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(
        fails_start(*driver, "channels a and b both write owner drv-test.ab"));
}

TEST_F(DriverProcess, ATagOfAnotherChannelsOwnerFailsTheStart) {
    // Channel a's second device has its tag in channel b's owner.
    start_tagd({{.name = "a", .tags = {"d1.v"}},
                {.name = "b", .tags = {"d2.v", "d3.v"}}});
    const LocalPort port(false);
    auto driver =
        start_driver(joined(tcp_channel("a", port.port()), device("d1", 1, "0"),
                            device("d3", 1, "0"), tcp_channel("b", port.port()),
                            device("d2", 2, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(
        fails_start(*driver, "tag d3.v of channel a is owned by drv-test.b"));
}

// --- One notify per delivery (reference 5.3) --------------------------------

TEST_F(DriverProcess, EveryDeliveryWakesTheConsumers) {
    // `scada_tag_notify` advances the process's cycle counter: at least
    // once per delivery that wrote a change. A point of the 1 s group with
    // `max_age` 300 ms changes twice a second (fresh, STALE); an unchanged
    // value is not written again, so it is no delivery to count.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "4"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    std::vector<std::string> point = device("d1", 1, "1");
    point.insert(point.end(), {"--max-age-ms", "300"});
    auto driver =
        start_driver(joined(tcp_channel("line1", port_of(*sim)), point));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    ASSERT_TRUE(eventually(handle("d1.v"), [](const scada_value& value) {
        return good_with(value, 4);
    }));
    drain();
    const std::uint32_t before = driver_status().cycle_seq;
    ASSERT_TRUE(changes(4));
    // The fourth change is written before its notify: wait for the counter.
    EXPECT_TRUE(cycles_since(before, 4));
    EXPECT_TRUE(stops_cleanly(*driver));
}

// --- SUBSTITUTED through real tags (#154; contract 5.2, D-145) -------------

bool substituted_with(const scada_value& value, std::int64_t expected) {
    return value.quality == SCADA_QUALITY_UNCERTAIN &&
           (value.quality_flags & SCADA_FLAG_SUBSTITUTED) != 0 &&
           std::bit_cast<std::int64_t>(value.value) == expected;
}

TEST_F(DriverProcess, ASubstituteIsSubstitutedAndAValueReadEndsIt) {
    // The point reads 999, the marker of its `on_invalid: { substitute: 5 }`
    // (`--substitute 999 5`): the tag holds 5, UNCERTAIN with SUBSTITUTED.
    // The next driver reads a good 42 from another simulator: it starts from
    // the stored substitute, and the value read ends the flag.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto marked = start_sim({"--set", "1", "0", "0", "999"});
    auto good = start_sim({"--set", "1", "0", "0", "42"});
    if (!marked.has_value() || !good.has_value()) {
        FAIL() << "no simulator";
    }
    std::vector<std::string> point = device("d1", 1, "0");
    point.insert(point.end(), {"--substitute", "999", "5"});
    ASSERT_TRUE(run_until(
        joined(tcp_channel("line1", port_of(*marked)), point), "d1.v",
        [](const scada_value& value) { return substituted_with(value, 5); }));
    // The driver has stopped: the stored substitute keeps its flag.
    const scada_value stored = read(handle("d1.v"));
    EXPECT_NE(stored.quality_flags & SCADA_FLAG_SUBSTITUTED, 0);
    EXPECT_EQ(std::bit_cast<std::int64_t>(stored.value), 5);
    ASSERT_TRUE(run_until(joined(tcp_channel("line1", port_of(*good)), point),
                          "d1.v", [](const scada_value& value) {
                              return good_with(value, 42) &&
                                     (value.quality_flags &
                                      SCADA_FLAG_SUBSTITUTED) == 0;
                          }));
}

// --- Conformance tests 16 and 17 --------------------------------------------

TEST_F(DriverProcess, ALostConnectionSetsEveryDeviceBadWithCommFail) {
    start_tagd({{.name = "line1", .tags = {"d1.v", "d2.v"}}});
    auto sim =
        start_sim({"--set", "1", "0", "0", "5", "--set", "2", "0", "0", "6"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver =
        start_driver(joined(tcp_channel("line1", port_of(*sim)),
                            device("d1", 1, "0"), device("d2", 2, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    const std::uint32_t one = handle("d1.v");
    const std::uint32_t two = handle("d2.v");
    ASSERT_TRUE(eventually(one, [&](const auto& value) {
        return good_with(value, 5) && good_with(read(two), 6);
    }));
    // The peer goes: every device of the channel BAD with COMM_FAIL; the
    // reconnects are refused and the tags stay so, with their values.
    ASSERT_TRUE(killed(*sim));
    EXPECT_TRUE(eventually(one, [&](const auto& value) {
        return comm_fail(value) && comm_fail(read(two)) &&
               holds_value(value, SCADA_QUALITY_BAD, 5);
    }));
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(DriverProcess, ARefusedConnectionIsCommFail) {
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    const LocalPort refusing(false);
    auto driver = start_driver(
        joined(tcp_channel("line1", refusing.port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(eventually(handle("d1.v"), comm_fail));
    EXPECT_TRUE(stops_cleanly(*driver));
}

// #364 (D-278): a device that answers every read, as a whole, that it
// cannot serve its values now (2.2, 5.2 row 4, annex A's exception 04) has
// its point written BAD without COMM_FAIL, and counted in `invalid`; the
// answer keeps it RUNNING. Before the fix nothing was written, and a point
// read before kept its GOOD value. The point is read first (#628): a point
// never read keeps NOT_INIT on every write (D-131), as the start's 9.1
// write left it, so only a value read before shows the write. The wait is
// for the stored write alone: BAD with the value read, 5, kept, without
// NOT_INIT (so it was read), COMM_FAIL or OWNER_DOWN (a read of an owner
// not yet up, which once let this test pass on a race). Before the device
// turns, the point is GOOD, so no wait on the turn's timing is needed. The
// whole answer's mark is BAD, so the point is BAD with the mapping's flags
// (5.2 row 4), none here.
TEST_F(DriverProcess, AWholeAnswerDeviceInvalidIsBadWithoutCommFail) {
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    // Ten reads answered as usual, every later one DEVICE_INVALID.
    auto sim = start_sim(
        {"--set", "1", "0", "0", "5", "--device-invalid-after", "1", "10"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(eventually(handle("d1.v"), [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               std::bit_cast<std::int64_t>(value.value) == 5 &&
               (value.quality_flags &
                (SCADA_FLAG_COMM_FAIL | SCADA_FLAG_NOT_INIT |
                 SCADA_FLAG_OWNER_DOWN)) == 0;
    })) << driver->err();
    EXPECT_TRUE(
        eventually(handle("sys.dev.d1.invalid"), [](const scada_value& value) {
            return value.quality == SCADA_QUALITY_GOOD && value.value >= 1;
        }));
    EXPECT_TRUE(
        eventually(handle("sys.dev.d1.state"), [](const scada_value& value) {
            return value.value == 3;  // RUNNING
        }));
    EXPECT_TRUE(stops_cleanly(*driver));
}

// DI 3.5, 7.4 (0.19, D-278): a device that refuses service for a full poll
// period (every group capped at 1 s) is REFUSING (6), its point BAD without
// COMM_FAIL. Its recovery is the engine's test.
TEST_F(DriverProcess, ADeviceRefusingServiceIsRefusingWithoutCommFail) {
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim =
        start_sim({"--set", "1", "0", "0", "5", "--refuse-service", "1"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    std::vector<std::string> channel = tcp_channel("line1", port_of(*sim));
    channel.insert(channel.end(), {"--groups-at-most-ms", "1000"});
    auto driver = start_driver(joined(channel, device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(eventually(handle("sys.dev.d1.state"),
                           [](const scada_value& value) {
                               return value.quality == SCADA_QUALITY_GOOD &&
                                      value.value == 6;
                           }))
        << driver->err();
    // Never read, the point keeps NOT_INIT (D-131).
    EXPECT_TRUE(eventually(handle("d1.v"), [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) == 0;
    }));
    EXPECT_TRUE(stops_cleanly(*driver));
}

// --- 11.1: the system tags --------------------------------------------------

bool good(const scada_value& value) {
    return value.quality == SCADA_QUALITY_GOOD;
}
std::int64_t as_i64(const scada_value& value) {
    return std::bit_cast<std::int64_t>(value.value);
}
double as_f64(const scada_value& value) {
    return std::bit_cast<double>(value.value);
}

// Reads the system tags by name: each check one assertion.
// The simulator's output once the driver's connection ended, either way.
bool saw_the_close(std::string_view out) {
    return out.find("peer closed") != std::string_view::npos ||
           out.find("peer reset") != std::string_view::npos;
}

// The requests to `unit` in the simulator's output `out`: its lines
// "request TIME UNIT FIRST".
std::size_t requests_to_unit(std::string_view out, unsigned unit) {
    std::size_t count = 0;
    const std::string field = " " + std::to_string(unit) + " ";
    for (std::size_t at = out.find("request "); at != std::string_view::npos;
         at = out.find("request ", at + 1)) {
        if (at != 0 && out[at - 1] != '\n') {
            continue;
        }
        const std::size_t time_end = out.find(' ', at + 8);
        if (time_end != std::string_view::npos &&
            out.compare(time_end, field.size(), field) == 0) {
            ++count;
        }
    }
    return count;
}

// A counter of at least three: GOOD.
bool three_requests(const scada_value& value) {
    return good(value) && value.value >= 3;
}

// The channel connected: GOOD, CONNECTED (2), its owner up.
bool connected_up(const scada_value& value) {
    return good(value) && !owner_down(value) &&
           std::bit_cast<std::int64_t>(value.value) == 2;
}

class SystemTags : public DriverProcess {
protected:
    // GOOD, with the value bits `bits`.
    ::testing::AssertionResult is(const std::string& name, std::uint64_t bits) {
        const scada_value value = read(handle(name));
        if (good(value) && value.value == bits) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << ": quality " << int{value.quality} << ", value "
               << value.value;
    }
    ::testing::AssertionResult is_i64(const std::string& name,
                                      std::int64_t number) {
        return is(name, std::bit_cast<std::uint64_t>(number));
    }
    // GOOD, a FLOAT64 above `low`.
    ::testing::AssertionResult above(const std::string& name, double low) {
        const scada_value value = read(handle(name));
        if (good(value) && as_f64(value) > low) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << ": quality " << int{value.quality} << ", value "
               << as_f64(value);
    }
    // GOOD, a FLOAT64 of at least `low`.
    ::testing::AssertionResult at_least(const std::string& name, double low) {
        const scada_value value = read(handle(name));
        if (good(value) && as_f64(value) >= low) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << ": quality " << int{value.quality} << ", value "
               << as_f64(value);
    }
    // GOOD, an INT64 above 0.
    ::testing::AssertionResult positive(const std::string& name) {
        const scada_value value = read(handle(name));
        if (good(value) && as_i64(value) > 0) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << ": quality " << int{value.quality} << ", value "
               << as_i64(value);
    }
    // `channel` connected, its owner up, and its `connects` 1: a life that
    // counts from 0.
    // `driver` shows `channel` connected, stops cleanly, and connected
    // once in its life: `connects` as the stop wrote it (D-389).
    ::testing::AssertionResult connected_once(const std::string& channel,
                                              ChildProcess& driver) {
        if (!eventually(handle("sys.drv." + channel + ".state"),
                        connected_up)) {
            return ::testing::AssertionFailure() << channel << " not connected";
        }
        if (const ::testing::AssertionResult stopped = stops_cleanly(driver);
            !stopped) {
            return stopped;
        }
        return ended("sys.drv." + channel + ".connects", 1, 1);
    }
    // A simulator and a driver running against it.
    struct Running {
        ChildProcess sim;
        ChildProcess driver;
    };
    // d1 read in the fast group from the simulator's unit 1 and d2
    // disabled, observed once the simulator has seen three requests of d1.
    // The counters are written every 10 s (D-389): a test that reads them
    // while the driver runs waits for that write itself.
    std::optional<Running> live_and_disabled() {
        start_tagd({{.name = "line1", .tags = {"d1.v", "d2.v"}}});
        std::optional<ChildProcess> sim =
            start_sim({"--set", "1", "0", "0", "7"});
        if (!sim.has_value()) {
            return std::nullopt;
        }
        std::vector<std::string> disabled = device("d2", 2, "0");
        disabled.emplace_back("--disabled");
        std::optional<ChildProcess> driver =
            start_driver(joined(tcp_channel("line1", port_of(*sim)),
                                device("d1", 1, "0"), disabled));
        if (!driver.has_value()) {
            return std::nullopt;
        }
        observe();
        if (!prints_times(*sim, "request ", 3)) {
            ADD_FAILURE() << driver->err();
            return std::nullopt;
        }
        return Running{.sim = std::move(*sim), .driver = std::move(*driver)};
    }
    // GOOD, a FLOAT64 from 0 to `most`, a whole number of tenths, once d1's
    // counters were written after its first answers (every 10 s, D-389).
    ::testing::AssertionResult response_in_tenths(const std::string& name,
                                                  double most) {
        if (!eventually(handle("sys.dev.d1.requests"), three_requests)) {
            return ::testing::AssertionFailure() << "no counters written";
        }
        const scada_value value = read(handle(name));
        const double number = as_f64(value);
        if (good(value) && number >= 0.0 && number <= most &&
            std::abs((number * 10.0) - std::round(number * 10.0)) < 1e-6) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << ": quality " << int{value.quality} << ", value "
               << number;
    }
    // BAD with NOT_INIT, as the walk of 9.1 wrote it.
    ::testing::AssertionResult not_initialised(const std::string& name) {
        const scada_value value = read(handle(name));
        if (value.quality == SCADA_QUALITY_BAD &&
            (value.quality_flags & SCADA_FLAG_NOT_INIT) != 0) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << ": quality " << int{value.quality} << ", flags "
               << value.quality_flags;
    }
    // The first of `results` that failed, else success.
    static ::testing::AssertionResult all(
        std::initializer_list<::testing::AssertionResult> results) {
        for (const ::testing::AssertionResult& result : results) {
            if (!result) {
                return result;
            }
        }
        return ::testing::AssertionSuccess();
    }
    // After the stop, which writes every counter at once (D-389): the
    // counter `name` ended between `least` and `most`. The process is gone,
    // so its tags are OWNER_DOWN and the value alone is read.
    ::testing::AssertionResult ended(const std::string& name,
                                     std::uint64_t least, std::uint64_t most) {
        const std::uint64_t value = read(handle(name)).value;
        if (value >= least && value <= most) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << " ended at " << value << ", not " << least << " to "
               << most;
    }
    // Each of `names` GOOD and 0.
    ::testing::AssertionResult zero(std::initializer_list<const char*> names) {
        for (const char* name : names) {
            const ::testing::AssertionResult held = is(name, 0);
            if (!held) {
                return held;
            }
        }
        return ::testing::AssertionSuccess();
    }
};

TEST_F(SystemTags, ShowTheChannelAndItsDevices) {
    // A device read in the fast group and a disabled one: the counters of
    // 11.1 move for the first, and the second shows DISABLED (3.5).
    std::optional<Running> run = live_and_disabled();
    if (!run.has_value()) {
        FAIL() << "no simulator or no driver";
    }
    // The rate counts complete seconds only, and the counters are written
    // every 10 s (D-146, D-389): the rate is waited for, not read once.
    EXPECT_TRUE(eventually(handle("sys.drv.line1.requests_per_s"),
                           [](const scada_value& value) {
                               return good(value) && as_f64(value) > 0.0;
                           }))
        << "requests_per_s stayed 0";
    // The channel: connected (2) once, never refused.
    EXPECT_TRUE(
        all({is_i64("sys.drv.line1.state", 2), is("sys.drv.line1.connects", 1),
             zero({"sys.drv.line1.refused_connects", "sys.drv.line1.secured"}),
             above("sys.drv.line1.requests_per_s", 0.0),
             above("sys.drv.line1.period.fast", 0.0)}));
    // d1 RUNNING (3) and answering; d2 DISABLED (0), never asked.
    EXPECT_TRUE(
        all({is_i64("sys.dev.d1.state", 3), positive("sys.dev.d1.last_ok_time"),
             is("sys.dev.d1.requests_per_scan", 1),
             zero({"sys.dev.d1.errors", "sys.dev.d1.timeouts",
                   "sys.dev.d1.exceptions", "sys.dev.d1.refusals",
                   "sys.dev.d1.points_absent", "sys.dev.d1.pacing_limited",
                   "sys.dev.d2.requests"}),
             is_i64("sys.dev.d2.state", 0)}));
    EXPECT_TRUE(stops_cleanly(run->driver));
}

TEST_F(SystemTags, AnAverageIsInTenthsAndTheUnbuiltTagsAreNotInitialised) {
    std::optional<Running> run = live_and_disabled();
    if (!run.has_value()) {
        FAIL() << "no simulator or no driver";
    }
    // A local answer: within the device's 500 ms time-out, in tenths of a
    // ms (review S1, S4).
    EXPECT_TRUE(response_in_tenths("sys.dev.d1.response_ms", 500.0));
    // The validator's other device tags, which no slice built yet writes,
    // read NOT_INIT from the walk of 9.1 (review S2).
    for (const SystemTag& tag : UNWRITTEN_DEVICE_TAGS) {
        EXPECT_TRUE(not_initialised("sys.dev.d1." + std::string(tag.signal)));
        EXPECT_TRUE(not_initialised("sys.dev.d2." + std::string(tag.signal)));
    }
    EXPECT_TRUE(stops_cleanly(run->driver));
}

TEST_F(SystemTags, TheStopLeavesEveryStateNotConnected) {
    // The stop closed the connection, and the states say so before the
    // process ended: the channel not connected, d1 CONNECTING (1), d2
    // DISABLED, the configuration no longer applied (review M3). The read
    // adds OWNER_DOWN only.
    std::optional<Running> run = live_and_disabled();
    if (!run.has_value()) {
        FAIL() << "no simulator or no driver";
    }
    ASSERT_TRUE(stops_cleanly(run->driver));
    EXPECT_EQ(as_i64(read(handle("sys.drv.line1.state"))), 0);
    EXPECT_EQ(as_i64(read(handle("sys.dev.d1.state"))), 1);
    EXPECT_EQ(as_i64(read(handle("sys.dev.d2.state"))), 0);
    EXPECT_EQ(as_i64(read(handle("sys.dev.d1.pacing_limited"))), 0);
    EXPECT_EQ(as_i64(read(handle("sys.proc.drv-test.config_state"))), 0);
}

TEST_F(SystemTags, TheStopWritesTheCountersLastValues) {
    // The period holds back a counter's newest value up to 10 s; the
    // stop writes it, so that `requests` after the stop is every request
    // the simulator received from the driver (D-146).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "7"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    ASSERT_TRUE(prints_times(*sim, "request ", 3)) << driver->err();
    // Stopped while the tag is behind the simulator: a value held back.
    const std::uint64_t shown = read(handle("sys.dev.d1.requests")).value;
    ASSERT_TRUE(prints_times(*sim, "request ", shown + 1));
    ASSERT_TRUE(stops_cleanly(*driver));
    // Every request is printed before the simulator sees the close: a FIN,
    // or a reset when the stop abandoned a read in flight (`Worker::serve`).
    ASSERT_TRUE(sim->wait_for_output(saw_the_close, WAIT_LIMIT)) << sim->out();
    const std::size_t received = count_of(sim->out(), "request ");
    EXPECT_EQ(read(handle("sys.dev.d1.requests")).value, received)
        << sim->out();
}

// The point of the simulator's unit 1, read: GOOD, 7.
bool read_seven(const scada_value& value) {
    return good_with(value, 7);
}

// A counter written at least once after a request: GOOD, at least 1.
bool counted_one(const scada_value& value) {
    return good(value) && value.value >= 1;
}

TEST_F(SystemTags, AStateIsWrittenInTheStepThatChangedIt) {
    // One device in the slow group (10 s): its state RUNNING is written in
    // the step of its first answer, with the point, not at the next second
    // (D-146).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "7"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "2")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    ASSERT_TRUE(eventually(handle("d1.v"), read_seven)) << driver->err();
    const std::int64_t answered = read(handle("d1.v")).update_time_ns;
    const scada_value state = read(handle("sys.dev.d1.state"));
    EXPECT_EQ(as_i64(state), 3);  // RUNNING
    EXPECT_LT(state.update_time_ns - answered, 500'000'000);
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(SystemTags, ACounterIsWrittenWithinItsPeriodOfAChange) {
    // One device in the idle group (60 s): nothing else wakes the worker.
    // Its `requests` is written within the counters' period (10 s, D-389)
    // of its first answer, with 1.5 s of slack: the worker wakes for it, and
    // waits neither for the next poll, 60 s later, nor for a cap of every
    // wait, a third of the stall limit: 5 s with a connect timeout of 5 s,
    // after the due time (2.6; D-146).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "7"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(joined(
        tcp_channel("line1", port_of(*sim), "5000"), device("d1", 1, "3")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    ASSERT_TRUE(eventually(handle("d1.v"), read_seven)) << driver->err();
    const std::int64_t answered = read(handle("d1.v")).update_time_ns;
    ASSERT_TRUE(eventually(handle("sys.dev.d1.requests"), counted_one));
    EXPECT_LT(read(handle("sys.dev.d1.requests")).update_time_ns - answered,
              11'500'000'000);
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(SystemTags, ACounterIsWrittenAtMostOnceEvery10s) {
    // The fast group (200 ms) counts five requests a second: two writes of
    // `requests` in a row are the period, 10 s, apart, less the scheduling
    // slack (11.1, test 34; D-389).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "7"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    const std::uint32_t tag = handle("sys.dev.d1.requests");
    ASSERT_TRUE(eventually(tag, [](const auto& value) {
        return good(value) && value.value >= 1;
    }));
    // The first write after the start's, then the next.
    std::vector<std::int64_t> times{read(tag).update_time_ns};
    const std::uint64_t before = read(tag).value;
    ASSERT_TRUE(eventually(tag, [before](const scada_value& value) {
        return value.value != before;
    }));
    times.push_back(read(tag).update_time_ns);
    for (std::size_t index = 1; index < times.size(); ++index) {
        EXPECT_GE(times[index] - times[index - 1], 9'900'000'000) << index;
    }
    EXPECT_TRUE(stops_cleanly(*driver));
}

// The channel connecting: CONNECTING (1).
bool connecting(const scada_value& value) {
    return good(value) && as_i64(value) == 1;
}

// The channel not connected: DISCONNECTED (0).
bool disconnected(const scada_value& value) {
    return good(value) && as_i64(value) == 0;
}

TEST_F(SystemTags, AConnectThatWaitsIsConnectingAndWakesTheReaders) {
    // A listener whose queue is full: each connect waits its 1 s time-out.
    // `state` 1 is written and the readers woken before the connect, which
    // blocks the worker (D-146; review S4): a read right after a notify of
    // the driver sees it. The first attempt may overlap the notify of
    // READY=1, so the check is on a later one: after READY, once an attempt
    // was seen and ended.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    const LocalPort waiting(true);
    auto driver = start_driver(
        joined(tcp_channel("line1", waiting.port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    const std::uint32_t state = handle("sys.drv.line1.state");
    ASSERT_TRUE(eventually(state, connecting)) << driver->err();
    ASSERT_TRUE(eventually(state, disconnected));
    EXPECT_TRUE(notified_while(state, connecting)) << driver->err();
    EXPECT_EQ(as_i64(read(handle("sys.dev.d1.state"))), 1);  // CONNECTING
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(SystemTags, TheirValuesAreWrittenBeforeReady) {
    // 9.1: "Diagnostic tags are written with their current values" before
    // READY=1. The first connect waits 3 s, so no step after READY wrote
    // them (review S4).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    const LocalPort waiting(true);
    auto driver = start_driver(joined(
        tcp_channel("line1", waiting.port(), "3000"), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    EXPECT_TRUE(all({is("sys.dev.d1.requests_per_scan", 1),
                     zero({"sys.dev.d1.requests", "sys.drv.line1.connects",
                           "sys.drv.line1.secured"})}));
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(SystemTags, ADeadDeviceShowsItsTimeoutsAndItsDemotion) {
    // d1's unit never answers: its time-outs are counted and it is DEMOTED
    // (4); d2 on the same line runs on (review S4).
    start_tagd({{.name = "line1", .tags = {"d1.v", "d2.v"}}});
    auto sim = start_sim({"--set", "2", "0", "0", "7", "--silent", "1"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver =
        start_driver(joined(tcp_channel("line1", port_of(*sim)),
                            device("d1", 1, "0", "100"), device("d2", 2, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(eventually(handle("sys.dev.d1.state"), [](const auto& value) {
        return good(value) && as_i64(value) == 4;
    })) << driver->err();
    // Three time-outs of d1, as the simulator saw the requests: the fourth
    // is sent once the third has timed out. The counters are read as the
    // stop wrote them (D-389).
    EXPECT_TRUE(sim->wait_for_output(
        [](std::string_view out) { return requests_to_unit(out, 1) >= 4; },
        WAIT_LIMIT))
        << sim->out();
    EXPECT_TRUE(is_i64("sys.dev.d2.state", 3));
    EXPECT_TRUE(stops_cleanly(*driver));
    EXPECT_TRUE(all({ended("sys.dev.d1.timeouts", 3,
                           std::numeric_limits<std::uint64_t>::max()),
                     ended("sys.dev.d2.timeouts", 0, 0)}));
}

// #514: the observer asks for the driver's change ring, then, 250 ms
// later, for its tags region, both before the driver has made them. The
// look of scada_sub_next that finds the ring comes before the tags region
// is due for its own look again (a second after its ask), and after that
// scada_sub_next looks no more. Only the observer's own looks
// (scada_tag_status, TD 11.4 step 5) find the tags: without them d1.state
// reads BAD with OWNER_DOWN for the whole wait.
TEST_F(SystemTags, AnObserverThatAskedBeforeTheDriverStartedSeesItsState) {
    constexpr int SPACING_MS = 250;
    start_tagd({{.name = "line1", .tags = {"d1.v", "d2.v"}}});
    auto sim = start_sim({"--set", "2", "0", "0", "7", "--silent", "1"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    observe();
    // The ring is missing, so the wait ends without a change: the spacing
    // of the two asks is checked, not assumed.
    ASSERT_EQ(sub_next_code(SPACING_MS), SCADA_E_TIMEOUT);
    const std::uint32_t state = handle("sys.dev.d1.state");
    auto driver =
        start_driver(joined(tcp_channel("line1", port_of(*sim)),
                            device("d1", 1, "0", "100"), device("d2", 2, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(eventually(state, [](const auto& value) {
        return good(value) && as_i64(value) == 4;
    })) << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(SystemTags, AKilledDriversTagsAreOwnerDownAndTheNextLifeCountsAgain) {
    // A kill writes nothing: the tags read OWNER_DOWN. The next life starts
    // its counts again from 0 and connects once (review S4).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "7"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    const std::vector<std::string> args =
        joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0"));
    auto first = start_driver(args);
    if (!first.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    const std::uint32_t state = handle("sys.drv.line1.state");
    ASSERT_TRUE(eventually(state, connected_up));
    ASSERT_TRUE(killed(*first));
    EXPECT_TRUE(eventually(state, owner_down));
    auto second = start_driver(args);
    if (!second.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(connected_once("line1", *second));
}

TEST_F(DriverProcess, ASystemTagOfAnotherOwnerFailsTheStart) {
    // CS 12.5: a channel's system tags have the channel's owner. Here they
    // have the main thread's, which would make two writers (review S3).
    start_tagd(
        {{.name = "line1", .tags = {"d1.v"}, .system_owner = "drv-test"}});
    auto driver = start_driver(joined(
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(*driver,
                            "tag sys.drv.line1.state of channel line1 is "
                            "owned by drv-test, not by the owner of channel "
                            "line1"));
}

// `--refuse-write TAG VALUE SKIP` of scada-drv-test: the driver's system
// tag writes go through a write that refuses that one (review M4).
std::vector<std::string> refusing(const std::string& tag,
                                  const std::string& value,
                                  const std::string& skip) {
    return {"--refuse-write", tag, value, skip};
}

TEST_F(DriverProcess, ARefusedProcessTagWriteFailsTheStart) {
    // As a refused write of 9.1 (D-142): the tags would keep the previous
    // life's values (review M4).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto driver = start_driver(joined(
        refusing("sys.proc.drv-test.config_id", "0", "0"),
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(
        *driver, "the writes of the sys.proc tags of drv-test were refused"));
}

TEST_F(DriverProcess, ARefusedProcessTagWriteWhileRunningIsLogged) {
    // `config_state` APPLIED, written once READY=1 is sent, refused: the
    // driver runs on and the heartbeat logs the count (review M4).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto driver = start_driver(joined(
        refusing("sys.proc.drv-test.config_state", "1", "0"),
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(driver->wait_for_error(
        [](std::string_view err) {
            return has(
                std::string(err),
                R"(MESSAGE_ID="driver-writes-refused" OWNER="drv-test" COUNT="1")");
        },
        WAIT_LIMIT))
        << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(DriverProcess, ADisabledChannelsRefusedWriteIsLogged) {
    // A disabled channel writes its system tags once; a refusal is counted
    // and logged as a running channel's (review M4).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    std::vector<std::string> channel =
        tcp_channel("line1", LocalPort(false).port());
    channel.emplace_back("--disabled");
    auto driver =
        start_driver(joined(refusing("sys.dev.d1.requests_per_scan", "1", "0"),
                            channel, device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(driver->wait_for_error(
        [](std::string_view err) {
            return has(
                std::string(err),
                R"(MESSAGE_ID="driver-writes-refused" CHANNEL="line1" COUNT="1")");
        },
        WAIT_LIMIT))
        << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(DriverProcess, AWorkersRefusedStopWriteIsLoggedAtTheStop) {
    // d1 CONNECTING (1) is written once before it connects, and again at
    // the stop: the second is refused. No heartbeat follows the stop, so
    // the count is logged once every worker returned (review M4).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "7"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    auto driver = start_driver(joined(refusing("sys.dev.d1.state", "1", "1"),
                                      tcp_channel("line1", port_of(*sim)),
                                      device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    ASSERT_TRUE(eventually(handle("d1.v"), read_seven)) << driver->err();
    ASSERT_TRUE(stops_cleanly(*driver));
    EXPECT_TRUE(
        has(driver->err(),
            R"(MESSAGE_ID="driver-writes-refused" CHANNEL="line1" COUNT="1")"))
        << driver->err();
}

TEST_F(DriverProcess, TheMainThreadsRefusedStopWriteIsLoggedAtTheStop) {
    // `config_state` LOADING (0) is written at the start and again at the
    // stop: the second is refused and logged at once (review M4).
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto driver = start_driver(joined(
        refusing("sys.proc.drv-test.config_state", "0", "1"),
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    ASSERT_TRUE(stops_cleanly(*driver));
    EXPECT_TRUE(
        has(driver->err(),
            R"(MESSAGE_ID="driver-writes-refused" OWNER="drv-test" COUNT="1")"))
        << driver->err();
}

TEST_F(DriverProcess, TheProcessOwnersTagsAreWrittenNotInitialisedFirst) {
    // 9.1 for the main thread's owner (D-146; review M8): a tag of that
    // owner that no code of the driver writes holds a previous life's GOOD
    // value; once the driver is ready it reads BAD with NOT_INIT, from the
    // walk of the owner's slots.
    add_process_tag("sys.proc.drv-test.spare");
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    ASSERT_TRUE(write_as_driver("sys.proc.drv-test.spare", 5));
    auto driver = start_driver(joined(
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    const scada_value spare = read(handle("sys.proc.drv-test.spare"));
    EXPECT_EQ(spare.quality, SCADA_QUALITY_BAD);
    EXPECT_NE(spare.quality_flags & SCADA_FLAG_NOT_INIT, 0);
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(DriverProcess, AMissingProcessTagFailsTheStart) {
    omit_tag("sys.proc.drv-test.log_dropped");
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto driver = start_driver(joined(
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(
        *driver, "the tag set has no tag sys.proc.drv-test.log_dropped"));
}

TEST_F(DriverProcess, AMistypedDeviceOrPeriodTagFailsTheStart) {
    const std::vector<std::string> args = joined(
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0"));
    retype_tag("sys.dev.d1.requests", "bool");
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto device_tag = start_driver(args);
    if (!device_tag.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(
        *device_tag, "tag sys.dev.d1.requests is not of its type (11.1)"));
    whole_tag_sets();
    retype_tag("sys.drv.line1.period.fast", "int64");
    const std::vector<ChannelTags> channels{
        {.name = "line1", .tags = {"d1.v"}}};
    restart_tagd(&channels);
    auto period = start_driver(args);
    if (!period.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(
        *period, "tag sys.drv.line1.period.fast is not of its type (11.1)"));
}

TEST_F(DriverProcess, ARefusedConnectIsCountedOnTheChannel) {
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    const LocalPort refusing(false);
    auto driver = start_driver(
        joined(tcp_channel("line1", refusing.port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(eventually(
        handle("sys.drv.line1.refused_connects"),
        [](const auto& value) { return good(value) && value.value >= 1; }));
    EXPECT_EQ(read(handle("sys.drv.line1.connects")).value, 0U);
    // Not connected (0) between the attempts; each refused attempt is 1 for
    // no longer than its refusal (review, the delta check).
    EXPECT_TRUE(eventually(
        handle("sys.drv.line1.state"),
        [](const auto& value) { return good(value) && as_i64(value) == 0; }));
    EXPECT_EQ(as_i64(read(handle("sys.dev.d1.state"))), 1);  // CONNECTING
    EXPECT_EQ(read(handle("sys.dev.d1.requests")).value, 0U);
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(SystemTags, OfADisabledChannelShowItWasNeverConnected) {
    // A disabled channel has no engine: its system tags are written once
    // at its start (9.1, D-146), the channel disconnected, its device
    // DISABLED, every count 0 but what a scan of the plan would send.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    std::vector<std::string> off =
        tcp_channel("line1", LocalPort(false).port());
    off.emplace_back("--disabled");
    auto driver = start_driver(joined(off, device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    EXPECT_TRUE(is_i64("sys.drv.line1.state", 0));  // disconnected
    EXPECT_TRUE(is_i64("sys.dev.d1.state", 0));     // DISABLED
    EXPECT_TRUE(is("sys.dev.d1.requests_per_scan", 1));
    EXPECT_TRUE(
        zero({"sys.drv.line1.connects", "sys.drv.line1.refused_connects",
              "sys.drv.line1.secured", "sys.drv.line1.requests_per_s",
              "sys.drv.line1.period.fast", "sys.dev.d1.requests",
              "sys.dev.d1.last_ok_time", "sys.dev.d1.pacing_limited"}));
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(DriverProcess, AChannelWithoutDevicesIsOwnedByItsSystemTags) {
    // No point tag to learn the owner from: the channel's state tag gives
    // it (D-146).
    start_tagd({{.name = "line1", .tags = {}}});
    auto driver = start_driver(tcp_channel("line1", LocalPort(false).port()));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    EXPECT_TRUE(good(read(handle("sys.drv.line1.state"))));
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(DriverProcess, AMissingOrMistypedSystemTagFailsTheStart) {
    // CS 12.5: a tag set lists the system tags; one that lacks one, or
    // gives one another type, does not run the driver (D-146).
    const std::vector<std::string> args = joined(
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0"));
    start_tagd({{.name = "line1", .tags = {"d1.v"}, .system_tags = false}});
    auto missing = start_driver(args);
    if (!missing.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(
        fails_start(*missing, "the tag set has no tag sys.drv.line1.state"));
    // Every channel system tag, all INT64: `connects` is UINT64.
    std::vector<std::string> all_int64;
    all_int64.reserve(CHANNEL_SYSTEM_TAGS.size());
    for (const SystemTag& tag : CHANNEL_SYSTEM_TAGS) {
        all_int64.push_back("sys.drv.line1." + std::string(tag.signal));
    }
    const std::vector<ChannelTags> mistyped{
        {.name = "line1", .tags = {"d1.v"}, .system_tags = false}};
    restart_tagd(&mistyped, all_int64);
    auto wrong = start_driver(args);
    if (!wrong.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(
        *wrong, "tag sys.drv.line1.connects is not of its type (11.1)"));
}

TEST_F(SystemTags, OfTheProcessAreTheMainThreads) {
    // `sys.proc.drv-test.*`, owner `drv-test`, written by the main thread
    // (D-146): no real-time thread, no `config_id` until the compile step,
    // APPLIED (1) once READY=1 is sent, every count 0. The owner has no
    // channel and is no unused owner.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto driver = start_driver(joined(
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    ASSERT_TRUE(eventually(handle("sys.proc.drv-test.config_state"),
                           [](const scada_value& value) {
                               return good(value) && as_i64(value) == 1;
                           }));
    EXPECT_TRUE(
        zero({"sys.proc.drv-test.realtime", "sys.proc.drv-test.config_id",
              "sys.proc.drv-test.stale_outcomes",
              "sys.proc.drv-test.answers_dropped",
              "sys.proc.drv-test.safe_unjournalled",
              "sys.proc.drv-test.log_dropped"}));
    EXPECT_TRUE(stops_cleanly(*driver));
}

TEST_F(DriverProcess, TheMainThreadsOwnerIsNoChannels) {
    // CS 12.5: the owner named like the process is the main thread's; a
    // channel on it would be its second writer (TD 13.2).
    start_tagd({{.name = "line1", .tags = {"d1.v"}, .owner = "drv-test"}});
    auto driver = start_driver(joined(
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(
        *driver, "channel line1 writes owner drv-test, the main thread's"));
}

TEST_F(DriverProcess, ATagSetWithoutTheProcessOwnerFailsTheStart) {
    without_process_tags();
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto driver = start_driver(joined(
        tcp_channel("line1", LocalPort(false).port()), device("d1", 1, "0")));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(fails_start(
        *driver, "the tag set has no owner drv-test for the sys.proc tags"));
}

TEST_F(DriverProcess, StaleAfterMaxAgeAndClearedByTheNextRead) {
    // 7.5: a point of the 1 s group with `max_age` 300 ms goes STALE
    // between its reads; the next read clears it.
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    auto sim = start_sim({"--set", "1", "0", "0", "9"});
    if (!sim.has_value()) {
        FAIL() << "no simulator";
    }
    std::vector<std::string> point = device("d1", 1, "1");
    point.insert(point.end(), {"--max-age-ms", "300"});
    auto driver =
        start_driver(joined(tcp_channel("line1", port_of(*sim)), point));
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    const std::uint32_t tag = handle("d1.v");
    const auto fresh = [](const auto& value) { return good_with(value, 9); };
    ASSERT_TRUE(eventually(tag, fresh));
    EXPECT_TRUE(eventually(tag, stale));
    EXPECT_TRUE(eventually(tag, fresh));
    EXPECT_TRUE(eventually(tag, stale));
    EXPECT_TRUE(stops_cleanly(*driver));
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

}  // namespace
}  // namespace scada::test::driver_it
