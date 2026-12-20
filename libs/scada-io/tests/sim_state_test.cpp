// The simulator's shared state (driver interface contract 14; #107,
// D-307): create and open, each way an open is refused, positions written
// by another process checked at each use, the report's ring, a torn slot
// and the stop step's lock.

#include "scada/io/sim_state.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/io/sim_command.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io::sim {
namespace {

constexpr std::uint32_t RING = 2;
constexpr std::string_view BENCH = "bench";  // the first channel's name
constexpr std::int64_t TIME_NS = 1'000'000'007;
// Values another process might write where they do not belong.
constexpr std::uint32_t PAST_THE_LINES = 5;
constexpr std::uint32_t FAR_PAST_THE_LINES = 99;
constexpr std::uint32_t NO_SUCH_FAULT = 7;
constexpr unsigned FAR_PAST_THE_RING_SHIFT = 40;

const std::vector<SimChannelSpec>& specs() {
    static const std::vector<SimChannelSpec> CHANNELS{
        {.name = std::string(BENCH), .lines = {"0", "1", "relay"}},
        {.name = "ai", .lines = {"voltage0"}},
    };
    return CHANNELS;
}

// Writes `value`'s bytes at `offset` of the file, as another process would.
template <typename Value>
void poke(const std::filesystem::path& path, std::uint64_t offset,
          Value value) {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(file.is_open());
    file.seekp(static_cast<std::streamoff>(offset));
    const auto bytes = std::bit_cast<std::array<char, sizeof(Value)>>(value);
    file.write(bytes.data(), bytes.size());
    ASSERT_TRUE(file.good());
}

class IoSimState : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<test::TempDirectory> made_dir =
            test::TempDirectory::create("scada-io-sim-");
        if (!made_dir) {
            GTEST_FAIL() << "no temporary directory";
        }
        dir_ = made_dir->path();
        temp_.emplace(std::move(*made_dir));
        path_ = dir_ / "state";
        const Result<SimState> made =
            SimState::create(path_.string(), specs(), RING);
        ASSERT_TRUE(made.ok()) << made.status().message();
    }

    [[nodiscard]] const std::filesystem::path& dir() const { return dir_; }
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

    [[nodiscard]] Result<SimState> open(
        MapAccess access = MapAccess::READ_WRITE) const {
        return SimState::open(path_.string(), access);
    }

    [[nodiscard]] static SimCounts counts() {
        return {.channels = 2, .lines = 4, .ring_slots = RING};
    }

    // An open refused for `why`.
    void expect_refused(std::string_view why) const {
        const Result<SimState> opened = open();
        ASSERT_FALSE(opened.ok()) << why;
        EXPECT_EQ(opened.status().message(), why);
    }

private:
    std::optional<test::TempDirectory> temp_;
    std::filesystem::path dir_;
    std::filesystem::path path_;
};

TEST_F(IoSimState, CreateThenOpenSeesTheLayout) {
    Result<SimState> opened = open(MapAccess::READ_ONLY);
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    const SimState& state = opened.value();
    EXPECT_EQ(state.find_channel("bench"), 0U);
    EXPECT_EQ(state.find_channel("ai"), 1U);
    EXPECT_EQ(state.find_channel("none"), std::nullopt);
    EXPECT_EQ(state.find_line(0, "relay"), 2U);
    EXPECT_EQ(state.find_line(1, "voltage0"), 0U);
    EXPECT_EQ(state.find_line(1, "relay"), std::nullopt);
    EXPECT_EQ(state.line_count(0), 3U);
    EXPECT_EQ(state.line_count(2), 0U);
}

TEST_F(IoSimState, ANewStateHasEveryLineUnsetAndNoWrite) {
    Result<SimState> opened = open(MapAccess::READ_ONLY);
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    const SimState& state = opened.value();
    const std::vector<SimLevel> levels = state.levels(0);
    ASSERT_EQ(levels.size(), 3U);
    EXPECT_EQ(levels[2].key, "relay");
    EXPECT_TRUE(std::ranges::none_of(
        levels, [](const SimLevel& level) { return level.level.has_value(); }));
    EXPECT_TRUE(state.report(0).writes.empty());
    EXPECT_EQ(std::filesystem::status(path()).permissions() &
                  std::filesystem::perms::all,
              std::filesystem::perms::owner_read |
                  std::filesystem::perms::owner_write |
                  std::filesystem::perms::group_read |
                  std::filesystem::perms::group_write);
}

TEST_F(IoSimState, CreateRefusesWhatCannotBeLaidOut) {
    const auto refused = [this](std::vector<SimChannelSpec> channels,
                                std::uint32_t ring) {
        const Result<SimState> made =
            SimState::create((dir() / "other").string(), channels, ring);
        EXPECT_EQ(made.status().code(), StatusCode::INVALID_ARGUMENT);
    };
    refused({}, RING);
    refused({{.name = "", .lines = {"0"}}}, RING);
    refused({{.name = std::string(SIM_TEXT_BYTES, 'a'), .lines = {"0"}}}, RING);
    refused({{.name = "a b", .lines = {"0"}}}, RING);
    refused({{.name = "a", .lines = {"0"}}, {.name = "a", .lines = {"1"}}},
            RING);
    refused({{.name = "a", .lines = {"0", "0"}}}, RING);
    refused({{.name = "a", .lines = {}}}, RING);  // no line at all
    refused({{.name = "a", .lines = {"0"}}}, 0);
    refused({{.name = "a", .lines = {"0"}}}, SIM_MAX_RING_SLOTS + 1);
    EXPECT_FALSE(std::filesystem::exists(dir() / "other"));
}

TEST_F(IoSimState, CreateNeverReplacesNorFollows) {
    EXPECT_EQ(SimState::create(path().string(), specs(), RING).status().code(),
              StatusCode::ALREADY_EXISTS);
    const std::filesystem::path link = dir() / "link";
    std::filesystem::create_symlink(dir() / "target", link);
    EXPECT_EQ(SimState::create(link.string(), specs(), RING).status().code(),
              StatusCode::ALREADY_EXISTS);
    EXPECT_FALSE(std::filesystem::exists(dir() / "target"));
}

TEST_F(IoSimState, OpenRefusesAMissingFileOrALink) {
    EXPECT_EQ(SimState::open((dir() / "none").string(), MapAccess::READ_ONLY)
                  .status()
                  .code(),
              StatusCode::NOT_FOUND);
    const std::filesystem::path link = dir() / "link";
    std::filesystem::create_symlink(path(), link);
    EXPECT_EQ(
        SimState::open(link.string(), MapAccess::READ_ONLY).status().code(),
        StatusCode::IO_ERROR);  // ELOOP: never followed
}

TEST_F(IoSimState, OpenRefusesWhatIsNotARegularFile) {
    const Result<SimState> opened =
        SimState::open(dir().string(), MapAccess::READ_ONLY);
    EXPECT_EQ(opened.status().message(), "not a regular file");
}

TEST_F(IoSimState, OpenRefusesAFileOthersMayWrite) {
    std::filesystem::permissions(path(), std::filesystem::perms::others_write,
                                 std::filesystem::perm_options::add);
    expect_refused("writable by others");
}

TEST_F(IoSimState, OpenRefusesAFileOfAnotherSize) {
    std::filesystem::resize_file(path(), sim_size(counts()) + 1);
    expect_refused("file size");
    std::filesystem::resize_file(path(), sim_size(counts()) - 1);
    expect_refused("file size");
    std::filesystem::resize_file(path(), sizeof(SimHeader) - 1);
    expect_refused("file size");
}

TEST_F(IoSimState, OpenRefusesABadHeader) {
    poke(path(), offsetof(SimHeader, magic), std::uint64_t{0});
    expect_refused("magic");
}

TEST_F(IoSimState, OpenRefusesAnotherOwner) {
    poke(path(), offsetof(SimHeader, owner_uid),
         static_cast<std::uint32_t>(::geteuid() + 1));
    expect_refused("owner");
}

TEST_F(IoSimState, OpenRefusesABadChannelOrLine) {
    const std::uint64_t channel = sim_channels_offset();
    poke(path(), channel + offsetof(SimChannel, line_count), PAST_THE_LINES);
    expect_refused("a channel's line range");
    poke(path(), channel + offsetof(SimChannel, line_count), std::uint32_t{3});
    poke(path(), channel + offsetof(SimChannel, first_line), PAST_THE_LINES);
    expect_refused("a channel's line range");
    poke(path(), channel + offsetof(SimChannel, first_line), std::uint32_t{0});
    ASSERT_TRUE(open().ok());

    poke(path(), channel + offsetof(SimChannel, name), ' ');
    expect_refused("a channel name");
    // "ai" repeats the second channel's name
    poke(path(), channel + offsetof(SimChannel, name),
         std::array<char, BENCH.size()>{'a', 'i', '\0', '\0', '\0'});
    expect_refused("a channel name");
    poke(path(), channel + offsetof(SimChannel, name),
         std::array<char, BENCH.size()>{'b', 'e', 'n', 'c', 'h'});
    ASSERT_TRUE(open().ok());

    poke(path(), sim_lines_offset(counts()) + offsetof(SimLine, key), '\0');
    expect_refused("a line key");
}

TEST_F(IoSimState, APositionChangedAfterOpenIsCheckedAtEachUse) {
    Result<SimState> opened = open();
    ASSERT_TRUE(opened.ok());
    const SimState& state = opened.value();
    ASSERT_EQ(state.find_line(0, "relay"), 2U);

    // Another process widens the first channel's lines past the last.
    poke(path(), sim_channels_offset() + offsetof(SimChannel, line_count),
         FAR_PAST_THE_LINES);
    bool refused = false;
    EXPECT_EQ(state.line_count(0), 0U);
    EXPECT_EQ(state.find_line(0, "relay"), std::nullopt);
    EXPECT_FALSE(state.write(0, 2, Call::WRITE, true, TIME_NS, refused));
    EXPECT_EQ(state.input(0, 0), std::nullopt);
    EXPECT_TRUE(state.levels(0).empty());

    // And a ring's count past its size: only the slots that exist are read.
    poke(path(), sim_channels_offset() + offsetof(SimChannel, written),
         std::uint64_t{1} << FAR_PAST_THE_RING_SHIFT);
    EXPECT_EQ(state.report(0).writes.size(), RING);
}

// The settings of `channel`, an index past the counts, read as none.
void expect_no_settings(const SimState& state, std::uint32_t channel) {
    SCOPED_TRACE(channel);
    EXPECT_EQ(state.open_fault(channel), OpenFault::NONE);
    EXPECT_FALSE(state.calls_failed(channel));
    EXPECT_EQ(state.delay_ms(channel, Call::READ), 0U);
    EXPECT_EQ(state.input(channel, 0), std::nullopt);
}

// `channel`, an index past the counts, has no lines, writes nothing and
// reports nothing.
void expect_no_lines(const SimState& state, std::uint32_t channel) {
    SCOPED_TRACE(channel);
    bool refused = false;
    EXPECT_EQ(state.line_count(channel), 0U);
    EXPECT_EQ(state.find_line(channel, "0"), std::nullopt);
    EXPECT_FALSE(state.write(channel, 0, Call::WRITE, true, TIME_NS, refused));
    EXPECT_TRUE(state.levels(channel).empty());
    EXPECT_TRUE(state.report(channel).writes.empty());
}

TEST_F(IoSimState, AChannelIndexOutOfRangeIsIgnored) {
    Result<SimState> opened = open();
    ASSERT_TRUE(opened.ok());
    for (const std::uint32_t channel : {2U, 3U, 255U, 1U << 20U}) {
        expect_no_settings(opened.value(), channel);
        expect_no_lines(opened.value(), channel);
    }
}

TEST_F(IoSimState, WritesAreReportedInOrderAndAFullRingCountsWhatItDrops) {
    Result<SimState> opened = open();
    ASSERT_TRUE(opened.ok());
    const SimState& state = opened.value();
    bool refused = true;
    ASSERT_TRUE(state.write(0, 2, Call::WRITE, true, TIME_NS, refused));
    EXPECT_FALSE(refused);
    ASSERT_TRUE(state.write(0, 0, Call::SAFE, false, TIME_NS + 1, refused));
    ASSERT_TRUE(state.write(0, 2, Call::WRITE, false, TIME_NS + 2, refused));

    const SimReportCopy report = state.report(0);
    ASSERT_EQ(report.writes.size(), RING);
    EXPECT_EQ(report.dropped, 1U);
    EXPECT_TRUE(report.writes[0].complete);
    EXPECT_EQ(report.writes[0].line, 2U);
    EXPECT_EQ(report.writes[0].call, Call::WRITE);
    EXPECT_TRUE(report.writes[0].value);
    EXPECT_EQ(report.writes[0].time_ns, TIME_NS);
    EXPECT_TRUE(report.writes[1].complete);
    EXPECT_EQ(report.writes[1].line, 0U);
    EXPECT_EQ(report.writes[1].call, Call::SAFE);
    EXPECT_FALSE(report.writes[1].value);
    EXPECT_EQ(report.writes[1].time_ns, TIME_NS + 1);

    // The dropped write still set its level: the ring is the history only.
    const std::vector<SimLevel> levels = state.levels(0);
    EXPECT_EQ(levels[0].level, false);
    EXPECT_EQ(levels[1].level, std::nullopt);
    EXPECT_EQ(levels[2].level, false);
    // The other channel's ring is its own.
    EXPECT_TRUE(state.report(1).writes.empty());
    EXPECT_EQ(state.report(1).dropped, 0U);
}

TEST_F(IoSimState, ARefusedWriteStoresNothing) {
    Result<SimState> opened = open();
    ASSERT_TRUE(opened.ok());
    SimState& state = opened.value();
    state.set_write_mode(0, 1, WriteMode::REFUSE);
    bool refused = false;
    ASSERT_TRUE(state.write(0, 1, Call::WRITE, true, TIME_NS, refused));
    EXPECT_TRUE(refused);
    EXPECT_EQ(state.levels(0)[1].level, std::nullopt);
    EXPECT_TRUE(state.report(0).writes.empty());

    state.set_write_mode(0, 1, WriteMode::APPLY);
    ASSERT_TRUE(state.write(0, 1, Call::WRITE, true, TIME_NS, refused));
    EXPECT_FALSE(refused);
    EXPECT_EQ(state.levels(0)[1].level, true);
}

TEST_F(IoSimState, ATornSlotIsReportedIncomplete) {
    Result<SimState> opened = open();
    ASSERT_TRUE(opened.ok());
    const SimState& state = opened.value();
    bool refused = false;
    ASSERT_TRUE(state.write(0, 0, Call::WRITE, true, TIME_NS, refused));
    ASSERT_TRUE(state.write(0, 1, Call::WRITE, true, TIME_NS, refused));
    const std::uint64_t first_slot = sim_rings_offset(counts());

    // A writer stopped before its sequence number: the slot still holds 0.
    poke(path(), first_slot + offsetof(SimReport, seq), std::uint64_t{0});
    SimReportCopy report = state.report(0);
    ASSERT_EQ(report.writes.size(), 2U);
    EXPECT_FALSE(report.writes[0].complete);
    EXPECT_TRUE(report.writes[1].complete);

    // A number that is not the slot's place, and a call no writer stores.
    poke(path(), first_slot + offsetof(SimReport, seq), std::uint64_t{2});
    EXPECT_FALSE(state.report(0).writes[0].complete);
    poke(path(), first_slot + offsetof(SimReport, seq), std::uint64_t{1});
    EXPECT_TRUE(state.report(0).writes[0].complete);
    poke(path(), first_slot + offsetof(SimReport, call),
         std::uint32_t{SIM_CALL_READ});
    EXPECT_FALSE(state.report(0).writes[0].complete);
}

TEST_F(IoSimState, TheSettingsReadBack) {
    Result<SimState> opened = open();
    ASSERT_TRUE(opened.ok());
    SimState& state = opened.value();
    constexpr double VALUE = -2.5;
    state.set_input(1, 0, VALUE);
    EXPECT_EQ(state.input(1, 0), VALUE);
    state.set_input(1, 0, std::nullopt);
    EXPECT_EQ(state.input(1, 0), std::nullopt);

    EXPECT_EQ(state.open_fault(0), OpenFault::NONE);
    state.set_open_fault(0, OpenFault::ABSENT);
    EXPECT_EQ(state.open_fault(0), OpenFault::ABSENT);
    state.set_open_fault(0, OpenFault::FAILED);
    EXPECT_EQ(state.open_fault(0), OpenFault::FAILED);
    // A value outside the enumeration reads as the fault.
    poke(path(), sim_channels_offset() + offsetof(SimChannel, open_fault),
         NO_SUCH_FAULT);
    EXPECT_EQ(state.open_fault(0), OpenFault::FAILED);

    EXPECT_FALSE(state.calls_failed(0));
    state.set_calls_failed(0, true);
    EXPECT_TRUE(state.calls_failed(0));

    constexpr std::uint32_t DELAY_MS = 250;
    state.set_delay(0, Call::WRITE, DELAY_MS);
    EXPECT_EQ(state.delay_ms(0, Call::WRITE), DELAY_MS);
    EXPECT_EQ(state.delay_ms(0, Call::READ), 0U);
    EXPECT_EQ(state.delay_ms(1, Call::WRITE), 0U);
    // A delay written past the bound reads as the bound.
    poke(path(), sim_channels_offset() + offsetof(SimChannel, delay_ms),
         std::uint32_t{MAX_DELAY_MS + 1});
    EXPECT_EQ(state.delay_ms(0, Call::READ), MAX_DELAY_MS);

    // Indexes out of range read as nothing set.
    EXPECT_EQ(state.open_fault(2), OpenFault::NONE);
    EXPECT_FALSE(state.calls_failed(2));
    EXPECT_EQ(state.input(0, 3), std::nullopt);
}

TEST_F(IoSimState, AReadOnlyMappingWritesNothing) {
    Result<SimState> opened = open(MapAccess::READ_ONLY);
    ASSERT_TRUE(opened.ok());
    SimState& state = opened.value();
    bool refused = false;
    EXPECT_FALSE(state.write(0, 0, Call::WRITE, true, TIME_NS, refused));
    state.set_calls_failed(0, true);  // ignored, not a fault
    EXPECT_FALSE(state.calls_failed(0));
}

TEST_F(IoSimState, TheLockIsHeldByOneOpenAtATime) {
    std::optional<Result<SimState>> first = open();
    Result<SimState> second = open();
    ASSERT_TRUE(first->ok() && second.ok());
    ASSERT_TRUE(first->value().lock().ok());
    EXPECT_EQ(second.value().lock().code(), StatusCode::UNAVAILABLE);
    first.reset();  // the holder is gone, as `scada-io` exiting
    EXPECT_TRUE(second.value().lock().ok());
}

}  // namespace
}  // namespace scada::io::sim
