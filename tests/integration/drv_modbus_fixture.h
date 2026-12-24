#ifndef SCADA_TEST_DRV_MODBUS_FIXTURE_H
#define SCADA_TEST_DRV_MODBUS_FIXTURE_H

// The fixture of the Modbus driver's process tests (issue #105; decisions
// D-257, D-268): scada-drv-modbus --store against scada-tagd and
// scada-modbus-sim, with a store written as scada-conf writes it, and the
// simulator driven through its control socket.

#include "compile_fixture.h"
#include "driver_fixture.h"
#include "requester.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/test/child_process.h"
#include "scada/test/line_client.h"

#include <gtest/gtest.h>

#include <fcntl.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::driver_it {

namespace fs = std::filesystem;

constexpr std::string_view CONFIG_ID =
    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
constexpr std::uint64_t CONFIG_ID_TAG = 0xCCCC'CCCC'CCCC'CCCCU;
// The `config_id` of a second version, and its first 64 bits.
constexpr std::string_view CONFIG_ID_2 =
    "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
constexpr std::uint64_t CONFIG_ID_2_TAG = 0xDDDD'DDDD'DDDD'DDDDU;
constexpr std::int64_t SOME_TIME_MS = 1'700'000'000'000;
// `config_state` APPLIED (DI 11.1).
constexpr std::uint64_t APPLIED = 1;
// What the simulator holds at unit 1, holding register 1.
constexpr std::int64_t SIM_VALUE = 42;
// The line of an `rtu` channel on use_rtu(): 115,200 bit/s 8N1, a gap of
// 1.75 ms, so that the tests of a pty take no longer than over TCP.
constexpr std::string_view RTU_LINE =
    "baud: 115200, parity: none, stop_bits: 1";
// An output's mode MANUAL, and the reason NOT_SUPPORTED of a result (DI
// 9.4: the reason in the upper 16 bits).
constexpr std::int64_t MANUAL = 2;
constexpr std::int32_t NOT_SUPPORTED = 24 << 16;

inline std::string hex(const scada::tag::ConfigHash& hash) {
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

// Channel `name` of `keys` (YAML flow-map entries) with device `device`
// of unit 1 and its point `p`, holding register 1.
inline std::string channel(std::string_view name, std::string_view keys,
                           std::string_view device) {
    std::string text = "  - protocol: modbus\n    file: drivers/modbus/";
    text += name;
    text += ".yaml\n    channel: { name: ";
    text += name;
    text += ", ";
    text += keys;
    text += " }\n    devices:\n      - name: ";
    text += device;
    text +=
        "\n        unit_id: 1\n        points:\n"
        "          - { name: p, address: { table: holding, register: 1, "
        "type: uint16 } }\n";
    return text;
}

// One tcp channel at `port`: d1.p on holding register 1 and the sbo
// setpoint out1 on d1.level, holding register 2; `device_keys` (lines
// indented by eight spaces) on d1.
inline std::string held_tree(std::uint16_t port,
                             std::string_view device_keys = {},
                             std::string_view output_keys = {}) {
    return "channels:\n"
           "  - protocol: modbus\n"
           "    file: drivers/modbus/c1.yaml\n"
           "    channel: { name: c1, type: tcp, host: 127.0.0.1, port: " +
           std::to_string(port) +
           " }\n"
           "    devices:\n"
           "      - name: d1\n"
           "        unit_id: 1\n" +
           std::string(device_keys) +
           "        points:\n"
           "          - { name: p, address: { table: holding, "
           "register: 1, type: uint16 } }\n"
           "          - { name: level, access: rw, storage: volatile, "
           "address: { table: holding, register: 2, type: uint16 } }\n"
           "outputs:\n"
           "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d1.level, no_feedback: true, sbo: true" +
           std::string(output_keys) + " }\n";
}

// The SELECT of `value` on `target` by an operator, or with `operation`.
inline scada_write_request request_of(std::uint32_t target,
                                      std::uint8_t operation,
                                      std::uint64_t value) {
    scada_write_request request{};
    request.target_handle = target;
    request.operation = operation;
    request.source = SCADA_SOURCE_OPERATOR;
    request.value_type = SCADA_TYPE_INT64;
    request.value = value;
    request.user_id = 1;
    return request;
}

// Posts `request` and returns its result. The requester attached before
// the driver: until its library sees the driver's process up (TD 8.4), a
// post is PEER_DOWN and nothing is queued.
inline std::optional<scada_write_result> post_and_answer(
    Requester& requester, const scada_write_request& request) {
    constexpr std::chrono::milliseconds RESULT_WAIT{50};
    int posted = requester.post(0, request);
    const auto until = std::chrono::steady_clock::now() + WAIT_LIMIT;
    while (posted == SCADA_E_PEER_DOWN &&
           std::chrono::steady_clock::now() < until) {
        (void)requester.result(0, RESULT_WAIT);
        posted = requester.post(0, request);
    }
    if (posted != SCADA_OK) {
        ADD_FAILURE() << "post refused: " << posted;
        return std::nullopt;
    }
    return requester.result(0);
}

class ModbusProcess : public DriverProcess {
protected:
    // Every change of the observed owner since the last drain(), up to
    // now: each change of the ring, not only the last value (test 36).
    std::vector<scada_change> changes_since_drain() {
        timespec now{};
        ::clock_gettime(CLOCK_MONOTONIC, &now);
        constexpr std::int64_t NS_PER_S = 1'000'000'000;
        const std::int64_t until = (now.tv_sec * NS_PER_S) + now.tv_nsec;
        std::vector<scada_change> changes;
        for (std::optional<scada_change> change =
                 next_change(std::chrono::milliseconds{1});
             change.has_value() && change->update_mono_ns <= until;
             change = next_change(std::chrono::milliseconds{1})) {
            changes.push_back(*change);
        }
        return changes;
    }

    // Whether any of `changes` stored `name` with a quality other than GOOD
    // or, when `value` is given, another value.
    bool left(const std::vector<scada_change>& changes, const std::string& name,
              std::optional<std::int64_t> value = std::nullopt) {
        const std::uint32_t tag = handle(name);
        return std::ranges::any_of(
            changes, [tag, value](const scada_change& change) {
                return change.handle == tag &&
                       (change.quality != SCADA_QUALITY_GOOD ||
                        (value.has_value() &&
                         std::bit_cast<std::int64_t>(change.value) != *value));
            });
    }

    ModbusProcess() {
        process_name = "drv-modbus";
        driver_command = "SCADA_DRV_MODBUS_COMMAND";
        driver_heartbeat_ms = false;
    }

    // Test 30's generation change of two channels, in the fixture's
    // framing (drv_modbus_integration_test.cpp); `next_line`, on a line,
    // gives the new version's lines another rate.
    void generation_change_of_two_channels(
        const std::optional<std::string>& next_line = std::nullopt);

    void SetUp() override {
        DriverProcess::SetUp();
        store_ = temp_dir() / "store";
        fs::create_directories(store_ / "versions");
    }

    void TearDown() override {
        control_.reset();
        sim_.reset();
        temp_dir_fd_.reset();
        DriverProcess::TearDown();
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

    // Version `number` of `config_id`, made active, with the expanded file
    // of process drv-modbus made from `yaml` and its command `sources`, as
    // scada-conf writes them, for the tag set written last.
    void activate(std::string_view yaml,
                  const std::vector<std::string>& sources = {},
                  scada::confstore::VersionNumber number = 1,
                  std::string_view config_id = CONFIG_ID) {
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
        // A tree written for `tcp` runs in the fixture's framing (#106, r-4).
        const std::string framed = framed_as_the_fixture(yaml);
        std::optional<scada::conf::ExpandedConfig> file =
            scada::driver::test::expanded_of(
                channel_type_ == "rtu" ? serial_keys(framed) : framed);
        if (!file.has_value()) {
            FAIL() << "no file";
        }
        file->process = process_name;
        file->config_id = std::string(config_id);
        file->config_hash = meta.config_hash;
        file->sources = sources;
        // Each output's authority entry is placed, as the writer places it.
        for (scada::conf::OutputAuthority& authority : file->authority) {
            authority.at.file = "drivers/modbus/c1.yaml";
            authority.at.line = 1;
            authority.at.column = 1;
        }
        file->process_settings.generation_change_limit = "5s";
        file->process_settings.control_attach_grace = "60s";
        ASSERT_TRUE(scada::conf::resolve_process_settings(
            file->process_settings, file->process));
        const scada::Result<std::string> expanded =
            scada::conf::write_expanded_config(*file);
        ASSERT_TRUE(expanded.ok()) << expanded.status().message();
        std::ofstream(dir / "expanded" / (process_name + ".json"))
            << expanded.value();
        // `active` is replaced by a rename, as an apply does (CS 13.5).
        const fs::path temporary = store_ / "active.tmp";
        fs::remove(temporary);
        fs::create_symlink(scada::confstore::link_target(number), temporary);
        fs::rename(temporary, store_ / "active");
    }

    // scada-modbus-sim with one listener and unit 1's holding register 1
    // at SIM_VALUE; its port, or 0 when it did not start.
    std::uint16_t start_modbus_sim() {
        const std::vector<std::uint16_t> ports = start_listeners({"gw"});
        return ports.empty() ? 0 : ports.front();
    }

    // From now on, the trees of the fixture are of `rtu_over_tcp` channels
    // and the simulator listens in RTU framing (#106, r-3b).
    void use_rtu_over_tcp() { channel_type_ = "rtu_over_tcp"; }

    // From now on, the trees of the fixture are of `rtu` channels on a
    // serial line, the simulator serves each listener on a pseudo-terminal
    // (#106, r-3c), and a channel's `host` and `port` stand for the line
    // `line`: activate() writes the pty's path and `line` in their place.
    void use_rtu(std::string line = std::string(RTU_LINE)) {
        channel_type_ = "rtu";
        serial_line_ = std::move(line);
    }

    // From now on, the simulator gives its ptys to the user `uid` before it
    // reports them (`--pty-owner`; #106, r-3c), for a driver run as `uid`.
    void give_ptys_to(std::uint32_t uid) { pty_owner_ = uid; }

    // The `type` of the fixture's channels: `tcp` unless use_rtu_over_tcp()
    // or use_rtu().
    [[nodiscard]] std::string_view channel_type() const {
        return channel_type_;
    }

    // scada-modbus-sim with a listener of each name, each with unit 1's
    // holding registers 1 (SIM_VALUE) and 2 (0), then the map lines `more`;
    // its control socket open for sim(). The listeners frame as
    // channel_type() does. Their ports in that order, or nothing when it
    // did not start.
    std::vector<std::uint16_t> start_listeners(
        const std::vector<std::string>& names, std::string_view more = {}) {
        const fs::path map = temp_dir() / "devices.txt";
        std::vector<std::string> args = control_arguments();
        if (args.empty()) {
            return {};
        }
        {
            std::ofstream lines(map);
            for (const std::string& name : names) {
                lines << "device " << name << " 1\nset " << name
                      << " 1 holding 1 " << SIM_VALUE << " 0\n";
                args.insert(args.end(), {listen_option(), name});
            }
            lines << more;
        }
        args.insert(args.end(), {"--map", map.string()});
        if (pty_owner_.has_value()) {
            args.insert(args.end(),
                        {"--pty-owner", std::to_string(*pty_owner_)});
        }
        std::optional<ChildProcess> sim =
            ChildProcess::start(command_from("SCADA_MODBUS_SIM_COMMAND", args),
                                {.working_directory = temp_dir().string()});
        if (!sim.has_value()) {
            ADD_FAILURE() << "the simulator could not be started";
            return {};
        }
        ChildProcess& child = *sim;
        if (!child.wait_for_output(
                [](std::string_view out) {
                    return out.find("ready\n") != std::string_view::npos;
                },
                WAIT_LIMIT)) {
            ADD_FAILURE() << "the simulator is not ready: " << not_ready(child);
            return {};
        }
        std::vector<std::uint16_t> ports;
        std::istringstream out(child.out());
        std::string word;
        std::string name;
        if (channel_type_ == "rtu") {
            // `pty NAME PATH`, one per listener: the "ports" are their
            // numbers from 1, which activate() turns into the paths.
            pty_paths_.clear();
            std::string path;
            while (pty_paths_.size() < names.size() &&
                   out >> word >> name >> path && word == "pty") {
                pty_paths_.push_back(path);
                ports.push_back(static_cast<std::uint16_t>(pty_paths_.size()));
            }
        } else {
            std::uint16_t port = 0;
            while (ports.size() < names.size() && out >> word >> name >> port &&
                   word == "listening") {
                ports.push_back(port);
            }
        }
        sim_.emplace(std::move(child));
        return ports.size() == names.size() ? ports
                                            : std::vector<std::uint16_t>{};
    }

    [[nodiscard]] const fs::path& store() const { return store_; }

    // d1.p and d2.p read the simulator GOOD, and the configuration of
    // `config_id_tag` is applied.
    ::testing::AssertionResult both_read_under(std::uint64_t config_id_tag) {
        for (const char* const name : {"d1.p", "d2.p"}) {
            if (!eventually(handle(name), [](const scada_value& value) {
                    return good_with(value, SIM_VALUE);
                })) {
                return ::testing::AssertionFailure() << name << " is not GOOD";
            }
        }
        if (!eventually(handle("sys.proc.drv-modbus.config_id"),
                        [config_id_tag](const scada_value& value) {
                            return value.value == config_id_tag;
                        }) ||
            read(handle("sys.proc.drv-modbus.config_state")).value != APPLIED) {
            return ::testing::AssertionFailure() << "not applied";
        }
        return ::testing::AssertionSuccess();
    }

    // The tag set with the requester `cmd`, scada-tagd, the simulator and
    // held_tree() active; then the requester of drv-modbus with out1 set to
    // MANUAL. Null (with a failure) if any of it did not happen.
    std::unique_ptr<Requester> prepare_held_tree(
        std::string_view device_keys = {}, std::string_view output_keys = {}) {
        with_requester({.sources = {"cmd"}, .tags = {{"out1.mode", "int64"}}});
        start_tagd({{.name = "c1", .tags = {"d1.p", "d1.level"}}});
        const std::uint16_t port = start_modbus_sim();
        if (port == 0) {
            ADD_FAILURE() << "no simulator";
            return nullptr;
        }
        activate(held_tree(port, device_keys, output_keys), {"cmd"});
        std::unique_ptr<Requester> requester =
            Requester::attach(base().string(), {"cmd"}, "modbus");
        if (requester == nullptr ||
            !requester->write_int("out1.mode", MANUAL)) {
            return nullptr;
        }
        return requester;
    }

    // The device `device` of the channel `channel` waits for a port that
    // is not there: CONNECTING (1), its point `point` BAD, and the channel
    // never connected.
    ::testing::AssertionResult waits_for_its_port(const std::string& channel,
                                                  const std::string& device,
                                                  const std::string& point) {
        if (!eventually(handle("sys.dev." + device + ".state"),
                        [](const scada_value& value) {
                            return holds_value(value, SCADA_QUALITY_GOOD, 1);
                        })) {
            return ::testing::AssertionFailure() << device << " not CONNECTING";
        }
        if (read(handle("sys.drv." + channel + ".connects")).value != 0U) {
            return ::testing::AssertionFailure() << channel << " connected";
        }
        if (read(handle(point)).quality != SCADA_QUALITY_BAD) {
            return ::testing::AssertionFailure() << point << " is not BAD";
        }
        return ::testing::AssertionSuccess();
    }

    // d1.p reads the simulator's value GOOD.
    bool reads_the_simulator() {
        return eventually(handle("d1.p"), [](const scada_value& value) {
            return good_with(value, SIM_VALUE);
        });
    }

    // The simulator's `--control` arguments, and the client that `sim`
    // sends through. The control socket is named relative to the
    // simulator's working directory, the test's temporary one, and reached
    // through this process's descriptor of that directory: a Unix socket's
    // path holds at most 107 bytes, which a long TMPDIR would exceed
    // (#435). Empty, with a failure added, if the directory cannot be
    // opened.
    std::vector<std::string> control_arguments() {
        if (!temp_dir_fd_.valid()) {
            temp_dir_fd_ = open_path(temp_dir());
        }
        if (!temp_dir_fd_.valid()) {
            ADD_FAILURE() << "cannot open " << temp_dir();
            return {};
        }
        control_.emplace("/proc/self/fd/" + std::to_string(temp_dir_fd_.get()) +
                         "/" + std::string(CONTROL_NAME));
        return {"--control", std::string(CONTROL_NAME)};
    }

    // Sends the control command `line` to the simulator; its reply, `ok`
    // when carried out.
    std::string sim(const std::string& line) {
        return control_.has_value() ? control_->command(line, WAIT_LIMIT)
                                    : std::string("no simulator");
    }

    // Waits until `condition`, given everything the simulator wrote so
    // far, holds; false if WAIT_LIMIT passes first.
    bool sim_says(const std::function<bool(std::string_view)>& condition) {
        return sim_.has_value() && sim_->wait_for_output(condition, WAIT_LIMIT);
    }

    // Everything the simulator wrote so far, read without waiting.
    [[nodiscard]] std::string sim_out() {
        return sim_.has_value() ? sim_->out() : std::string();
    }

    // The pty of the simulator's listener `number` (from 1), on use_rtu().
    [[nodiscard]] std::string pty_path(std::size_t number) const {
        return number >= 1 && number <= pty_paths_.size()
                   ? pty_paths_[number - 1]
                   : std::string();
    }

private:
    [[nodiscard]] const char* listen_option() const {
        if (channel_type_ == "tcp") {
            return "--listen";
        }
        return channel_type_ == "rtu" ? "--pty" : "--listen-rtu";
    }

    // `yaml` with each `type: tcp, ` of a channel given channel_type()
    // instead, unless the fixture's channels are `tcp`. In another framing,
    // a tree that then has no channel of it fails the test: it would run
    // unconverted.
    [[nodiscard]] std::string framed_as_the_fixture(
        std::string_view yaml) const {
        std::string text(yaml);
        if (channel_type_ == "tcp") {
            return text;
        }
        constexpr std::string_view TCP = "type: tcp, ";
        const std::string framed = "type: " + std::string(channel_type_) + ", ";
        for (std::size_t at = text.find(TCP); at != std::string::npos;
             at = text.find(TCP, at + framed.size())) {
            text.replace(at, TCP.size(), framed);
        }
        // A tree may be written in the framing already (r-3b's tests).
        if (text.find(framed) == std::string::npos) {
            ADD_FAILURE() << "no channel of `" << channel_type_ << "`, or `"
                          << TCP << "` to convert, in: " << yaml;
        }
        return text;
    }

    // `yaml` with each `type: rtu, host: 127.0.0.1, port: N` of a channel
    // given the path of pty N and the line keys of use_rtu() instead.
    [[nodiscard]] std::string serial_keys(std::string_view yaml) const {
        static const std::regex STAND_IN(
            R"(type: rtu, host: 127\.0\.0\.1, port: ([0-9]+))");
        const std::string text(yaml);
        std::string out;
        auto copied = text.cbegin();
        for (std::sregex_iterator match(text.cbegin(), text.cend(), STAND_IN),
             end;
             match != end; ++match) {
            out.append(copied, (*match)[0].first);
            out += "type: rtu, device: " +
                   pty_path(std::stoul((*match)[1].str())) + ", " +
                   serial_line_;
            copied = (*match)[0].second;
        }
        out.append(copied, text.cend());
        return out;
    }

    // The name of the simulator's control socket in the test's temporary
    // directory.
    static constexpr std::string_view CONTROL_NAME = "sim.sock";

    // A descriptor of the directory `path` that only names it (O_PATH),
    // closed on exec; invalid when it cannot be opened.
    [[nodiscard]] static UniqueFd open_path(const fs::path& path) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        return UniqueFd(::open(path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    }

    // Why `child` did not print "ready": how it ended, or that it still
    // runs, and the end of its standard error, at most ERROR_TAIL bytes.
    [[nodiscard]] static std::string not_ready(ChildProcess& child) {
        constexpr std::size_t ERROR_TAIL = 2000;
        const std::optional<ChildEnding> ending =
            child.wait_for_ending(std::chrono::milliseconds(0));
        std::string text = "still running";
        if (ending.has_value()) {
            text = ending->by_signal
                       ? "ended by signal " + std::to_string(ending->number)
                       : "exited with " + std::to_string(ending->number);
        }
        const std::string& err = child.err();
        text += "; standard error ";
        text += err.size() > ERROR_TAIL
                    ? "ends: " + err.substr(err.size() - ERROR_TAIL)
                    : "is: " + err;
        return text;
    }

    fs::path store_;
    std::string_view channel_type_ = "tcp";
    std::string serial_line_;
    std::vector<std::string> pty_paths_;
    std::optional<std::uint32_t> pty_owner_;
    std::optional<ChildProcess> sim_;
    std::optional<LineClient> control_;
    // The test's temporary directory, open for the whole test, which the
    // control socket's path goes through.
    UniqueFd temp_dir_fd_;
};

}  // namespace scada::test::driver_it

#endif  // SCADA_TEST_DRV_MODBUS_FIXTURE_H
