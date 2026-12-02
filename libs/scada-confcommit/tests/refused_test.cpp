// The refusal record of `scada-tagd` (configuration schemas 13.5, "G2
// refused with no generation"; decision D-210): taken only if every check
// holds; anything else is no record, with the reason for the log.

#include "scada/confcommit/refused.h"

#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scada::confcommit {
namespace {

namespace fs = std::filesystem;

const std::string HASH(64, 'b');
const std::string OTHER_HASH(64, 'a');
constexpr const char* BOOT = "11111111-2222-3333-4444-555555555555";

// The record as `scada-tagd` writes it, with `replace` applied to its text.
std::string record_text(const std::string& hash = HASH,
                        const std::string& boot = BOOT,
                        const std::string& more = "") {
    return "{\"format\":\"scada-tagd-refused\",\"format_version\":\"1\","
           "\"config_hash\":\"" +
           hash + "\",\"boot_id\":\"" + boot +
           "\",\"time_ms\":\"1764460800000\",\"reason\":\"it does not build\"" +
           more + "}\n";
}

class RefusedTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-confcommit-refused-");
        ASSERT_TRUE(temp.has_value());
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
        return read_tagd_refusal(place_, HASH);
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
    EXPECT_EQ(reading.record->config_hash, HASH);
    EXPECT_EQ(reading.record->boot_id, BOOT);
    EXPECT_EQ(reading.record->reason, "it does not build");
    EXPECT_EQ(reading.ignored, "");
}

TEST_F(RefusedTest, NoFileIsNoRecordAndNothingToLog) {
    const RefusalReading reading = read();
    EXPECT_FALSE(reading.record.has_value());
    EXPECT_EQ(reading.ignored, "");
}

// What 13.5 checks on the opened file.
TEST_F(RefusedTest, TheFileItselfIsChecked) {
    write(record_text(), 0644);
    expect_ignored();
    write(record_text(), 0600);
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
    write(record_text(HASH, "99999999-2222-3333-4444-555555555555"));
    expect_ignored();
    write(record_text(OTHER_HASH));
    expect_ignored();
    write(record_text());
    fs::remove(dir() / "boot_id");
    expect_ignored();
}

// The form: exactly the six keys, each a string, within its bounds.
TEST_F(RefusedTest, TheFormIsStrict) {
    const std::vector<std::string> texts = {
        record_text(HASH, BOOT, ",\"more\":\"x\""),
        "{\"format\":\"scada-tagd-refused\",\"format_version\":\"1\"}",
        record_text().replace(record_text().find("scada-tagd-refused"), 18,
                              "scada-tagd-accepts"),
        record_text().replace(record_text().find("\"1\""), 3, "\"2\""),
        record_text(std::string(64, 'B')),
        record_text().replace(record_text().find("1764460800000"), 13,
                              "17644608000x0"),
        record_text().replace(record_text().find("it does not build"), 17,
                              std::string(MAX_REFUSED_REASON_BYTES + 1, 'r')),
        "[]",
        "{\"format\":\"scada-tagd-refused\",\"format\":\"scada-tagd-refused\"}",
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
