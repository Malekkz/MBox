// The names of the version store (configuration schemas 13.2).

#include "scada/confstore/layout.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <optional>
#include <string_view>

namespace scada::confstore {
namespace {

constexpr VersionNumber SEVEN = 7;
constexpr VersionNumber TWELVE = 12;
constexpr VersionNumber FORTY_TWO = 42;
constexpr VersionNumber SOME_VERSION = 987;

void expect_other(std::string_view name) {
    const VersionEntry entry = classify_version_entry(name);
    EXPECT_EQ(entry.kind, EntryKind::OTHER) << name;
    EXPECT_EQ(entry.number, 0U) << name;
}

void expect_round_trip(VersionNumber number) {
    EXPECT_EQ(parse_version_number(version_name(number)),
              std::optional<VersionNumber>(number));
    EXPECT_EQ(classify_version_entry(temporary_name(number)).number, number);
    EXPECT_EQ(classify_version_entry(removing_name(number)).number, number);
    EXPECT_EQ(parse_link_target(link_target(number)),
              std::optional<VersionNumber>(number));
}

TEST(StoreLayout, VersionNumbers) {
    EXPECT_EQ(parse_version_number("1"), std::optional<VersionNumber>(1));
    EXPECT_EQ(parse_version_number("42"),
              std::optional<VersionNumber>(FORTY_TWO));
    EXPECT_EQ(parse_version_number("999999999999999999"),
              std::optional<VersionNumber>(MAX_VERSION));
    for (const std::string_view refused :
         {"", "0", "01", "-1", "+1", " 1", "1 ", "1a", "0x1", "1.0",
          "1000000000000000000", "99999999999999999999"}) {
        EXPECT_FALSE(parse_version_number(refused).has_value()) << refused;
    }
}

TEST(StoreLayout, EntriesOfVersions) {
    const VersionEntry version = classify_version_entry("7");
    EXPECT_EQ(version.kind, EntryKind::VERSION);
    EXPECT_EQ(version.number, SEVEN);
    const VersionEntry temporary = classify_version_entry("7.tmp");
    EXPECT_EQ(temporary.kind, EntryKind::TEMPORARY);
    EXPECT_EQ(temporary.number, SEVEN);
    const VersionEntry removing = classify_version_entry("12.del");
    EXPECT_EQ(removing.kind, EntryKind::REMOVING);
    EXPECT_EQ(removing.number, TWELVE);
    for (const std::string_view other :
         {"", ".tmp", ".del", "07.tmp", "7.tmp.del", "7.TMP", "7.del.tmp", "x",
          "0", "0.del", "lost+found", "7.tmpx"}) {
        expect_other(other);
    }
}

TEST(StoreLayout, NamesAreWrittenAsTheyAreRead) {
    EXPECT_EQ(version_name(TWELVE), "12");
    EXPECT_EQ(temporary_name(TWELVE), "12.tmp");
    EXPECT_EQ(removing_name(TWELVE), "12.del");
    EXPECT_EQ(link_target(SEVEN), "versions/7");
    EXPECT_EQ(expanded_file_path("drv-modbus"), "expanded/drv-modbus.json");
    for (const VersionNumber number :
         {VersionNumber{1}, SOME_VERSION, MAX_VERSION}) {
        expect_round_trip(number);
    }
}

TEST(StoreLayout, OnlyTheExactLinkTargetIsRead) {
    for (const std::string_view refused :
         {"", "versions/", "versions/05", "versions/5/", "./versions/5",
          "/var/lib/scada/conf/versions/5", "versions//5", "version/5",
          "versions/5.tmp", "versions/../versions/5", "5"}) {
        EXPECT_FALSE(parse_link_target(refused).has_value()) << refused;
    }
}

TEST(StoreLayout, ProcessNames) {
    for (const std::string_view process :
         {"tagd", "control", "cmd", "alarm", "hist", "api", "audit", "io",
          "drv-modbus", "drv-a", "drv-abcdefghij"}) {
        EXPECT_TRUE(is_process_name(process)) << process;
    }
    for (const std::string_view other :
         {"", "tag", "drv-", "drv-io", "drv-Modbus", "drv-abcdefghijk",
          "drv-mod_bus", "drv-mod-bus", "IO", "io "}) {
        EXPECT_FALSE(is_process_name(other)) << other;
    }
}

TEST(StoreLayout, ProtocolNames) {
    EXPECT_TRUE(is_protocol_name("iec104"));
    EXPECT_TRUE(is_protocol_name("abcdefghij"));
    EXPECT_FALSE(is_protocol_name(""));
    EXPECT_FALSE(is_protocol_name("abcdefghijk"));
    EXPECT_FALSE(is_protocol_name("Modbus"));
}

}  // namespace
}  // namespace scada::confstore
