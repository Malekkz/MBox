// `tag-set-names.json` (configuration schemas 12.3, 13.2; decision D-205):
// its writer, and its reader of outside input. Invented names only.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tag_set_names.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace scada::conf {
namespace {

const std::string HASH(64, 'a');

TagSetNames small_names() {
    TagSetNames names;
    names.config_hash = HASH;
    names.names.emplace(
        "control", GeneratedName{.kind = GeneratedKind::PROCESS,
                                 .of = "control",
                                 .protocol = {}});
    names.names.emplace(
        "drv-modbus.line1", GeneratedName{.kind = GeneratedKind::CHANNEL,
                                          .of = "line1",
                                          .protocol = "modbus"});
    names.names.emplace("io.scan", GeneratedName{.kind = GeneratedKind::SCAN,
                                                 .of = "io",
                                                 .protocol = {}});
    names.names.emplace(
        "cmd.modbus.pumps", GeneratedName{.kind = GeneratedKind::TASK,
                                          .of = "pumps",
                                          .protocol = "modbus"});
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

void expect_equal(const TagSetNames& lhs, const TagSetNames& rhs) {
    EXPECT_EQ(lhs.config_hash, rhs.config_hash);
    ASSERT_EQ(lhs.names.size(), rhs.names.size());
    for (const auto& [name, entry] : lhs.names) {
        const auto found = rhs.names.find(name);
        ASSERT_NE(found, rhs.names.end()) << name;
        EXPECT_EQ(found->second.kind, entry.kind) << name;
        EXPECT_EQ(found->second.of, entry.of) << name;
        EXPECT_EQ(found->second.protocol, entry.protocol) << name;
    }
}

TEST(TagSetNames, TheForm) {
    const Result<std::string> text = write_tag_set_names(small_names());
    ASSERT_TRUE(text.ok()) << text.status().message();
    EXPECT_EQ(text.value(),
              "{\n\"format\":\"scada-tag-set-names\",\n"
              "\"format_version\":\"1\",\n"
              "\"config_hash\":\"" +
                  HASH +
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
    expect_equal(read.value(), names);
}

// The bound of D-205: every owner and queue a tag set may have, each with
// the longest name, `of` and protocol, fits; one name more is refused.
TEST(TagSetNames, TheLargestMapFitsItsBound) {
    TagSetNames names;
    names.config_hash = HASH;
    const std::string of = "c" + std::string(30, 'x');
    for (std::size_t i = 0; i < MAX_TAG_SET_NAMES; ++i) {
        std::string name = std::to_string(i);
        name.insert(0, 31 - name.size(), 'n');
        names.names.emplace(std::move(name),
                            GeneratedName{.kind = GeneratedKind::CHANNEL,
                                          .of = of,
                                          .protocol = std::string(10, 'p')});
    }
    const Result<std::string> text = write_tag_set_names(names);
    ASSERT_TRUE(text.ok()) << text.status().message();
    EXPECT_LE(text.value().size(), MAX_TAG_SET_NAMES_BYTES);
    const Result<TagSetNames> read = parse(text.value());
    ASSERT_TRUE(read.ok()) << read.status().message();
    EXPECT_EQ(read.value().names.size(), MAX_TAG_SET_NAMES);

    names.names.emplace("one.more",
                        GeneratedName{.kind = GeneratedKind::CHANNEL,
                                      .of = of,
                                      .protocol = {}});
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

// Each change of a valid file that the reader must refuse.
TEST(TagSetNames, TheReaderRefusesWhatTheWriterNeverWrites) {
    const Result<std::string> written = write_tag_set_names(small_names());
    ASSERT_TRUE(written.ok());
    const std::string& text = written.value();
    const auto changed = [&](std::string_view from, std::string_view to) {
        std::string out = text;
        const std::size_t at = out.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        out.replace(at, from.size(), to);
        return out;
    };
    const std::string short_hash(63, 'a');
    const std::string upper_hash(64, 'A');
    const std::string long_name = "\"" + std::string(32, 'n') + "\"";
    const std::pair<std::string_view, std::string_view> changes[] = {
        {"scada-tag-set-names", "scada-tag-set"},
        {"\"format_version\":\"1\"", "\"format_version\":\"2\""},
        {"\"format\"", "\"form\""},
        {HASH, short_hash},
        {HASH, upper_hash},
        {"\"kind\":\"task\"", "\"kind\":\"thread\""},
        {"\"of\":\"pumps\"", "\"of\":\"Pumps\""},
        {"\"of\":\"control\"", "\"of\":\"drv-io\""},
        {"\"of\":\"io\"", "\"of\":\"drv-modbus\""},
        {"\"protocol\":\"modbus\"}", "\"protocol\":\"mod-bus\"}"},
        {"\"io.scan\"", "\"io.Scan\""},
        {"\"io.scan\"", long_name},
        {"\"io.scan\"", "\"control\""},
        {"\"kind\":\"scan\",\"of\":\"io\"", "\"of\":\"io\",\"kind\":\"scan\""},
        {"\"protocol\":\"\"}\n}", "\"protocol\":\"\",\"more\":\"\"}\n}"},
        {"}\n}\n", "},\"more\":\"\"\n}\n"},
        {"\"io\",\"protocol\":\"\"", "\"io\",\"protocol\":null"},
        {"\"names\":{", "\"names\":["},
    };
    for (const auto& [from, to] : changes) {
        SCOPED_TRACE(std::string(from) + " -> " + std::string(to));
        const std::string bad = changed(from, to);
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
