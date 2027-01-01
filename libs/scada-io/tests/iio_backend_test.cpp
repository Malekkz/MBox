// The `iio` backend, analog inputs (driver interface contract 13;
// configuration schemas contract annex B; #107 slice 107-h1, D-403), on a
// directory the test lays out as the IIO bus's (`iio::SysfsTree`), with
// `FaultySysfs` for the errors a real bus gives and a directory cannot: the
// device found by its name, the outcome of each way an open fails, the read
// of the cycle and its failures, the placement, and every descriptor closed.

#include "io_fixture.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/io/iio_sysfs.h"
#include "scada/io/io_hal.h"
#include "scada/io/sim_state.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

namespace fs = std::filesystem;

using driver::DeliveredSample;
using driver::HalChannelState;
using driver::HalStatus;
using driver::Outcome;
using test::compile_io;
using test::IoCompiled;
using test::TestClock;

constexpr std::string_view CHANNEL = "backend: iio, device: adc";

// The records a logger delivered, each as "LEVEL|message|KEY=value|...".
class Records {
public:
    void add(std::string line) {
        const std::lock_guard<std::mutex> hold(mutex_);
        lines_.push_back(std::move(line));
    }
    [[nodiscard]] std::vector<std::string> lines() const {
        const std::lock_guard<std::mutex> hold(mutex_);
        return lines_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> lines_;
};

class RecordsSink final : public LogSink {
public:
    explicit RecordsSink(Records& records) : records_(&records) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        try {
            std::string line = std::to_string(static_cast<int>(record.level)) +
                               "|" + std::string(record.message);
            for (const LogField& field : record.fields) {
                line.append("|").append(field.key).append("=").append(
                    field.value);
            }
            records_->add(std::move(line));
        } catch (...) {
            return {StatusCode::RESOURCE_EXHAUSTED, "no memory"};
        }
        return {};
    }

private:
    Records* records_;
};

// The directory's bus with errors a test sets, and the descriptors it holds.
class FaultySysfs final : public iio::Sysfs {
public:
    explicit FaultySysfs(const iio::Sysfs& real) noexcept : real_(&real) {}

    [[nodiscard]] int devices(
        std::vector<std::string>& names) const noexcept override {
        return devices_error != 0 ? devices_error : real_->devices(names);
    }
    [[nodiscard]] int read_attribute(
        std::string_view device, std::string_view attribute,
        std::string& text) const noexcept override {
        const auto error = name_errors.find(std::string(device));
        if (error != name_errors.end()) {
            return error->second;
        }
        return real_->read_attribute(device, attribute, text);
    }
    [[nodiscard]] int open_attribute(std::string_view device,
                                     std::string_view attribute,
                                     int& descriptor) const noexcept override {
        const auto error = open_errors.find(std::string(attribute));
        if (error != open_errors.end()) {
            return error->second;
        }
        const int opened = real_->open_attribute(device, attribute, descriptor);
        open += opened == 0 ? 1 : 0;
        return opened;
    }
    void close(int descriptor) const noexcept override {
        --open;
        real_->close(descriptor);
    }
    SCADA_RT [[nodiscard]] int read_value(
        int descriptor, std::span<char> buffer,
        std::size_t& bytes) const noexcept override {
        ++reads;
        if (!read_errors.empty()) {
            const int error = read_errors.front();
            read_errors.pop_front();
            if (error != 0) {
                return error;
            }
        }
        return real_->read_value(descriptor, buffer, bytes);
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a test's bus, set and read by the test
    int devices_error = 0;
    std::map<std::string, int> name_errors;  // by device
    std::map<std::string, int> open_errors;  // by attribute
    mutable std::deque<int> read_errors;     // the next reads', 0 for none
    mutable int open = 0;                    // descriptors held
    mutable int reads = 0;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)

private:
    const iio::Sysfs* real_;
};

// An analog input `name` on IIO channel `channel`.
std::string input(std::string_view name, std::string_view channel) {
    return "          - { name: " + std::string(name) +
           ", address: { channel: " + std::string(channel) + " } }\n";
}

// A bus in a temporary directory, an I/O HAL on it, and a channel of
// `points` on the device `adc`.
struct Fixture {
    explicit Fixture(std::string_view points,
                     std::string_view channel = CHANNEL)
        : temp(scada::test::TempDirectory::create("scada-io-iio-")),
          root(temp ? temp->path() : fs::path("/nonexistent")),
          tree(root.string()),
          sysfs(tree),
          compiled(compile_io(test::io_tree(channel, points))) {
        Result<Logger> made =
            Logger::create(std::make_unique<RecordsSink>(records),
                           LoggerOptions{.component = "scada-io-test",
                                         .min_level = LogLevel::DEBUG});
        if (made.ok()) {
            logger.emplace(std::move(made).value());
        }
        hal = std::make_unique<IoHal>(clock, logger ? &*logger : nullptr,
                                      sim::SimWriter::IO, nullptr, &sysfs);
    }

    // A device directory `directory` named `name`, with `attributes`.
    void device(std::string_view directory, std::string_view name,
                const std::map<std::string, std::string>& attributes) const {
        const fs::path where = root / directory;
        fs::create_directories(where);
        std::ofstream(where / "name") << name << "\n";
        for (const auto& [attribute, text] : attributes) {
            std::ofstream(where / attribute) << text;
        }
    }

    // The attribute's text, as the converter's next value.
    void set(std::string_view directory, std::string_view attribute,
             std::string_view text) const {
        std::ofstream(root / directory / attribute) << text;
    }

    [[nodiscard]] const driver::CompiledChannel& channel() const {
        return compiled.config.channels.at(0);
    }

    HalStatus open() {
        return hal->open_channel(channel(), driver::OpenKind::START, state);
    }

    // The samples of one read, by point index.
    std::map<std::uint32_t, driver::RawSample> read(HalStatus& status) const {
        std::array<DeliveredSample, 64> storage{};
        driver::SampleSink sink(storage);
        status = hal->read_inputs(channel(), *state, sink);
        std::map<std::uint32_t, driver::RawSample> out;
        for (const DeliveredSample& each : sink.samples()) {
            out[each.point] = each.sample;
        }
        return out;
    }

    // Every record so far; the logger is gone afterwards.
    std::vector<std::string> records_now() {
        logger.reset();
        return records.lines();
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a test's fixture, read and set by the test
    std::optional<scada::test::TempDirectory> temp;
    fs::path root;  // the bus's directory
    iio::SysfsTree tree;
    FaultySysfs sysfs;
    TestClock clock;
    Records records;
    std::optional<Logger> logger;
    IoCompiled compiled;
    std::unique_ptr<IoHal> hal;
    std::unique_ptr<HalChannelState> state;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)
};

// A VALUE sample of `value`.
::testing::AssertionResult value_of(
    const std::map<std::uint32_t, driver::RawSample>& samples,
    std::uint32_t point, double value) {
    const auto found = samples.find(point);
    if (found == samples.end()) {
        return ::testing::AssertionFailure() << "no sample of " << point;
    }
    if (found->second.outcome != Outcome::VALUE ||
        found->second.raw.kind != driver::RawKind::FLOAT ||
        found->second.raw.number_f != value) {
        return ::testing::AssertionFailure()
               << "point " << point << ": outcome "
               << static_cast<int>(found->second.outcome) << ", "
               << found->second.raw.number_f;
    }
    return ::testing::AssertionSuccess();
}

std::optional<double> parse(std::string_view text) {
    return iio::parse_raw(std::span<const char>(text.data(), text.size()));
}

TEST(IioRaw, TheConvertersIntegerIsItsValue) {
    const std::array<std::pair<std::string_view, double>, 6> accepted = {{
        {"0\n", 0.0},
        {"1234\n", 1234.0},
        {"-512\n", -512.0},
        {"65535", 65535.0},
        {"9007199254740992\n", 9007199254740992.0},  // 2^53
        {"-9007199254740992\n", -9007199254740992.0},
    }};
    for (const auto& [text, value] : accepted) {
        EXPECT_EQ(parse(text), value) << text;
    }
}

// `-0` is 0, never the binary64's negative zero (the C++ review of PR 652).
TEST(IioRaw, MinusZeroIsZero) {
    const std::optional<double> zero = parse("-0\n");
    ASSERT_TRUE(zero.has_value());
    EXPECT_EQ(zero.value_or(1.0), 0.0);
    EXPECT_FALSE(std::signbit(zero.value_or(-1.0)));
}

TEST(IioRaw, AnyOtherTextIsNoValue) {
    for (const std::string_view bad :
         {"", "\n", "-", "-\n", "+5\n", " 5\n", "5 \n", "5\n\n", "5x\n",
          "1.5\n", "0x10\n", "9007199254740993\n", "12345678901234567\n",
          "--5\n", "5\n7"}) {
        EXPECT_FALSE(parse(bad).has_value()) << bad;
    }
}

TEST(IioSysfs, ADeviceNameIsIioDeviceAndDigits) {
    EXPECT_TRUE(iio::device_name("iio:device0"));
    EXPECT_TRUE(iio::device_name("iio:device12"));
    for (const std::string_view bad :
         {"iio:device", "iio:device1/..", "trigger0", "iio:devicex", ""}) {
        EXPECT_FALSE(iio::device_name(bad)) << bad;
    }
}

TEST(IioSysfs, AnAttributeNameIsLettersDigitsUnderscoresAndHyphens) {
    EXPECT_TRUE(iio::attribute_name("in_voltage0_raw"));
    EXPECT_TRUE(iio::attribute_name("in_voltage1-voltage2_raw"));
    EXPECT_TRUE(iio::attribute_name("name"));
    for (const std::string_view bad : {"", "../name", "../x", "a/b", ".", "..",
                                       "in..", "in voltage", "x.y", "a:b"}) {
        EXPECT_FALSE(iio::attribute_name(bad)) << bad;
    }
    EXPECT_FALSE(iio::attribute_name(std::string(65, 'a')));
}

// The device found by its name, not its number; each point its channel's
// value, as an integer in a binary64; every descriptor closed at the close.
TEST(IioBackend, EachPointReadsItsChannelsValue) {
    Fixture fixture(input("a", "in_voltage0") + input("b", "in_voltage1"));
    ASSERT_TRUE(fixture.temp.has_value());
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    fixture.device("iio:device0", "other", {{"in_voltage0_raw", "1\n"}});
    fixture.device(
        "iio:device3", "adc",
        {{"in_voltage0_raw", "1234\n"}, {"in_voltage1_raw", "-7\n"}});
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_EQ(fixture.sysfs.open, 2);
    HalStatus status = HalStatus::FAILED;
    auto samples = fixture.read(status);
    EXPECT_EQ(status, HalStatus::OK);
    EXPECT_TRUE(value_of(samples, 0, 1234.0));
    EXPECT_TRUE(value_of(samples, 1, -7.0));
    // Each read takes the value anew, from the attribute's start.
    fixture.set("iio:device3", "in_voltage0_raw", "99\n");
    samples = fixture.read(status);
    EXPECT_EQ(status, HalStatus::OK);
    EXPECT_TRUE(value_of(samples, 0, 99.0));
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    EXPECT_EQ(fixture.sysfs.open, 0);
}

// Every IIO channel is read on a helper (DI 13.1), bounded by 1 s (D-403).
TEST(IioBackend, ItsChannelIsAHelpersWithABoundOf1s) {
    Fixture fixture(input("a", "in_voltage0"));
    ASSERT_TRUE(fixture.temp.has_value());
    fixture.device("iio:device0", "adc", {{"in_voltage0_raw", "1\n"}});
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    const driver::HalPlacement placed =
        fixture.hal->placement(fixture.channel(), *fixture.state);
    EXPECT_TRUE(placed.helper);
    EXPECT_EQ(placed.reason, driver::PlacementReason::IIO);
    EXPECT_EQ(placed.call_bound_ns, 1'000'000'000);
    EXPECT_EQ(placed.call_bound_ns, IIO_CALL_BOUND_NS);
}

// A point of a disabled device is not opened (3.5), and an iio channel
// has no output.
TEST(IioBackend, ADisabledDevicesPointIsNotOpened) {
    Fixture fixture(input("a", "in_voltage0"));
    ASSERT_TRUE(fixture.temp.has_value());
    fixture.compiled.config.channels.at(0).devices.at(0).enabled = false;
    fixture.device("iio:device0", "adc", {});  // no channel at all
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_EQ(fixture.sysfs.open, 0);
    HalStatus status = HalStatus::FAILED;
    EXPECT_TRUE(fixture.read(status).empty());
    EXPECT_EQ(status, HalStatus::OK);
    std::array<driver::HalWriteResult, 0> results{};
    EXPECT_EQ(fixture.hal->write_outputs(fixture.channel(), *fixture.state, {},
                                         results),
              HalStatus::FAILED);
}

// One read OK, point 0 DEVICE_INVALID and point 1 VALUE 5.
::testing::AssertionResult invalid_beside_five(const Fixture& fixture) {
    HalStatus status = HalStatus::FAILED;
    const auto samples = fixture.read(status);
    if (status != HalStatus::OK || samples.count(0) != 1 ||
        samples.at(0).outcome != Outcome::DEVICE_INVALID) {
        return ::testing::AssertionFailure()
               << "status " << static_cast<int>(status) << ", "
               << samples.size() << " samples";
    }
    return value_of(samples, 1, 5.0);
}

// A value that is not one is that point's DEVICE_INVALID; the others read.
TEST(IioBackend, AValueThatIsNotOneIsDeviceInvalid) {
    Fixture fixture(input("a", "in_voltage0") + input("b", "in_voltage1"));
    ASSERT_TRUE(fixture.temp.has_value());
    fixture.device("iio:device0", "adc",
                   {{"in_voltage0_raw", "12x\n"}, {"in_voltage1_raw", "5\n"}});
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    for (const std::string_view bad :
         {std::string_view("12x\n"), std::string_view(""),
          std::string_view("1.5\n"),
          std::string_view("999999999999999999999999999999999\n")}) {
        fixture.set("iio:device0", "in_voltage0_raw", bad);
        EXPECT_TRUE(invalid_beside_five(fixture)) << bad;
    }
}

// One read with the next reads' errors `errors`: `expected`, with both
// points' values when OK and no sample otherwise.
::testing::AssertionResult read_with(Fixture& fixture, std::deque<int> errors,
                                     HalStatus expected) {
    fixture.sysfs.read_errors = std::move(errors);
    HalStatus status = HalStatus::OK;
    const auto samples = fixture.read(status);
    fixture.sysfs.read_errors.clear();
    if (status != expected) {
        return ::testing::AssertionFailure()
               << "status " << static_cast<int>(status);
    }
    if (expected != HalStatus::OK) {
        return samples.empty() ? ::testing::AssertionSuccess()
                               : ::testing::AssertionFailure()
                                     << samples.size() << " samples";
    }
    const ::testing::AssertionResult first = value_of(samples, 0, 1.0);
    return first ? value_of(samples, 1, 2.0) : first;
}

// A read answering ENODEV is GONE, any other error FAILED, both with no
// sample; one EINTR is read again, a second is a failure.
TEST(IioBackend, AFailedReadGivesNoSample) {
    Fixture fixture(input("a", "in_voltage0") + input("b", "in_voltage1"));
    ASSERT_TRUE(fixture.temp.has_value());
    fixture.device("iio:device0", "adc",
                   {{"in_voltage0_raw", "1\n"}, {"in_voltage1_raw", "2\n"}});
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_TRUE(read_with(fixture, {0, ENODEV}, HalStatus::GONE));
    EXPECT_TRUE(read_with(fixture, {ENODEV}, HalStatus::GONE));
    EXPECT_TRUE(read_with(fixture, {0, EIO}, HalStatus::FAILED));
    EXPECT_TRUE(read_with(fixture, {EBUSY}, HalStatus::FAILED));
    EXPECT_TRUE(read_with(fixture, {EINTR, EINTR}, HalStatus::FAILED));
    EXPECT_TRUE(read_with(fixture, {EINTR, 0, EINTR}, HalStatus::OK));
}

// One way an open fails: the bus as the case lays it out, the outcome, and
// the record's reason and POINTS.
struct OpenCase {
    std::string name;
    void (*bus)(Fixture&);
    HalStatus expected;
    std::string reason;
    std::string points;  // the record's POINTS; empty for none
};

// NOLINTNEXTLINE(readability-identifier-naming): the name GoogleTest looks for
void PrintTo(const OpenCase& each, std::ostream* out) {
    *out << each.name;
}

void adc_with_voltage0(Fixture& fixture) {
    fixture.device("iio:device0", "adc", {{"in_voltage0_raw", "1\n"}});
}

class IioOpenFails : public ::testing::TestWithParam<OpenCase> {};

// No state, no descriptor held, the outcome, and one record of it however
// often the open is retried with the same reason (13.5).
TEST_P(IioOpenFails, NothingIsHeldAndTheReasonIsRecordedOnce) {
    const OpenCase& each = GetParam();
    Fixture fixture(input("a", "in_voltage0") + input("b", "in_voltage1"));
    ASSERT_TRUE(fixture.temp.has_value());
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    each.bus(fixture);
    EXPECT_EQ(fixture.open(), each.expected);
    EXPECT_EQ(fixture.state, nullptr);
    EXPECT_EQ(fixture.sysfs.open, 0);
    EXPECT_EQ(fixture.open(), each.expected);
    const std::vector<std::string> records = fixture.records_now();
    ASSERT_EQ(records.size(), 1U) << ::testing::PrintToString(records);
    const std::string& record = records.front();
    EXPECT_NE(record.find("iio channel not opened"), std::string::npos);
    EXPECT_NE(record.find("MESSAGE_ID=io-iio-channel-not-opened"),
              std::string::npos);
    EXPECT_NE(record.find("CHANNEL=c1"), std::string::npos);
    EXPECT_NE(record.find("REASON=" + each.reason), std::string::npos)
        << record;
    EXPECT_EQ(record.find("POINTS="),
              each.points.empty() ? std::string::npos
                                  : record.find("POINTS=" + each.points))
        << record;
}

INSTANTIATE_TEST_SUITE_P(
    Cases, IioOpenFails,
    ::testing::Values(
        OpenCase{"NoBus",
                 [](Fixture& fixture) { fixture.sysfs.devices_error = ENOENT; },
                 HalStatus::ABSENT, "the kernel has no IIO bus", ""},
        OpenCase{"BusUnreadable",
                 [](Fixture& fixture) { fixture.sysfs.devices_error = EACCES; },
                 HalStatus::FAILED,
                 "the IIO devices could not be listed: EACCES", ""},
        OpenCase{
            "NoDeviceOfTheName",
            [](Fixture& fixture) { fixture.device("iio:device0", "adcx", {}); },
            HalStatus::ABSENT, "no IIO device named \"adc\"", ""},
        OpenCase{"TwoDevicesOfTheName",
                 [](Fixture& fixture) {
                     adc_with_voltage0(fixture);
                     fixture.device("iio:device1", "adc", {});
                 },
                 HalStatus::FAILED, "two IIO devices are named \"adc\"", ""},
        OpenCase{"ANameUnreadAndNoMatch",
                 [](Fixture& fixture) {
                     fixture.device("iio:device0", "other", {});
                     fixture.device("iio:device1", "adc", {});
                     fixture.sysfs.name_errors["iio:device1"] = EACCES;
                 },
                 HalStatus::FAILED,
                 "no IIO device named \"adc\", and the name of one could not "
                 "be read: EACCES",
                 ""},
        OpenCase{"OnlyInput",
                 [](Fixture& fixture) {
                     fixture.device("iio:device0", "adc",
                                    {{"in_voltage0_raw", "1\n"},
                                     {"in_voltage1_input", "1\n"}});
                 },
                 HalStatus::FAILED,
                 "channel in_voltage1 has no `_raw` (only `_input`); not "
                 "supported",
                 "b"},
        OpenCase{"NoSuchChannel", adc_with_voltage0, HalStatus::ABSENT,
                 "no channel in_voltage1 on the IIO device", "b"},
        OpenCase{"Unpermitted",
                 [](Fixture& fixture) {
                     adc_with_voltage0(fixture);
                     fixture.sysfs.open_errors["in_voltage1_raw"] = EACCES;
                 },
                 HalStatus::FAILED,
                 "channel in_voltage1 could not be opened: EACCES", "b"},
        OpenCase{"GoneWhileOpening",
                 [](Fixture& fixture) {
                     adc_with_voltage0(fixture);
                     fixture.sysfs.open_errors["in_voltage1_raw"] = ENODEV;
                 },
                 HalStatus::ABSENT, "the IIO device went away", "b"}),
    [](const ::testing::TestParamInfo<OpenCase>& each) {
        return each.param.name;
    });

// A differential channel, named with a `-`, is read as any other.
TEST(IioBackend, ADifferentialChannelIsRead) {
    Fixture fixture(input("d", "in_voltage1-voltage2"));
    ASSERT_TRUE(fixture.temp.has_value());
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    fixture.device("iio:device0", "adc",
                   {{"in_voltage1-voltage2_raw", "-34\n"}});
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    HalStatus status = HalStatus::FAILED;
    EXPECT_TRUE(value_of(fixture.read(status), 0, -34.0));
    EXPECT_EQ(status, HalStatus::OK);
}

// A device whose name cannot be read is passed over when another has the
// name: it is not the one.
TEST(IioBackend, AnUnreadNameIsPassedOverWhenAnotherMatches) {
    Fixture fixture(input("a", "in_voltage0"));
    ASSERT_TRUE(fixture.temp.has_value());
    fixture.device("iio:device0", "other", {});
    fixture.device("iio:device1", "adc", {{"in_voltage0_raw", "3\n"}});
    fixture.sysfs.name_errors["iio:device0"] = EIO;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    HalStatus status = HalStatus::FAILED;
    EXPECT_TRUE(value_of(fixture.read(status), 0, 3.0));
}

// A channel name that is no attribute name is never joined to a path:
// validation takes any text (B.2), the open refuses it.
TEST(IioBackend, AChannelNameThatIsNoAttributeFails) {
    for (const std::string_view channel :
         {"\"../name\"", "\"in voltage0\"", "\"a/b\""}) {
        Fixture fixture(input("a", channel));
        ASSERT_TRUE(fixture.temp.has_value());
        ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
        adc_with_voltage0(fixture);
        EXPECT_EQ(fixture.open(), HalStatus::FAILED) << channel;
        EXPECT_EQ(fixture.sysfs.open, 0);
    }
}

// The record is written again when the reason changes, and the channel's
// reason forgotten once it opens.
TEST(IioBackend, TheRecordIsWrittenOncePerChange) {
    Fixture fixture(input("a", "in_voltage0"));
    ASSERT_TRUE(fixture.temp.has_value());
    EXPECT_EQ(fixture.open(), HalStatus::ABSENT);  // no device
    EXPECT_EQ(fixture.open(), HalStatus::ABSENT);
    fixture.device("iio:device0", "adc", {});
    EXPECT_EQ(fixture.open(), HalStatus::ABSENT);  // no channel
    fixture.set("iio:device0", "in_voltage0_raw", "1\n");
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    fixture.state.reset();
    fs::remove(fixture.root / "iio:device0" / "in_voltage0_raw");
    EXPECT_EQ(fixture.open(), HalStatus::ABSENT);  // the same as before
    const std::vector<std::string> records = fixture.records_now();
    EXPECT_EQ(records.size(), 3U) << ::testing::PrintToString(records);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
