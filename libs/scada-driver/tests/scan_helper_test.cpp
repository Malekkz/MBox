// A helper channel on the scan (driver interface contract 13.1, 13.5;
// D-359): its calls posted in the mailbox and their answers applied one
// exchange later, by the code that applies the scan thread's own calls.
// The test serves the mailbox itself, as the helper would, so that each
// step is deterministic. Review by a person: command handling, fail-safe
// output behaviour.
#include <gtest/gtest.h>
#include <sys/eventfd.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "../src/channel_opener.h"
#include "../src/command_link.h"
#include "../src/helper_mailbox.h"
#include "../src/scan_engine.h"
#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "test_hal.h"

namespace scada::driver::test {
namespace {

using detail::ChannelSlot;
using detail::HelperMailbox;
using detail::Order;
using detail::OrderLink;
using detail::OrderWake;
using detail::ScanChannel;
using detail::ScanEngine;
using detail::ScanOrderHost;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::size_t CAPACITY = 4;
constexpr std::int64_t PERIOD_NS = 10'000'000;
// The points of d1 by index: `button` 0 (line 3), `lamp` 1 (line 5).
constexpr std::uint32_t BUTTON = 0;
constexpr std::uint32_t LAMP = 1;

std::string tree() {
    return one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true }\n";
}

// No AUTO and no controller: no fail-safe condition holds.
class Host final : public ScanOrderHost {
public:
    SCADA_RT [[nodiscard]] bool auto_allowed(
        std::uint32_t /*device*/, std::uint32_t /*output*/) noexcept override {
        return true;
    }
    SCADA_RT void fail_safe_read(std::uint32_t /*device*/,
                                 std::uint32_t /*output*/, std::int64_t /*now*/,
                                 detail::FailSafeRead& out) noexcept override {
        out = detail::FailSafeRead{};
    }
};

class ScanHelperTest : public ::testing::Test {
protected:
    // The tree the test compiles.
    [[nodiscard]] virtual std::string source() const { return tree(); }

    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, source());
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
        ASSERT_TRUE(wake_.valid());
        ASSERT_TRUE(link_.open(wake_.get(), OrderWake::POLLED).ok());
        // As the opener hands a helper channel over (D-359).
        slot_.hand_over(state_.get(), true);
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .slot = &slot_,
                        .mailbox = &mailbox_,
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto made = ScanEngine::create(hal_, channels, clock_);
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    // The take-over (its devices published RUNNING with a new epoch, D-344)
    // and its first exchange, so that an order made next carries the epoch
    // the scan will check.
    void taken_over() {
        scan();
        ASSERT_TRUE(serve());
        scan();
        (void)outcomes();
    }

    // One scan at the next period. The scan must make no HAL call of a
    // helper channel (D-359): every call while it runs is counted.
    void scan() {
        now_ += PERIOD_NS;
        clock_.advance_to(now_);
        lines_.forbid_calls = true;
        engine_->scan();
        lines_.forbid_calls = false;
    }
    void TearDown() override { EXPECT_EQ(lines_.forbidden_calls, 0U); }
    // The helper's turn: serves the request posted, if any.
    bool serve() {
        return detail::serve_request(hal_, config_.channels.at(0), *state_,
                                     mailbox_, clock_);
    }

    // The channel's slot, as the main thread reads it.
    [[nodiscard]] const ChannelSlot& slot() const { return slot_; }
    [[nodiscard]] DeviceStatus device_state() const {
        return link_.device(0).state();
    }

    [[nodiscard]] Order lamp_on(std::int64_t expiry_in_ns = 10'000'000'000) {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = LAMP;
        made.output = 0;
        made.list = OrderList::ON;
        made.epoch = link_.device(0).epoch();
        made.request.source = SCADA_SOURCE_OPERATOR;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + expiry_in_ns;
        made.value.written = bool_value(true);
        return made;
    }
    // The outcomes posted over `scans` scans, the helper not served.
    [[nodiscard]] std::size_t answers_over(int scans) {
        std::size_t answers = 0;
        for (int each = 0; each < scans; ++each) {
            scan();
            answers += outcomes().size();
        }
        return answers;
    }
    [[nodiscard]] std::vector<detail::Outcome> outcomes() {
        std::vector<detail::Outcome> taken;
        detail::Outcome outcome{};
        while (link_.take_outcome(outcome)) {
            taken.push_back(outcome);
        }
        return taken;
    }

    [[nodiscard]] TestLines& lines() { return lines_; }
    [[nodiscard]] RecordingTags& tags() { return tags_; }
    [[nodiscard]] OrderLink& link() { return link_; }
    [[nodiscard]] HelperMailbox& mailbox() { return mailbox_; }
    [[nodiscard]] std::int64_t now() const { return now_; }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    SimClock clock_;
    std::int64_t now_ = 1'000'000'000;
    RecordingTags tags_;
    Host host_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    OrderLink link_{CAPACITY, 1};
    ChannelSlot slot_;
    HelperMailbox mailbox_{2, 2};
    std::unique_ptr<ScanEngine> engine_;
    std::uint64_t tickets_ = 0;
};

TEST_F(ScanHelperTest, TheScanMakesNoHalCallOfAHelperChannel) {
    scan();
    scan();
    // Nothing served: the scan posted one request and waits for it.
    EXPECT_TRUE(mailbox().in_flight());
    EXPECT_EQ(lines().write_calls, 0U);
    EXPECT_EQ(tags().point(0, BUTTON).writes, 0);
}

TEST_F(ScanHelperTest, AnInputArrivesOneExchangeLater) {
    lines().lines[3].level = true;
    scan();  // the read is posted
    EXPECT_EQ(tags().point(0, BUTTON).writes, 0);
    ASSERT_TRUE(serve());
    scan();  // its result applied
    EXPECT_EQ(tags().point(0, BUTTON).writes, 1);
    EXPECT_EQ(tags().point(0, BUTTON).value, 1);
    EXPECT_EQ(tags().point(0, BUTTON).quality, tag::Quality::GOOD);
}

TEST_F(ScanHelperTest, AnOrderIsWrittenByTheHelperAndAnsweredOnce) {
    taken_over();
    Order order = lamp_on();
    ASSERT_TRUE(link().admit(order));
    // A read is out: the order is picked only once its result is in, one
    // exchange at a time (D-359).
    scan();
    EXPECT_FALSE(lines().lines[5].level);
    ASSERT_TRUE(serve());
    scan();  // the read applied; the order picked and posted
    EXPECT_TRUE(outcomes().empty());
    EXPECT_FALSE(lines().lines[5].level);
    ASSERT_TRUE(serve());
    EXPECT_TRUE(lines().lines[5].level);  // the helper wrote it
    scan();                               // the answer
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, order.ticket);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_OK);
    EXPECT_TRUE(answered[0].sent);
    EXPECT_EQ(tags().point(0, LAMP).quality, tag::Quality::UNCERTAIN);
    ASSERT_TRUE(serve());  // the next request: the read only
    scan();
    EXPECT_TRUE(outcomes().empty());
}

// The committee on the 107-f plan, point 4: an order out when its expiry
// passes is answered TIMEOUT NO_RESPONSE once; its late result answers
// nothing more, and only settles the line's tag.
TEST_F(ScanHelperTest, AnOrderOutAtItsExpiryIsAnsweredOnce) {
    taken_over();
    ASSERT_TRUE(serve());  // the read out since the take-over
    Order order = lamp_on(PERIOD_NS + PERIOD_NS / 2);
    ASSERT_TRUE(link().admit(order));
    scan();  // the read applied; the order posted, not yet expired
    EXPECT_TRUE(outcomes().empty());
    scan();  // expired while out: answered now
    std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(answered[0].reason,
              static_cast<std::uint16_t>(Reason::NO_RESPONSE));
    EXPECT_TRUE(answered[0].sent);
    ASSERT_TRUE(serve());  // the write lands late
    scan();
    EXPECT_TRUE(outcomes().empty());  // never answered twice
    EXPECT_TRUE(lines().lines[5].level);
    EXPECT_EQ(tags().point(0, LAMP).quality, tag::Quality::UNCERTAIN);
}

// D-359's latency bounds, with the helper served once per scan period
// (H = S = the period, C = the test HAL's call bound): an input within
// H + S + C, an order answered within 2 x (H + S + C), even when each
// arrives just after an exchange was posted.
constexpr std::int64_t ONE_WAY = PERIOD_NS + PERIOD_NS + TEST_CALL_BOUND_NS;

TEST_F(ScanHelperTest, AnInputArrivesWithinTheLatencyBound) {
    taken_over();  // a read was just posted
    lines().lines[3].level = true;
    const std::int64_t changed = now();
    while (tags().point(0, BUTTON).value != 1 && now() - changed <= ONE_WAY) {
        (void)serve();
        scan();
    }
    EXPECT_EQ(tags().point(0, BUTTON).value, 1);
    EXPECT_LE(now() - changed, ONE_WAY);
}

TEST_F(ScanHelperTest, AnOrderIsAnsweredWithinTheLatencyBound) {
    taken_over();  // a read was just posted: the order waits for it
    Order order = lamp_on();
    ASSERT_TRUE(link().admit(order));
    const std::int64_t admitted = now();
    std::vector<detail::Outcome> answered;
    while (answered.empty() && now() - admitted <= 2 * ONE_WAY) {
        (void)serve();
        scan();
        answered = outcomes();
    }
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_OK);
    EXPECT_LE(now() - admitted, 2 * ONE_WAY);
}

// An order out with the helper is not answered before its expiry, however
// many scans pass while it is out; once its expiry passes it is answered
// TIMEOUT once, and its late result answers nothing more (the C++ review of
// PR 584: `expire_in_flight` must read the order's expiry).
TEST_F(ScanHelperTest, AnOrderOutBeforeItsExpiryWaitsThenIsAnsweredOnce) {
    taken_over();
    ASSERT_TRUE(serve());  // the read out since the take-over
    Order order = lamp_on(5 * PERIOD_NS + PERIOD_NS / 2);
    ASSERT_TRUE(link().admit(order));
    scan();  // the order posted to the helper, which does not serve it yet
    // Out, and before its expiry: four scans answer nothing.
    EXPECT_EQ(answers_over(4), 0U);
    scan();  // its expiry has passed while it is out
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, order.ticket);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(answers_over(1), 0U);
    ASSERT_TRUE(serve());            // the write lands late
    EXPECT_EQ(answers_over(1), 0U);  // never answered twice
}

// A READ_NOW taken while a read is out waits for the next read (D-359).
TEST_F(ScanHelperTest, AReadNowTakenWhileAReadIsOutWaitsForTheNext) {
    scan();  // a read is out
    Order read{};
    read.ticket = 99;
    read.device = 0;
    read.point = BUTTON;
    read.output = detail::NO_OUTPUT;
    read.epoch = link().device(0).epoch();
    read.request.operation = SCADA_OP_READ_NOW;
    read.request.expiry_mono_ns = now() + 10'000'000'000;
    ASSERT_TRUE(link().admit(read));
    ASSERT_TRUE(serve());
    scan();  // the first read applied; the READ_NOW was not in it
    EXPECT_TRUE(outcomes().empty());
    ASSERT_TRUE(serve());
    scan();  // the read it waited for
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, 99U);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_OK);
}

// An order answered as one whose write was not made: REJECTED COMM_FAIL,
// nothing sent.
bool not_written(const detail::Outcome& outcome) {
    return outcome.status == SCADA_RESULT_REJECTED &&
           outcome.reason == static_cast<std::uint16_t>(Reason::COMM_FAIL) &&
           !outcome.sent;
}

// d1 with the button, the lamp, and a horn on line 6: two writes in one
// helper call.
class ScanHelperGoneTest : public ScanHelperTest {
protected:
    static constexpr std::uint32_t HORN = 2;

    [[nodiscard]] std::string source() const override {
        return one_device(
                   "          - { name: button, address: { line: 3, "
                   "direction: input } }\n"
                   "          - { name: lamp, access: rw, storage: volatile, "
                   "address: { line: 5, direction: output, at_start: hold } "
                   "}\n"
                   "          - { name: horn, access: rw, storage: volatile, "
                   "address: { line: 6, direction: output, at_start: hold } "
                   "}\n") +
               "outputs:\n"
               "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
               "target: d1.lamp, no_feedback: true }\n"
               "  - { name: horn_cmd, area: a, safe_state: off, kind: single, "
               "target: d1.horn, no_feedback: true }\n";
    }

    [[nodiscard]] Order horn_on() {
        Order made = lamp_on();
        made.point = HORN;
        made.output = 1;
        return made;
    }

    // Not ended: the slot does not read GONE, and its state is still
    // handed over, the helper's.
    [[nodiscard]] bool not_ended() const {
        return slot().status() != detail::OpenStatus::GONE &&
               slot().state() != nullptr;
    }
};

// GONE on a channel served by a helper is a failed call until 107-f2
// (D-359, D-351; the C++ re-check of PR 578): the channel is not ended and
// the helper keeps its state, the device is DEMOTED, not CONNECTING, and
// every order of the call is answered not written, the one whose line
// request went before the failing one included.
TEST_F(ScanHelperGoneTest, AGoneWriteOfAHelperIsAFailedCall) {
    taken_over();
    Order lamp = lamp_on();
    Order horn = horn_on();
    ASSERT_TRUE(link().admit(lamp));
    ASSERT_TRUE(link().admit(horn));
    scan();  // a read is out
    ASSERT_TRUE(serve());
    scan();  // the read applied; both orders picked and posted
    lines().gone_at_write = 1;  // the lamp's write goes, then the chip
    ASSERT_TRUE(serve());
    EXPECT_TRUE(lines().lines[5].level);
    scan();  // the answer applied
    EXPECT_TRUE(not_ended());
    EXPECT_EQ(device_state(), DeviceStatus::DEMOTED);
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 2U);
    EXPECT_TRUE(std::all_of(answered.begin(), answered.end(), not_written));
}

// The same for a read: a failed read, DEMOTED, the channel not ended.
TEST_F(ScanHelperGoneTest, AGoneReadOfAHelperIsAFailedRead) {
    taken_over();
    lines().gone.store(true);
    scan();  // a read is out
    ASSERT_TRUE(serve());
    scan();  // its GONE applied
    EXPECT_TRUE(not_ended());
    EXPECT_EQ(device_state(), DeviceStatus::DEMOTED);
    EXPECT_TRUE(tags().has_flag(0, BUTTON, tag::QualityFlag::COMM_FAIL));
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
