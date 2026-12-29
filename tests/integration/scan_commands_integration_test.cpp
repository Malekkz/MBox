// The orders of local I/O from a request to the line and back (#107 slice
// 107-c2a, D-335; driver interface contract 2.4, 8.2, 8.6, 13.2, 13.3): the
// product's scan thread, order link, command thread and tag writer, wired as
// `Driver::Impl` wires them, over the test HAL and scada-tagd, with the
// requester `cmd` on the real queues. scada-io itself refuses every
// configured output until 107-c2b (D-305), so what needs an output is shown
// here; its process tests with outputs are a condition of that slice.
// Review by a person: command handling.

#include "driver_fixture.h"
#include "hal_fixture.h"
#include "requester.h"
#include "test_hal.h"

#include "channel_thread.h"
#include "command_core.h"
#include "command_link.h"
#include "command_thread.h"
#include "fail_safe.h"
#include "pending_texts.h"
#include "scan_engine.h"
#include "scan_runner.h"
#include "system_tags.h"
#include "tag_host.h"
#include "tag_writer.h"

#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/failure.h"
#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

using scada::driver::CompiledConfig;
using scada::driver::CompiledOutput;
using scada::driver::ControlModel;
using scada::driver::FailSafeAction;
using scada::driver::Reason;
using scada::driver::SystemClock;
using scada::driver::detail::ChannelWatch;
using scada::driver::detail::CommandThread;
using scada::driver::detail::ControlRead;
using scada::driver::detail::FailSafeRead;
using scada::driver::detail::OrderLink;
using scada::driver::detail::OrderWake;
using scada::driver::detail::OutputHandles;
using scada::driver::detail::OutputWatch;
using scada::driver::detail::PendingRoom;
using scada::driver::detail::PointHandles;
using scada::driver::detail::RefusalHandover;
using scada::driver::detail::ScanBegin;
using scada::driver::detail::ScanRunner;
using scada::driver::detail::ScanThread;
using scada::driver::detail::SystemTagHandles;
using scada::driver::detail::TagHost;
using scada::driver::detail::TagWriter;
using scada::driver::detail::TargetRef;
using scada::driver::test::HalCompiled;
using scada::driver::test::TestHal;
using scada::driver::test::TestLines;

constexpr std::int64_t AUTO = 1;
constexpr std::int64_t MANUAL = 2;
constexpr std::int64_t PERIOD_NS = 2'000'000;
constexpr std::uint32_t LAMP_LINE = 5;
constexpr std::uint32_t GENERATION = 7;
constexpr std::uint64_t EPOCH = 4;
constexpr std::size_t CAPACITY = 3;
constexpr std::chrono::milliseconds NO_MORE{100};
constexpr std::chrono::milliseconds SHORT_LIFETIME{200};
constexpr unsigned REASON_SHIFT = 16;  // of protocol_error (8.7)
constexpr std::int64_t NONE = 0;       // `<output>.failsafe` (8.13.3)
constexpr std::int64_t APPLIED = 1;
constexpr std::int64_t PENDING = 2;
constexpr std::int64_t RECONNECT_NS = 10'000'000;  // 10 ms

// What a test changes of the wiring before it runs.
struct Wiring {
    ControlModel model = ControlModel::DIRECT;
    std::uint32_t scan_generation = GENERATION;
    std::uint64_t scan_epoch = EPOCH;
    // The panel tag the scan thread re-checks; the command thread reads
    // `area.panel` always.
    std::string scan_panel = "area.panel";
    bool open_fails = false;
    // The process whose heartbeat the fail-safe table judges; empty: the
    // output's request tag has no owner the driver could resolve.
    std::string controller = "control";
    std::int64_t grace_ns = 0;
    // The channel's back-off, least and most alike; 0: the tree's.
    std::int64_t reconnect_ns = 0;
    // The lamp has no safe value (`safe_state: hold`): a reopen requests it
    // as it is (D-351).
    bool no_safe_value = false;
    // The channel's first open is a REOPEN, as the driver marks a channel
    // whose device went GONE while its lines were held (D-351).
    bool reopen_first = false;
};

// Every record as `|KEY=VALUE` fields, for the tests of what is logged.
class RecordLines {
public:
    void add(std::string line) {
        const std::scoped_lock lock(mutex_);
        lines_.push_back(std::move(line));
    }
    // A record holds every one of `parts`.
    [[nodiscard]] bool has(const std::vector<std::string>& parts) {
        const std::scoped_lock lock(mutex_);
        return std::ranges::any_of(lines_, [&](const std::string& line) {
            return std::ranges::all_of(parts, [&](const std::string& part) {
                return line.find("|" + part + "|") != std::string::npos;
            });
        });
    }
    // The records that hold every one of `parts`.
    [[nodiscard]] std::size_t count(const std::vector<std::string>& parts) {
        const std::scoped_lock lock(mutex_);
        return static_cast<std::size_t>(
            std::ranges::count_if(lines_, [&](const std::string& line) {
                return std::ranges::all_of(parts, [&](const std::string& part) {
                    return line.find("|" + part + "|") != std::string::npos;
                });
            }));
    }

private:
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

class RecordSink final : public LogSink {
public:
    explicit RecordSink(RecordLines& lines) : lines_(&lines) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        std::string line = "|";
        for (const LogField& field : record.fields) {
            line.append(field.key).append("=").append(field.value).append("|");
        }
        lines_->add(std::move(line));
        return {};
    }

private:
    RecordLines* lines_;
};

class ScanCommands : public DriverProcess {
protected:
    ScanCommands() { process_name = "io"; }

    void SetUp() override {
        DriverProcess::SetUp();
        with_requester({.sources = {"cmd"},
                        .tags = {{"lamp_cmd.mode", "int64"},
                                 {"area.panel", "bool"},
                                 {"area.number", "int64"}},
                        .control_tags = {{"lamp_cmd.req_auto", "bool"}}});
        start_tagd({ChannelTags{.name = "c1",
                                .tags = {"lamp_cmd.failsafe"},
                                .owner = "io.scan",
                                .bool_tags = {"d1.button", "d1.lamp"}}});
        ASSERT_FALSE(HasFatalFailure());
        requester_ = Requester::attach(base().string(), {"cmd"}, "io");
        ASSERT_NE(requester_, nullptr);
        ASSERT_TRUE(requester_->write_int("lamp_cmd.mode", MANUAL));
        ASSERT_TRUE(requester_->write_bool("area.panel", false));
        ASSERT_TRUE(requester_->write_int("area.number", 0));
        control_starts();
        make_log();
        lines_.before_read = [this] { in_read(); };
    }

private:
    // Up, so that no test but the ones about it loses control.
    void control_starts() {
        const scada_attach_opts options{.base_dir = base().c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        ASSERT_EQ(scada_tag_attach_opts("control", &options, &control_),
                  SCADA_OK);
        ASSERT_EQ(scada_tag_heartbeat(control_), SCADA_OK);
    }
    // The main thread's log queue, whose records `logged` finds.
    void make_log() {
        constexpr std::size_t RECORDS = 64;
        Result<Logger> made = Logger::create(
            std::make_unique<RecordSink>(records_), {.component = "test"});
        ASSERT_TRUE(made.ok());
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue = logger_->make_queue(RECORDS);
        ASSERT_TRUE(queue.ok());
        main_log_ = std::move(queue).value();
    }

protected:
    void TearDown() override {
        release_scan();
        stop();
        command_.reset();
        if (runner_) {
            (void)runner_->close_all();
        }
        thread_.reset();
        runner_.reset();
        link_.reset();
        if (ctx_io_ != nullptr) {
            scada_tag_detach(ctx_io_);
        }
        requester_.reset();
        control_ends();
        DriverProcess::TearDown();
    }

    // The control process ends: it reads down from here on (TD 10.1).
    void control_ends() {
        if (control_ != nullptr) {
            scada_tag_detach(std::exchange(control_, nullptr));
        }
    }
    // scada-cmd's stand-in ends too, so the mode tag reads OWNER_DOWN.
    void requester_ends() { requester_.reset(); }

    // `lamp_cmd.failsafe` as the scan writes it (8.13.3).
    [[nodiscard]] std::int64_t fail_safe() {
        scada_value read{};
        const int code =
            scada_tag_read(ctx_io_, io_handle("lamp_cmd.failsafe"), &read);
        return code == SCADA_OK && read.quality == SCADA_QUALITY_GOOD
                   ? static_cast<std::int64_t>(read.value)
                   : -1;
    }
    // A look of the main thread, as its loop makes one per heartbeat: the
    // refused regions it saw, then the journal into the log.
    void main_thread_looks(std::uint64_t refused_now) {
        scada_map_status seen{};
        seen.refused_now = static_cast<decltype(seen.refused_now)>(refused_now);
        runner_->feed_refusal(SCADA_OK, seen);
        (void)runner_->poll(clock_.monotonic_ns());
    }
    // The main thread closes the channels, after `stop`.
    [[nodiscard]] std::size_t close_all() { return runner_->close_all(); }
    [[nodiscard]] bool logged(const std::vector<std::string>& parts) {
        EXPECT_TRUE(logger_->flush(std::chrono::seconds(30)).ok());
        return records_.has(parts);
    }
    [[nodiscard]] std::size_t records_with(
        const std::vector<std::string>& parts) {
        EXPECT_TRUE(logger_->flush(std::chrono::seconds(30)).ok());
        return records_.count(parts);
    }
    // The scan has completed `count` more cycles, whole ones.
    [[nodiscard]] bool scans(std::uint64_t count) {
        const std::uint64_t end = thread_->progress() + count + 1;
        return until([&] { return thread_->progress() >= end; });
    }
    // The fail-safe writes that reached the lamp's line. Stops both
    // threads, as `writes`.
    [[nodiscard]] std::uint32_t safe_writes() {
        release_scan();
        stop();
        return lines_.lines[LAMP_LINE].safe_writes;
    }

    // The scan's host for one device whose two outputs share the control
    // process, for the test's thread: both threads are stopped, since the
    // context is one thread's at a time.
    [[nodiscard]] std::unique_ptr<TagHost> host_of_two_outputs() {
        stop();
        std::uint16_t process = 0;
        EXPECT_EQ(scada_proc_resolve(ctx_io_, "control", &process), SCADA_OK);
        const OutputWatch watch{.mode = io_handle("lamp_cmd.mode"),
                                .controller = process};
        no_tags_ = std::make_unique<TagWriter>(
            ctx_io_, PointHandles{}, PendingRoom{}, SystemTagHandles{});
        return std::make_unique<TagHost>(
            ctx_io_, config_.channels.at(0), *no_tags_,
            ChannelWatch{.first = {0}, .outputs = {watch, watch}},
            no_refusals_);
    }
    [[nodiscard]] static ControlRead control_read(TagHost& host,
                                                  std::uint32_t output,
                                                  std::int64_t now) {
        FailSafeRead read{};
        host.fail_safe_read(0, output, now, read);
        return read.control;
    }

    // The driver's threads over the test HAL, running.
    [[nodiscard]] bool runs(const Wiring& wiring = {}) {
        run(wiring);
        return !HasFatalFailure();
    }

private:
    void run(const Wiring& wiring) {
        lines_.failing_open = wiring.open_fails;
        HalCompiled compiled = scada::driver::test::compile_with(
            hal_, scada::driver::test::io_tree("hold"));
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        config_.channels.at(0).max_pending_writes = CAPACITY;
        if (wiring.reconnect_ns > 0) {
            config_.channels.at(0).connection.reconnect_min_ns =
                wiring.reconnect_ns;
            config_.channels.at(0).connection.reconnect_max_ns =
                wiring.reconnect_ns;
        }
        CompiledOutput& lamp = output();
        lamp.model = wiring.model;
        lamp.local_blocks_auto = true;
        lamp.panel_input = "area.panel";
        lamp.panel_active = true;
        // The local defaults of 8.13.1: safe at once, and at the stop.
        lamp.fail_safe.on_control_loss = FailSafeAction::SAFE;
        lamp.fail_safe.control_loss_after_ns = 0;
        if (wiring.no_safe_value) {
            lamp.fail_safe.safe.reset();
            lamp.fail_safe.on_control_loss = FailSafeAction::HOLD;
            lamp.fail_safe.on_shutdown = FailSafeAction::HOLD;
        }
        const scada_attach_opts options{.base_dir = base().c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        ASSERT_EQ(scada_tag_attach_opts("io", &options, &ctx_io_), SCADA_OK);
        start_scan(wiring);
        ASSERT_FALSE(HasFatalFailure());
        start_commands();
    }

protected:
    // The next cycle's read is entered and held until `release_scan`: the
    // orders taken by then are answered, a later one waits in the link.
    [[nodiscard]] bool holds_scan() {
        held_.store(false, std::memory_order_release);
        hold_.store(true, std::memory_order_release);
        return until([this] { return held_.load(); });
    }
    void release_scan() { hold_.store(false, std::memory_order_release); }
    // The lamp's chip is unplugged: every HAL call answers GONE until the
    // main thread closes the channel (13.5).
    void unplug() { lines_.gone.store(true); }
    // Unplugged, seen CONNECTING, then opened again by the main thread's
    // looks and seen RUNNING.
    [[nodiscard]] bool gone_and_back() {
        using scada::driver::DeviceStatus;
        unplug();
        return until([this] {
                   return device_state() == DeviceStatus::CONNECTING;
               }) &&
               until([this] {
                   main_thread_looks(0);
                   return device_state() == DeviceStatus::RUNNING;
               });
    }

    // From the read the scan is held in on, `count` reads fail. Only while
    // it is held: the scan thread counts them.
    void fail_reads(std::uint32_t count) { lines_.failing_reads = count; }
    // The device's state, as check 8 reads it.
    [[nodiscard]] scada::driver::DeviceStatus device_state() const {
        return link_->device(0).state();
    }

    // Every request posted was taken: `count` orders are with the scan.
    [[nodiscard]] bool dispatched(std::size_t count) {
        return until([&] { return command_->held_by_workers() >= count; });
    }

    // Ends both threads in the driver's order (finish(), Q5).
    void stop() {
        if (command_) {
            (void)command_->begin_stop();
        }
        if (thread_) {
            thread_->request_stop();
            EXPECT_TRUE(until([this] { return thread_->join_if_returned(); }));
        }
        if (command_) {
            command_->stop();
        }
    }

    // Running, the scan held in a read and the link full of orders.
    [[nodiscard]] bool runs_held_and_full() {
        if (!runs() || !holds_scan()) {
            return false;
        }
        for (std::size_t order = 0; order < CAPACITY; ++order) {
            post(request(SCADA_OP_DIRECT, true));
        }
        return dispatched(CAPACITY);
    }

    // The write calls that reached the HAL and the lamp's level. Stops both
    // threads first, since the scan thread writes them while it runs: ask
    // only at a test's end.
    [[nodiscard]] std::uint32_t writes() {
        release_scan();
        stop();
        return lines_.write_calls;
    }
    [[nodiscard]] bool level() const { return lines_.lines[LAMP_LINE].level; }

    [[nodiscard]] scada_write_request request(
        std::uint8_t operation, bool value,
        std::uint8_t source = SCADA_SOURCE_OPERATOR) {
        scada_write_request made{};
        made.target_handle = requester_->handle("d1.lamp");
        made.operation = operation;
        made.source = source;
        made.value_type = SCADA_TYPE_BOOL;
        made.value = value ? 1 : 0;
        made.user_id = source == SCADA_SOURCE_OPERATOR ? 1 : 0;
        return made;
    }

    void post(
        const scada_write_request& request,
        std::chrono::milliseconds lifetime = Requester::DEFAULT_LIFETIME) {
        // The driver's main thread beats; without it the library takes the
        // process for down and refuses the post (TD 9.3).
        (void)scada_tag_heartbeat(ctx_io_);
        ASSERT_EQ(requester_->post(0, request, lifetime), SCADA_OK);
    }

    // The next result is `status` for `reason`.
    ::testing::AssertionResult answers(std::uint8_t status, Reason reason) {
        const std::optional<scada_write_result> got = requester_->result(0);
        if (!got.has_value()) {
            return ::testing::AssertionFailure() << "no result";
        }
        const std::int32_t code = scada::driver::protocol_error(reason, 0);
        if (got->status != status || got->protocol_error != code) {
            return ::testing::AssertionFailure()
                   << "status " << int{got->status} << ", reason "
                   << (got->protocol_error >> REASON_SHIFT);
        }
        return ::testing::AssertionSuccess();
    }
    // The next `count` results are each `status` for `reason`.
    ::testing::AssertionResult answers_each(std::size_t count,
                                            std::uint8_t status,
                                            Reason reason) {
        for (std::size_t each = 0; each < count; ++each) {
            if (const auto one = answers(status, reason); !one) {
                return ::testing::AssertionFailure()
                       << "result " << each << ": " << one.message();
            }
        }
        return ::testing::AssertionSuccess();
    }
    ::testing::AssertionResult answers_ok() {
        return answers(SCADA_RESULT_OK, Reason::NONE);
    }
    // A request that names the selection `selection`.
    [[nodiscard]] scada_write_request naming(std::uint8_t operation, bool value,
                                             std::uint64_t selection) {
        scada_write_request made = request(operation, value);
        made.select_request_id = selection;
        return made;
    }
    // The request id of a SELECT of `value` that was answered OK, which its
    // OPERATE names; 0 for none.
    [[nodiscard]] std::uint64_t select(bool value) {
        post(request(SCADA_OP_SELECT, value));
        const scada_write_result got =
            requester_->result(0).value_or(scada_write_result{});
        return got.status == SCADA_RESULT_OK ? got.request_id : 0;
    }
    [[nodiscard]] bool nothing_more() {
        return !requester_->result(0, NO_MORE).has_value();
    }

    Requester& requester() { return *requester_; }
    CommandThread& command() { return *command_; }
    ScanThread& scan() { return *thread_; }
    // What the command thread's gate saw of itself.
    [[nodiscard]] int policy() const { return policy_.load(); }
    [[nodiscard]] std::size_t stack() const { return stack_.load(); }

    // `holds` within the wait's limit.
    static bool until(const std::function<bool()>& holds) {
        const auto end = std::chrono::steady_clock::now() + WAIT_LIMIT;
        while (!holds()) {
            if (std::chrono::steady_clock::now() >= end) {
                return holds();
            }
            std::this_thread::yield();
        }
        return true;
    }

private:
    CompiledOutput& output() {
        return config_.channels.at(0).devices.at(0).outputs.at(0);
    }

    // On the scan thread, at the start of each read.
    void in_read() {
        while (hold_.load(std::memory_order_acquire)) {
            held_.store(true, std::memory_order_release);
            std::this_thread::yield();
        }
    }

    [[nodiscard]] std::uint32_t io_handle(const std::string& name) {
        std::uint32_t found = SCADA_INVALID_HANDLE;
        (void)scada_tag_resolve(ctx_io_, name.c_str(), &found);
        return found;
    }

    void start_scan(const Wiring& wiring) {
        const std::uint32_t button = io_handle("d1.button");
        const std::uint32_t lamp = io_handle("d1.lamp");
        scada_tag_info_t info{};
        ASSERT_EQ(scada_tag_info(ctx_io_, lamp, &info), SCADA_OK);
        runner_ = std::make_unique<ScanRunner>(hal_, PERIOD_NS);
        std::unique_ptr<scada::driver::detail::ChannelThread> made =
            runner_->make_writer(ctx_io_, info.owner_index, clock_,
                                 &scada_tag_write);
        auto* const scan_thread = dynamic_cast<ScanThread*>(made.get());
        ASSERT_NE(scan_thread, nullptr);
        [[maybe_unused]] const auto* const same = made.release();
        thread_.reset(scan_thread);
        ASSERT_TRUE(runner_
                        ->assign(*thread_, config_.channels, clock_, 0,
                                 main_log_, nullptr)
                        .ok());
        ASSERT_TRUE(thread_->start().ok());
        link_ = std::make_unique<OrderLink>(CAPACITY, 1);
        command_ = std::make_unique<CommandThread>(
            ctx_io_, config_, std::vector<OrderLink*>{link_.get()}, clock_);
        ASSERT_TRUE(
            link_->open(command_->outcome_wake(), OrderWake::POLLED).ok());
        std::vector<ScanBegin> begins;
        begins.push_back(begin_of(wiring, button, lamp));
        thread_->begin(std::move(begins), wiring.grace_ns);
        first_open(wiring);
    }

    // The main thread's first open, a REOPEN where the wiring marks it, and
    // the scan running on it.
    void first_open(const Wiring& wiring) {
        if (wiring.reopen_first) {
            runner_->reopen_next(0);
        }
        (void)runner_->poll(clock_.monotonic_ns());
        using scada::driver::DeviceStatus;
        const DeviceStatus wanted = wiring.open_fails ? DeviceStatus::CONNECTING
                                                      : DeviceStatus::RUNNING;
        const std::uint64_t scanning = thread_->progress() + 3;
        ASSERT_TRUE(until([&] {
            return thread_->progress() >= scanning &&
                   link_->device(0).state() == wanted;
        }));
    }

    // What the main thread resolves for the scan.
    [[nodiscard]] ScanBegin begin_of(const Wiring& wiring, std::uint32_t button,
                                     std::uint32_t lamp) {
        ScanBegin begin;
        begin.points.first = {0};
        begin.points.handles = {button, lamp};
        begin.points.bit_first = {0, 0};
        begin.points.panel_first = {0};
        begin.points.panels = {io_handle(wiring.scan_panel)};
        begin.points.fail_safes = {io_handle("lamp_cmd.failsafe")};
        begin.watch.first = {0};
        begin.watch.outputs = {
            OutputWatch{.mode = io_handle("lamp_cmd.mode"), .controller = {}}};
        if (!wiring.controller.empty()) {
            std::uint16_t process = 0;
            EXPECT_EQ(scada_proc_resolve(ctx_io_, wiring.controller.c_str(),
                                         &process),
                      SCADA_OK);
            begin.watch.outputs.front().controller = process;
        }
        begin.link = link_.get();
        begin.generation = wiring.scan_generation;
        begin.config_epoch = wiring.scan_epoch;
        return begin;
    }

    void start_commands() {
        command_->set_generation(GENERATION);
        command_->set_config_epoch(EPOCH);
        command_->set_take_gate([this] {
            pthread_attr_t attributes{};
            std::size_t bytes = 0;
            if (::pthread_getattr_np(::pthread_self(), &attributes) == 0) {
                (void)::pthread_attr_getstacksize(&attributes, &bytes);
                (void)::pthread_attr_destroy(&attributes);
            }
            stack_.store(bytes);
            policy_.store(::sched_getscheduler(0));
            return true;
        });
        std::string detail;
        ASSERT_TRUE(
            command_->open("io", std::vector<std::string>{"cmd"}, detail).ok())
            << detail;
        command_->add_target(
            io_handle("d1.button"),
            TargetRef{.channel = 0, .device = 0, .point = 0, .scanned = true});
        command_->add_target(io_handle("d1.lamp"), TargetRef{.channel = 0,
                                                             .device = 0,
                                                             .point = 1,
                                                             .output = 0,
                                                             .scanned = true});
        command_->add_output(output(),
                             OutputHandles{.mode = io_handle("lamp_cmd.mode"),
                                           .panel = io_handle("area.panel"),
                                           .target = io_handle("d1.lamp")});
        ASSERT_TRUE(command_->start().ok());
    }

    RecordLines records_;
    std::unique_ptr<Logger> logger_;
    std::shared_ptr<LogQueue> main_log_;
    TestLines lines_;
    TestHal hal_{lines_};
    SystemClock clock_;
    CompiledConfig config_;
    std::unique_ptr<Requester> requester_;
    scada_ctx* ctx_io_ = nullptr;
    scada_ctx* control_ = nullptr;  // scada-control's stand-in
    std::unique_ptr<TagWriter> no_tags_;
    RefusalHandover no_refusals_;
    std::unique_ptr<ScanRunner> runner_;
    std::unique_ptr<OrderLink> link_;
    std::unique_ptr<ScanThread> thread_;
    std::unique_ptr<CommandThread> command_;
    std::atomic<bool> hold_{false};
    std::atomic<bool> held_{false};
    std::atomic<int> policy_{-1};
    std::atomic<std::size_t> stack_{0};
};

TEST_F(ScanCommands, ADirectReachesTheLineAndIsAnswered) {
    ASSERT_TRUE(runs());
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers_ok());
    EXPECT_TRUE(nothing_more());
    EXPECT_EQ(writes(), 1U);
    EXPECT_TRUE(level());
}

// A READ_NOW is OK after the read; of the output's point, never read back
// (13.2), it is refused.
TEST_F(ScanCommands, AReadNowIsAnsweredForAnInputOnly) {
    ASSERT_TRUE(runs());
    scada_write_request read = request(SCADA_OP_READ_NOW, false);
    post(read);
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED));
    read.target_handle = requester().handle("d1.button");
    post(read);
    EXPECT_TRUE(answers_ok());
    EXPECT_EQ(writes(), 0U);
}

// Check 8 with a DEMOTED device (3.5, 13.2; 0.36, D-344): a write is refused
// there; a READ_NOW passes and is answered by the scan's next read, TIMEOUT
// while the reads fail and OK once they answer.
TEST_F(ScanCommands, ADemotedDeviceRefusesWritesAndAnswersReadNows) {
    using scada::driver::DeviceStatus;
    constexpr std::uint32_t ALL = 1'000'000;
    ASSERT_TRUE(runs());
    ASSERT_TRUE(holds_scan());
    fail_reads(ALL);
    release_scan();
    ASSERT_TRUE(
        until([this] { return device_state() == DeviceStatus::DEMOTED; }));
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE));
    scada_write_request read = request(SCADA_OP_READ_NOW, false);
    read.target_handle = requester().handle("d1.button");
    post(read);
    EXPECT_TRUE(answers(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    // Check 8 lets the next one through while the scan stands in a read, so
    // the device is DEMOTED for certain; the reads answer from there on.
    ASSERT_TRUE(holds_scan());
    fail_reads(0);
    post(read);
    ASSERT_TRUE(dispatched(1));
    EXPECT_EQ(device_state(), DeviceStatus::DEMOTED);
    release_scan();
    EXPECT_TRUE(answers_ok());
    EXPECT_TRUE(nothing_more());
    EXPECT_EQ(writes(), 0U);
}

// 8.6: an OPERATE that names no selection, or its selection with another
// value, writes nothing; and an SBO output takes no DIRECT.
TEST_F(ScanCommands, AnOperateWithoutItsSelectionIsRefused) {
    constexpr std::uint64_t NO_SELECTION = 99;
    ASSERT_TRUE(runs({.model = ControlModel::SBO}));
    post(naming(SCADA_OP_OPERATE, true, NO_SELECTION));
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::NOT_SELECTED));
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::WRONG_CONTROL_MODEL));
    const std::uint64_t selection = select(true);
    ASSERT_NE(selection, 0U);
    post(naming(SCADA_OP_OPERATE, false, selection));
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::SELECTION_MISMATCH));
    EXPECT_TRUE(nothing_more());
    EXPECT_EQ(writes(), 0U);
}

// 8.6: a SELECT writes nothing and its OPERATE writes; a CANCEL ends the
// selection.
TEST_F(ScanCommands, ASelectionGuardsItsOperate) {
    ASSERT_TRUE(runs({.model = ControlModel::SBO}));
    const std::uint64_t first = select(true);
    ASSERT_NE(first, 0U);
    post(naming(SCADA_OP_CANCEL, false, first));
    EXPECT_TRUE(answers_ok());
    post(naming(SCADA_OP_OPERATE, true, first));
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::NOT_SELECTED));
    const std::uint64_t second = select(true);
    ASSERT_NE(second, 0U);
    post(naming(SCADA_OP_OPERATE, true, second));
    EXPECT_TRUE(answers_ok());
    EXPECT_EQ(writes(), 1U);  // the OPERATE's: no SELECT and no CANCEL wrote
    EXPECT_TRUE(level());
}

// D-324: a reload of an identical or period-only file keeps the threads, so
// a selection made before it operates after it (DI 12).
TEST_F(ScanCommands, ASelectionLivesThroughALiveRetime) {
    ASSERT_TRUE(runs({.model = ControlModel::SBO}));
    const std::uint64_t selection = select(true);
    ASSERT_NE(selection, 0U);
    ASSERT_TRUE(ScanRunner::retime(scan(), 2 * PERIOD_NS).ok());
    const std::uint64_t cycles = scan().progress() + 3;
    ASSERT_TRUE(until([&] { return scan().progress() >= cycles; }));
    post(naming(SCADA_OP_OPERATE, true, selection));
    EXPECT_TRUE(answers_ok());
    EXPECT_EQ(writes(), 1U);
}

// Check 5: AUTO writes only in AUTO, the operator only outside it.
TEST_F(ScanCommands, TheModeDecidesWhoMayWrite) {
    ASSERT_TRUE(runs());
    post(request(SCADA_OP_DIRECT, true, SCADA_SOURCE_AUTO));
    EXPECT_TRUE(answers(SCADA_RESULT_NOT_AUTHORISED, Reason::NONE));
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers(SCADA_RESULT_NOT_AUTHORISED, Reason::NONE));
    post(request(SCADA_OP_DIRECT, true, SCADA_SOURCE_AUTO));
    EXPECT_TRUE(answers_ok());
    EXPECT_EQ(writes(), 1U);
}

// Check 6 at the command thread: AUTO under local control is refused, and
// the operator, whom the panel does not block, is not.
TEST_F(ScanCommands, AnAutoOrderUnderLocalControlIsRefused) {
    ASSERT_TRUE(runs());
    ASSERT_TRUE(requester().write_bool("area.panel", true));
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers_ok());
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    post(request(SCADA_OP_DIRECT, false, SCADA_SOURCE_AUTO));
    EXPECT_TRUE(answers(SCADA_RESULT_NOT_AUTHORISED, Reason::LOCAL_AUTHORITY));
    EXPECT_EQ(writes(), 1U);
}

// R-21: the panel goes local, or its input is no longer GOOD, after an AUTO
// order passed every check of the command thread and waits for the scan.
// The scan reads the panel again right before the write.
class PanelAfterQueueing : public ScanCommands,
                           public ::testing::WithParamInterface<std::uint8_t> {
};

TEST_P(PanelAfterQueueing, TheScanRefusesTheOrder) {
    ASSERT_TRUE(runs());
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    ASSERT_TRUE(holds_scan());
    post(request(SCADA_OP_DIRECT, true, SCADA_SOURCE_AUTO));
    ASSERT_TRUE(dispatched(1));
    const std::uint8_t quality = GetParam();
    // Local when GOOD; still remote, but not known to be, otherwise.
    ASSERT_TRUE(requester().write_bool("area.panel",
                                       quality == SCADA_QUALITY_GOOD, quality));
    release_scan();
    EXPECT_TRUE(answers(SCADA_RESULT_NOT_AUTHORISED, Reason::LOCAL_AUTHORITY));
    EXPECT_EQ(writes(), 0U);
}

INSTANTIATE_TEST_SUITE_P(LocalBadUncertain, PanelAfterQueueing,
                         ::testing::Values(SCADA_QUALITY_GOOD,
                                           SCADA_QUALITY_BAD,
                                           SCADA_QUALITY_UNCERTAIN));

// A panel handle the scan could not resolve, or one of a tag that is no
// BOOL, blocks AUTO at the scan although the command thread let it go.
class PanelOfTheScan : public ScanCommands,
                       public ::testing::WithParamInterface<const char*> {};

TEST_P(PanelOfTheScan, AnUnknownPanelIsNotRemote) {
    ASSERT_TRUE(runs({.scan_panel = GetParam()}));
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    post(request(SCADA_OP_DIRECT, true, SCADA_SOURCE_AUTO));
    EXPECT_TRUE(answers(SCADA_RESULT_NOT_AUTHORISED, Reason::LOCAL_AUTHORITY));
    // The operator is not asked for it.
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", MANUAL));
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers_ok());
    EXPECT_EQ(writes(), 1U);
}

INSTANTIATE_TEST_SUITE_P(MissingOrInt64, PanelOfTheScan,
                         ::testing::Values("area.none", "area.number"));

// 8.13.2, the reads of rules 1 and 2 on the real tags (D-353). In AUTO, the
// control process that ends sends the output safe at once, and its
// `<output>.failsafe` says APPLIED; before that it said NONE.
TEST_F(ScanCommands, ControlLostSendsAnAutoOutputSafe) {
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    ASSERT_TRUE(runs());
    post(request(SCADA_OP_DIRECT, true, SCADA_SOURCE_AUTO));
    ASSERT_TRUE(answers_ok());
    ASSERT_TRUE(scans(3));
    EXPECT_EQ(fail_safe(), NONE);
    control_ends();
    EXPECT_TRUE(until([this] { return fail_safe() == APPLIED; }));
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(level());
}

// The journal of the action reaches the log through the main thread's look
// (8.13.5, D-274). With a region refused at that look the controller reads
// down for a cause that is not known, and the record says so (#308); the
// output goes safe all the same.
TEST_F(ScanCommands, TheMainThreadLogsTheActionAndWhyControlReadDown) {
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    ASSERT_TRUE(runs());
    ASSERT_TRUE(holds_scan());
    main_thread_looks(1);
    control_ends();
    release_scan();
    ASSERT_TRUE(until([this] { return fail_safe() == APPLIED; }));
    main_thread_looks(1);
    EXPECT_TRUE(logged({"MESSAGE_ID=io-failsafe", "OUTPUT=lamp_cmd",
                        "CONDITION=control_lost", "CONTROL=not_known"}));
    EXPECT_TRUE(logged(
        {"MESSAGE_ID=io-failsafe", "OUTPUT=lamp_cmd", "EVENT=first_write"}));
}

// What the main thread has not looked at yet is logged before the lines are
// released (the owner's ruling on #528).
TEST_F(ScanCommands, ClosingTheChannelsLogsTheRestOfTheJournalFirst) {
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    ASSERT_TRUE(runs());
    control_ends();
    ASSERT_TRUE(until([this] { return fail_safe() == APPLIED; }));
    stop();
    EXPECT_FALSE(logged({"MESSAGE_ID=io-failsafe", "EVENT=first_write"}));
    EXPECT_EQ(close_all(), 0U);
    EXPECT_TRUE(logged({"MESSAGE_ID=io-failsafe", "EVENT=first_write"}));
}

// A channel with an output whose device goes and comes back (#525's
// second part, D-351): the applied safe write goes back to PENDING, the
// journal says its level is not known, the main thread takes the state
// back and opens it again with the output at its safe value, which is the
// row's write: APPLIED again with a `reopen` record, with no second write
// and no restart.
TEST_F(ScanCommands, AGoneOutputIsSafeAgainAfterTheReopen) {
    Wiring wiring;
    wiring.reconnect_ns = RECONNECT_NS;
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    ASSERT_TRUE(runs(wiring));
    control_ends();
    ASSERT_TRUE(until([this] { return fail_safe() == APPLIED; }));
    unplug();
    EXPECT_TRUE(until([this] { return fail_safe() == PENDING; }));
    // The main thread's looks, as at each heartbeat: one takes the state
    // back once the scan has given it, a later one opens it again. Only
    // the main thread opens it, so PENDING was seen before.
    EXPECT_TRUE(until([this] {
        main_thread_looks(0);
        return fail_safe() == APPLIED;
    }));
    main_thread_looks(0);
    EXPECT_TRUE(logged({"MESSAGE_ID=io-failsafe", "OUTPUT=lamp_cmd",
                        "EVENT=level_unknown", "FROM=applied", "TO=pending"}));
    EXPECT_TRUE(logged({"MESSAGE_ID=io-channel-open", "STATE=gone"}));
    EXPECT_TRUE(
        logged({"MESSAGE_ID=io-channel-open", "STATE=open", "WAS=gone"}));
    EXPECT_TRUE(logged({"MESSAGE_ID=io-failsafe", "OUTPUT=lamp_cmd",
                        "EVENT=reopen", "FROM=pending", "TO=applied"}));
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(level());
}

// The same in normal control (#640, D-399): the output is on, its device
// goes and comes back, and the reopen puts it at its safe value. One record
// says so for each reopen, with no condition and no change of state.
TEST_F(ScanCommands, AReopenInNormalControlIsLoggedForEachOutput) {
    Wiring wiring;
    wiring.reconnect_ns = RECONNECT_NS;
    ASSERT_TRUE(runs(wiring));
    post(request(SCADA_OP_DIRECT, true));
    ASSERT_TRUE(answers_ok());
    const std::vector<std::string> record{
        "MESSAGE_ID=io-failsafe", "OUTPUT=lamp_cmd", "EVENT=reopen",
        "CONDITION=none",         "FROM=none",       "TO=none"};
    ASSERT_TRUE(gone_and_back());
    main_thread_looks(0);
    EXPECT_EQ(records_with(record), 1U);
    ASSERT_TRUE(gone_and_back());
    main_thread_looks(0);
    EXPECT_EQ(records_with(record), 2U);
    EXPECT_EQ(fail_safe(), NONE);
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_FALSE(level());
}

// An output with no safe value is reopened as it was (the committee on
// #525, Q2): one WARNING `io-output-level-uncertain` for it; a second
// reopen within the limit's 10 s is held for its summary.
TEST_F(ScanCommands, AnOutputReopenedAsItWasIsLoggedUncertain) {
    Wiring wiring;
    wiring.reconnect_ns = RECONNECT_NS;
    wiring.no_safe_value = true;
    ASSERT_TRUE(runs(wiring));
    post(request(SCADA_OP_DIRECT, true));
    ASSERT_TRUE(answers_ok());
    ASSERT_TRUE(gone_and_back());
    ASSERT_TRUE(gone_and_back());
    main_thread_looks(0);
    EXPECT_TRUE(logged({"MESSAGE_ID=io-output-level-uncertain",
                        "OUTPUT=lamp_cmd", "LEVEL=high", "EPISODES=1"}));
    EXPECT_EQ(records_with({"MESSAGE_ID=io-output-level-uncertain"}), 1U);
    EXPECT_EQ(writes(), 1U);  // the DIRECT's: nothing written again
}

// A channel the driver marked a reopen (its device went GONE while its
// lines were held across a generation change) is taken over as one with
// no GONE of the scan's own (the SCADA review of PR 596): the output with
// no safe value is logged uncertain.
TEST_F(ScanCommands, AChannelMarkedAReopenIsLoggedUncertain) {
    Wiring wiring;
    wiring.no_safe_value = true;
    wiring.reopen_first = true;
    ASSERT_TRUE(runs(wiring));
    main_thread_looks(0);
    EXPECT_TRUE(logged({"MESSAGE_ID=io-output-level-uncertain",
                        "OUTPUT=lamp_cmd", "LEVEL=low", "EPISODES=1"}));
    EXPECT_EQ(writes(), 0U);
}

// A selection held when its channel goes (the committee on #525, D-351):
// the end publishes the device CONNECTING with a new epoch, which ends the
// selection (8.6 rule 3), so its OPERATE after the reopen is refused
// NOT_SELECTED and nothing reaches the line: nothing held before is
// carried out after.
TEST_F(ScanCommands, ASelectionHeldWhenTheChannelGoesDoesNotOperateAfter) {
    using scada::driver::DeviceStatus;
    Wiring wiring{.model = ControlModel::SBO};
    wiring.reconnect_ns = RECONNECT_NS;
    ASSERT_TRUE(runs(wiring));
    const std::uint64_t held = select(true);
    ASSERT_NE(held, 0U);
    unplug();
    ASSERT_TRUE(
        until([this] { return device_state() == DeviceStatus::CONNECTING; }));
    ASSERT_TRUE(until([this] {
        main_thread_looks(0);
        return device_state() == DeviceStatus::RUNNING;
    }));
    post(naming(SCADA_OP_OPERATE, true, held));
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::NOT_SELECTED));
    EXPECT_EQ(writes(), 0U);
    EXPECT_FALSE(level());
}

// The stored AUTO of a mode whose owner is down counts too (ruling O-2).
TEST_F(ScanCommands, ControlLostIsSeenWithTheModesOwnerDownToo) {
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    ASSERT_TRUE(runs());
    requester_ends();
    ASSERT_TRUE(scans(3));
    EXPECT_EQ(fail_safe(), NONE);
    control_ends();
    EXPECT_TRUE(until([this] { return fail_safe() == APPLIED; }));
}

// Two outputs that share a controller see one read of it per cycle: a
// controller that ends between their reads is up for both in that cycle,
// and down for both in the next.
TEST_F(ScanCommands, OutputsOfOneControllerSeeOneReadOfItPerCycle) {
    ASSERT_TRUE(runs());
    const std::unique_ptr<TagHost> host = host_of_two_outputs();
    constexpr std::int64_t CYCLE = 1'000'000'000;
    EXPECT_EQ(control_read(*host, 0, CYCLE), ControlRead::UP);
    control_ends();
    EXPECT_EQ(control_read(*host, 1, CYCLE), ControlRead::UP);
    EXPECT_EQ(control_read(*host, 0, CYCLE + 1), ControlRead::DOWN);
    EXPECT_EQ(control_read(*host, 1, CYCLE + 1), ControlRead::DOWN);
}

// In MANUAL the control process is not in charge: nothing is written.
TEST_F(ScanCommands, ControlLostLeavesAManualOutputAlone) {
    ASSERT_TRUE(runs());
    post(request(SCADA_OP_DIRECT, true));
    ASSERT_TRUE(answers_ok());
    control_ends();
    ASSERT_TRUE(scans(5));
    EXPECT_EQ(fail_safe(), NONE);
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_TRUE(level());
}

// A request tag whose owner could not be resolved reads DOWN, the safe
// side, but only after the grace (8.13.2 rule 3).
TEST_F(ScanCommands, AnUnknownControllerIsDownOnceTheGraceHasPassed) {
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    ASSERT_TRUE(runs({.controller = ""}));
    EXPECT_TRUE(until([this] { return fail_safe() == APPLIED; }));
}
TEST_F(ScanCommands, AnUnknownControllerIsNotLostWithinTheGrace) {
    constexpr std::int64_t HOUR_NS = 3'600'000'000'000;
    ASSERT_TRUE(requester().write_int("lamp_cmd.mode", AUTO));
    ASSERT_TRUE(runs({.controller = "", .grace_ns = HOUR_NS}));
    ASSERT_TRUE(scans(5));
    EXPECT_EQ(fail_safe(), NONE);
    EXPECT_EQ(safe_writes(), 0U);
}

// DI 9.2 step 7, D-217: an order of another generation or configuration
// than the scan runs is ended with nothing written.
TEST_F(ScanCommands, AnOrderOfAnOlderGenerationIsAborted) {
    ASSERT_TRUE(runs({.scan_generation = GENERATION + 1}));
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers(SCADA_RESULT_ABORTED, Reason::NOT_STARTED));
    EXPECT_EQ(writes(), 0U);
}

TEST_F(ScanCommands, AnOrderOfAnOlderConfigurationIsAborted) {
    ASSERT_TRUE(runs({.scan_epoch = EPOCH + 1}));
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers(SCADA_RESULT_ABORTED, Reason::NOT_STARTED));
    EXPECT_EQ(writes(), 0U);
}

// Check 11: expired while the scan was busy.
TEST_F(ScanCommands, AnOrderThatExpiresBeforeTheScanTakesItIsNotWritten) {
    ASSERT_TRUE(runs());
    ASSERT_TRUE(holds_scan());
    post(request(SCADA_OP_DIRECT, true), SHORT_LIFETIME);
    ASSERT_TRUE(dispatched(1));
    const auto expired = std::chrono::steady_clock::now() + SHORT_LIFETIME;
    ASSERT_TRUE(
        until([&] { return std::chrono::steady_clock::now() >= expired; }));
    release_scan();
    const std::optional<scada_write_result> got = requester().result(0);
    ASSERT_TRUE(got.has_value());
    EXPECT_NE(got.value_or(scada_write_result{}).status, SCADA_RESULT_OK);
    EXPECT_EQ(writes(), 0U);
}

// Check 10: no more orders than `max_pending_writes`; the next is BUSY.
TEST_F(ScanCommands, AFullLinkAnswersBusyAndTheRestAreWritten) {
    ASSERT_TRUE(runs());
    ASSERT_TRUE(holds_scan());
    for (std::size_t order = 0; order <= CAPACITY; ++order) {
        post(request(SCADA_OP_DIRECT, order % 2 == 0));
    }
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::BUSY));
    release_scan();
    EXPECT_TRUE(answers_each(CAPACITY, SCADA_RESULT_OK, Reason::NONE));
    EXPECT_TRUE(nothing_more());
    // One write per line and cycle (13.5), so a call for each.
    EXPECT_EQ(writes(), CAPACITY);
}

TEST_F(ScanCommands, AnOrderToAChannelNotOpenIsRefused) {
    ASSERT_TRUE(runs({.open_fails = true}));
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_EQ(writes(), 0U);
}

// The stop (DI 10; Q5): the orders the scan has not started are answered
// ABORTED by the command thread, once, and the scan then writes none.
TEST_F(ScanCommands, TheStopAnswersEveryQueuedOrderOnce) {
    ASSERT_TRUE(runs_held_and_full());
    ASSERT_TRUE(command().begin_stop());
    EXPECT_TRUE(
        answers_each(CAPACITY, SCADA_RESULT_ABORTED, Reason::NOT_STARTED));
    release_scan();
    EXPECT_EQ(writes(), 0U);
    EXPECT_TRUE(nothing_more());
    EXPECT_EQ(command().held_by_workers(), 0U);
}

// D-335: the command thread runs under the normal scheduler, whatever the
// scan's, on the workers' stack size, not the C library's 8 MiB.
TEST_F(ScanCommands, TheCommandThreadIsAnOrdinaryThreadOfTheWorkersStack) {
    ASSERT_TRUE(runs());
    post(request(SCADA_OP_DIRECT, true));
    EXPECT_TRUE(answers_ok());
    EXPECT_EQ(policy(), SCHED_OTHER);
    EXPECT_EQ(stack(), std::size_t{SCADA_DRIVER_WORKER_STACK_BYTES});
}

}  // namespace
}  // namespace scada::test::driver_it
