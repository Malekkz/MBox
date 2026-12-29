// The exchange between the scan thread and a helper (driver interface
// contract 2.7, 13.1, 13.5; D-359): one exchange in flight, results taken
// only by their own sequence, the helper's calls in 13.5's order.
#include "helper_mailbox.h"

#include "compile_fixture.h"
#include "hal_fixture.h"
#include "sim_transport.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/transport.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>

namespace scada::driver::detail {
namespace {

using scada::driver::test::HalCompiled;
using scada::driver::test::SimClock;
using scada::driver::test::TestHal;
using scada::driver::test::TestLines;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

// One device: input `button` (line 3, point 0) and output `lamp` (line 5,
// point 1), opened on the test HAL.
class Opened {
public:
    explicit Opened(TestHal& hal) {
        HalCompiled compiled = test::compile_with(
            hal, test::one_device(
                     "          - { name: button, address: { line: 3, "
                     "direction: input } }\n"
                     "          - { name: lamp, access: rw, storage: volatile, "
                     "address: { line: 5, direction: output, at_start: hold } "
                     "}\n") +
                     "outputs:\n"
                     "  - { name: lamp_cmd, area: a, safe_state: off, kind: "
                     "single, target: d1.lamp, no_feedback: true }\n");
        EXPECT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        EXPECT_EQ(
            hal.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
    }
    [[nodiscard]] const CompiledChannel& channel() const {
        return config_.channels.at(0);
    }
    [[nodiscard]] HalChannelState& state() { return *state_; }
    [[nodiscard]] const Clock& clock() const { return clock_; }
    void advance_to(std::int64_t time_ns) { clock_.advance_to(time_ns); }

private:
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    SimClock clock_;
};

constexpr std::uint32_t LAMP = 1;  // the output's point within the channel

TEST(HelperMailbox, OneExchangeIsInFlightUntilItsResultIsTaken) {
    HelperMailbox mailbox(2, 4);
    EXPECT_FALSE(mailbox.in_flight());
    EXPECT_EQ(mailbox.posted_at(), 0);
    EXPECT_EQ(mailbox.take(), nullptr);  // nothing posted
    EXPECT_EQ(mailbox.next(), nullptr);  // nothing to serve

    HelperRequest& request = mailbox.request();
    request.read = true;
    mailbox.post(1'000);
    EXPECT_TRUE(mailbox.in_flight());
    EXPECT_EQ(mailbox.posted_at(), 1'000);
    EXPECT_EQ(mailbox.take(), nullptr);  // not answered yet

    const HelperRequest* served = mailbox.next();
    ASSERT_NE(served, nullptr);
    EXPECT_TRUE(served->read);
    EXPECT_EQ(mailbox.next(), nullptr);  // one request is served once
    mailbox.result().sample_count = 3;
    mailbox.answer();

    const HelperResult* result = mailbox.take();
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->sample_count, 3U);
    EXPECT_FALSE(mailbox.in_flight());
    EXPECT_EQ(mailbox.posted_at(), 0);
    EXPECT_EQ(mailbox.take(), nullptr);  // taken once
}

TEST(HelperMailbox, ANewRequestStartsEmpty) {
    HelperMailbox mailbox(2, 1);
    HelperRequest& first = mailbox.request();
    first.safe_count = 1;
    first.write_count = 2;
    first.read = true;
    mailbox.post(1);
    (void)mailbox.next();
    mailbox.answer();
    ASSERT_NE(mailbox.take(), nullptr);
    const HelperRequest& second = mailbox.request();
    EXPECT_EQ(second.safe_count, 0U);
    EXPECT_EQ(second.write_count, 0U);
    EXPECT_FALSE(second.read);
    EXPECT_EQ(mailbox.outputs(), 2U);
    EXPECT_EQ(mailbox.points(), 1U);
}

// Two threads, 10^5 exchanges: every result the scan takes is its own
// request's, none is taken twice and none is missed. The thread sanitizer
// checks the ownership windows.
TEST(HelperMailbox, TwoThreadsExchangeInOrder) {
    constexpr std::uint64_t EXCHANGES = 100'000;
    HelperMailbox mailbox(1, 1);
    std::atomic<bool> done{false};
    std::thread helper([&] {
        while (!done.load(std::memory_order_acquire)) {
            const HelperRequest* request = mailbox.next();
            if (request == nullptr) {
                std::this_thread::yield();
                continue;
            }
            // Echo the request's write value into the result.
            HelperResult& result = mailbox.result();
            result.sample_count = request->write_count;
            result.dropped = request->writes[0].value.pattern;
            mailbox.answer();
        }
    });
    std::uint64_t taken = 0;
    for (std::uint64_t each = 1; each <= EXCHANGES; ++each) {
        HelperRequest& request = mailbox.request();
        request.writes[0].value.pattern = each;
        request.write_count = 1;
        mailbox.post(static_cast<std::int64_t>(each));
        const HelperResult* result = nullptr;
        while ((result = mailbox.take()) == nullptr) {
            std::this_thread::yield();
        }
        ASSERT_EQ(result->dropped, each);
        ASSERT_EQ(result->sample_count, 1U);
        ++taken;
    }
    done.store(true, std::memory_order_release);
    helper.join();
    EXPECT_EQ(taken, EXCHANGES);
}

TEST(HelperMailbox, TheHelperCallsInTheContractsOrder) {
    TestLines lines;
    TestHal hal(lines);
    lines.lines[3].level = true;
    Opened setup(hal);
    HelperMailbox mailbox(1, 2);

    HelperRequest& request = mailbox.request();
    request.safe[0] = HalWrite{.point = LAMP, .value = RawValue{}};
    request.safe_count = 1;
    request.writes[0] =
        HalWrite{.point = LAMP, .value = RawValue{.pattern = 1, .number_u = 1}};
    request.write_count = 1;
    request.read = true;
    mailbox.post(1);
    ASSERT_TRUE(serve_request(hal, setup.channel(), setup.state(), mailbox,
                              setup.clock()));
    EXPECT_FALSE(serve_request(hal, setup.channel(), setup.state(), mailbox,
                               setup.clock()));  // served once

    const HelperResult* result = mailbox.take();
    ASSERT_NE(result, nullptr);
    ASSERT_TRUE(result->safe.made);
    ASSERT_TRUE(result->write.made);
    ASSERT_TRUE(result->read.made);
    EXPECT_EQ(result->safe.status, HalStatus::OK);
    EXPECT_EQ(result->write.status, HalStatus::OK);
    EXPECT_EQ(result->read.status, HalStatus::OK);
    EXPECT_EQ(result->safe_results[0], HalWriteResult::OK);
    EXPECT_EQ(result->write_results[0], HalWriteResult::OK);
    EXPECT_EQ(result->sample_count, 1U);  // the one input
    EXPECT_TRUE(lines.lines[5].level);    // the order's write came last
    // 13.5: set_safe_state before write_outputs.
    EXPECT_LT(lines.last_safe_call, lines.last_write_call);
}

// One request of a safe write and an order, both to the lamp, served; its
// result, null if it was not.
const HelperResult* serve_both(const TestHal& hal, Opened& opened,
                               HelperMailbox& mailbox) {
    HelperRequest& request = mailbox.request();
    request.safe[0] = HalWrite{.point = LAMP, .value = raw_bool(true)};
    request.safe_count = 1;
    request.writes[0] = HalWrite{.point = LAMP, .value = raw_bool(true)};
    request.write_count = 1;
    mailbox.post(1);
    (void)serve_request(hal, opened.channel(), opened.state(), mailbox,
                        opened.clock());
    return mailbox.take();
}

// A call that fails before it touches a line leaves its results as given:
// they read NOT_WRITTEN, never the OK of the request before (D-411).
TEST(HelperMailbox, AFailedCallNeverReadsAsTheLastRequestsOk) {
    TestLines lines;
    TestHal hal(lines);
    Opened opened(hal);
    HelperMailbox mailbox(1, 1);
    const HelperResult* result = serve_both(hal, opened, mailbox);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->safe_results.at(0), HalWriteResult::OK);
    EXPECT_EQ(result->write_results.at(0), HalWriteResult::OK);
    lines.failing_safe = 1;
    lines.failing_writes = 1;
    result = serve_both(hal, opened, mailbox);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->safe.status, HalStatus::FAILED);
    EXPECT_EQ(result->write.status, HalStatus::FAILED);
    EXPECT_EQ(result->safe_results.at(0), HalWriteResult::NOT_WRITTEN);
    EXPECT_EQ(result->write_results.at(0), HalWriteResult::NOT_WRITTEN);
}

TEST(HelperMailbox, ARequestWithNothingMakesNoCall) {
    TestLines lines;
    TestHal hal(lines);
    Opened setup(hal);
    HelperMailbox mailbox(1, 2);
    (void)mailbox.request();
    mailbox.post(1);
    ASSERT_TRUE(serve_request(hal, setup.channel(), setup.state(), mailbox,
                              setup.clock()));
    const HelperResult* result = mailbox.take();
    ASSERT_NE(result, nullptr);
    EXPECT_FALSE(result->safe.made);
    EXPECT_FALSE(result->write.made);
    EXPECT_FALSE(result->read.made);
    EXPECT_EQ(lines.write_calls, 0U);
}

// One request posted on `mailbox`, with a fail-safe write, an order's
// write and the read as asked, served at `at_ns`: the start the mailbox
// shows after it, or -1 if it was not served whole.
std::int64_t start_shown(HelperMailbox& mailbox, const TestHal& hal,
                         Opened& setup, std::int64_t at_ns, bool safe,
                         bool write, bool read) {
    HelperRequest& request = mailbox.request();
    if (safe) {
        request.safe[0] = HalWrite{.point = LAMP, .value = RawValue{}};
        request.safe_count = 1;
    }
    if (write) {
        request.writes[0] = HalWrite{
            .point = LAMP, .value = RawValue{.pattern = 1, .number_u = 1}};
        request.write_count = 1;
    }
    request.read = read;
    mailbox.post(1);
    setup.advance_to(at_ns);
    if (!serve_request(hal, setup.channel(), setup.state(), mailbox,
                       setup.clock()) ||
        mailbox.take() == nullptr) {
        return -1;
    }
    return mailbox.call_started();
}

// Each call publishes its start before it is made (DI 13.1, 0.45; D-359):
// the scan measures a stall from the later of the post and that start.
TEST(HelperMailbox, EachCallPublishesItsStart) {
    TestLines lines;
    TestHal hal(lines);
    Opened setup(hal);
    HelperMailbox mailbox(1, 2);
    EXPECT_EQ(mailbox.call_started(), 0);
    EXPECT_EQ(start_shown(mailbox, hal, setup, 5'000, false, false, true),
              5'000);
    EXPECT_EQ(start_shown(mailbox, hal, setup, 9'000, false, true, false),
              9'000);
    EXPECT_EQ(start_shown(mailbox, hal, setup, 12'000, true, false, false),
              12'000);
    // No call: no new start.
    EXPECT_EQ(start_shown(mailbox, hal, setup, 15'000, false, false, false),
              12'000);
}

// At a stop (D-359): once the stop flag is set, a request's writes are
// still made, which the stop's rows need, but not its read.
TEST(HelperMailbox, AtAStopTheWritesAreMadeAndNotTheRead) {
    TestLines lines;
    TestHal hal(lines);
    Opened setup(hal);
    HelperMailbox mailbox(1, 2);
    HelperRequest& request = mailbox.request();
    request.safe[0] = HalWrite{.point = LAMP, .value = RawValue{}};
    request.safe_count = 1;
    request.read = true;
    mailbox.post(1);
    const std::atomic<bool> stop{true};
    ASSERT_TRUE(serve_request(hal, setup.channel(), setup.state(), mailbox,
                              setup.clock(), &stop));
    const HelperResult* result = mailbox.take();
    ASSERT_NE(result, nullptr);
    EXPECT_TRUE(result->safe.made);
    EXPECT_FALSE(result->read.made);
}

// Given up on (D-359): after the call in progress, no further call and no
// answer.
TEST(HelperMailbox, AnAbandonedHelperMakesNoFurtherCallAndNoAnswer) {
    TestLines lines;
    TestHal hal(lines);
    Opened setup(hal);
    HelperMailbox mailbox(1, 2);
    HelperRequest& request = mailbox.request();
    request.safe[0] = HalWrite{.point = LAMP, .value = RawValue{}};
    request.safe_count = 1;
    request.writes[0] =
        HalWrite{.point = LAMP, .value = RawValue{.pattern = 1, .number_u = 1}};
    request.write_count = 1;
    request.read = true;
    mailbox.post(1);
    const std::atomic<bool> abandoned{true};
    ASSERT_TRUE(serve_request(hal, setup.channel(), setup.state(), mailbox,
                              setup.clock(), nullptr, &abandoned));
    EXPECT_EQ(lines.lines[5].safe_writes, 1U);  // the call it was in
    EXPECT_EQ(lines.write_calls, 0U);           // none after it
    EXPECT_EQ(mailbox.take(), nullptr);
    EXPECT_EQ(mailbox.call_in_progress(), HelperCallKind::NONE);
}

// A request with a safe write, an order's write and a read.
void post_all(HelperMailbox& mailbox) {
    HelperRequest& request = mailbox.request();
    request.safe[0] = HalWrite{.point = LAMP, .value = RawValue{}};
    request.safe_count = 1;
    request.writes[0] =
        HalWrite{.point = LAMP, .value = RawValue{.pattern = 1, .number_u = 1}};
    request.write_count = 1;
    request.read = true;
    mailbox.post(1);
}

// A result whose set_safe_state answered GONE and which holds nothing
// after it: no write call, every write NOT_WRITTEN, no read.
::testing::AssertionResult ended_at_safe(const HelperResult* result) {
    if (result == nullptr) {
        return ::testing::AssertionFailure() << "no answer";
    }
    if (!result->safe.made || result->safe.status != HalStatus::GONE) {
        return ::testing::AssertionFailure() << "set_safe_state not GONE";
    }
    if (result->write.made || result->read.made) {
        return ::testing::AssertionFailure() << "a call after the GONE";
    }
    if (result->write_results[0] != HalWriteResult::NOT_WRITTEN) {
        return ::testing::AssertionFailure() << "a write not made reads set";
    }
    return ::testing::AssertionSuccess();
}

// GONE (13.5; D-406): the call that answers it is the channel's last. The
// helper makes no further call, the order's write reads as not written, it
// lets the state go, then answers.
TEST(HelperMailbox, AGoneCallIsTheLastAndTheHelperLetsTheStateGo) {
    TestLines lines;
    TestHal hal(lines);
    Opened setup(hal);
    HelperMailbox mailbox(1, 2);
    // An earlier answer's OK must not be read again.
    mailbox.result().write_results[0] = HalWriteResult::OK;
    post_all(mailbox);
    lines.gone.store(true);
    int reads = 0;
    lines.before_read = [&reads] { ++reads; };
    std::atomic<HalChannelState*> holder{&setup.state()};
    ASSERT_TRUE(serve_request(hal, setup.channel(), setup.state(), mailbox,
                              setup.clock(), nullptr, nullptr, &holder));
    EXPECT_EQ(lines.write_calls, 0U);
    EXPECT_EQ(reads, 0);
    EXPECT_EQ(holder.load(), nullptr);
    EXPECT_TRUE(ended_at_safe(mailbox.take()));
}

// The same for a read: the helper lets the state go before its answer.
TEST(HelperMailbox, AGoneReadLetsTheStateGo) {
    TestLines lines;
    TestHal hal(lines);
    Opened setup(hal);
    HelperMailbox mailbox(1, 2);
    HelperRequest& request = mailbox.request();
    request.read = true;
    mailbox.post(1);
    lines.gone.store(true);
    std::atomic<HalChannelState*> holder{&setup.state()};
    ASSERT_TRUE(serve_request(hal, setup.channel(), setup.state(), mailbox,
                              setup.clock(), nullptr, nullptr, &holder));
    EXPECT_EQ(holder.load(), nullptr);
    const HelperResult* result = mailbox.take();
    ASSERT_NE(result, nullptr);
    EXPECT_TRUE(result->read.made);
    EXPECT_EQ(result->read.status, HalStatus::GONE);
}

// Given up on in the call that answered GONE (D-406, the abandon checked
// first): the helper neither lets the state go nor answers.
TEST(HelperMailbox, AnAbandonedHelperNeitherLetsAGoneStateGoNorAnswers) {
    TestLines lines;
    TestHal hal(lines);
    Opened setup(hal);
    HelperMailbox mailbox(1, 2);
    post_all(mailbox);
    lines.gone.store(true);
    const std::atomic<bool> abandoned{true};
    std::atomic<HalChannelState*> holder{&setup.state()};
    ASSERT_TRUE(serve_request(hal, setup.channel(), setup.state(), mailbox,
                              setup.clock(), nullptr, &abandoned, &holder));
    EXPECT_EQ(holder.load(), &setup.state());
    EXPECT_EQ(mailbox.take(), nullptr);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
