#include "drv_test_support.h"
#include "hold_fail_safe.h"

#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/driver.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/identity.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/timing.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "test_protocol.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <unistd.h>

namespace scada::driver::test {
namespace {

// The one system tag write that `--refuse-write` refuses (PR 159 review):
// set before any thread starts, then read by the thread that owns the tag,
// which alone counts down `skip`.
struct Refusal {
    std::array<char, SCADA_TAG_NAME_SIZE> name{};
    std::uint64_t bits = 0;
    std::uint64_t skip = 0;
};

Refusal& refusal() noexcept {
    static Refusal instance;
    return instance;
}

// The library's write, but the chosen one refused as a full ring or a lost
// owner would be.
int refusing_write(scada_ctx* ctx, std::uint32_t handle,
                   const scada_value* value) {
    Refusal& refused = refusal();
    scada_tag_info_t info{};
    if (value->value == refused.bits &&
        scada_tag_info(ctx, handle, &info) == SCADA_OK &&
        std::string_view(std::data(info.name)) ==
            std::string_view(refused.name.data())) {
        if (refused.skip == 0) {
            return SCADA_E_NOT_OWNER;
        }
        --refused.skip;
    }
    return scada_tag_write(ctx, handle, value);
}

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t MAX_MS = 3'600'000;
// CS `select_timeout`'s maximum (60 s).
constexpr std::int64_t MAX_SELECT_TIMEOUT_NS = 60'000'000'000;
constexpr std::uint16_t SERIAL_BITS_8N1 = 10;
// The limits of the command line: those of CS 4.6 and A.1 where it has them.
constexpr std::int64_t MAX_UID = std::int64_t{1} << 31;
// The value and the count of `--refuse-write`.
constexpr std::uint64_t MAX_REFUSED = std::uint64_t{1} << 32;
constexpr std::uint8_t MAX_UNIT_ID = 247;
constexpr std::uint8_t MAX_RETRIES = 10;
constexpr std::uint32_t MAX_REGISTER = 1'000'000;
constexpr std::uint32_t MAX_GROUP = 3;
// A unit of the test protocol is 16 bits; a substitute is any INT64 the
// command line can give.
constexpr std::uint64_t MAX_RAW = 0xFFFFU;
constexpr std::int64_t MAX_SUBSTITUTE = 1'000'000'000;
// A test point's raw width: one 16-bit unit (test_protocol.h).
constexpr std::uint8_t TEST_RAW_WIDTH = 16;
constexpr std::uint32_t MAX_PORT = 65'535;
constexpr std::uint32_t MAX_BAUD = 4'000'000;
// The CS 4.6 default poll groups, in ms.
constexpr std::int64_t FAST_MS = 200;
constexpr std::int64_t NORMAL_MS = 1'000;
constexpr std::int64_t SLOW_MS = 10'000;
// Group 3: a worker idle for a minute between polls (DI conformance test 2,
// D-236).
constexpr std::int64_t IDLE_MS = 60'000;
constexpr std::size_t MAX_LOG_QUEUE = LOG_MAX_QUEUE_CAPACITY;
// CS 4.6 `max_pending_writes`: 1 to 256.
constexpr std::size_t MAX_PENDING_WRITES = 256;
// `--unreadable-loads`: a few are enough for any test.
constexpr std::uint32_t MAX_UNREADABLE_LOADS = 100;
// `--reload-fallback-bytes`: up to 1 TiB.
constexpr std::uint64_t MAX_FALLBACK_BYTES = std::uint64_t{1} << 40U;
// A queue name is at most 31 bytes (TD 1.3): `result.test.` takes 12.
constexpr std::size_t MAX_SOURCE_NAME = 19;

constexpr std::string_view USAGE =
    "usage: scada-drv-test --base-dir DIR [--retain-dir DIR] [--tagd-uid N]\n"
    "           [--heartbeat-ms N] [--refuse-write TAG VALUE SKIP]\n"
    "           [--worker-log-queue N] [--refuse-log MS] [--process NAME]\n"
    "         ( --store DIR [--hold-load FIFO] [--hold-load-open FIFO]\n"
    "           [--hold-start FIFO]\n"
    "           [--hold-written FIFO] [--gate-takes PATH] [--gate-stop PATH]\n"
    "           [--gate-drain PATH]\n"
    "           [--unreadable-loads N] [--zone-dir DIR]\n"
    "           [--unwritable-shapes] [--not-run-rtu]\n"
    "           [--held-from REGISTER]\n"
    "           [--reload-ignore-offers]\n"
    "           [--fail-configure-allocation UNIT]\n"
    "           [--fail-plan-allocation UNIT [--fail-plan-allocations N]]\n"
    "           [--refuse-command-reloads PATH] [--gate-retries PATH]\n"
    "           [--gate-running-polls PATH] [--failing-warning-ms N]\n"
    "           [--fault-holds (store | store-missing | memory | io | "
    "other-id)\n"
    "               PATH]\n"
    "           [--offer-with-strings-pending] [--pin-small-block-at-attach]\n"
    "           [--gate-offers PATH] [--gate-release PATH]\n"
    "           [--fault-loads PATH] [--fault-starts PATH "
    "[--fault-starts-memory]]\n"
    "           [--park-at-starts]\n"
    "           [--reload-fallback-bytes N]\n"
    "           (--endpoint CHANNEL (tcp HOST PORT | serial PATH BAUD))...\n"
    "         | [--source S]...\n"
    "         ( --channel NAME (tcp HOST PORT | serial PATH BAUD)\n"
    "               [--connect-timeout-ms N] [--reconnect-ms MIN MAX]\n"
    "               [--groups-at-most-ms N]\n"
    "               [--max-pending-writes N]\n"
    "               [--disabled] [--hang | --spin | --hang-after N]\n"
    "           ( --device NAME UNIT [--timeout-ms N] [--retries N] "
    "[--disabled]\n"
    "             [--write-interval-ms N] [--backoff-ms MIN MAX]\n"
    "             ( --point NAME FIRST GROUP [--max-age-ms N]\n"
    "                 [--bit N NAME]... [--tag-false]\n"
    "                 [--substitute RAW VALUE] )...\n"
    "             [--identify-equals POINT VALUE]... [--on-mismatch-warn]\n"
    "             [--restart-decreases POINT]...\n"
    "             [--output NAME KIND [--write-list N] [--sbo]\n"
    "                [--select-timeout-ms N] [--on-only]\n"
    "                [--min N] [--max N]\n"
    "                [--rate N] [--local-panel TAG] [--panel-active 0|1]\n"
    "                [--write-min-interval-ms N] [--write-max-per-day N]\n"
    "                [--wo] [--feedback POINT]... [--settle-ms N]]...\n"
    "           )... )...\n"
    "         )\n"
    "       scada-drv-test --check   (the expanded file on descriptor 3)\n"
    "       scada-drv-test --help\n"
    "\n"
    "--check is the check mode scada-conf runs at validation (CS 13.1): the\n"
    "expanded file of drv-test, open read-only on descriptor 3, is loaded\n"
    "and compiled as at the start, and its diagnostics are written to\n"
    "standard output in the line form of 13.1. Exit 0: accepted; 1:\n"
    "refused, with at least one error line; 2: it could not run, with the\n"
    "reason on standard error. Nothing is attached, opened or started.\n"
    "--store loads the configuration of the process (--process, by default\n"
    "drv-test) from the version store DIR, as a driver does (slice 8a-3b):\n"
    "the generation's file, checked and compiled; each channel connects\n"
    "where its --endpoint says. When the generation retires, it changes\n"
    "to the next one and loads it; without --store the run ends with\n"
    "status 1. --hold-load makes each load wait for one\n"
    "byte from the FIFO before its result is taken; --hold-load-open,\n"
    "for one byte before it opens the store. --hold-start makes\n"
    "the start wait for one byte from its FIFO once config_state 1 is\n"
    "written, before any channel begins. --hold-written makes the start\n"
    "wait for one byte from its FIFO once the writer threads have started,\n"
    "before the wait for their writes of 9.1. --gate-takes makes the\n"
    "command thread take no request while PATH exists. --gate-stop makes\n"
    "a generation change wait, after the drain and before its workers stop,\n"
    "while PATH exists, until the stop's deadline. --gate-drain makes a\n"
    "generation change's drain wait, once what was queued is answered,\n"
    "while PATH exists, for at most 10 s. --unreadable-loads\n"
    "makes the first N loads end as loads of files not readable now.\n"
    "--zone-dir loads the zone files from DIR instead of the build's.\n"
    "--unwritable-shapes\n"
    "makes the protocol report no point's raw shape writable.\n"
    "--not-run-rtu makes the protocol declare every rtu and rtu_over_tcp\n"
    "channel not runnable: it runs as a disabled one, with a record.\n"
    "--held-from makes the protocol hold every output whose target's first\n"
    "register is at least REGISTER: commands to it are refused\n"
    "NOT_SUPPORTED, with a record.\n"
    "--fail-configure-allocation and --fail-plan-allocation make the\n"
    "protocol's configure or plan of the device of unit UNIT ask for a\n"
    "block no system grants: the load ends out of memory and is retried.\n"
    "--fail-plan-allocations makes that plan fault fire only the first N\n"
    "times.\n"
    "--refuse-command-reloads makes the command thread refuse a reload\n"
    "offered to it while PATH holds a count above 0, and takes one from\n"
    "the count; the reload is retried.\n"
    "--gate-retries holds a reload's retry that is due while PATH exists.\n"
    "--gate-running-polls holds the running poll of the store (every\n"
    "5 s) while PATH exists; a look of the watch, a retry and the look\n"
    "after a reload still run.\n"
    "--failing-warning-ms repeats the WARNING of a load that keeps failing\n"
    "for a reason that passes, and that of scada-tagd down, every N ms\n"
    "instead of every 10 min.\n"
    "--fault-holds does the same to the hold of the running configuration's\n"
    "file at a reload through the detach: the store's open meets an I/O\n"
    "error (store), memory runs out (memory) or the file cannot be read\n"
    "(io), each retried, or the store is opened at a path that does not\n"
    "exist (store-missing) or the file is of another config_id (other-id),\n"
    "each a refusal.\n"
    "--reload-ignore-offers makes the workers never take a reload's\n"
    "hand-over, so that the reload ends as a stall (exit 4).\n"
    "--offer-with-strings-pending makes a running channel's worker take a\n"
    "reload's hand-over only at a step whose STRING writes are still\n"
    "pending, so that the hand-over writes them first.\n"
    "--pin-small-block-at-attach keeps one 24-byte heap block alive from\n"
    "each attach to the next, for the generation change's memory test.\n"
    "--gate-offers makes the workers take no reload's hand-over while\n"
    "PATH exists; the main loop runs on. --gate-release makes the main\n"
    "thread hold the command thread's release of a reload, once every\n"
    "worker took it over, while PATH exists.\n"
    "--fault-loads makes a load end as one of files not readable now while\n"
    "PATH holds a count above 0, and takes one from the count.\n"
    "--fault-starts does the same to the start of a loaded configuration,\n"
    "which then fails; with --fault-starts-memory, as out of memory.\n"
    "--park-at-starts starts, at each start of a loaded configuration, a\n"
    "few threads that do nothing until the run ends, so that the command\n"
    "thread started next cannot reuse the id of the thread that ended last.\n"
    "--reload-fallback-bytes sets the memory bound of a live reload (both\n"
    "expanded files together; default RELOAD_FALLBACK_BYTES): at or above\n"
    "it a reload goes through the detach and reattach.\n"
    "Without --store, the configuration is given by the options below.\n"
    "A driver of the test protocol. A point reads one unit of space 0 into\n"
    "an INT64 tag <device>.<point>; GROUP is 0 (200 ms), 1 (1 s), 2\n"
    "(10 s) or 3 (60 s). --hang and --spin make the channel's first receive "
    "block or\n"
    "spin for good, deaf to the stop; --hang-after makes the receive after\n"
    "N exchanges block so. --refuse-write refuses the writes of\n"
    "VALUE to the system tag TAG once SKIP of them were written.\n"
    "--worker-log-queue sets the records of each worker's log queue (by\n"
    "default two per device of its channel, at least 64). --refuse-log\n"
    "writes every log record, waits MS ms (0 to 1000) and then reports it\n"
    "refused, as a slow journal that refuses it would, so that\n"
    "log_dropped counts it.\n"
    "--source takes write requests from cmd.test.S and answers them in\n"
    "result.test.S (a source of CS 12.3: cmd, or a task's short name); a\n"
    "request that passes the checks is executed and its result answered;\n"
    "a READ_NOW reads its point once, and probes a demoted device.\n"
    "--max-pending-writes sets the orders a channel holds (1 to 256, by\n"
    "default 16).\n"
    "--substitute writes VALUE, UNCERTAIN with SUBSTITUTED, when the point\n"
    "reads RAW (`on_invalid: { substitute: VALUE }` of that pattern).\n"
    "--identify-equals checks that the device's POINT (its index among\n"
    "the device's points so far) reads VALUE before any point is\n"
    "published; a mismatch is MISMATCH, or with --on-mismatch-warn the\n"
    "device runs. --restart-decreases makes a decrease of POINT a\n"
    "restart of the device (`restart_indication: { decreases: ... }`).\n"
    "--output makes the device's last point the target of an output NAME of\n"
    "KIND (single, double, setpoint, step, pulse or trigger), its mode tag\n"
    "NAME.mode, written at the point's register: the value for a setpoint\n"
    "and a single, 1 for on and 0 for off for the other kinds;\n"
    "--write-list N (1 to 4) adds the writes of 1 to N-1 to the registers\n"
    "after it, one list; --sbo, --select-timeout-ms (at most 60000; by\n"
    "default 30000), --on-only, --min, --max, --rate (per second),\n"
    "--local-panel (the panel input of local_blocks_auto) and\n"
    "--panel-active (the value that input reads in local, by default 1)\n"
    "set its keys, and the --write-* options its target's write_limits\n"
    "(--write-max-per-day at most 100000). --wo makes the target write-only:\n"
    "never polled, its tag the value last written, UNCERTAIN with\n"
    "LOCAL_TIME, on OK. --feedback (at most twice) names a point of the\n"
    "device (its index among the device's points so far) as the output's\n"
    "feedback, read back --settle-ms (by default 0) after an OK, PARTIAL or\n"
    "TIMEOUT write.\n"
    "Every number is unsigned.\n"
    "Exit status: 0 stopped, 1 failed, 2 usage, 3 thread check, 4 stall.\n";

[[noreturn]] void thread_check_failed(std::string_view call) noexcept {
    // Not through the logger: the check stops the process at once.
    const std::string line = "thread check failed: " + std::string(call) + "\n";
    // The status says it if the line cannot be written.
    if (::write(STDERR_FILENO, line.data(), line.size()) < 0) {
        std::_Exit(EXIT_THREAD_CHECK);
    }
    std::_Exit(EXIT_THREAD_CHECK);
}

// A transport whose first receive, or for HANG_AFTER the receive after
// `hang_after` sends, never returns and never looks at the stop: a worker
// that stops moving its progress counter (2.6).
class FaultyTransport final : public Transport {
public:
    FaultyTransport(std::unique_ptr<Transport> inner, Fault fault,
                    std::uint32_t hang_after)
        : inner_(std::move(inner)), fault_(fault), hang_after_(hang_after) {}
    IoStatus connect(std::int64_t deadline_ns) noexcept override {
        return inner_->connect(deadline_ns);
    }
    void close(bool abortive) noexcept override { inner_->close(abortive); }
    [[nodiscard]] int poll_fd() const noexcept override {
        return inner_->poll_fd();
    }
    [[nodiscard]] bool closed_by_peer() noexcept override {
        return inner_->closed_by_peer();
    }
    IoStatus send(std::span<const std::byte> frame) noexcept override {
        ++sent_;
        return inner_->send(frame);
    }
    IoStatus receive(std::span<std::byte> into, std::int64_t deadline,
                     std::size_t& received) noexcept override {
        if (fault_ == Fault::HANG_AFTER && sent_ <= hang_after_) {
            return inner_->receive(into, deadline, received);
        }
        received = 0;
        std::atomic<std::uint64_t> turns{0};
        for (;;) {
            if (fault_ == Fault::SPIN) {
                // Busy, never blocked: the CPU is used, the counter is not.
                turns.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            // The stop signals are blocked on a worker: nothing ends this
            // wait.
            (void)::ppoll(nullptr, 0, nullptr, nullptr);
        }
    }
    bool discard_input() noexcept override { return inner_->discard_input(); }

private:
    std::unique_ptr<Transport> inner_;
    Fault fault_;
    std::uint32_t hang_after_;
    std::uint32_t sent_ = 0;  // the worker's thread only
};

template <class T>
std::optional<T> number(std::string_view text, T limit) {
    // from_chars takes a minus for a signed type: a sign is refused here.
    if (text.empty() || text.front() == '-' || text.front() == '+') {
        return std::nullopt;
    }
    T value{};
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() ||
        value > limit) {
        return std::nullopt;
    }
    return value;
}

class Parser {
public:
    Parser(std::span<const char* const> args, std::ostream& err)
        : args_(args), err_(&err) {}

    std::optional<DrvTestOptions> parse() {
        options_.settings.process = "drv-test";
        while (at_ < args_.size()) {
            const std::string_view arg = next();
            if (arg == "--help") {
                options_.help = true;
                return std::move(options_);
            }
            if (!option(arg)) {
                *err_ << "scada-drv-test: bad argument " << arg << "\n"
                      << USAGE;
                return std::nullopt;
            }
        }
        if (options_.from_store) {
            if (options_.settings.base_dir.empty() ||
                !options_.config.channels.empty()) {
                *err_ << "scada-drv-test: --store needs --base-dir and no "
                         "--channel\n"
                      << USAGE;
                return std::nullopt;
            }
            return std::move(options_);
        }
        if (options_.settings.base_dir.empty() ||
            options_.config.channels.empty() ||
            !options_.named_endpoints.empty() || !options_.hold_fifo.empty() ||
            !options_.hold_open_fifo.empty() ||
            !options_.hold_start_fifo.empty() ||
            !options_.hold_written_fifo.empty() ||
            !options_.gate_takes.empty() || !options_.gate_stop.empty() ||
            !options_.gate_drain.empty() || !options_.gate_offers.empty() ||
            !options_.gate_release.empty() || options_.unreadable_loads != 0 ||
            !options_.fault_loads.empty() || !options_.fault_starts.empty() ||
            options_.fault_starts_memory || options_.park_at_starts ||
            options_.settings.reload_fallback_bytes != RELOAD_FALLBACK_BYTES ||
            !options_.settings.zone_dir.empty() || options_.unwritable_shapes ||
            options_.not_run_rtu || options_.held_from.has_value() ||
            options_.fail_configure_unit.has_value() ||
            options_.fail_plan_unit.has_value() ||
            options_.fail_plan_times.has_value() ||
            !options_.refuse_command_reloads.empty() ||
            !options_.gate_retries.empty() || !options_.fault_holds.empty() ||
            !options_.gate_running_polls.empty() ||
            options_.settings.failing_warning_period_ns !=
                FAILING_WARNING_PERIOD_NS ||
            options_.settings.offer_with_strings_pending ||
            options_.settings.pin_small_block_at_attach) {
            *err_ << "scada-drv-test: --base-dir and a --channel are "
                     "required, --endpoint, --hold-load, --hold-load-open, "
                     "--hold-start, "
                     "--hold-written, --gate-takes, --gate-stop, --gate-drain, "
                     "--gate-offers, "
                     "--gate-release, "
                     "--unreadable-loads, --fault-loads, --fault-starts, "
                     "--fault-starts-memory, "
                     "--park-at-starts, "
                     "--reload-fallback-bytes, "
                     "--zone-dir, --unwritable-shapes, --not-run-rtu, "
                     "--held-from, "
                     "--fail-configure-allocation, --fail-plan-allocation, "
                     "--fail-plan-allocations, --refuse-command-reloads, "
                     "--gate-retries, "
                     "--gate-running-polls, --failing-warning-ms, "
                     "--fault-holds, "
                     "--offer-with-strings-pending and "
                     "--pin-small-block-at-attach only with --store\n"
                  << USAGE;
            return std::nullopt;
        }
        return std::move(options_);
    }

private:
    std::string_view next() {
        return at_ < args_.size() && args_[at_] != nullptr ? args_[at_++] : "";
    }

    template <class T>
    bool take(T& out, T limit) {
        const auto value = number<T>(next(), limit);
        if (value) {
            out = *value;
        }
        return value.has_value();
    }

    bool millis(std::int64_t& out_ns) {
        std::int64_t value = 0;
        const bool valid = take(value, MAX_MS) && value > 0;
        out_ns = value * NS_PER_MS;
        return valid;
    }

    // A flag of the store mode, which takes no value: whether `arg` is one
    // (it is then set).
    bool store_flag(std::string_view arg) {
        const auto flags = std::to_array<std::pair<std::string_view, bool*>>({
            {"--reload-ignore-offers", &options_.settings.reload_ignore_offers},
            {"--offer-with-strings-pending",
             &options_.settings.offer_with_strings_pending},
            {"--pin-small-block-at-attach",
             &options_.settings.pin_small_block_at_attach},
            {"--unwritable-shapes", &options_.unwritable_shapes},
            {"--not-run-rtu", &options_.not_run_rtu},
            {"--fault-starts-memory", &options_.fault_starts_memory},
        });
        const auto* const found = std::ranges::find_if(
            flags, [arg](const auto& entry) { return entry.first == arg; });
        if (found == flags.end()) {
            return false;
        }
        *found->second = true;
        return true;
    }

    // `--held-from REGISTER` (D-258): whether REGISTER is valid.
    bool held_from() {
        std::uint32_t first = 0;
        if (!take(first, std::numeric_limits<std::uint32_t>::max())) {
            return false;
        }
        options_.held_from = first;
        return true;
    }

    // An option of the store mode (8a-3b; D-213): whether it was valid, or
    // nothing if `arg` is none of them.
    // The options of the reload's failures that pass (#301, D-292).
    std::optional<bool> reload_fault_option(std::string_view arg) {
        if (arg == "--hold-load-open") {
            options_.hold_open_fifo = next();
            return !options_.hold_open_fifo.empty();
        }
        if (arg == "--gate-retries") {
            options_.gate_retries = next();
            return !options_.gate_retries.empty();
        }
        if (arg == "--refuse-command-reloads") {
            options_.refuse_command_reloads = next();
            return !options_.refuse_command_reloads.empty();
        }
        if (arg == "--fault-holds") {
            const std::string_view kind = next();
            using Fault = DriverSettings::HoldFault;
            if (kind == "store") {
                options_.hold_fault_kind = Fault::STORE;
            } else if (kind == "store-missing") {
                options_.hold_fault_kind = Fault::STORE_MISSING;
            } else if (kind == "memory") {
                options_.hold_fault_kind = Fault::MEMORY;
            } else if (kind == "io") {
                options_.hold_fault_kind = Fault::IO;
            } else if (kind == "other-id") {
                options_.hold_fault_kind = Fault::OTHER_ID;
            } else {
                return false;
            }
            options_.fault_holds = next();
            return !options_.fault_holds.empty();
        }
        if (arg == "--fail-plan-allocations") {
            std::uint32_t times = 0;
            if (!take(times, MAX_UNREADABLE_LOADS) || times == 0) {
                return false;
            }
            options_.fail_plan_times = times;
            return true;
        }
        return std::nullopt;
    }

    // The --gate-* options of the store mode, each a PATH that holds its
    // step while it exists.
    std::optional<bool> gate_option(std::string_view arg) {
        std::string* path = nullptr;
        if (arg == "--gate-release") {
            path = &options_.gate_release;
        } else if (arg == "--gate-offers") {
            path = &options_.gate_offers;
        } else if (arg == "--gate-stop") {
            path = &options_.gate_stop;
        } else if (arg == "--gate-drain") {
            path = &options_.gate_drain;
        } else if (arg == "--gate-takes") {
            path = &options_.gate_takes;
        } else if (arg == "--gate-running-polls") {
            path = &options_.gate_running_polls;
        } else {
            return std::nullopt;
        }
        *path = next();
        return !path->empty();
    }

    std::optional<bool> store_option(std::string_view arg) {
        if (store_flag(arg)) {
            return true;
        }
        if (arg == "--store") {
            options_.from_store = true;
            options_.settings.store_dir = next();
            return !options_.settings.store_dir.empty();
        }
        if (arg == "--process") {
            options_.settings.process = next();
            return !options_.settings.process.empty();
        }
        if (arg == "--hold-load") {
            options_.hold_fifo = next();
            return !options_.hold_fifo.empty();
        }
        if (arg == "--hold-start") {
            options_.hold_start_fifo = next();
            return !options_.hold_start_fifo.empty();
        }
        if (arg == "--hold-written") {
            options_.hold_written_fifo = next();
            return !options_.hold_written_fifo.empty();
        }
        if (arg == "--fault-loads") {
            options_.fault_loads = next();
            return !options_.fault_loads.empty();
        }
        if (const std::optional<bool> taken = reload_fault_option(arg)) {
            return taken;
        }
        if (arg == "--fault-starts") {
            options_.fault_starts = next();
            return !options_.fault_starts.empty();
        }
        if (arg == "--park-at-starts") {
            options_.park_at_starts = true;
            return true;
        }
        if (arg == "--reload-fallback-bytes") {
            return take(options_.settings.reload_fallback_bytes,
                        MAX_FALLBACK_BYTES) &&
                   options_.settings.reload_fallback_bytes > 0;
        }
        if (arg == "--failing-warning-ms") {
            return millis(options_.settings.failing_warning_period_ns);
        }
        if (arg == "--unreadable-loads") {
            return take(options_.unreadable_loads, MAX_UNREADABLE_LOADS) &&
                   options_.unreadable_loads > 0;
        }
        if (arg == "--zone-dir") {
            options_.settings.zone_dir = next();
            return !options_.settings.zone_dir.empty();
        }
        if (const std::optional<bool> taken = gate_option(arg)) {
            return taken;
        }
        if (arg == "--fail-configure-allocation" ||
            arg == "--fail-plan-allocation") {
            std::uint8_t unit = 0;
            if (!take(unit, std::numeric_limits<std::uint8_t>::max())) {
                return false;
            }
            (arg == "--fail-plan-allocation" ? options_.fail_plan_unit
                                             : options_.fail_configure_unit) =
                unit;
            return true;
        }
        if (arg == "--held-from") {
            return held_from();
        }
        return std::nullopt;
    }

    bool option(std::string_view arg) {
        if (arg == "--base-dir") {
            options_.settings.base_dir = next();
            return !options_.settings.base_dir.empty();
        }
        if (arg == "--retain-dir") {
            options_.settings.retain_dir = next();
            return !options_.settings.retain_dir.empty();
        }
        if (arg == "--tagd-uid") {
            return take(options_.settings.tagd_uid, MAX_UID);
        }
        if (arg == "--heartbeat-ms") {
            return millis(options_.settings.heartbeat_period_ns);
        }
        if (arg == "--refuse-write") {
            return refuse_write();
        }
        if (arg == "--refuse-log") {
            constexpr std::int64_t MOST_MS = 1'000;
            if (!take(options_.refuse_log_ms, MOST_MS)) {
                return false;
            }
            options_.refuse_log = true;
            return true;
        }
        if (arg == "--worker-log-queue") {
            std::size_t records = 0;
            if (!take(records, MAX_LOG_QUEUE) || records == 0) {
                return false;
            }
            options_.settings.worker_log_queue = records;
            return true;
        }
        if (arg == "--source") {
            const std::string_view source = next();
            if (source.empty() || source.size() > MAX_SOURCE_NAME) {
                return false;
            }
            options_.config.sources.emplace_back(source);
            return true;
        }
        if (const std::optional<bool> taken = store_option(arg)) {
            return *taken;
        }
        if (arg == "--endpoint") {
            return named_endpoint();
        }
        if (arg == "--channel") {
            return channel();
        }
        if (options_.config.channels.empty()) {
            return false;
        }
        return channel_option(arg);
    }

    // `--refuse-write TAG VALUE SKIP`.
    bool refuse_write() {
        const std::string_view tag = next();
        Refusal& refused = refusal();
        if (tag.empty() || tag.size() >= refused.name.size() ||
            !take(refused.bits, MAX_REFUSED) ||
            !take(refused.skip, MAX_REFUSED)) {
            return false;
        }
        std::copy(tag.begin(), tag.end(), refused.name.begin());
        options_.settings.system_write = &refusing_write;
        return true;
    }

    bool named_endpoint() {
        std::string name(next());
        const std::string_view kind = next();
        Endpoint endpoint;
        endpoint.host_or_path = next();
        if (kind == "serial") {
            endpoint.serial = true;
        } else if (kind != "tcp") {
            return false;
        }
        if (name.empty() || !take(endpoint.port_or_baud,
                                  endpoint.serial ? MAX_BAUD : MAX_PORT)) {
            return false;
        }
        options_.named_endpoints.emplace_back(std::move(name),
                                              std::move(endpoint));
        return true;
    }

    bool channel() {
        CompiledChannel channel;
        channel.name = next();
        channel.poll_groups = {
            {.name = "fast", .period_ns = FAST_MS * NS_PER_MS, .priority = 1},
            {.name = "normal",
             .period_ns = NORMAL_MS * NS_PER_MS,
             .priority = 2},
            {.name = "slow", .period_ns = SLOW_MS * NS_PER_MS, .priority = 3},
            {.name = "idle", .period_ns = IDLE_MS * NS_PER_MS, .priority = 4}};
        Endpoint endpoint;
        const std::string_view kind = next();
        endpoint.host_or_path = next();
        if (kind == "tcp") {
            channel.transport = TransportKind::TCP;
        } else if (kind == "serial") {
            channel.transport = TransportKind::SERIAL;
            endpoint.serial = true;
        } else {
            return false;
        }
        if (!take(endpoint.port_or_baud,
                  endpoint.serial ? MAX_BAUD : MAX_PORT)) {
            return false;
        }
        if (endpoint.serial) {
            channel.line = LineTiming{.bit_rate = endpoint.port_or_baud,
                                      .bits_per_char = SERIAL_BITS_8N1,
                                      .turnaround_ns = 0};
        }
        options_.config.channels.push_back(std::move(channel));
        options_.endpoints.push_back(std::move(endpoint));
        return !options_.config.channels.back().name.empty();
    }

    bool channel_option(std::string_view arg) {
        CompiledChannel& channel = options_.config.channels.back();
        if (arg == "--connect-timeout-ms") {
            return millis(channel.connection.connect_timeout_ns);
        }
        if (arg == "--groups-at-most-ms") {
            // Every poll group's period capped: a full poll period (DI 7.4)
            // short enough for a process test.
            std::int64_t most_ns = 0;
            if (!millis(most_ns)) {
                return false;
            }
            for (CompiledPollGroup& group : channel.poll_groups) {
                group.period_ns = std::min(group.period_ns, most_ns);
            }
            return true;
        }
        if (arg == "--reconnect-ms") {
            const bool valid = millis(channel.connection.reconnect_min_ns) &&
                               millis(channel.connection.reconnect_max_ns);
            return valid && channel.connection.reconnect_max_ns >=
                                channel.connection.reconnect_min_ns;
        }
        if (arg == "--max-pending-writes") {
            return take(channel.max_pending_writes, MAX_PENDING_WRITES) &&
                   channel.max_pending_writes > 0;
        }
        if (arg == "--hang-after") {
            constexpr std::uint32_t MOST = 1'000'000;
            options_.endpoints.back().fault = Fault::HANG_AFTER;
            return take(options_.endpoints.back().hang_after, MOST);
        }
        if (arg == "--hang" || arg == "--spin") {
            options_.endpoints.back().fault =
                arg == "--hang" ? Fault::HANG : Fault::SPIN;
            return true;
        }
        if (arg == "--disabled" && channel.devices.empty()) {
            channel.enabled = false;  // its worker writes 9.1 only (M2)
            return true;
        }
        if (arg == "--not-run" && channel.devices.empty()) {
            // As the compile leaves a channel its protocol cannot run
            // (D-244): disabled, with the reason.
            channel.not_run = next();
            channel.enabled = false;
            return true;
        }
        if (arg == "--device") {
            CompiledDevice device;
            device.name = next();
            std::uint8_t unit = 0;
            if (device.name.empty() || !take(unit, MAX_UNIT_ID)) {
                return false;
            }
            device.unit = unit;
            auto binding = std::make_unique<TestDevice>();
            binding->unit_id = unit;
            device.protocol = std::move(binding);
            channel.devices.push_back(std::move(device));
            return true;
        }
        if (channel.devices.empty()) {
            return false;
        }
        return device_option(arg, channel.devices.back());
    }

    // The failure rules of a device (7.4): `--timeout-ms`, `--retries` and
    // `--backoff-ms`; nullopt for another option.
    std::optional<bool> failure_option(std::string_view arg,
                                       FailureRules& rules) {
        if (arg == "--timeout-ms") {
            const bool valid = millis(rules.timeout_ns);
            rules.write_timeout_ns = rules.timeout_ns;
            return valid;
        }
        if (arg == "--retries") {
            return take(rules.retries, MAX_RETRIES);
        }
        if (arg == "--backoff-ms") {
            // `backoff` and `backoff_max`: probes soon enough for a process
            // test to see several.
            return millis(rules.backoff_ns) && millis(rules.backoff_max_ns) &&
                   rules.backoff_max_ns >= rules.backoff_ns;
        }
        return std::nullopt;
    }

    bool device_option(std::string_view arg, CompiledDevice& device) {
        if (const std::optional<bool> valid =
                failure_option(arg, device.failure)) {
            return *valid;
        }
        if (arg == "--disabled") {
            device.enabled = false;  // its tags get the writes of 9.1 only
            return true;
        }
        if (arg == "--write-interval-ms") {
            // The device's `min_write_interval` (6.4): a list waits between
            // its steps (D-181).
            return millis(device.pacing.min_write_interval_ns);
        }
        if (arg == "--point") {
            CompiledPoint point;
            point.name = next();
            auto binding = std::make_unique<TestPoint>();
            std::uint32_t group = 0;
            if (point.name.empty() || !take(binding->first, MAX_REGISTER) ||
                !take(group, MAX_GROUP)) {
                return false;
            }
            point.poll_group = group;
            point.protocol = std::move(binding);
            device.points.push_back(std::move(point));
            return true;
        }
        if ((arg == "--bit" || arg == "--tag-false") &&
            !device.points.empty()) {
            return bit_option(arg, device.points.back());
        }
        if (arg == "--max-age-ms" && !device.points.empty()) {
            return millis(device.points.back().rules.max_age_ns);
        }
        if (arg == "--identify-equals" || arg == "--restart-decreases") {
            return identity_option(arg, device);
        }
        if (arg == "--on-mismatch-warn") {
            device.refuse_on_mismatch = false;
            return true;
        }
        if (arg == "--output" && !device.points.empty()) {
            return output(device);
        }
        if (!device.outputs.empty() && output_option(arg, device)) {
            return true;
        }
        if (arg == "--substitute" && !device.points.empty()) {
            std::uint64_t raw = 0;
            std::int64_t value = 0;
            if (!take(raw, MAX_RAW) || !take(value, MAX_SUBSTITUTE)) {
                return false;
            }
            device.points.back().rules.markers.push_back(
                InvalidMarker{.pattern = raw,
                              .action = InvalidAction::SUBSTITUTE,
                              .substitute = int64_value(value)});
            return true;
        }
        return false;
    }

    // `--output NAME KIND`: the device's last point is the target of an
    // output (D-150; the compile step's until slice 8). Test points are
    // INT64 tags of one 16-bit unit.
    bool output(CompiledDevice& device) {
        CompiledOutput made;
        made.name = next();
        const std::string_view kind = next();
        static constexpr std::array<std::pair<std::string_view, OutputKind>, 6>
            KINDS{{{"single", OutputKind::SINGLE},
                   {"double", OutputKind::DOUBLE},
                   {"setpoint", OutputKind::SETPOINT},
                   {"step", OutputKind::STEP},
                   {"pulse", OutputKind::PULSE},
                   {"trigger", OutputKind::TRIGGER}}};
        const auto* found = std::find_if(
            KINDS.begin(), KINDS.end(),
            [&](const auto& entry) { return entry.first == kind; });
        if (made.name.empty() || found == KINDS.end()) {
            return false;
        }
        made.kind = found->second;
        // The tool's outputs hold in every case and have no refresh (D-150):
        // they take commands under R-22.
        made.fail_safe = HOLD_FAIL_SAFE;
        made.on_only =
            made.kind == OutputKind::PULSE || made.kind == OutputKind::TRIGGER;
        made.point = static_cast<std::uint32_t>(device.points.size() - 1);
        made.raw_width = TEST_RAW_WIDTH;
        device.points.back().access = Access::RW;
        // The lists of writes `configure` would compile (D-180, D-181): one
        // write of the target's register, the value for a setpoint and a
        // single, 1 for on and 0 for off for the other kinds.
        const auto* target =
            dynamic_cast<const TestPoint*>(device.points.back().protocol.get());
        if (target == nullptr) {
            return false;
        }
        const WriteStep step{.unit_id = static_cast<std::uint8_t>(device.unit),
                             .first = target->first};
        made.value = one_step(step);
        if (made.kind != OutputKind::SETPOINT &&
            made.kind != OutputKind::SINGLE) {
            WriteStep fixed = step;
            fixed.carries = WriteStep::Carries::FIXED;
            fixed.width = TEST_RAW_WIDTH;
            fixed.pattern = 1;
            made.on = one_step(fixed);
            fixed.pattern = 0;
            made.off = one_step(fixed);
        }
        device.outputs.push_back(std::move(made));
        return true;
    }

    static WriteList one_step(const WriteStep& step) {
        WriteList list;
        list.steps[0] = step;
        list.size = 1;
        return list;
    }

    // The keys of the device's last output, and the write limits of its
    // target.
    bool output_option(std::string_view arg, CompiledDevice& device) {
        if (arg == "--wo" || arg == "--feedback" || arg == "--settle-ms" ||
            arg == "--select-timeout-ms") {
            return read_back_option(arg, device);
        }
        CompiledOutput& last = device.outputs.back();
        CompiledPoint& target = device.points.at(last.point);
        std::int64_t number = 0;
        if (arg == "--sbo") {
            last.model = ControlModel::SBO;
            return true;
        }
        if (arg == "--on-only") {
            last.on_only = true;
            return true;
        }
        if (arg == "--write-list") {
            // N steps: the value at the target's register, then fixed writes
            // of each step's index to the registers after it (6.6).
            std::uint8_t steps = 0;
            if (!take(steps, static_cast<std::uint8_t>(WRITE_STEPS_MAX)) ||
                steps == 0) {
                return false;
            }
            const WriteStep first = last.value.steps[0];
            for (std::uint8_t index = 1; index < steps; ++index) {
                WriteStep fixed = first;
                fixed.first = first.first + index;
                fixed.carries = WriteStep::Carries::FIXED;
                fixed.width = TEST_RAW_WIDTH;
                fixed.pattern = index;
                *std::next(last.value.steps.begin(), index) = fixed;
            }
            last.value.size = steps;
            return true;
        }
        if (arg == "--min" || arg == "--max") {
            if (!take(number, MAX_SUBSTITUTE)) {
                return false;
            }
            // The target is an INT64 tag: the bound is an INT64 too (M1).
            (arg == "--min" ? last.limits.min : last.limits.max) =
                int64_value(number);
            return true;
        }
        if (arg == "--rate") {
            if (!take(number, MAX_SUBSTITUTE)) {
                return false;
            }
            last.limits.rate = static_cast<double>(number);
            return true;
        }
        if (arg == "--local-panel") {
            last.local_blocks_auto = true;
            last.panel_input = next();
            return !last.panel_input.empty();
        }
        if (arg == "--panel-active") {
            std::uint32_t active = 0;
            if (!take(active, std::uint32_t{1})) {
                return false;
            }
            last.panel_active = active == 1;
            return true;
        }
        if (arg == "--write-min-interval-ms") {
            return millis(target.write_limits.min_interval_ns);
        }
        if (arg == "--write-max-per-day") {
            // Above the cap is refused, as the compile step will (S2).
            return take(target.write_limits.max_per_day,
                        std::uint64_t{MAX_WRITES_PER_DAY});
        }
        return false;
    }

    // The output's `select_timeout` (8.6, rule 5; D-184): at most 60 s as
    // CS allows; shorter for the tests.
    bool select_timeout(CompiledOutput& last) {
        return millis(last.select_timeout_ns) &&
               last.select_timeout_ns <= MAX_SELECT_TIMEOUT_NS;
    }

    // What follows a write of the device's last output (8.10; D-183): a
    // write-only target, never polled; a feedback point of the device (its
    // index among the device's points so far, at most two); the settle
    // time of its read-back.
    // Also takes the output's `select_timeout`, so that `output_option`
    // stays within its complexity.
    bool read_back_option(std::string_view arg, CompiledDevice& device) {
        CompiledOutput& last = device.outputs.back();
        if (arg == "--select-timeout-ms") {
            return select_timeout(last);
        }
        if (arg == "--wo") {
            CompiledPoint& target = device.points.at(last.point);
            target.access = Access::WO;
            target.poll_group = std::nullopt;
            return true;
        }
        if (arg == "--settle-ms") {
            return millis(last.settle_ns);
        }
        std::uint32_t point = 0;
        if (!take(point, MAX_REGISTER) || point >= device.points.size() ||
            last.feedback_count >= last.feedback_points.size()) {
            return false;
        }
        *std::next(last.feedback_points.begin(), last.feedback_count) = point;
        ++last.feedback_count;
        return true;
    }

    // `--identify-equals POINT VALUE` and `--restart-decreases POINT`, on a
    // point the device already has.
    // `--bit N NAME`: a bit of `point` with its own BOOL tag
    // `<device>.<name>` (CS 5.4); `--tag-false`: no tag of its own.
    bool bit_option(std::string_view arg, CompiledPoint& point) {
        if (arg == "--tag-false") {
            point.rules.has_tag = false;
            return true;
        }
        std::uint8_t bit = 0;
        if (!take(bit, MAX_BIT_NUMBER)) {
            return false;
        }
        BitRule rule{.bit = bit, .name = std::string(next())};
        if (rule.name.empty()) {
            return false;
        }
        point.rules.bits.push_back(std::move(rule));
        return true;
    }

    bool identity_option(std::string_view arg, CompiledDevice& device) {
        std::uint32_t point = 0;
        if (!take(point, MAX_REGISTER) || point >= device.points.size()) {
            return false;
        }
        if (arg == "--restart-decreases") {
            device.restart_indication.push_back(RestartRule{
                .point = point, .kind = RestartRule::Kind::DECREASES});
            return true;
        }
        std::int64_t value = 0;
        if (!take(value, MAX_SUBSTITUTE)) {
            return false;
        }
        IdentityCheck check;
        check.point = point;
        check.kind = IdentityCheck::Kind::EQUALS;
        check.values = {ExpectedValue{.type = tag::TagType::INT64, .i = value}};
        device.identify.push_back(std::move(check));
        return true;
    }

    std::span<const char* const> args_;
    std::ostream* err_;
    std::size_t at_ = 1;
    DrvTestOptions options_;
};

}  // namespace

bool take_fault(const std::string& path) {
    std::uint64_t left = 0;
    {
        std::ifstream count(path);
        if (!(count >> left) || left == 0) {
            return false;
        }
    }
    std::ofstream(path, std::ios::trunc) << (left - 1) << '\n';
    return true;
}

std::string_view drv_test_usage() noexcept {
    return USAGE;
}

std::optional<DrvTestOptions> parse_drv_test_args(
    std::span<const char* const> args, std::ostream& err) {
    return Parser(args, err).parse();
}

void hold_on_fifo(const std::string& path) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) {
        return;
    }
    char byte = 0;
    // A read that fails ends the hold as one that succeeds does.
    [[maybe_unused]] const ssize_t got = ::read(descriptor, &byte, 1);
    (void)::close(descriptor);
}

ThreadCheckedProtocol::ThreadCheckedProtocol(const CompiledConfig& config)
    : main_(std::this_thread::get_id()) {
    std::size_t slot = 0;
    for (const CompiledChannel& channel : config.channels) {
        for (const CompiledDevice& device : channel.devices) {
            slots_.emplace(&device, slot++);
        }
    }
    workers_ = std::vector<std::atomic<std::thread::id>>(slot);
}

Status ThreadCheckedProtocol::configure(const DriverConfig& config,
                                        CompiledConfig& out,
                                        ConfigErrors& errors) const noexcept {
    on_main("configure");
    return inner_.configure(config, out, errors);
}

DeviceCaps ThreadCheckedProtocol::device_caps(
    const CompiledDevice& device) const noexcept {
    on_main("device_caps");  // DI 2.3: Main (review M12)
    return inner_.device_caps(device);
}

PointCaps ThreadCheckedProtocol::point_caps(
    const CompiledPoint& point) const noexcept {
    on_main("point_caps");
    return inner_.point_caps(point);
}

Status ThreadCheckedProtocol::plan(const CompiledDevice& device,
                                   const ReadRules& rules,
                                   ReadPlan& out) const noexcept {
    on_main("plan");
    return inner_.plan(device, rules, out);
}

EncodeResult ThreadCheckedProtocol::encode(const CompiledDevice& device,
                                           ChannelState& channel,
                                           const Request& request,
                                           Attempt& attempt,
                                           TxBuffer& out) const noexcept {
    on_worker(device, "encode");
    return inner_.encode(device, channel, request, attempt, out);
}

FrameState ThreadCheckedProtocol::frame_state(
    const Request& request, const Attempt& attempt,
    std::span<const std::byte> received) const noexcept {
    if (std::this_thread::get_id() == main_) {
        thread_check_failed("frame_state on the main thread");
    }
    return inner_.frame_state(request, attempt, received);
}

DecodeResult ThreadCheckedProtocol::decode(const CompiledDevice& device,
                                           DeviceState& state,
                                           const Request& request,
                                           const Attempt& attempt,
                                           std::span<const std::byte> frame,
                                           SampleSink& sink) const noexcept {
    on_worker(device, "decode");
    return inner_.decode(device, state, request, attempt, frame, sink);
}

void ThreadCheckedProtocol::on_main(std::string_view call) const noexcept {
    if (std::this_thread::get_id() != main_) {
        thread_check_failed(call);
    }
}

void ThreadCheckedProtocol::on_worker(const CompiledDevice& device,
                                      std::string_view call) const noexcept {
    const std::thread::id self = std::this_thread::get_id();
    const auto found = slots_.find(&device);
    if (self == main_ || found == slots_.end()) {
        thread_check_failed(call);
    }
    std::thread::id expected{};
    std::atomic<std::thread::id>& slot = workers_[found->second];
    if (!slot.compare_exchange_strong(expected, self) && expected != self) {
        thread_check_failed(call);
    }
}

bool plan_all(CompiledConfig& config, const FrameProtocol& protocol,
              std::ostream& err) {
    for (CompiledChannel& channel : config.channels) {
        for (CompiledDevice& device : channel.devices) {
            device.plan.by_group.resize(channel.poll_groups.size());
            const Status planned = protocol.plan(
                device, ReadRules{.max_units = MAX_UNITS}, device.plan);
            if (!planned.ok()) {
                err << "scada-drv-test: device " << device.name
                    << " cannot be planned: " << planned.message() << "\n";
                return false;
            }
        }
    }
    return true;
}

std::unique_ptr<Transport> make_transport(const CompiledChannel& channel,
                                          const Endpoint& endpoint,
                                          const Clock& clock) {
    std::unique_ptr<Transport> made;
    if (endpoint.serial) {
        made = std::make_unique<SerialTransport>(
            SerialSettings{.device = endpoint.host_or_path,
                           .baud = endpoint.port_or_baud,
                           .parity = Parity::NONE,
                           .stop_bits = 1},
            clock);
    } else {
        made = std::make_unique<TcpTransport>(
            TcpEndpoint{
                .host = endpoint.host_or_path,
                .port = static_cast<std::uint16_t>(endpoint.port_or_baud),
                .user_timeout_ns = tcp_user_timeout_ns(channel)},
            clock);
    }
    if (endpoint.fault != Fault::NONE) {
        made = std::make_unique<FaultyTransport>(
            std::move(made), endpoint.fault, endpoint.hang_after);
    }
    return made;
}

namespace {

class RefusingSink final : public LogSink {
public:
    RefusingSink(std::unique_ptr<LogSink> inner, std::int64_t delay_ms)
        : inner_(std::move(inner)), delay_(delay_ms) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        (void)inner_->write(record);
        // The journal's slowness, not a wait for something.
        std::this_thread::sleep_for(delay_);
        return {StatusCode::UNAVAILABLE, "refused by --refuse-log"};
    }

private:
    std::unique_ptr<LogSink> inner_;
    std::chrono::milliseconds delay_;
};

}  // namespace

std::unique_ptr<LogSink> refusing_sink(std::unique_ptr<LogSink> inner,
                                       std::int64_t delay_ms) {
    return std::make_unique<RefusingSink>(std::move(inner), delay_ms);
}

}  // namespace scada::driver::test
