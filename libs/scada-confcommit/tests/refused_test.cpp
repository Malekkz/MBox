// The refusal record of `scada-tagd` (configuration schemas 13.5, "G2
// refused with no generation"; decision D-210): taken only if every check
// holds; anything else is no record, with the reason for the log.

#include "scada/confcommit/refused.h"

#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confcommit {
namespace {

namespace fs = std::filesystem;

// The `config_hash` of `active`, and another.
constexpr std::size_t HASH_DIGITS = 64;
std::string hash_of_active() {
    std::string hash(HASH_DIGITS, 'b');
    return hash;
}
std::string another_hash() {
    std::string hash(HASH_DIGITS, 'a');
    return hash;
}
constexpr std::string_view BOOT = "11111111-2222-3333-4444-555555555555";
// The modes a wrong file has.
constexpr mode_t WORLD_READABLE = 0644;
constexpr mode_t OWNER_ONLY = 0600;

// The record as `scada-tagd` writes it, for `hash` and `boot`, with `more`
// members added.
std::string record_text(const std::string& hash = hash_of_active(),
                        std::string_view boot = BOOT,
                        const std::string& more = "") {
    return R"({"format":"scada-tagd-refused","format_version":"1",)"
           R"("config_hash":")" +
           hash + R"(","boot_id":")" + std::string(boot) +
           R"(","time_ms":"1764460800000","reason":"it does not build")" +
           more + "}\n";
}

class RefusedTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-confcommit-refused-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        dir_ = temp.value().path();
        temp_.emplace(std::move(temp).value());
        std::ofstream(dir_ / "boot_id") << BOOT << "\n";
        place_.path = (dir_ / "refused.json").string();
        place_.tagd_uid = ::geteuid();
        place_.boot_id_path = (dir_ / "boot_id").string();
    }

    void write(const std::string& text, mode_t mode = REFUSED_MODE) const {
        std::ofstream(place_.path, std::ios::trunc) << text;
        ASSERT_EQ(::chmod(place_.path.c_str(), mode), 0);
    }

    [[nodiscard]] RefusalReading read() const {
        return read_tagd_refusal(place_, hash_of_active());
    }

    // Not taken, with a reason for the log.
    void expect_ignored() const {
        const RefusalReading reading = read();
        EXPECT_FALSE(reading.record.has_value());
        EXPECT_NE(reading.ignored, "");
    }

    [[nodiscard]] const fs::path& dir() const { return dir_; }
    RefusedRecordPlace& place() { return place_; }

private:
    std::optional<test::TempDirectory> temp_;
    fs::path dir_;
    RefusedRecordPlace place_;
};

TEST_F(RefusedTest, AValidRecordIsTaken) {
    write(record_text());
    const RefusalReading reading = read();
    ASSERT_TRUE(reading.record.has_value()) << reading.ignored;
    const RefusedRecord record = reading.record.value_or(RefusedRecord{});
    EXPECT_EQ(record.config_hash, hash_of_active());
    EXPECT_EQ(record.boot_id, BOOT);
    EXPECT_EQ(record.reason, "it does not build");
    EXPECT_EQ(reading.ignored, "");
}

TEST_F(RefusedTest, NoFileIsNoRecordAndNothingToLog) {
    const RefusalReading reading = read();
    EXPECT_FALSE(reading.record.has_value());
    EXPECT_EQ(reading.ignored, "");
}

// What 13.5 checks on the opened file.
TEST_F(RefusedTest, TheFileItselfIsChecked) {
    write(record_text(), WORLD_READABLE);
    expect_ignored();
    write(record_text(), OWNER_ONLY);
    expect_ignored();
    write(record_text() + std::string(MAX_REFUSED_BYTES, ' '));
    expect_ignored();
    write(record_text());
    place().tagd_uid = ::geteuid() + 1;
    expect_ignored();
}

// A link in its place is not followed; a FIFO cannot hang the reader.
TEST_F(RefusedTest, ALinkOrAFifoIsNotARecord) {
    std::ofstream(dir() / "elsewhere") << record_text();
    fs::permissions(dir() / "elsewhere", fs::perms::owner_read |
                                             fs::perms::owner_write |
                                             fs::perms::group_read);
    fs::create_symlink(dir() / "elsewhere", place().path);
    expect_ignored();
    fs::remove(place().path);
    ASSERT_EQ(::mkfifo(place().path.c_str(), REFUSED_MODE), 0);
    expect_ignored();
}

// The record must be of this boot and of the tag set of `active`.
TEST_F(RefusedTest, AStaleOrForeignRecordIsNotTaken) {
    write(
        record_text(hash_of_active(), "99999999-2222-3333-4444-555555555555"));
    expect_ignored();
    write(record_text(another_hash()));
    expect_ignored();
    write(record_text());
    fs::remove(dir() / "boot_id");
    expect_ignored();
}

// An unreadable or empty boot id is no boot: a record with an empty
// `boot_id` beside an empty boot id file is not taken.
TEST_F(RefusedTest, AnEmptyBootIdIsNoBoot) {
    std::ofstream(dir() / "boot_id", std::ios::trunc) << "";
    write(record_text(hash_of_active(), ""));
    expect_ignored();
    fs::remove(dir() / "boot_id");
    expect_ignored();
}

// A key given twice is no record, whichever of the two would be kept.
TEST_F(RefusedTest, AKeyGivenTwiceIsNoRecord) {
    write(record_text(hash_of_active(), BOOT, R"(,"reason":"again")"));
    expect_ignored();
}

// The form: exactly the six keys, each a string, within its bounds.
TEST_F(RefusedTest, TheFormIsStrict) {
    const std::vector<std::string> texts = {
        record_text(hash_of_active(), BOOT, R"(,"more":"x")"),
        R"({"format":"scada-tagd-refused","format_version":"1"})",
        record_text().replace(record_text().find("scada-tagd-refused"), 18,
                              "scada-tagd-accepts"),
        record_text().replace(record_text().find("\"1\""), 3, "\"2\""),
        record_text(std::string(64, 'B')),
        record_text().replace(record_text().find("1764460800000"), 13,
                              "17644608000x0"),
        record_text().replace(record_text().find("it does not build"), 17,
                              std::string(MAX_REFUSED_REASON_BYTES + 1, 'r')),
        "[]",
        R"({"format":"scada-tagd-refused","format":"scada-tagd-refused"})",
        "",
    };
    for (const std::string& text : texts) {
        SCOPED_TRACE(text.substr(0, 80));
        write(text);
        expect_ignored();
    }
}

}  // namespace
}  // namespace scada::confcommit
