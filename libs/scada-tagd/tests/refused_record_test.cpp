// The record of a refused tag set with no generation (configuration schemas
// 13.5, decision D-227). This test alone links libscada-confcommit, to read
// what the writer wrote with `scada-conf`'s own reader; libscada-tagd and
// scada-tagd never link it (D-190's link checks).

#include "refused_record.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/refused.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace scada::tagd {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view HASH =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view OTHER_HASH =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr std::string_view BOOT = "6f9619ff-8b86-d011-b42d-00c04fc964ff";
constexpr std::int64_t TIME_MS = 1'764'633'600'000;

class RefusedRecord : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ =
            fs::path(::testing::TempDir()) /
            ("refused-" + std::to_string(::getpid()) + "-" +
             ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir_);
        fs::create_directories(dir_);
        std::ofstream(dir_ / "boot_id") << BOOT << "\n";
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        fd_ = Fd(::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        ASSERT_TRUE(fd_.valid());
    }
    void TearDown() override { fs::remove_all(dir_); }

    [[nodiscard]] static Refusal refusal(std::string reason = "too small") {
        return {.config_hash = std::string(HASH),
                .boot_id = std::string(BOOT),
                .time_ms = TIME_MS,
                .reason = std::move(reason)};
    }

    // What `scada-conf`'s reader makes of the record.
    [[nodiscard]] confcommit::RefusalReading read(
        std::string_view hash = HASH) const {
        return confcommit::read_tagd_refusal(
            {.path = (dir_ / "refused.json").string(),
             .tagd_uid = ::geteuid(),
             .boot_id_path = (dir_ / "boot_id").string()},
            hash);
    }

    [[nodiscard]] int dir() const { return fd_.get(); }
    [[nodiscard]] const fs::path& path() const { return dir_; }

private:
    fs::path dir_;
    Fd fd_;
};

// What the writer writes, the reader takes, whatever the umask.
TEST_F(RefusedRecord, TheReaderTakesWhatIsWritten) {
    const mode_t old_mask = ::umask(0077);
    std::string detail;
    const Status written = write_refusal(dir(), refusal(), detail);
    ::umask(old_mask);
    ASSERT_TRUE(written.ok()) << detail;
    const confcommit::RefusalReading reading = read();
    ASSERT_TRUE(reading.record.has_value()) << reading.ignored;
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    EXPECT_EQ(reading.record->config_hash, HASH);
    EXPECT_EQ(reading.record->boot_id, BOOT);
    EXPECT_EQ(reading.record->time_ms, std::to_string(TIME_MS));
    EXPECT_EQ(reading.record->reason, "too small");
    // NOLINTEND(bugprone-unchecked-optional-access)
    struct stat info {};
    ASSERT_EQ(::stat((path() / "refused.json").c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 07777, 0640U);
    EXPECT_FALSE(fs::exists(path() / "refused.json.tmp"));
    // Another tag set's: no record for it.
    EXPECT_FALSE(read(OTHER_HASH).record.has_value());
}

// The reason is fitted to its bound and to the subset: control characters
// and bytes that are not UTF-8 become `?`, and a cut never splits a
// character. The longest record still fits 4 KiB.
TEST_F(RefusedRecord, TheReasonFitsItsBounds) {
    std::string detail;
    ASSERT_TRUE(write_refusal(dir(),
                              refusal("a\x01"
                                      "b\xff"
                                      "c\xc3\xa9"),
                              detail)
                    .ok())
        << detail;
    confcommit::RefusalReading reading = read();
    ASSERT_TRUE(reading.record.has_value()) << reading.ignored;
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    EXPECT_EQ(reading.record->reason, "a?b?c\xc3\xa9");

    // 1,023 bytes and a two-byte character: the character does not fit.
    std::string long_reason(MAX_REFUSED_REASON_BYTES - 1, 'x');
    long_reason += "\xc3\xa9";
    ASSERT_TRUE(write_refusal(dir(), refusal(long_reason), detail).ok());
    reading = read();
    ASSERT_TRUE(reading.record.has_value()) << reading.ignored;
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    EXPECT_EQ(reading.record->reason,
              std::string(MAX_REFUSED_REASON_BYTES - 1, 'x'));

    // Every byte escaped: still within 4 KiB, and taken.
    const Result<std::string> quoted =
        refusal_text(refusal(std::string(4 * MAX_REFUSED_REASON_BYTES, '"')));
    ASSERT_TRUE(quoted.ok());
    EXPECT_LE(quoted.value().size(), MAX_REFUSED_BYTES);
    ASSERT_TRUE(
        write_refusal(dir(), refusal(std::string(5000, '\\')), detail).ok());
    reading = read();
    ASSERT_TRUE(reading.record.has_value()) << reading.ignored;
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    EXPECT_EQ(reading.record->reason,
              std::string(MAX_REFUSED_REASON_BYTES, '\\'));
}

// The fields the reader would refuse are refused before anything is
// written.
TEST_F(RefusedRecord, InvalidFieldsWriteNothing) {
    std::string detail;
    Refusal bad = refusal();
    bad.config_hash = std::string(HASH);
    bad.config_hash.front() = 'A';
    EXPECT_EQ(write_refusal(dir(), bad, detail).code(),
              StatusCode::INVALID_ARGUMENT);
    bad = refusal();
    bad.boot_id = "a b";
    EXPECT_EQ(write_refusal(dir(), bad, detail).code(),
              StatusCode::INVALID_ARGUMENT);
    bad = refusal();
    bad.time_ms = -1;
    EXPECT_EQ(write_refusal(dir(), bad, detail).code(),
              StatusCode::INVALID_ARGUMENT);
    EXPECT_FALSE(fs::exists(path() / "refused.json"));
    EXPECT_FALSE(fs::exists(path() / "refused.json.tmp"));
}

// A link at the record's name, or at the temporary name, is never
// followed: the file it points to is untouched, and the record replaces
// the link.
TEST_F(RefusedRecord, ALinkIsNeverFollowed) {
    const fs::path target = path() / "target";
    std::ofstream(target) << "kept";
    fs::create_symlink(target, path() / "refused.json");
    fs::create_symlink(target, path() / "refused.json.tmp");
    std::string detail;
    ASSERT_TRUE(write_refusal(dir(), refusal(), detail).ok()) << detail;
    EXPECT_FALSE(fs::is_symlink(path() / "refused.json"));
    EXPECT_FALSE(fs::exists(path() / "refused.json.tmp"));
    const std::ifstream file(target);
    std::stringstream text;
    text << file.rdbuf();
    EXPECT_EQ(text.str(), "kept");
    EXPECT_TRUE(read().record.has_value());
}

// The record and a leftover temporary file are removed; removing nothing
// is no error.
TEST_F(RefusedRecord, RemovalIsDoneWhenNothingIsThere) {
    std::string detail;
    ASSERT_TRUE(write_refusal(dir(), refusal(), detail).ok());
    std::ofstream(path() / "refused.json.tmp") << "half";
    ASSERT_TRUE(remove_refusal(dir(), detail).ok()) << detail;
    EXPECT_FALSE(fs::exists(path() / "refused.json"));
    EXPECT_FALSE(fs::exists(path() / "refused.json.tmp"));
    EXPECT_TRUE(remove_refusal(dir(), detail).ok()) << detail;
}

// This boot's id, without its line feed; anything else is refused.
TEST_F(RefusedRecord, TheBootIdIsReadStrictly) {
    std::string detail;
    const Result<std::string> boot =
        read_boot_id((path() / "boot_id").string(), detail);
    ASSERT_TRUE(boot.ok()) << detail;
    EXPECT_EQ(boot.value(), BOOT);
    std::ofstream(path() / "bad") << "two words\n";
    EXPECT_FALSE(read_boot_id((path() / "bad").string(), detail).ok());
    std::ofstream(path() / "empty") << "\n";
    EXPECT_FALSE(read_boot_id((path() / "empty").string(), detail).ok());
    EXPECT_FALSE(read_boot_id((path() / "none").string(), detail).ok());
}

}  // namespace
}  // namespace scada::tagd
