// The file that names the configuration scada-io last served (#107 slice
// 107-c2b-2, D-354): its strict format, its atomic replacement, and what
// the reader refuses.

#include "running_config.h"

#include "scada/common/result.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace scada::driver::detail {
namespace {

constexpr std::size_t HASH_DIGITS = 64;
constexpr std::uint64_t GENERATION = 7;

RunningConfig sample() {
    return {.config_id = std::string(HASH_DIGITS, 'a'),
            .config_hash = std::string(HASH_DIGITS, '0'),
            .generation = GENERATION};
}

std::string text_of(const RunningConfig& config) {
    const Result<std::string> text = running_text(config);
    return text.ok() ? text.value() : std::string();
}

std::string sample_text() {
    return text_of(sample());
}

std::string replaced(std::string text, std::string_view from,
                     std::string_view with) {
    const std::size_t place = text.find(from);
    EXPECT_NE(place, std::string::npos) << from;
    return place == std::string::npos ? text
                                      : text.replace(place, from.size(), with);
}

bool fails(const RunningRead& read, RunningFailure failure) {
    return std::holds_alternative<RunningFailure>(read) &&
           std::get<RunningFailure>(read) == failure;
}

TEST(RunningText, IsFourLinesAndReadsBack) {
    const std::string text = sample_text();
    EXPECT_EQ(text, "scada-io-running 1\nconfig_id " +
                        std::string(HASH_DIGITS, 'a') + "\nconfig_hash " +
                        std::string(HASH_DIGITS, '0') + "\ngeneration 7\n");
    EXPECT_EQ(parse_running(text), RunningRead(sample()));
}

TEST(RunningText, TheLargestFitsTheBound) {
    RunningConfig config = sample();
    config.generation = std::numeric_limits<std::uint64_t>::max();
    const std::string text = text_of(config);
    ASSERT_FALSE(text.empty());
    EXPECT_LE(text.size(), MAX_RUNNING_BYTES);
    EXPECT_EQ(parse_running(text), RunningRead(config));
}

TEST(RunningText, IsNotMadeOfAHashThatIsNone) {
    RunningConfig config = sample();
    config.config_id.pop_back();
    EXPECT_FALSE(running_text(config).ok());
    config = sample();
    config.config_hash[3] = 'A';
    EXPECT_FALSE(running_text(config).ok());
}

TEST(RunningText, AnotherVersionIsNamed) {
    EXPECT_TRUE(fails(parse_running(replaced(sample_text(), " 1\n", " 2\n")),
                      RunningFailure::VERSION));
    // The rest of an unknown version is not judged.
    EXPECT_TRUE(fails(parse_running("scada-io-running 12\nother\n"),
                      RunningFailure::VERSION));
}

TEST(RunningText, AnythingElseIsRefused) {
    const std::string text = sample_text();
    const std::string hash(HASH_DIGITS, '0');
    for (const std::string& bad :
         {std::string(),
          std::string("\n"),
          text.substr(0, text.size() - 1),
          text + "\n",
          text + "x",
          " " + text,
          replaced(text, "running 1", "running  1"),
          replaced(text, "running 1", "running 01"),
          replaced(text, "running 1", "running x"),
          replaced(text, "\n", "\r\n"),
          replaced(text, "config_id", "config-id"),
          replaced(text, "aa\n", "a\n"),
          replaced(text, "aa\n", "aA\n"),
          replaced(text, "aa\n", "aaa\n"),
          replaced(text, "00\n", "0g\n"),
          replaced(text, "config_hash " + hash + "\n", ""),
          replaced(text, "generation 7", "generation "),
          replaced(text, "generation 7", "generation 07"),
          replaced(text, "generation 7", "generation -7"),
          replaced(text, "generation 7", "generation 7 "),
          replaced(text, "generation 7", "generation 18446744073709551616"),
          replaced(text, "aaa", std::string("a\0a", 3)),
          text + std::string(MAX_RUNNING_BYTES, 'x')}) {
        EXPECT_TRUE(fails(parse_running(bad), RunningFailure::REFUSED)) << bad;
    }
}

class RunningFile : public ::testing::Test {
protected:
    void SetUp() override {
        std::string name =
            (std::filesystem::temp_directory_path() / "running-XXXXXX")
                .string();
        ASSERT_NE(::mkdtemp(name.data()), nullptr);
        dir_ = name;
    }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(dir_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& dir() const { return dir_; }
    [[nodiscard]] std::filesystem::path file() const {
        return dir_ / RUNNING_NAME;
    }
    [[nodiscard]] std::filesystem::path temporary() const {
        return dir_ / RUNNING_TEMPORARY_NAME;
    }
    [[nodiscard]] RunningRead read() const {
        return read_running(dir_.string(), ::geteuid());
    }
    void put(std::string_view text) const {
        std::ofstream(file(), std::ios::binary) << text;
        ASSERT_EQ(::chmod(file().c_str(), 0640), 0);
    }
    void write(const RunningConfig& config) const {
        std::string detail;
        ASSERT_TRUE(write_running(dir_.string(), config, detail).ok())
            << detail;
    }

private:
    std::filesystem::path dir_;
};

TEST_F(RunningFile, IsWrittenAndReplacedWhole) {
    write(sample());
    EXPECT_EQ(read(), RunningRead(sample()));
    RunningConfig next = sample();
    next.config_id = std::string(HASH_DIGITS, 'b');
    next.generation = GENERATION + 1;
    write(next);
    EXPECT_EQ(read(), RunningRead(next));
    EXPECT_FALSE(std::filesystem::exists(temporary()));
}

TEST_F(RunningFile, ItsModeDoesNotDependOnTheUmask) {
    const mode_t before = ::umask(0077);
    write(sample());
    (void)::umask(before);
    struct stat about {};
    ASSERT_EQ(::stat(file().c_str(), &about), 0);
    EXPECT_EQ(about.st_mode & 07777U, 0640U);
}

TEST_F(RunningFile, ATemporaryFileOfACrashIsReplaced) {
    std::ofstream(temporary()) << "half";
    write(sample());
    EXPECT_EQ(read(), RunningRead(sample()));
    EXPECT_FALSE(std::filesystem::exists(temporary()));
}

// The reader opens a new inode each time: what it holds is never changed
// under it, which a write in place would do.
TEST_F(RunningFile, IsReplacedAndNeverWrittenInPlace) {
    write(sample());
    const std::ifstream held(file(), std::ios::binary);
    RunningConfig next = sample();
    next.generation = GENERATION + 1;
    write(next);
    std::ostringstream text;
    text << held.rdbuf();
    EXPECT_EQ(text.str(), sample_text());
}

TEST_F(RunningFile, AFailedWriteLeavesTheOldFileAndSaysWhy) {
    write(sample());
    // A directory in the temporary file's place cannot be unlinked.
    ASSERT_TRUE(std::filesystem::create_directory(temporary()));
    RunningConfig next = sample();
    next.generation = GENERATION + 1;
    std::string detail;
    EXPECT_FALSE(write_running(dir().string(), next, detail).ok());
    EXPECT_FALSE(detail.empty());
    EXPECT_EQ(read(), RunningRead(sample()));
}

TEST_F(RunningFile, NoDirectoryIsAnErrorToWriteAndMissingToRead) {
    std::string detail;
    const std::string gone = (dir() / "gone").string();
    EXPECT_FALSE(write_running(gone, sample(), detail).ok());
    EXPECT_TRUE(
        fails(read_running(gone, ::geteuid()), RunningFailure::MISSING));
    EXPECT_TRUE(fails(read(), RunningFailure::MISSING));
}

TEST_F(RunningFile, OfAnotherOwnerIsRefused) {
    write(sample());
    EXPECT_TRUE(fails(read_running(dir().string(), ::geteuid() + 1),
                      RunningFailure::REFUSED));
}

TEST_F(RunningFile, ThatOthersMayWriteIsRefused) {
    put(sample_text());
    EXPECT_EQ(read(), RunningRead(sample()));
    for (const mode_t mode : {mode_t{0660}, mode_t{0642}}) {
        ASSERT_EQ(::chmod(file().c_str(), mode), 0);
        EXPECT_TRUE(fails(read(), RunningFailure::REFUSED)) << mode;
    }
}

TEST_F(RunningFile, ThatIsNoRegularFileIsRefused) {
    const std::filesystem::path real = dir() / "real";
    std::ofstream(real, std::ios::binary) << sample_text();
    std::filesystem::create_symlink(real, file());
    EXPECT_TRUE(fails(read(), RunningFailure::REFUSED));
    std::filesystem::remove(file());
    std::filesystem::create_directory(file());
    EXPECT_TRUE(fails(read(), RunningFailure::REFUSED));
    std::filesystem::remove(file());
    // With no writer: the read must not wait for one.
    ASSERT_EQ(::mkfifo(file().c_str(), 0640), 0);
    EXPECT_TRUE(fails(read(), RunningFailure::REFUSED));
}

// The directory is not followed through a link either, by both sides.
TEST_F(RunningFile, InADirectoryThatIsALinkIsRefused) {
    write(sample());
    const std::string link = (dir() / "link").string();
    std::filesystem::create_directory_symlink(dir(), link);
    EXPECT_TRUE(
        fails(read_running(link, ::geteuid()), RunningFailure::REFUSED));
    std::string detail;
    EXPECT_FALSE(write_running(link, sample(), detail).ok());
}

TEST_F(RunningFile, LongerThanTheBoundIsRefused) {
    put(sample_text() + std::string(MAX_RUNNING_BYTES, '\n'));
    EXPECT_TRUE(fails(read(), RunningFailure::REFUSED));
}

TEST(RunningFailureName, IsTheReasonLogged) {
    EXPECT_EQ(name_of(RunningFailure::MISSING), "missing");
    EXPECT_EQ(name_of(RunningFailure::REFUSED), "refused");
    EXPECT_EQ(name_of(RunningFailure::VERSION), "version");
}

}  // namespace
}  // namespace scada::driver::detail
