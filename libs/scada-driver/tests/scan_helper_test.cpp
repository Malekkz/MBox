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
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "../src/channel_end.h"
#include "../src/channel_opener.h"
#include "../src/command_link.h"
#include "../src/helper_mailbox.h"
#include "../src/scan_engine.h"
#include "../src/system_tags.h"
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
// The points of d1 by index: `button` 0 (line 3), `lamp` 1 (line 5),
// `horn` 2 (line 6); the outputs `lamp_cmd` 0 and `horn_cmd` 1.
constexpr std::uint32_t BUTTON = 0;
constexpr std::uint32_t LAMP = 1;
constexpr std::uint32_t HORN = 2;
// How long an exchange may be out before it is a stall (D-359).
constexpr std::int64_t STALL_NS =
    TEST_CALL_BOUND_NS + detail::HELPER_STALL_MARGIN_NS;

std::string tree() {
    return one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n"
               "          - { name: horn, access: rw, storage: volatile, "
               "address: { line: 6, direction: output, at_start: hold } }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true }\n"
           "  - { name: horn_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.horn, no_feedback: true }\n";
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
        slot_.hand_over(state_.get(), true, TEST_CALL_BOUND_NS);
        holder_.store(state_.get());  // as HelperThread::hand_over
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
                                     mailbox_, clock_, nullptr, nullptr,
                                     &holder_);
    }
    // The state the helper holds: cleared by a call that answered GONE.
    [[nodiscard]] HalChannelState* held() const { return holder_.load(); }

    // The channel's slot, as the main thread reads it.
    [[nodiscard]] const ChannelSlot& slot() const { return slot_; }
    [[nodiscard]] DeviceStatus device_state() const {
        return link_.device(0).state();
    }

    [[nodiscard]] Order lamp_on(std::int64_t expiry_in_ns = 10'000'000'000) {
        return turn_on(LAMP, 0, expiry_in_ns);
    }
    [[nodiscard]] Order horn_on(std::int64_t expiry_in_ns = 10'000'000'000) {
        return turn_on(HORN, 1, expiry_in_ns);
    }
    [[nodiscard]] Order turn_on(std::uint32_t point, std::uint32_t output,
                                std::int64_t expiry_in_ns) {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = point;
        made.output = output;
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

    // The next scan at `at`, not a period later.
    void scan_at(std::int64_t at_ns) {
        now_ = at_ns - PERIOD_NS;
        scan();
    }
    [[nodiscard]] detail::ScanCounts counts() const {
        return engine_->counts(0);
    }
    // `last_status` of the channel's first device (11.1).
    [[nodiscard]] std::int64_t last_status() const {
        const detail::LocalChannel* const local = engine_->local(0);
        return local == nullptr ? -1 : local->devices.at(0).counts.last_status;
    }
    [[nodiscard]] std::size_t engine_pending() const {
        return engine_->pending_orders(0);
    }
    [[nodiscard]] detail::Demotions demotions() const {
        return engine_->demotions(0, 0);
    }
    // Served and scanned until the device is RUNNING, at most `limit`
    // times: how many it took, or `limit` + 1 if it never was.
    [[nodiscard]] std::uint32_t reads_until_running(std::uint32_t limit) {
        for (std::uint32_t read = 0; read < limit; ++read) {
            if (link_.device(0).state() == DeviceStatus::RUNNING) {
                return read;
            }
            (void)serve();
            scan();
        }
        return link_.device(0).state() == DeviceStatus::RUNNING ? limit
                                                                : limit + 1;
    }
    // Each order admitted, in turn.
    [[nodiscard]] bool admit_all(std::initializer_list<Order*> orders) {
        return std::all_of(orders.begin(), orders.end(), [this](Order* order) {
            return link_.admit(*order);
        });
    }
    // Served and scanned until an outcome is posted, at most `limit` times.
    [[nodiscard]] std::vector<detail::Outcome> answers_within(int limit) {
        std::vector<detail::Outcome> answered;
        for (int each = 0; each < limit && answered.empty(); ++each) {
            (void)serve();
            scan();
            answered = outcomes();
        }
        return answered;
    }
    // A slow helper's two exchanges: one answered just past the stall
    // bound (a stall, then its late result), one just within it.
    [[nodiscard]] bool slow_round() {
        scan_at(now_ + STALL_NS + 1);
        if (!serve()) {
            return false;
        }
        scan();
        scan_at(now_ + STALL_NS - PERIOD_NS);
        const bool served = serve();
        scan();
        return served;
    }
    // No device state RUNNING among those shown from `from` on.
    [[nodiscard]] ::testing::AssertionResult never_running_from(
        std::size_t from) const {
        const auto& shown = tags_.states();
        for (std::size_t each = from; each < shown.size(); ++each) {
            if (shown[each].second == DeviceStatus::RUNNING) {
                return ::testing::AssertionFailure() << "RUNNING at " << each;
            }
        }
        return ::testing::AssertionSuccess();
    }
    // `answered` is exactly `tickets`, each with `status`.
    static ::testing::AssertionResult are(
        const std::vector<detail::Outcome>& answered,
        std::initializer_list<std::uint64_t> tickets, std::uint8_t status) {
        if (answered.size() != tickets.size()) {
            return ::testing::AssertionFailure()
                   << answered.size() << " answers";
        }
        for (const detail::Outcome& each : answered) {
            if (std::find(tickets.begin(), tickets.end(), each.ticket) ==
                    tickets.end() ||
                each.status != status) {
                return ::testing::AssertionFailure()
                       << "ticket " << each.ticket << " status "
                       << int{each.status};
            }
        }
        return ::testing::AssertionSuccess();
    }

    // D-420 (#705): a READ_NOW of the button.
    [[nodiscard]] Order read_now(std::uint64_t ticket) {
        Order read{};
        read.ticket = ticket;
        read.device = 0;
        read.point = BUTTON;
        read.output = detail::NO_OUTPUT;
        read.epoch = link_.device(0).epoch();
        read.request.operation = SCADA_OP_READ_NOW;
        read.request.expiry_mono_ns = now_ + 100 * STALL_NS;
        return read;
    }
    // D-420: an exchange out carrying READ_NOW `OUT_READ` and the lamp's
    // write, with READ_NOW `WAITING_READ` and the horn's write taken while
    // it is out, waiting behind it. Their tickets in `out_write_` and
    // `waiting_write_`.
    void exchange_out_with_orders_waiting() {
        exchange_out();
        ASSERT_FALSE(HasFatalFailure());
        orders_waiting();
    }
    // The exchange out, with the lamp's write and READ_NOW `OUT_READ`.
    void exchange_out() {
        taken_over();
        ASSERT_TRUE(serve());  // the read out since the take-over
        Order lamp = lamp_on(100 * STALL_NS);
        Order read = read_now(OUT_READ);
        ASSERT_TRUE(admit_all({&lamp, &read}));
        scan();  // the read applied; the lamp's write and the READ_NOW out
        ASSERT_TRUE(outcomes().empty());
        ASSERT_TRUE(mailbox_.in_flight());
        out_write_ = lamp.ticket;
    }
    // The horn's write and READ_NOW `WAITING_READ`, taken behind it.
    void orders_waiting() {
        Order horn = horn_on(100 * STALL_NS);
        Order waiting = read_now(WAITING_READ);
        ASSERT_TRUE(admit_all({&horn, &waiting}));
        scan();  // both taken, behind the exchange
        ASSERT_TRUE(outcomes().empty());
        ASSERT_EQ(engine_pending(), 2U);
        waiting_write_ = horn.ticket;
    }
    // Served and scanned until `stop` is done, at most `limit` times: the
    // outcomes posted meanwhile.
    [[nodiscard]] std::vector<detail::Outcome> answers_until_done(
        std::uint64_t stop, int limit) {
        std::vector<detail::Outcome> answered;
        for (int each = 0; each < limit && !engine_->stop_done(stop); ++each) {
            (void)serve();
            scan();
            const std::vector<detail::Outcome> more = outcomes();
            answered.insert(answered.end(), more.begin(), more.end());
        }
        return answered;
    }
    // `answered` is the exchange's orders answered OK by its result and the
    // waiting ones ABORTED NOT_STARTED, nothing sent.
    [[nodiscard]] ::testing::AssertionResult applied_and_refused(
        const std::vector<detail::Outcome>& answered) const {
        std::vector<detail::Outcome> applied;
        std::vector<detail::Outcome> refused;
        for (const detail::Outcome& each : answered) {
            (each.status == SCADA_RESULT_OK ? applied : refused)
                .push_back(each);
        }
        if (const ::testing::AssertionResult ok_ones =
                are(applied, {OUT_READ, out_write_}, SCADA_RESULT_OK);
            !ok_ones) {
            return ok_ones;
        }
        if (const ::testing::AssertionResult refused_ones = are(
                refused, {WAITING_READ, waiting_write_}, SCADA_RESULT_ABORTED);
            !refused_ones) {
            return refused_ones;
        }
        return not_started(refused);
    }
    // `left` is the exchange's orders answered as at a stall: TIMEOUT
    // NO_RESPONSE, the write sent, the READ_NOW not.
    [[nodiscard]] ::testing::AssertionResult as_at_a_stall(
        const std::vector<detail::Outcome>& left) const {
        if (const ::testing::AssertionResult both =
                are(left, {OUT_READ, out_write_}, SCADA_RESULT_TIMEOUT);
            !both) {
            return both;
        }
        for (const detail::Outcome& each : left) {
            if (each.reason !=
                    static_cast<std::uint16_t>(Reason::NO_RESPONSE) ||
                each.sent != (each.ticket == out_write_)) {
                return ::testing::AssertionFailure()
                       << "ticket " << each.ticket << " reason " << each.reason
                       << " sent " << each.sent;
            }
        }
        return ::testing::AssertionSuccess();
    }
    static constexpr std::uint64_t OUT_READ = 77;
    static constexpr std::uint64_t WAITING_READ = 78;
    [[nodiscard]] std::uint64_t out_write() const { return out_write_; }
    [[nodiscard]] std::uint64_t waiting_write() const { return waiting_write_; }
    [[nodiscard]] ScanEngine& engine() { return *engine_; }
    // Every outcome of `answered` ABORTED NOT_STARTED with nothing sent.
    static ::testing::AssertionResult not_started(
        const std::vector<detail::Outcome>& answered) {
        for (const detail::Outcome& each : answered) {
            if (each.status != SCADA_RESULT_ABORTED ||
                each.reason !=
                    static_cast<std::uint16_t>(Reason::NOT_STARTED) ||
                each.sent) {
                return ::testing::AssertionFailure()
                       << "ticket " << each.ticket << " status "
                       << int{each.status} << " reason " << each.reason
                       << " sent " << each.sent;
            }
        }
        return ::testing::AssertionSuccess();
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
    std::atomic<HalChannelState*> holder_{nullptr};
    HelperMailbox mailbox_{3, 3};
    std::unique_ptr<ScanEngine> engine_;
    std::uint64_t tickets_ = 0;
    std::uint64_t out_write_ = 0;
    std::uint64_t waiting_write_ = 0;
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

// A FAILED call of a helper keeps the result of each line (13.5; D-411), as
// one on the scan thread: the order that moved its line is answered OK, the
// one whose line is not known NO_RESPONSE.
TEST_F(ScanHelperTest, AFailedCallOfAHelperKeepsTheResultOfEachLine) {
    taken_over();
    Order lamp = lamp_on();
    Order horn = horn_on();
    ASSERT_TRUE(admit_all({&lamp, &horn}));
    scan();  // a read is out
    ASSERT_TRUE(serve());
    scan();  // the read applied; both orders picked and posted
    lines().failed_at_write = 1;
    ASSERT_TRUE(serve());
    scan();  // the answers
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 2U);
    EXPECT_EQ(answered[0].ticket, lamp.ticket);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_OK);
    EXPECT_EQ(answered[1].status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(answered[1].reason,
              static_cast<std::uint16_t>(Reason::NO_RESPONSE));
    EXPECT_TRUE(answered[0].sent && answered[1].sent);
    EXPECT_EQ(counts().write_failures, 1U);
    EXPECT_EQ(device_state(), DeviceStatus::DEMOTED);
}

// REFUSED from a cycle call of a helper is taken as FAILED (13.5; #675), in
// the mailbox as on the scan thread: COMM_FAIL, a read failure, and FAILED
// as last_status.
TEST_F(ScanHelperTest, ARefusedReadOfAHelperIsTakenAsFailed) {
    lines().refusing_cycle = true;
    lines().failing_reads = 1;
    scan();  // the read is posted
    ASSERT_TRUE(serve());
    scan();  // its result applied
    EXPECT_TRUE(tags().has_flag(0, BUTTON, tag::QualityFlag::COMM_FAIL));
    EXPECT_EQ(counts().read_failures, 1U);
    EXPECT_EQ(last_status(), static_cast<std::int64_t>(HalStatus::FAILED));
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

// 107-f1b (DI 13.1; D-359): an exchange out for the call bound plus 1 s,
// with no call started since its post, is a stall, applied once as a failed
// read_inputs (D-344). One nanosecond less is not.
TEST_F(ScanHelperTest, AnExchangeOutForTheStallBoundIsAStallAndNotBefore) {
    taken_over();  // a read was just posted
    const std::int64_t posted = now();
    const std::uint64_t epoch = link().device(0).epoch();
    scan_at(posted + STALL_NS - 1);
    EXPECT_EQ(counts().helper_stalls, 0U);
    EXPECT_FALSE(counts().helper_stalled);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::RUNNING);
    scan_at(posted + STALL_NS);
    EXPECT_EQ(counts().helper_stalls, 1U);
    EXPECT_TRUE(counts().helper_stalled);
    EXPECT_EQ(counts().read_failures, 1U);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    EXPECT_NE(link().device(0).epoch(), epoch);
    EXPECT_EQ(tags().point(0, BUTTON).quality, tag::Quality::BAD);
}

// The stall is measured per call (the committee's ruling on 107-f1b, A): a
// request's calls run one after another, so from the later of the post and
// the start of the helper's call in progress. A call started half a second
// after the post is not a stall at the post's bound, and is one at its own:
// one nanosecond before it, not yet.
TEST_F(ScanHelperTest, AStallIsMeasuredFromTheCallInProgress) {
    taken_over();  // a read was just posted
    const std::int64_t posted = now();
    const std::int64_t started = posted + (STALL_NS / 2);
    mailbox().call_starts(started, detail::HelperCallKind::READ_INPUTS);
    scan_at(posted + STALL_NS);
    EXPECT_EQ(counts().helper_stalls, 0U);
    scan_at(started + STALL_NS - 1);
    EXPECT_EQ(counts().helper_stalls, 0U);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::RUNNING);
    scan_at(started + STALL_NS);
    EXPECT_EQ(counts().helper_stalls, 1U);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
}

// The late result's samples keep their own times (the SCADA ruling on Q1,
// condition 1): the time the helper's read was answered, never the scan's
// when it applies them.
TEST_F(ScanHelperTest, ALateResultsSamplesKeepTheirOwnTimes) {
    taken_over();
    lines().lines[3].level = true;
    scan_at(now() + STALL_NS);
    const std::int64_t answered = now();
    ASSERT_TRUE(serve());  // the late read, answered now
    scan_at(answered + (5 * PERIOD_NS));
    EXPECT_EQ(tags().point(0, BUTTON).value, 1);
    EXPECT_EQ(tags().point(0, BUTTON).time_ns,
              answered + SimClock::REALTIME_OFFSET_NS);
}

// A chronically slow helper (the SCADA ruling on Q1, condition 2): its
// calls return alternately just past the stall bound and just within it.
// Each stall restarts the count of OK reads, so the device stays DEMOTED,
// demoted once, never flapping to RUNNING; each stall is counted for the
// rate-limited record (StallLogTest).
TEST_F(ScanHelperTest, AChronicallySlowHelperStaysDemoted) {
    taken_over();
    const std::size_t shown_before = tags().states().size();
    constexpr int ROUNDS = 12;
    int rounds = 0;
    while (rounds < ROUNDS && slow_round()) {
        ++rounds;
    }
    EXPECT_EQ(rounds, ROUNDS);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    EXPECT_EQ(counts().helper_stalls, static_cast<std::uint64_t>(ROUNDS));
    EXPECT_EQ(demotions().count, 1U);  // DEMOTED once, and still
    EXPECT_TRUE(never_running_from(shown_before));
}

// A stall is applied once, however long the helper stays out: the epoch
// moves once and one failed call is counted.
TEST_F(ScanHelperTest, AStallIsAppliedOnce) {
    taken_over();
    scan_at(now() + STALL_NS);
    const std::uint64_t epoch = link().device(0).epoch();
    for (int each = 0; each < 50; ++each) {
        scan();
    }
    EXPECT_EQ(counts().helper_stalls, 1U);
    EXPECT_EQ(counts().read_failures, 1U);
    EXPECT_EQ(link().device(0).epoch(), epoch);
    EXPECT_TRUE(counts().helper_stalled);
}

// The orders out at a stall are answered TIMEOUT NO_RESPONSE, sent, once;
// the late result answers nothing more and only lands the write.
TEST_F(ScanHelperTest, AnOrderOutAtAStallIsAnsweredOnce) {
    taken_over();
    ASSERT_TRUE(serve());  // the read out since the take-over
    Order order = lamp_on(100 * STALL_NS);
    ASSERT_TRUE(link().admit(order));
    scan();  // the read applied; the order posted
    EXPECT_TRUE(outcomes().empty());
    scan_at(now() + STALL_NS);
    std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, order.ticket);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(answered[0].reason,
              static_cast<std::uint16_t>(Reason::NO_RESPONSE));
    EXPECT_TRUE(answered[0].sent);
    ASSERT_TRUE(serve());  // the write lands late
    EXPECT_TRUE(lines().lines[5].level);
    EXPECT_EQ(answers_over(1), 0U);  // never answered twice
}

// A READ_NOW out at a stall is answered as after a failed read, once.
TEST_F(ScanHelperTest, AReadNowOutAtAStallIsAnsweredOnce) {
    taken_over();
    ASSERT_TRUE(serve());
    Order read{};
    read.ticket = 77;
    read.device = 0;
    read.point = BUTTON;
    read.output = detail::NO_OUTPUT;
    read.epoch = link().device(0).epoch();
    read.request.operation = SCADA_OP_READ_NOW;
    read.request.expiry_mono_ns = now() + 100 * STALL_NS;
    ASSERT_TRUE(link().admit(read));
    scan();  // the read applied; the next posted, the READ_NOW with it
    EXPECT_TRUE(outcomes().empty());
    scan_at(now() + STALL_NS);
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, 77U);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_TIMEOUT);
    // One taken during the stall waits for a read posted after it, not the
    // late one.
    read.ticket = 78;
    read.request.expiry_mono_ns = now() + 100 * STALL_NS;
    ASSERT_TRUE(link().admit(read));
    scan();
    ASSERT_TRUE(serve());
    EXPECT_EQ(answers_over(1), 0U);
    ASSERT_TRUE(serve());
    scan();
    const std::vector<detail::Outcome> later = outcomes();
    ASSERT_EQ(later.size(), 1U);
    EXPECT_EQ(later[0].ticket, 78U);
    EXPECT_EQ(later[0].status, SCADA_RESULT_OK);
}

// A late result is applied for what it says: an OK read delivers its
// inputs and counts toward the return, RUNNING after RECOVERY_CYCLES OK
// reads in a row (D-344), the late one the first.
TEST_F(ScanHelperTest, ALateOkResultIsAppliedAndTheDevicesReturn) {
    taken_over();
    lines().lines[3].level = true;
    scan_at(now() + STALL_NS);
    ASSERT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    ASSERT_TRUE(serve());
    scan();
    EXPECT_FALSE(counts().helper_stalled);
    EXPECT_EQ(tags().point(0, BUTTON).quality, tag::Quality::GOOD);
    EXPECT_EQ(tags().point(0, BUTTON).value, 1);
    // The late read was the first of the RECOVERY_CYCLES.
    EXPECT_EQ(reads_until_running(2 * detail::RECOVERY_CYCLES),
              detail::RECOVERY_CYCLES - 1);
    EXPECT_EQ(counts().helper_stalls, 1U);
}

// An order taken while the helper is stalled is not held for it: its
// device is DEMOTED with a new epoch, so it is refused at once with
// nothing sent (3.5; D-359), the exchange still out.
TEST_F(ScanHelperTest, AnOrderTakenDuringAStallIsRefusedAtOnce) {
    taken_over();
    Order order = lamp_on(100 * STALL_NS);  // checked while RUNNING
    scan_at(now() + STALL_NS);
    (void)outcomes();
    ASSERT_TRUE(link().admit(order));
    scan();
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, order.ticket);
    EXPECT_NE(answered[0].status, SCADA_RESULT_OK);
    EXPECT_FALSE(answered[0].sent);
    EXPECT_TRUE(mailbox().in_flight());
    ASSERT_TRUE(serve());
    EXPECT_FALSE(lines().lines[5].level);  // never written
    EXPECT_EQ(answers_over(1), 0U);
}

// An order taken while an exchange is out, and not in it, is answered
// EXPIRED at its expiry with nothing sent, not when the exchange returns.
TEST_F(ScanHelperTest, AnOrderWaitingForTheExchangeIsAnsweredAtItsExpiry) {
    taken_over();  // a read is out, not served
    Order order = lamp_on(3 * PERIOD_NS + PERIOD_NS / 2);
    ASSERT_TRUE(link().admit(order));
    EXPECT_EQ(answers_over(3), 0U);
    scan();  // its expiry has passed
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, order.ticket);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_EXPIRED);
    EXPECT_FALSE(answered[0].sent);
    ASSERT_TRUE(serve());
    EXPECT_EQ(answers_over(2), 0U);
    EXPECT_FALSE(lines().lines[5].level);
}

// The sweep keeps the places of the batch out: an order of the lamp
// behind the lamp's order out expires and leaves `pending`, and the horn's
// order after it, also out, is still answered by its own write, not the
// lamp's next order, which moves into the horn's old place.
TEST_F(ScanHelperTest, TheSweepKeepsTheBatchsPlaces) {
    taken_over();
    ASSERT_TRUE(serve());  // the read out since the take-over
    Order first = lamp_on();
    Order waiting = lamp_on(3 * PERIOD_NS + PERIOD_NS / 2);
    Order horn = horn_on();
    Order next = lamp_on();
    ASSERT_TRUE(admit_all({&first, &waiting, &horn, &next}));
    // `first` and `horn` out; `waiting` and `next` behind `first`.
    EXPECT_EQ(answers_over(3), 0U);
    scan();  // `waiting` expired and swept
    EXPECT_TRUE(are(outcomes(), {waiting.ticket}, SCADA_RESULT_EXPIRED));
    ASSERT_TRUE(serve());
    scan();
    EXPECT_TRUE(are(outcomes(), {first.ticket, horn.ticket}, SCADA_RESULT_OK));
    EXPECT_TRUE(lines().lines[5].level && lines().lines[6].level);
}

// The sweep and the orders the stop claimed at the post (the C++ review of
// PR 590): `first` (the lamp) is written; `horn`, picked with it, was
// claimed by the stop, so it is not written and leaves the queue with the
// result (`dropped`); `waiting`, behind `first`, expires while the exchange
// is out and is swept from below `horn`'s place, and so is `horn`'s own
// expiry passing. Each order is answered once, by the engine or the stop,
// and the queue ends empty.
TEST_F(ScanHelperTest, TheSweepKeepsTheStopsClaimsInPlace) {
    taken_over();  // a read is out, not served
    Order first = lamp_on();
    Order waiting = lamp_on(4 * PERIOD_NS + PERIOD_NS / 2);
    Order horn = horn_on(4 * PERIOD_NS + PERIOD_NS / 2);
    ASSERT_TRUE(admit_all({&first, &waiting, &horn}));
    scan();  // taken while the read is out: none picked
    ASSERT_TRUE(link().stop_claim(horn.cell, horn.sequence));
    ASSERT_TRUE(serve());
    scan();  // `first` posted; `horn` claimed by the stop; `waiting` waits
    EXPECT_EQ(engine_pending(), 3U);
    EXPECT_EQ(answers_over(2), 0U);
    scan();  // `waiting` (and `horn`) past their expiry while out
    EXPECT_TRUE(are(outcomes(), {waiting.ticket}, SCADA_RESULT_EXPIRED));
    // `waiting` swept; `first` out and `horn` the stop's stay for the result.
    ASSERT_EQ(engine_pending(), 2U);
    ASSERT_TRUE(serve());
    scan();
    EXPECT_TRUE(are(outcomes(), {first.ticket}, SCADA_RESULT_OK));
    EXPECT_EQ(engine_pending(), 0U);
    EXPECT_FALSE(lines().lines[6].level);  // the horn never written
    EXPECT_EQ(answers_over(3), 0U);
}

// After the return, a new order is written.
TEST_F(ScanHelperTest, AnOrderAfterTheReturnIsWritten) {
    taken_over();
    scan_at(now() + STALL_NS);
    ASSERT_LE(reads_until_running(2 * detail::RECOVERY_CYCLES),
              detail::RECOVERY_CYCLES);
    (void)outcomes();
    Order order = lamp_on();
    ASSERT_TRUE(link().admit(order));
    EXPECT_TRUE(are(answers_within(4), {order.ticket}, SCADA_RESULT_OK));
    EXPECT_TRUE(lines().lines[5].level);
}

// D-420 (#705), A1 and A2: at a reload's end, with an exchange out, the
// orders waiting behind it are refused at once, ABORTED NOT_STARTED with
// nothing sent; the end is not done until the exchange's own orders are
// answered by its result, each once.
TEST_F(ScanHelperTest, AnEndRefusesWhatWaitsAndWaitsForTheExchange) {
    exchange_out_with_orders_waiting();
    ASSERT_FALSE(HasFatalFailure());
    const std::uint64_t end =
        engine().request_channel_end(detail::ChannelEnd{});
    scan();
    const std::vector<detail::Outcome> refused = outcomes();
    EXPECT_TRUE(
        are(refused, {WAITING_READ, waiting_write()}, SCADA_RESULT_ABORTED));
    EXPECT_TRUE(not_started(refused));
    EXPECT_FALSE(engine().stop_done(end));
    scan();
    EXPECT_FALSE(engine().stop_done(end)) << "the exchange is still out";
    ASSERT_TRUE(serve());
    scan();
    const std::vector<detail::Outcome> answered = outcomes();
    EXPECT_TRUE(are(answered, {OUT_READ, out_write()}, SCADA_RESULT_OK));
    EXPECT_TRUE(engine().stop_done(end));
    EXPECT_EQ(engine_pending(), 0U);
    EXPECT_EQ(answers_over(2), 0U);  // never answered twice
    EXPECT_EQ(link().in_flight(), 0U);
}

// D-420: the stop (SIGTERM) settles the same way, its rows' own rules kept
// (A5): the waiting orders refused at once, the exchange's answered by its
// result, and the stop done only after both and the rows.
TEST_F(ScanHelperTest, AStopRefusesWhatWaitsAndWaitsForTheExchange) {
    exchange_out_with_orders_waiting();
    ASSERT_FALSE(HasFatalFailure());
    const std::uint64_t stop = engine().request_fail_safe_shutdown();
    scan();
    const std::vector<detail::Outcome> refused = outcomes();
    EXPECT_TRUE(
        are(refused, {WAITING_READ, waiting_write()}, SCADA_RESULT_ABORTED));
    EXPECT_TRUE(not_started(refused));
    EXPECT_FALSE(engine().stop_done(stop));
    const std::vector<detail::Outcome> answered = answers_until_done(stop, 4);
    EXPECT_TRUE(engine().stop_done(stop));
    EXPECT_TRUE(are(answered, {OUT_READ, out_write()}, SCADA_RESULT_OK));
    EXPECT_EQ(link().in_flight(), 0U);
}

// D-420, A4: the end's bound passed with the exchange still out. The
// engine's owner, the scan paused, answers what is left: the exchange's
// orders as at a stall (the write TIMEOUT NO_RESPONSE, sent; the READ_NOW as
// after a failed read), the waiting ones ABORTED NOT_STARTED. Each once: the
// late result answers nothing more.
TEST_F(ScanHelperTest, WhatIsLeftIsAnsweredOnceAsAtAStall) {
    exchange_out_with_orders_waiting();
    ASSERT_FALSE(HasFatalFailure());
    (void)engine().request_channel_end(detail::ChannelEnd{});
    scan();
    EXPECT_EQ(outcomes().size(), 2U);  // the waiting ones (above)
    engine().answer_left(now());
    EXPECT_TRUE(as_at_a_stall(outcomes()));
    EXPECT_EQ(engine_pending(), 0U);
    EXPECT_EQ(link().in_flight(), 0U);
    ASSERT_TRUE(serve());  // the late result
    engine().answer_left(now());
    EXPECT_TRUE(outcomes().empty());
}

// D-420, A4: a result already in the mailbox when the owner answers what
// is left is applied for what it says.
TEST_F(ScanHelperTest, WhatIsLeftTakesAResultAlreadyIn) {
    exchange_out_with_orders_waiting();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(serve());
    engine().answer_left(now());
    EXPECT_TRUE(applied_and_refused(outcomes()));
    EXPECT_EQ(link().in_flight(), 0U);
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

    // Served with the chip going away at write `write` of the call (the test
    // HAL's gone_at_write): true when the helper answered and made no read
    // after the call that answered GONE.
    [[nodiscard]] ::testing::AssertionResult served_gone_at(
        std::uint32_t write) {
        lines().gone_at_write = write;
        int reads = 0;
        lines().before_read = [&reads] { ++reads; };
        const bool served = serve();
        lines().before_read = nullptr;
        if (!served) {
            return ::testing::AssertionFailure() << "nothing to serve";
        }
        if (reads != 0) {
            return ::testing::AssertionFailure() << "a read after the GONE";
        }
        return ::testing::AssertionSuccess();
    }

    // Taken over, then both orders admitted, picked and posted in one
    // request to the helper.
    void orders_out(Order& lamp, Order& horn) {
        taken_over();
        // After the take-over: its new epoch is the one check 8 reads.
        lamp = lamp_on();
        horn = horn_on();
        ASSERT_TRUE(link().admit(lamp));
        ASSERT_TRUE(link().admit(horn));
        scan();  // a read is out
        ASSERT_TRUE(serve());
        scan();  // the read applied; both orders picked and posted
    }

    // Ended (13.5; D-406): the helper let the state go before its answer,
    // and the scan, which took it, gave it back: the slot reads GONE with
    // no state, for the main thread to close; the end counted once, the
    // device CONNECTING.
    [[nodiscard]] ::testing::AssertionResult ended() const {
        if (held() != nullptr) {
            return ::testing::AssertionFailure() << "the helper holds it";
        }
        if (slot().status() != detail::OpenStatus::GONE ||
            slot().state() != nullptr) {
            return ::testing::AssertionFailure() << "not given back";
        }
        if (counts().gone != 1U || device_state() != DeviceStatus::CONNECTING) {
            return ::testing::AssertionFailure() << "not ended once";
        }
        return ::testing::AssertionSuccess();
    }
};

// Two answers: `went` OK, the other REJECTED COMM_FAIL with nothing sent.
::testing::AssertionResult went_then_not_written(
    const std::vector<detail::Outcome>& answered, std::uint64_t went) {
    if (answered.size() != 2) {
        return ::testing::AssertionFailure() << answered.size() << " answers";
    }
    for (const detail::Outcome& each : answered) {
        const bool right = each.ticket == went ? each.status == SCADA_RESULT_OK
                                               : not_written(each);
        if (!right) {
            return ::testing::AssertionFailure() << "ticket " << each.ticket;
        }
    }
    return ::testing::AssertionSuccess();
}

// GONE on a channel served by a helper ends it as on the scan thread
// (13.5; D-406): the call that answered it is the channel's last, the
// writes before the failing line request keep their results and their
// orders' answers, the rest are answered not written by a device already
// CONNECTING.
TEST_F(ScanHelperGoneTest, AGoneWriteOfAHelperEndsTheChannel) {
    Order lamp{};
    Order horn{};
    orders_out(lamp, horn);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(served_gone_at(1));  // the lamp's write goes, then the chip
    EXPECT_TRUE(lines().lines[5].level);
    EXPECT_FALSE(lines().lines[6].level);
    scan();  // the answer applied
    EXPECT_TRUE(ended());
    EXPECT_TRUE(went_then_not_written(outcomes(), lamp.ticket));
    // Nothing is posted again while it is gone.
    scan();
    EXPECT_FALSE(mailbox().in_flight());
}

// The same for a read: the channel ends, its inputs 5.2's ABSENT, with no
// COMM_FAIL.
TEST_F(ScanHelperGoneTest, AGoneReadOfAHelperEndsTheChannel) {
    taken_over();
    lines().gone.store(true);
    scan();  // a read is out
    ASSERT_TRUE(serve());
    scan();  // its GONE applied
    EXPECT_TRUE(ended());
    EXPECT_FALSE(tags().has_flag(0, BUTTON, tag::QualityFlag::COMM_FAIL));
}

// A READ_NOW taken while the read that answers GONE is out is answered
// TIMEOUT NO_RESPONSE at the end too (8.14; D-406): none can reach the
// device now, and none waits for a read that never comes.
TEST_F(ScanHelperGoneTest, AReadNowTakenWhileAGoneReadIsOutIsAnswered) {
    taken_over();
    lines().gone.store(true);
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
    scan();  // taken while the read is out
    ASSERT_TRUE(serve());
    scan();  // its GONE applied
    ASSERT_TRUE(ended());
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, 99U);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_TIMEOUT);
}

// A GONE answered after a stall (13.1, 13.5; D-406): the late result ends
// the channel all the same.
TEST_F(ScanHelperGoneTest, ALateGoneAfterAStallEndsTheChannel) {
    taken_over();
    lines().gone.store(true);
    scan();  // a read is out
    scan_at(now() + STALL_NS + 1);
    ASSERT_EQ(counts().helper_stalls, 1U);
    EXPECT_EQ(device_state(), DeviceStatus::DEMOTED);
    ASSERT_TRUE(serve());
    scan();
    EXPECT_TRUE(ended());
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
