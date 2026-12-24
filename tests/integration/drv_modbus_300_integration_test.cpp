// The 300-device test of phase 2 (reference 18.2; issue #108, slice 108-a;
// decision D-338): the composition of configuration schemas 14 committed,
// run by scada-drv-modbus and scada-tagd against the simulator, and its
// live devices polled at their configured rates. Driver interface 15,
// tests 12 and 35, on the same run.
//
// What gates where (the committee's ruling Q3 on #108): every functional
// assert and every lower bound in every build; the upper bound of the rate
// gate only where the build is not a sanitizer's, which reports it instead.
//
// `Modbus300Perf` is the performance form (108-e; D-340's amendment): the
// same run on the `perf` build, with the release flags, labelled `perf`
// and `perf-root`. It gates the rates as above, the memory of the services
// it runs against reference 15.2, and the silence of the serial lines from
// below, and reports the driver's CPU, the tag database's size and the
// request rate. Its window is SCADA_300_WINDOW_SECONDS long, 60 s unless
// the measurements job asks for more.

#include "drv_modbus_300_fixture.h"

#include "scada/test/modbus_300_tree.h"

#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace scada::test::modbus_300 {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

// sys.dev.<device>.state (driver interface 3.5).
constexpr std::int64_t RUNNING = 3;
constexpr std::int64_t DEMOTED = 4;

// Configuration schemas 14: each live device's achieved period within 10 %
// of its configured period.
constexpr double RATE_TOLERANCE = 0.10;
// The upper side of the rate gate holds only outside the sanitizer builds
// (ruling Q3).
constexpr bool GATES_UPPER_BOUNDS = SCADA_300_SANITIZER_BUILD == 0;
// So does test 12's spacing (PR 538's review): under a sanitizer the
// simulator, which stamps the requests, runs slowly too, and a late stamp
// of one request shrinks the measured gap to the next. Reported there.
constexpr bool GATES_TEST_12 = SCADA_300_SANITIZER_BUILD == 0;
// How long the system may take to reach its steady state: a wait limit,
// not a bound (it reached it in 9.8 s in every dev run of D-338).
constexpr seconds STEADY_LIMIT{120};
// Before the window: two periods of the longest group, so that every
// group's mean covers whole cycles of the steady state.
constexpr seconds SETTLE{20};
// The window of the pipeline's form (D-338); the measurements job runs
// the perf form with a longer one (108-e, SCADA_300_WINDOW_SECONDS).
constexpr seconds WINDOW{60};
// The longest window the measurements job may ask for: its 600 s (CS 14's
// ten minutes) and room below the step's limit.
constexpr seconds LONGEST_WINDOW{700};
// How often the window samples `period.<group>` and the states.
constexpr milliseconds SAMPLE_STEP{1000};
constexpr milliseconds POLL_STEP{200};
// Test 12: the sim stamps a request when its first byte arrives, so two
// requests the driver sent `interval` apart can arrive a little closer:
// the allowance of the existing test-12 process test (ModbusConformance,
// D-281), 10 ms. D-338 measured at most 0.41 ms.
constexpr std::int64_t DELIVERY_JITTER_NS = 10'000'000;
constexpr std::int64_t NS_PER_MS = 1'000'000;
// Two requests of one group of one dead unit closer than this fraction of
// the group's period are a retry; a poll is a period apart, a probe at
// least `backoff` (driver interface 7.4).
constexpr double RETRY_FRACTION = 0.5;

double as_f64(const scada_value& value) {
    return std::bit_cast<double>(value.value);
}

// Whether `channel`'s rate is gated: not the dead-unit gateway, which has
// no live device, nor the paced one, which cannot keep its period on
// purpose (CW-606).
bool rate_gated(std::string_view channel) {
    return channel != MODBUS_300_DEAD_GATEWAY &&
           channel != MODBUS_300_PACED_GATEWAY;
}

// The group a request of the tree's templates reads, by its first
// address: each template reads one block per group.
std::string group_of_request(std::string_view channel, int address) {
    constexpr int METER_NORMAL = 20;
    constexpr int SENSOR_SLOW = 10;
    constexpr int INVERTER_SLOW = 100;
    if (channel.starts_with("m")) {
        return address < METER_NORMAL ? "fast" : "normal";
    }
    if (channel.starts_with("line")) {
        return address < SENSOR_SLOW ? "normal" : "slow";
    }
    return address < INVERTER_SLOW ? "normal" : "slow";
}

milliseconds period_of(std::string_view channel, std::string_view group) {
    for (const Modbus300Group& each : modbus_300_groups(channel)) {
        if (each.name == group) {
            return each.period;
        }
    }
    return milliseconds{0};
}

// The first point of the template of `device`.
std::string first_point(std::string_view device) {
    if (device.starts_with("m")) {
        return "p";
    }
    return device.starts_with("line") ? "t_air" : "p_ac";
}

using DeviceGroup = std::tuple<std::string, int, std::string>;

// `listener/unit/group`, for a message.
std::string label_of(const DeviceGroup& key) {
    std::string label = std::get<0>(key);
    label += "/";
    label += std::to_string(std::get<1>(key));
    label += "/";
    label += std::get<2>(key);
    return label;
}

// The request times of each listener, unit and group in `requests`.
std::map<DeviceGroup, std::vector<std::int64_t>> polls_of(
    const std::vector<Request>& requests) {
    std::map<DeviceGroup, std::vector<std::int64_t>> polls;
    for (const Request& request : requests) {
        polls[{request.listener, request.unit,
               group_of_request(request.listener, request.address)}]
            .push_back(request.time_ns);
    }
    return polls;
}

// What the window measured.
struct Window {
    // `period.<group>` of each gated channel, in ms, once a sample.
    std::map<std::pair<std::string, std::string>, std::vector<double>> samples;
    // The simulator's output written during the window.
    std::string sim_out;
};

class Modbus300Rates : public Modbus300 {
protected:
    // The device states, live and dead.
    void resolve_states() {
        for (const std::string& channel : channel_names()) {
            for (std::size_t unit = 1; unit <= units_of(channel); ++unit) {
                const std::string device = device_name(channel, unit);
                (is_dead(channel, unit) ? dead_ : live_)
                    .emplace_back(device,
                                  handle("sys.dev." + device + ".state"));
            }
        }
    }

    // Waits until every live device is RUNNING and every dead one DEMOTED,
    // and watches the live units of the silent-unit gateway on the way
    // (test 35): once RUNNING, none may leave it. False if the steady state
    // did not come within STEADY_LIMIT.
    bool wait_for_steady_state() {
        const Clock::time_point end = Clock::now() + STEADY_LIMIT;
        while (Clock::now() < end) {
            drain();
            looked_again();
            watch_silent_gateway();
            if (all_in(live_, RUNNING) && all_in(dead_, DEMOTED)) {
                return true;
            }
            std::this_thread::sleep_for(POLL_STEP);
        }
        return false;
    }

    // Lets SETTLE pass, still watching the silent-unit gateway.
    void settle() {
        const Clock::time_point end = Clock::now() + SETTLE;
        while (Clock::now() < end) {
            drain();
            looked_again();
            watch_silent_gateway();
            std::this_thread::sleep_for(POLL_STEP);
        }
    }

    // Samples the gated channels' `period.<group>` once every SAMPLE_STEP
    // for `length`, still watching the silent-unit gateway.
    Window sample_window(seconds length = WINDOW) {
        std::map<std::pair<std::string, std::string>, std::uint32_t> tags;
        for (const std::string& channel : channel_names()) {
            if (!rate_gated(channel)) {
                continue;
            }
            for (const Modbus300Group& group : modbus_300_groups(channel)) {
                const std::string name(group.name);
                std::string tag = "sys.drv.";
                tag += channel;
                tag += ".period.";
                tag += name;
                tags.emplace(std::pair{channel, name}, handle(tag));
            }
        }
        Window window;
        const std::size_t from = sim_process().out().size();
        Clock::time_point next = Clock::now();
        const Clock::time_point end = next + length;
        while (next < end) {
            drain();
            looked_again();
            watch_silent_gateway();
            for (const auto& [key, tag] : tags) {
                window.samples[key].push_back(as_f64(read(tag)));
            }
            next += SAMPLE_STEP;
            std::this_thread::sleep_until(next);
        }
        drain();
        window.sim_out = sim_process().out().substr(from);
        return window;
    }

    // The silent-unit gateway's live units that left RUNNING after
    // reaching it.
    [[nodiscard]] const std::set<std::string>& left_running() const {
        return left_running_;
    }

    [[nodiscard]] const std::vector<std::pair<std::string, std::uint32_t>>&
    live() const {
        return live_;
    }
    [[nodiscard]] const std::vector<std::pair<std::string, std::uint32_t>>&
    dead() const {
        return dead_;
    }

    // Test 35: none of the silent-unit gateway's live units left RUNNING
    // once it reached it, from the start to the end of the window.
    [[nodiscard]] ::testing::AssertionResult silent_gateway_kept_running()
        const {
        if (left_running_.empty()) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << left_running_.size() << " live units of "
               << MODBUS_300_SILENT_GATEWAY << " left RUNNING, the first "
               << *left_running_.begin();
    }

    // The gateways with dead units kept the one connection they made:
    // `connects` 1, one `accepted` and no `closed` in the simulator's
    // output `all`.
    ::testing::AssertionResult connections_kept(std::string_view all) {
        for (const std::string_view gateway :
             {MODBUS_300_DEAD_GATEWAY, MODBUS_300_SILENT_GATEWAY}) {
            const std::string name(gateway);
            const std::uint64_t connects =
                read(handle("sys.drv." + name + ".connects")).value;
            const std::size_t accepted =
                connection_lines(all, "accepted", name);
            const std::size_t closed = connection_lines(all, "closed", name);
            if (connects != 1 || accepted != 1 || closed != 0) {
                return ::testing::AssertionFailure()
                       << name << ": connects " << connects << ", accepted "
                       << accepted << ", closed " << closed;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // Every live device RUNNING at the end, its first point GOOD.
    ::testing::AssertionResult live_devices_good() {
        for (const auto& [device, state] : live_) {
            const std::uint64_t now = read(state).value;
            const std::uint8_t quality =
                read(handle(device + "." + first_point(device))).quality;
            if (now != static_cast<std::uint64_t>(RUNNING) ||
                quality != SCADA_QUALITY_GOOD) {
                return ::testing::AssertionFailure()
                       << device << ": state " << now << ", quality "
                       << int{quality};
            }
        }
        return ::testing::AssertionSuccess();
    }

    // The paced gateway: limited by its pacing, never faster than P.
    ::testing::AssertionResult paced_gateway_limited() {
        const std::string gateway(MODBUS_300_PACED_GATEWAY);
        const double period =
            as_f64(read(handle("sys.drv." + gateway + ".period.normal")));
        const std::uint64_t limited =
            read(handle("sys.dev." + device_name(gateway, 1) +
                        ".pacing_limited"))
                .value;
        if (period <
                static_cast<double>(period_of(gateway, "normal").count()) ||
            limited != 1) {
            return ::testing::AssertionFailure()
                   << gateway << ": period.normal " << period
                   << " ms, pacing_limited " << limited;
        }
        return ::testing::AssertionSuccess();
    }

private:
    bool all_in(
        const std::vector<std::pair<std::string, std::uint32_t>>& devices,
        std::int64_t state) {
        return std::all_of(devices.begin(), devices.end(),
                           [&](const auto& device) {
                               return read(device.second).value ==
                                      static_cast<std::uint64_t>(state);
                           });
    }

    void watch_silent_gateway() {
        for (const auto& [name, tag] : live_) {
            if (!name.starts_with(MODBUS_300_SILENT_GATEWAY)) {
                continue;
            }
            const bool running =
                read(tag).value == static_cast<std::uint64_t>(RUNNING);
            if (running) {
                ran_.insert(name);
            } else if (ran_.contains(name)) {
                left_running_.insert(name);
            }
        }
    }

    std::vector<std::pair<std::string, std::uint32_t>> live_;
    std::vector<std::pair<std::string, std::uint32_t>> dead_;
    std::set<std::string> ran_;
    std::set<std::string> left_running_;
};

// One gated tag's samples over the window, in P.
struct TagFigures {
    double mean = 0;
    double low = 0;
    double high = 0;
};

TagFigures figures_of(const std::vector<double>& values, double period) {
    double sum = 0;
    for (const double value : values) {
        sum += value;
    }
    return TagFigures{
        .mean = sum / static_cast<double>(values.size()) / period,
        .low = *std::min_element(values.begin(), values.end()) / period,
        .high = *std::max_element(values.begin(), values.end()) / period};
}

// The tag `period.<name>`'s side of the rate gate: its mean within
// RATE_TOLERANCE of P, and, outside the sanitizer builds, no sample above
// (1 + RATE_TOLERANCE) P.
::testing::AssertionResult tag_within(const std::string& name,
                                      const TagFigures& tag,
                                      std::size_t samples) {
    if (tag.mean < 1 - RATE_TOLERANCE ||
        (GATES_UPPER_BOUNDS && tag.mean > 1 + RATE_TOLERANCE)) {
        return ::testing::AssertionFailure()
               << "period." << name << ": mean " << tag.mean << " P over "
               << samples << " samples";
    }
    if (GATES_UPPER_BOUNDS && tag.high > 1 + RATE_TOLERANCE) {
        return ::testing::AssertionFailure()
               << "period." << name << ": a sample of " << tag.high << " P";
    }
    return ::testing::AssertionSuccess();
}

// The rate gate (configuration schemas 14; the lead's ruling on criterion
// 1, D-338). Upper side: per gated channel and group, the mean of its
// `period.<group>` samples, the slowest of its devices, at most
// (1 + RATE_TOLERANCE) P, and each single sample at most that too (the
// lead's ruling on PR 538, from the CI runs' worst samples). Lower side: the
// same mean, and per live device and group the mean interval of its
// requests in the window, at least (1 - RATE_TOLERANCE) P. Reports each
// figure that decides.
::testing::AssertionResult rates_within(const Window& window) {
    ::testing::AssertionResult result = ::testing::AssertionSuccess();
    double worst_tag = 0;
    std::string worst_tag_name;
    double worst_sample = 0;
    std::string worst_sample_name;
    for (const auto& [key, values] : window.samples) {
        const TagFigures tag = figures_of(
            values,
            static_cast<double>(period_of(key.first, key.second).count()));
        const double mean = tag.mean;
        const double low = tag.low;
        const double high = tag.high;
        const std::string name = key.first + "." + key.second;
        // Each channel's worst single sample: gated with the upper side,
        // reported in every build.
        std::cout << "sample: period." << name << " highest " << high
                  << " P, lowest " << low << " P\n";
        if (high > worst_sample) {
            worst_sample = high;
            worst_sample_name = name;
        }
        if (std::abs(mean - 1) >= worst_tag) {
            worst_tag = std::abs(mean - 1);
            worst_tag_name = name;
            worst_tag_name += " (samples ";
            worst_tag_name += std::to_string(low);
            worst_tag_name += " to ";
            worst_tag_name += std::to_string(high);
            worst_tag_name += ")";
        }
        if (const ::testing::AssertionResult within =
                tag_within(name, tag, values.size());
            !within) {
            result = within;
        }
    }
    double worst_device = 0;
    std::string worst_device_name;
    double longest = 0;
    std::string longest_name;
    for (const auto& [key, times] : polls_of(requests_in(window.sim_out))) {
        const auto& [listener, unit, group] = key;
        if (!rate_gated(listener) ||
            is_dead(listener, static_cast<std::size_t>(unit)) ||
            times.size() < 2) {
            continue;
        }
        const double period =
            static_cast<double>(period_of(listener, group).count() * NS_PER_MS);
        const double mean = static_cast<double>(times.back() - times.front()) /
                            static_cast<double>(times.size() - 1) / period;
        for (std::size_t i = 1; i < times.size(); ++i) {
            const double interval =
                static_cast<double>(times[i] - times[i - 1]) / period;
            if (interval > longest) {
                longest = interval;
                longest_name = label_of(key);
            }
        }
        const std::string name = label_of(key);
        if (std::abs(mean - 1) >= worst_device) {
            worst_device = std::abs(mean - 1);
            worst_device_name = name;
        }
        if (mean < 1 - RATE_TOLERANCE) {
            result = ::testing::AssertionFailure()
                     << name << ": mean interval " << mean << " P over "
                     << times.size() << " requests";
        }
    }
    std::cout << "rate: highest single sample " << worst_sample << " P at "
              << worst_sample_name << "\n";
    std::cout << "rate: worst |tag mean/P - 1| " << worst_tag << " at "
              << worst_tag_name << "; worst |device mean interval/P - 1| "
              << worst_device << " at " << worst_device_name
              << "; longest single interval " << longest << " P at "
              << longest_name << "; upper bound "
              << (GATES_UPPER_BOUNDS ? "gated" : "reported only (sanitizer)")
              << "\n";
    return result;
}

// Test 12 (driver interface 15): no two requests to one gateway unit,
// over the whole run, closer than its pacing, less the delivery jitter.
// Gated outside the sanitizer builds, reported in them (GATES_TEST_12).
::testing::AssertionResult paced(std::string_view out) {
    std::map<std::pair<std::string, int>, std::int64_t> last;
    std::int64_t closest = std::numeric_limits<std::int64_t>::max();
    std::string closest_name;
    for (const Request& request : requests_in(out)) {
        if (!request.listener.starts_with("gw")) {
            continue;
        }
        const auto key = std::pair{request.listener, request.unit};
        if (const auto found = last.find(key); found != last.end()) {
            const std::int64_t gap = request.time_ns - found->second;
            if (gap < closest) {
                closest = gap;
                closest_name =
                    request.listener + "/" + std::to_string(request.unit);
            }
        }
        last[key] = request.time_ns;
    }
    const std::int64_t bound =
        (MODBUS_300_UNIT_PACING.count() * NS_PER_MS) - DELIVERY_JITTER_NS;
    std::cout << "test 12: closest two requests to a gateway unit "
              << static_cast<double>(closest) / NS_PER_MS << " ms at "
              << closest_name << ", bound "
              << static_cast<double>(bound) / NS_PER_MS << " ms, "
              << (GATES_TEST_12 ? "gated" : "reported only (sanitizer)")
              << "\n";
    if (GATES_TEST_12 && closest < bound) {
        return ::testing::AssertionFailure()
               << closest_name << ": two requests " << closest << " ns apart";
    }
    return ::testing::AssertionSuccess();
}

// Ruling Q1: a 0x0B answer is never retried. Two requests of one group of
// a dead-unit gateway unit closer than RETRY_FRACTION of its period would
// be a retry.
::testing::AssertionResult never_retried(std::string_view out) {
    std::vector<Request> requests = requests_in(out);
    std::erase_if(requests, [](const Request& request) {
        return request.listener != MODBUS_300_DEAD_GATEWAY;
    });
    std::size_t counted = 0;
    for (const auto& [key, times] : polls_of(requests)) {
        const auto& [listener, unit, group] = key;
        const double least =
            RETRY_FRACTION *
            static_cast<double>(period_of(listener, group).count() * NS_PER_MS);
        counted += times.size();
        for (std::size_t i = 1; i < times.size(); ++i) {
            if (static_cast<double>(times[i] - times[i - 1]) < least) {
                return ::testing::AssertionFailure()
                       << listener << "/" << unit << "/" << group
                       << ": a retry " << times[i] - times[i - 1]
                       << " ns after the request before it";
            }
        }
    }
    if (counted == 0) {
        return ::testing::AssertionFailure() << "no request to a dead unit";
    }
    return ::testing::AssertionSuccess() << counted << " requests";
}

TEST_F(Modbus300Rates, TheLiveDevicesKeepTheirPeriods) {
    ASSERT_TRUE(start_system());
    resolve_states();
    ASSERT_EQ(live().size() + dead().size(), MODBUS_300_DEVICES);
    ASSERT_TRUE(wait_for_steady_state())
        << "every live device RUNNING and every dead one DEMOTED";
    settle();
    const Window window = sample_window();
    const std::string all = sim_process().out();

    // Criterion 1 (reference 18.2; configuration schemas 14).
    EXPECT_TRUE(rates_within(window));
    // Tests 12 and 35 (driver interface 15) over the whole run.
    EXPECT_TRUE(paced(all));
    EXPECT_TRUE(silent_gateway_kept_running());
    // Ruling Q1: the dead units' gateway answers 0x0B, never retried, and
    // neither gateway with dead units loses its connection.
    EXPECT_TRUE(never_retried(all));
    EXPECT_TRUE(connections_kept(all));
    EXPECT_TRUE(live_devices_good());
    EXPECT_TRUE(paced_gateway_limited());
}

// The performance form (108-e; D-340's amendment).

// Reference 15.2: "Memory use of all services: under 1.5 GB" (decimal).
// This harness runs two of them, so the sum gated is partial. What is
// summed (Systems' review of PR 568): each service's Pss_Anon and Pss_File,
// which leave out its share of shared memory, and the tag database's files
// once, by the blocks they hold. PSS alone would give part of the
// database's pages to the test process, which maps them too, and count no
// page of it that no one has mapped.
constexpr std::uint64_t ALL_SERVICES_BYTES = 1'500'000'000;
constexpr std::uint64_t BYTES_PER_KB = 1024;    // /proc's kB
constexpr std::uint64_t BYTES_PER_BLOCK = 512;  // stat's st_blocks
// The serial lines' keys in the tree: 19,200 bit/s, 8 data bits, no
// parity, 1 stop bit, so 10 bits a character.
constexpr std::uint64_t LINE_BIT_RATE = 19'200;
constexpr std::uint64_t LINE_BITS_PER_CHAR = 10;
// Driver interface 7.2: 3.5 characters of silence before the next request,
// from the last byte received; at 19,200 bit/s the rate is not above the
// fixed-gap rate, so 3.5 characters it is (35 bits, 1,822,917 ns rounded
// up). Computed here from the keys, not with the driver's own function.
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t LINE_SILENCE_NS = static_cast<std::int64_t>(
    ((7 * LINE_BITS_PER_CHAR * static_cast<std::uint64_t>(NS_PER_S)) +
     (2 * LINE_BIT_RATE) - 1) /
    (2 * LINE_BIT_RATE));
// The figure above, for a reader: 35 bits at 19,200 bit/s, rounded up.
constexpr std::int64_t LINE_SILENCE_FIGURE_NS = 1'822'917;
static_assert(LINE_SILENCE_NS == LINE_SILENCE_FIGURE_NS);

// SCADA_300_WINDOW_SECONDS, or WINDOW when it is not set; nothing if it
// is set to anything but a whole number of seconds from WINDOW to
// LONGEST_WINDOW.
std::optional<seconds> window_length() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* text = std::getenv("SCADA_300_WINDOW_SECONDS");
    if (text == nullptr) {
        return WINDOW;
    }
    std::istringstream words(text);
    std::int64_t value = 0;
    if (!(words >> value) || !words.eof() || value < WINDOW.count() ||
        value > LONGEST_WINDOW.count()) {
        return std::nullopt;
    }
    return seconds{value};
}

// One `kB` field of /proc/<pid>/<file>, such as `Pss:` of smaps_rollup.
std::optional<std::uint64_t> proc_kb(int pid, std::string_view file,
                                     std::string_view field) {
    std::ifstream proc("/proc/" + std::to_string(pid) + "/" +
                       std::string(file));
    std::string line;
    while (std::getline(proc, line)) {
        if (line.starts_with(field)) {
            std::istringstream words(line.substr(field.size()));
            std::uint64_t value = 0;
            if (words >> value) {
                return value;
            }
        }
    }
    return std::nullopt;
}

// The processor time `pid` has used, user and system, in clock ticks
// (fields 14 and 15 of /proc/<pid>/stat, after the command's parenthesis).
std::optional<std::uint64_t> cpu_ticks(int pid) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string text;  // one line
    if (!std::getline(stat, text)) {
        return std::nullopt;
    }
    const std::size_t close = text.rfind(')');
    if (close == std::string::npos) {
        return std::nullopt;
    }
    std::istringstream words(text.substr(close + 1));
    std::string field;
    constexpr int BEFORE_UTIME = 11;  // state .. cmajflt, fields 3 to 13
    for (int skip = 0; skip < BEFORE_UTIME; ++skip) {
        words >> field;
    }
    std::uint64_t utime = 0;
    std::uint64_t stime = 0;
    if (!(words >> utime >> stime)) {
        return std::nullopt;
    }
    return utime + stime;
}

// The bytes of the regular files under `dir`: the tag database's regions,
// in its generation's directory.
std::uint64_t bytes_in(const fs::path& dir) {
    std::uint64_t total = 0;
    std::error_code error;
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(dir, error)) {
        if (entry.is_regular_file(error)) {
            total += entry.file_size(error);
        }
    }
    return total;
}

// The bytes the regular files under `dir` hold, by their blocks: the tag
// database's memory, which a file on tmpfs keeps whether mapped or not.
std::uint64_t allocated_in(const fs::path& dir) {
    std::uint64_t total = 0;
    std::error_code error;
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(dir, error)) {
        struct stat status {};
        if (entry.is_regular_file(error) &&
            ::stat(entry.path().c_str(), &status) == 0) {
            total +=
                static_cast<std::uint64_t>(status.st_blocks) * BYTES_PER_BLOCK;
        }
    }
    return total;
}

// Driver interface 7.2 from below: on each serial line, every request the
// simulator stamped after an answer of that line came at least
// LINE_SILENCE_NS after it. The answer's stamp is its first byte's write
// and the request's its first byte's arrival, so the gap measured is never
// shorter than the driver's own silence from the last byte received: a
// lower bound, which needs no allowance. A pty is not a serial line: this
// shows the driver keeps the silence it computes, not line timing (#41).
::testing::AssertionResult silences_kept(std::string_view out,
                                         std::int64_t& least_ns) {
    std::map<std::string, std::int64_t> answered;
    std::size_t gaps = 0;
    least_ns = std::numeric_limits<std::int64_t>::max();
    std::istringstream lines{std::string(out)};
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::int64_t stamp = 0;
        std::string listener;
        if (!(words >> kind >> stamp >> listener) ||
            !listener.starts_with("line")) {
            continue;
        }
        if (kind == "answer") {
            answered[listener] = stamp;
            continue;
        }
        if (kind != "request") {
            continue;
        }
        const auto last = answered.find(listener);
        if (last == answered.end()) {
            continue;
        }
        const std::int64_t gap = stamp - last->second;
        answered.erase(last);
        ++gaps;
        least_ns = std::min(least_ns, gap);
        if (gap < LINE_SILENCE_NS) {
            return ::testing::AssertionFailure()
                   << listener << ": a request " << gap
                   << " ns after an answer, the least silence is "
                   << LINE_SILENCE_NS << " ns";
        }
    }
    if (gaps == 0) {
        return ::testing::AssertionFailure() << "no request after an answer";
    }
    return ::testing::AssertionSuccess() << gaps << " gaps";
}

class Modbus300Perf : public Modbus300Rates {
protected:
    // The tag database on tmpfs, as scada-tagd's default /dev/shm/scada
    // puts it in a deployment: its pages are then shared memory, which the
    // memory gate counts once, by the blocks of its files, and not on disk,
    // where each mapping process's Pss_File would count a share of them.
    Modbus300Perf() { on_tmpfs = true; }

    // What the window measured of the services, besides Window.
    struct Use {
        std::uint64_t driver_pss_kb = 0;
        std::uint64_t driver_rss_kb = 0;
        std::uint64_t driver_hwm_kb = 0;
        std::uint64_t tagd_pss_kb = 0;
        // Pss_Anon + Pss_File: without the share of shared memory.
        std::uint64_t driver_own_kb = 0;
        std::uint64_t tagd_own_kb = 0;
        std::uint64_t driver_ticks = 0;
    };

    // Pss_Anon + Pss_File of `pid`.
    static std::optional<std::uint64_t> own_kb(int pid) {
        const std::optional<std::uint64_t> anon =
            proc_kb(pid, "smaps_rollup", "Pss_Anon:");
        const std::optional<std::uint64_t> file =
            proc_kb(pid, "smaps_rollup", "Pss_File:");
        if (!anon || !file) {
            return std::nullopt;
        }
        return *anon + *file;
    }

    // The services' memory at the window's end, and the driver's processor
    // time over it; false if /proc could not be read.
    bool measure(Use& use, std::uint64_t ticks_before) {
        const int driver = driver_process().pid();
        const std::optional<std::uint64_t> pss =
            proc_kb(driver, "smaps_rollup", "Pss:");
        const std::optional<std::uint64_t> rss =
            proc_kb(driver, "smaps_rollup", "Rss:");
        const std::optional<std::uint64_t> hwm =
            proc_kb(driver, "status", "VmHWM:");
        const std::optional<std::uint64_t> tagd =
            proc_kb(tagd_pid(), "smaps_rollup", "Pss:");
        const std::optional<std::uint64_t> driver_own = own_kb(driver);
        const std::optional<std::uint64_t> tagd_own = own_kb(tagd_pid());
        const std::optional<std::uint64_t> ticks = cpu_ticks(driver);
        if (!pss || !rss || !hwm || !tagd || !driver_own || !tagd_own ||
            !ticks) {
            return false;
        }
        use = Use{.driver_pss_kb = *pss,
                  .driver_rss_kb = *rss,
                  .driver_hwm_kb = *hwm,
                  .tagd_pss_kb = *tagd,
                  .driver_own_kb = *driver_own,
                  .tagd_own_kb = *tagd_own,
                  .driver_ticks = *ticks - ticks_before};
        return true;
    }

    // The requests each device plans for one period of each of its
    // groups, summed over the tree.
    std::int64_t planned_per_scan() {
        std::int64_t total = 0;
        for (const auto& [device, state] : live()) {
            total += static_cast<std::int64_t>(
                read(handle("sys.dev." + device + ".requests_per_scan")).value);
        }
        for (const auto& [device, state] : dead()) {
            total += static_cast<std::int64_t>(
                read(handle("sys.dev." + device + ".requests_per_scan")).value);
        }
        return total;
    }
};

TEST_F(Modbus300Perf, TheTreeKeepsItsRatesMemoryAndSilences) {
    const std::optional<seconds> length = window_length();
    ASSERT_TRUE(length.has_value())
        << "SCADA_300_WINDOW_SECONDS: whole seconds from " << WINDOW.count()
        << " to " << LONGEST_WINDOW.count();
    const seconds window_length_s = length.value_or(WINDOW);
    ASSERT_TRUE(start_system());
    resolve_states();
    ASSERT_TRUE(wait_for_steady_state())
        << "every live device RUNNING and every dead one DEMOTED";
    settle();
    const std::optional<std::uint64_t> ticks_before =
        cpu_ticks(driver_process().pid());
    ASSERT_TRUE(ticks_before.has_value());
    const Window window = sample_window(window_length_s);
    Use use;
    ASSERT_TRUE(measure(use, ticks_before.value_or(0))) << "/proc not readable";
    const std::int64_t per_scan = planned_per_scan();
    const std::uint64_t database = bytes_in(base());
    const std::uint64_t database_held = allocated_in(base());

    // Criterion 1 and test 12, as the integration form gates them.
    EXPECT_TRUE(rates_within(window));
    EXPECT_TRUE(paced(window.sim_out));
    EXPECT_TRUE(silent_gateway_kept_running());
    EXPECT_TRUE(live_devices_good());

    // Reference 15.2, partial: the services this harness runs.
    const std::uint64_t services_bytes =
        ((use.driver_own_kb + use.tagd_own_kb) * BYTES_PER_KB) + database_held;
    EXPECT_LE(services_bytes, ALL_SERVICES_BYTES)
        << "scada-drv-modbus and scada-tagd (Pss_Anon + Pss_File) and the "
           "tag database's blocks";

    std::int64_t least_silence_ns = 0;
    EXPECT_TRUE(silences_kept(window.sim_out, least_silence_ns));

    const auto window_s = static_cast<double>(window_length_s.count());
    const auto ticks_per_s = static_cast<double>(::sysconf(_SC_CLK_TCK));
    const auto processors =
        static_cast<double>(::sysconf(_SC_NPROCESSORS_ONLN));
    constexpr double PERCENT = 100.0;
    const double cpu_one = PERCENT * static_cast<double>(use.driver_ticks) /
                           ticks_per_s / window_s;
    const double requests_per_s =
        static_cast<double>(requests_in(window.sim_out).size()) / window_s;
    constexpr double KB_PER_MB = 1024.0;
    std::cout << "perf 300: window " << window_length_s.count() << " s\n"
              << "perf 300: memory (partial: the services this harness runs): "
              << services_bytes << " bytes, bound " << ALL_SERVICES_BYTES
              << " bytes (reference 15.2, all services): Pss_Anon + Pss_File "
              << use.driver_own_kb << " kB (scada-drv-modbus) and "
              << use.tagd_own_kb << " kB (scada-tagd), tag database blocks "
              << database_held << " bytes\n"
              << "perf 300: scada-drv-modbus PSS " << use.driver_pss_kb
              << " kB, RSS " << use.driver_rss_kb << " kB, high-water RSS "
              << use.driver_hwm_kb << " kB; scada-tagd PSS " << use.tagd_pss_kb
              << " kB\n"
              << "perf 300: tag database " << database << " bytes ("
              << static_cast<double>(database) / KB_PER_MB / KB_PER_MB
              << " MiB)\n"
              << "perf 300: scada-drv-modbus CPU " << cpu_one
              << " % of one processor, " << cpu_one / processors << " % of "
              << processors << "\n"
              << "perf 300: requests " << requests_per_s
              << " per s; planned per scan of every group " << per_scan
              << " for " << MODBUS_300_DEVICES << " devices\n"
              << "perf 300: serial lines: least gap after an answer "
              << least_silence_ns << " ns, bound " << LINE_SILENCE_NS
              << " ns (driver interface 7.2; a pty, not line timing, #41)\n";
}

}  // namespace
}  // namespace scada::test::modbus_300
