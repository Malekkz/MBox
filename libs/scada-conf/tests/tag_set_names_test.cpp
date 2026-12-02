// `tag-set-names.json` (configuration schemas 12.3, 13.2; decision D-205):
// its writer, and its reader of outside input. Invented names only.

#include "scada/conf/tag_set_names.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/tag_set.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

constexpr std::string_view HASH =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
// The longest of each: a name and `of`, and a protocol (12.3, 2.1).
constexpr std::size_t LONGEST_NAME = 31;
constexpr std::size_t LONGEST_PROTOCOL = 10;

TagSetNames small_names() {
    TagSetNames names;
    names.config_hash = std::string(HASH);
    names.names.emplace("control", GeneratedName{.kind = GeneratedKind::PROCESS,
                                                 .of = "control",
                                                 .protocol = {}});
    names.names.emplace("drv-modbus.line1",
                        GeneratedName{.kind = GeneratedKind::CHANNEL,
                                      .of = "line1",
                                      .protocol = "modbus"});
    names.names.emplace(
        "io.scan",
        GeneratedName{.kind = GeneratedKind::SCAN, .of = "io", .protocol = {}});
    names.names.emplace(
        "cmd.modbus.pumps",
        GeneratedName{
            .kind = GeneratedKind::TASK, .of = "pumps", .protocol = "modbus"});
    return names;
}

Result<TagSetNames> parse(std::string_view text) {
    std::string detail;
    return parse_tag_set_names(text, detail);
}

std::string detail_of(std::string_view text) {
    std::string detail;
    const Result<TagSetNames> parsed = parse_tag_set_names(text, detail);
    EXPECT_FALSE(parsed.ok());
    return detail;
}

// The map as lines, `<name> <kind> <of> <protocol>`, to compare two.
std::vector<std::string> lines_of(const TagSetNames& names) {
    std::vector<std::string> out{names.config_hash};
    for (const auto& [name, entry] : names.names) {
        out.push_back(name + " " +
                      std::to_string(static_cast<int>(entry.kind)) + " " +
                      entry.of + " " + entry.protocol);
    }
    return out;
}

TEST(TagSetNames, TheForm) {
    const Result<std::string> text = write_tag_set_names(small_names());
    ASSERT_TRUE(text.ok()) << text.status().message();
    EXPECT_EQ(text.value(),
              "{\n\"format\":\"scada-tag-set-names\",\n"
              "\"format_version\":\"1\",\n"
              "\"config_hash\":\"" +
                  std::string(HASH) +
                  "\",\n"
                  "\"names\":{\n"
                  "\"cmd.modbus.pumps\":{\"kind\":\"task\",\"of\":\"pumps\","
                  "\"protocol\":\"modbus\"},\n"
                  "\"control\":{\"kind\":\"process\",\"of\":\"control\","
                  "\"protocol\":\"\"},\n"
                  "\"drv-modbus.line1\":{\"kind\":\"channel\",\"of\":"
                  "\"line1\",\"protocol\":\"modbus\"},\n"
                  "\"io.scan\":{\"kind\":\"scan\",\"of\":\"io\","
                  "\"protocol\":\"\"}\n"
                  "}\n"
                  "}\n");
}

TEST(TagSetNames, TheRoundTrip) {
    const TagSetNames names = small_names();
    const Result<std::string> text = write_tag_set_names(names);
    ASSERT_TRUE(text.ok());
    const Result<TagSetNames> read = parse(text.value());
    ASSERT_TRUE(read.ok()) << read.status().message();
    EXPECT_EQ(lines_of(read.value()), lines_of(names));
}

// The bound of D-205: every owner and queue a tag set may have, each with
// the longest name, `of` and protocol, fits; one name more is refused.
TEST(TagSetNames, TheLargestMapFitsItsBound) {
    TagSetNames names;
    names.config_hash = std::string(HASH);
    const std::string stands_for = "c" + std::string(LONGEST_NAME - 1, 'x');
    for (std::size_t i = 0; i < MAX_TAG_SET_NAMES; ++i) {
        std::string name = std::to_string(i);
        name.insert(0, LONGEST_NAME - name.size(), 'n');
        names.names.emplace(
            std::move(name),
            GeneratedName{.kind = GeneratedKind::CHANNEL,
                          .of = stands_for,
                          .protocol = std::string(LONGEST_PROTOCOL, 'p')});
    }
    const Result<std::string> text = write_tag_set_names(names);
    ASSERT_TRUE(text.ok()) << text.status().message();
    EXPECT_LE(text.value().size(), MAX_TAG_SET_NAMES_BYTES);
    const Result<TagSetNames> read = parse(text.value());
    ASSERT_TRUE(read.ok()) << read.status().message();
    EXPECT_EQ(read.value().names.size(), MAX_TAG_SET_NAMES);

    names.names.emplace(
        "one.more",
        GeneratedName{
            .kind = GeneratedKind::CHANNEL, .of = stands_for, .protocol = {}});
    EXPECT_EQ(write_tag_set_names(names).status().code(),
              StatusCode::INVALID_ARGUMENT);
    std::string over = text.value();
    const std::size_t last = over.find("}\n}\n");
    over.insert(last + 1,
                ",\n\"one.more\":{\"kind\":\"task\",\"of\":\"t\","
                "\"protocol\":\"\"}");
    const Result<TagSetNames> refused = parse(over);
    EXPECT_EQ(refused.status().code(), StatusCode::OUT_OF_RANGE);
}

TEST(TagSetNames, AFileOverItsBoundIsRefusedBeforeItIsRead) {
    const std::string text(MAX_TAG_SET_NAMES_BYTES + 1, ' ');
    EXPECT_EQ(parse(text).status().code(), StatusCode::OUT_OF_RANGE);
}

// `text` with its first `from` replaced by `with`.
std::string changed(std::string text, std::string_view from,
                    std::string_view with) {
    const std::size_t place = text.find(from);
    EXPECT_NE(place, std::string::npos) << from;
    if (place != std::string::npos) {
        text.replace(place, from.size(), with);
    }
    return text;
}

// Each change of a valid file that the reader must refuse.
TEST(TagSetNames, TheReaderRefusesWhatTheWriterNeverWrites) {
    const Result<std::string> written = write_tag_set_names(small_names());
    ASSERT_TRUE(written.ok());
    const std::string& text = written.value();
    const std::string short_hash(HASH.size() - 1, 'a');
    const std::string upper_hash(HASH.size(), 'A');
    const std::string long_name =
        "\"" + std::string(LONGEST_NAME + 1, 'n') + "\"";
    const std::vector<std::pair<std::string_view, std::string_view>> changes{
        {"scada-tag-set-names", "scada-tag-set"},
        {R"("format_version":"1")", R"("format_version":"2")"},
        {R"("format")", R"("form")"},
        {HASH, short_hash},
        {HASH, upper_hash},
        {R"("kind":"task")", R"("kind":"thread")"},
        {R"("of":"pumps")", R"("of":"Pumps")"},
        {R"("of":"control")", R"("of":"drv-io")"},
        {R"("of":"io")", R"("of":"drv-modbus")"},
        {R"("protocol":"modbus"})", R"("protocol":"mod-bus"})"},
        {R"("io.scan")", R"("io.Scan")"},
        {R"("io.scan")", long_name},
        {R"("io.scan")", R"("control")"},
        {R"("kind":"scan","of":"io")", R"("of":"io","kind":"scan")"},
        {"\"protocol\":\"\"}\n}", "\"protocol\":\"\",\"more\":\"\"}\n}"},
        {"}\n}\n", "},\"more\":\"\"\n}\n"},
        {R"("io","protocol":"")", R"("io","protocol":null)"},
        {R"("names":{)", R"("names":[)"},
    };
    for (const auto& [from, with] : changes) {
        SCOPED_TRACE(std::string(from) + " -> " + std::string(with));
        const std::string bad = changed(text, from, with);
        EXPECT_FALSE(parse(bad).ok());
        EXPECT_FALSE(detail_of(bad).empty());
    }
    EXPECT_TRUE(parse(text).ok());
}

TEST(TagSetNames, TheWriterRefusesWhatTheReaderWould) {
    TagSetNames names = small_names();
    names.config_hash = "abc";
    EXPECT_EQ(write_tag_set_names(names).status().code(),
              StatusCode::INVALID_ARGUMENT);
    names = small_names();
    names.names.emplace("bad name", GeneratedName{});
    EXPECT_EQ(write_tag_set_names(names).status().code(),
              StatusCode::INVALID_ARGUMENT);
    names = small_names();
    names.names.at("control").of = "nobody";
    EXPECT_EQ(write_tag_set_names(names).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

}  // namespace
}  // namespace scada::conf
