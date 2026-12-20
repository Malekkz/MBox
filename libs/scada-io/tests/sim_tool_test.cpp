// The control tool `scada-io-sim` (driver interface contract 14, "the
// control tool"; #107, D-307): its arguments, `create`, each setting reaching
// the state, and the report and levels as it prints them.

#include "scada/io/sim_tool.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/io/sim_command.h"
#include "scada/io/sim_state.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/stat.h>

namespace scada::io::sim {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

struct Outcome {
    int status = -1;
    std::string out;
    std::string err;
};

Outcome run(std::initializer_list<std::string_view> words) {
    const std::vector<std::string_view> args(words);
    std::ostringstream out;
    std::ostringstream err;
    Outcome outcome;
    outcome.status = run_tool(args, out, err);
    outcome.out = out.str();
    outcome.err = err.str();
    return outcome;
}

class IoSimTool : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<scada::test::TempDirectory> made =
            scada::test::TempDirectory::create("scada-io-sim-tool-");
        if (!made) {
            GTEST_FAIL() << "no temporary directory";
        }
        path_ = (made->path() / "state").string();
        temp_.emplace(std::move(*made));
    }

    // Creates the state with channel `c1` (lines a, b, 7) and `c2` (x).
    void create(std::string_view ring = "4") {
        const Outcome made = run(
            {"--state", path_, "create", "--ring", ring, "c1=a,b,7", "c2=x"});
        ASSERT_EQ(made.status, TOOL_OK) << made.err;
    }

    [[nodiscard]] Outcome on_state(
        std::initializer_list<std::string_view> words) const {
        std::vector<std::string_view> args{"--state", path_};
        args.insert(args.end(), words.begin(), words.end());
        std::ostringstream out;
        std::ostringstream err;
        Outcome outcome;
        outcome.status = run_tool(args, out, err);
        outcome.out = out.str();
        outcome.err = err.str();
        return outcome;
    }

    [[nodiscard]] SimState open() const {
        Result<SimState> opened = SimState::open(path_, MapAccess::READ_WRITE);
        EXPECT_TRUE(opened.ok()) << opened.status().message();
        return opened.ok() ? std::move(opened).value() : SimState{};
    }

    [[nodiscard]] const std::string& path() const { return path_; }

private:
    std::optional<scada::test::TempDirectory> temp_;
    std::string path_;
};

TEST_F(IoSimTool, HelpPrintsTheUsage) {
    const Outcome outcome = run({"--help"});
    EXPECT_EQ(outcome.status, TOOL_OK);
    EXPECT_NE(outcome.out.find("usage: scada-io-sim --state PATH create"),
              std::string::npos);
    EXPECT_NE(outcome.out.find("report CHANNEL"), std::string::npos);
    EXPECT_TRUE(outcome.err.empty());
}

TEST_F(IoSimTool, ArgumentsThatAreNoCommandAreAUsageError) {
    for (const std::initializer_list<std::string_view> words :
         {std::initializer_list<std::string_view>{},
          {"--state"},
          {"--state", "p"},
          {"--path", "p", "levels", "c1"},
          {"--state", "", "levels", "c1"},
          {"--state", "p", "nothing", "c1"},
          {"--state", "p", "levels", "c 1"},
          {"--state", "p", "set", "c1 a", "1"},
          {"--state", "p", "levels", ""},
          {"--state", "p", "levels", "c1", "c2"}}) {
        const Outcome outcome = run(words);
        EXPECT_EQ(outcome.status, TOOL_USAGE) << outcome.err;
        EXPECT_EQ(outcome.err.rfind("scada-io-sim: ", 0), 0U) << outcome.err;
        EXPECT_TRUE(outcome.out.empty());
    }
}

TEST_F(IoSimTool, CreateMakesTheStateWithItsChannelsAndRing) {
    create();
    struct stat info {};
    ASSERT_EQ(::stat(path().c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 07777U, 0660U);
    const SimState state = open();
    const std::optional<std::uint32_t> first = state.find_channel("c1");
    const std::optional<std::uint32_t> second = state.find_channel("c2");
    if (!first || !second) {
        GTEST_FAIL() << "a channel is missing";
    }
    EXPECT_EQ(state.line_count(*first), 3U);
    EXPECT_EQ(state.find_line(*first, "7"), 2U);
    EXPECT_EQ(state.line_count(*second), 1U);
}

TEST_F(IoSimTool, CreateWithoutRingUsesTheDefault) {
    const Outcome made = run({"--state", path(), "create", "c1=a"});
    ASSERT_EQ(made.status, TOOL_OK) << made.err;
    const SimState state = open();
    // The ring holds DEFAULT_RING_SLOTS writes before it drops one.
    bool refused = false;
    for (std::uint32_t each = 0; each <= DEFAULT_RING_SLOTS; ++each) {
        ASSERT_TRUE(
            state.write(0, 0, Call::WRITE, true, each, SimWriter::IO, refused));
    }
    EXPECT_EQ(state.report(0).dropped, 1U);
}

TEST_F(IoSimTool, CreateRefusesWhatIsThere) {
    create();
    const Outcome again = run({"--state", path(), "create", "c1=a"});
    EXPECT_EQ(again.status, TOOL_FAILED);
    EXPECT_NE(again.err.find("already there"), std::string::npos) << again.err;
}

TEST_F(IoSimTool, CreateRefusesABadChannel) {
    for (const std::string_view spec :
         {"c1", "=a", "c1=", "c1=a,,b", "c1=a,a"}) {
        const Outcome outcome =
            run({"--state", path() + ".new", "create", spec});
        EXPECT_EQ(outcome.status, TOOL_USAGE) << spec << ": " << outcome.err;
    }
    EXPECT_EQ(run({"--state", path() + ".new", "create"}).status, TOOL_USAGE);
}

TEST_F(IoSimTool, CreateRefusesABadRing) {
    for (const std::string_view slots : {"0", "65537", "x", "-1", ""}) {
        const Outcome outcome = run(
            {"--state", path() + ".new", "create", "--ring", slots, "c1=a"});
        EXPECT_EQ(outcome.status, TOOL_USAGE) << slots;
    }
    EXPECT_EQ(run({"--state", path() + ".new", "create", "--ring"}).status,
              TOOL_USAGE);
}

TEST_F(IoSimTool, EachSettingReachesTheState) {
    create();
    EXPECT_EQ(on_state({"set", "c1", "b", "2.5"}).status, TOOL_OK);
    EXPECT_EQ(on_state({"open", "c2", "absent"}).status, TOOL_OK);
    EXPECT_EQ(on_state({"calls", "c1", "failed"}).status, TOOL_OK);
    EXPECT_EQ(on_state({"delay", "c1", "safe", "250"}).status, TOOL_OK);
    EXPECT_EQ(on_state({"writes", "c1", "7", "refuse"}).status, TOOL_OK);
    const SimState state = open();
    EXPECT_EQ(state.input(0, 1), 2.5);
    EXPECT_EQ(state.open_fault(1), OpenFault::ABSENT);
    EXPECT_EQ(state.open_fault(0), OpenFault::NONE);
    EXPECT_TRUE(state.calls_failed(0));
    EXPECT_EQ(state.delay_ms(0, Call::SAFE), 250U);
    EXPECT_EQ(state.delay_ms(0, Call::READ), 0U);
    bool refused = false;
    EXPECT_TRUE(
        state.write(0, 2, Call::WRITE, true, 1, SimWriter::IO, refused));
    EXPECT_TRUE(refused);

    EXPECT_EQ(on_state({"clear", "c1", "b"}).status, TOOL_OK);
    EXPECT_EQ(on_state({"calls", "c1", "ok"}).status, TOOL_OK);
    EXPECT_EQ(on_state({"writes", "c1", "7", "apply"}).status, TOOL_OK);
    EXPECT_EQ(state.input(0, 1), std::nullopt);
    EXPECT_FALSE(state.calls_failed(0));
    EXPECT_TRUE(
        state.write(0, 2, Call::WRITE, true, 2, SimWriter::IO, refused));
    EXPECT_FALSE(refused);
}

TEST_F(IoSimTool, AnUnknownChannelOrLineFails) {
    create();
    for (const std::initializer_list<std::string_view> words :
         {std::initializer_list<std::string_view>{"set", "c3", "a", "1"},
          {"set", "c1", "x", "1"},
          {"clear", "c2", "a"},
          {"writes", "c1", "8", "refuse"},
          {"open", "c3", "failed"},
          {"report", "c3"},
          {"levels", "c3"}}) {
        const Outcome outcome = on_state(words);
        EXPECT_EQ(outcome.status, TOOL_FAILED) << outcome.err;
        EXPECT_NE(outcome.err.find("no "), std::string::npos) << outcome.err;
    }
}

TEST_F(IoSimTool, AMissingStateFails) {
    const Outcome outcome = on_state({"levels", "c1"});
    EXPECT_EQ(outcome.status, TOOL_FAILED);
    EXPECT_NE(outcome.err.find(path()), std::string::npos) << outcome.err;
}

TEST_F(IoSimTool, LevelsPrintEachLineOrUnset) {
    create();
    {
        const SimState state = open();
        bool refused = false;
        EXPECT_TRUE(
            state.write(0, 0, Call::WRITE, true, 10, SimWriter::IO, refused));
        EXPECT_TRUE(
            state.write(0, 2, Call::SAFE, false, 20, SimWriter::IO, refused));
    }
    const Outcome outcome = on_state({"levels", "c1"});
    EXPECT_EQ(outcome.status, TOOL_OK) << outcome.err;
    EXPECT_EQ(outcome.out, "a 1\nb unset\n7 0\n");
}

TEST_F(IoSimTool, TheReportPrintsEachAttemptInOrderAndTheDropped) {
    create("3");
    {
        SimState state = open();
        bool refused = false;
        EXPECT_TRUE(
            state.write(0, 0, Call::WRITE, true, 10, SimWriter::IO, refused));
        EXPECT_TRUE(
            state.write(0, 2, Call::SAFE, false, 20, SimWriter::SAFE, refused));
        state.set_write_mode(0, 1, WriteMode::REFUSE);
        EXPECT_TRUE(
            state.write(0, 1, Call::WRITE, true, 30, SimWriter::IO, refused));
        EXPECT_TRUE(refused);
        EXPECT_TRUE(
            state.write(0, 0, Call::WRITE, false, 40, SimWriter::IO, refused));
    }
    const Outcome outcome = on_state({"report", "c1"});
    EXPECT_EQ(outcome.status, TOOL_OK) << outcome.err;
    EXPECT_EQ(outcome.out,
              "0 write a 1 applied scada-io 10\n"
              "1 safe 7 0 applied scada-io-safe 20\n"
              "2 write b 1 refused scada-io 30\n"
              "dropped 1\n");
    EXPECT_EQ(on_state({"report", "c2"}).out, "dropped 0\n");
}

// Writes `value`'s bytes into the first report slot of channel c1, at the
// field's `offset`, as a process other than a writer could.
template <typename Value>
void poke_first_slot(const std::string& path, std::size_t offset, Value value) {
    const SimCounts counts{.channels = 2, .lines = 4, .ring_slots = 4};
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(file.is_open());
    file.seekp(static_cast<std::streamoff>(sim_rings_offset(counts) + offset));
    const auto bytes = std::bit_cast<std::array<char, sizeof(Value)>>(value);
    file.write(bytes.data(), bytes.size());
    ASSERT_TRUE(file.good());
}

TEST_F(IoSimTool, TheReportPrintsASlotChangedByAnotherAsIncomplete) {
    create();
    {
        const SimState state = open();
        bool refused = false;
        EXPECT_TRUE(
            state.write(0, 0, Call::WRITE, true, 10, SimWriter::IO, refused));
        EXPECT_TRUE(
            state.write(0, 1, Call::WRITE, false, 20, SimWriter::IO, refused));
    }
    poke_first_slot(path(), offsetof(SimReport, seq), std::uint64_t{0});
    const Outcome outcome = on_state({"report", "c1"});
    EXPECT_EQ(outcome.status, TOOL_OK) << outcome.err;
    EXPECT_EQ(outcome.out,
              "0 incomplete\n1 write b 0 applied scada-io 20\ndropped 0\n");
}

// A slot that reads whole but names a line the channel does not have: the
// tool has no key to print for it.
TEST_F(IoSimTool, TheReportPrintsASlotOfALinePastTheChannelAsIncomplete) {
    create();
    {
        const SimState state = open();
        bool refused = false;
        EXPECT_TRUE(
            state.write(0, 0, Call::WRITE, true, 10, SimWriter::IO, refused));
    }
    for (const std::uint32_t line : {3U, 4U, 1000U}) {
        poke_first_slot(path(), offsetof(SimReport, line), line);
        const Outcome outcome = on_state({"report", "c1"});
        EXPECT_EQ(outcome.status, TOOL_OK) << outcome.err;
        EXPECT_EQ(outcome.out, "0 incomplete\ndropped 0\n") << line;
    }
}

TEST_F(IoSimTool, ReadingTheReportDoesNotNeedWriteAccess) {
    create();
    ASSERT_EQ(::chmod(path().c_str(), 0440), 0);
    const Outcome outcome = on_state({"levels", "c2"});
    // As root the mode does not stop a write mapping; the read must work
    // either way.
    EXPECT_EQ(outcome.status, TOOL_OK) << outcome.err;
    EXPECT_EQ(outcome.out, "x unset\n");
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io::sim
