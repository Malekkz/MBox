// The node type: a Document is built only by a DocumentBuilder, and every
// accessor answers without throwing.

#include "scada/conf/node.h"

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace scada::conf {
namespace {

SourcePosition at(std::uint32_t line, std::uint32_t column,
                  FileIndex file = 0) {
    return SourcePosition{.file = file, .line = line, .column = column};
}

// { b: 1, a: [x, y], c: {} } from two files. Every step must succeed.
Document sample() {
    DocumentBuilder builder;
    bool good = builder.add_file("one.yaml").ok();
    good = good && builder.add_file("two.yaml").ok();
    good = good && builder.begin_map(at(1, 1)).ok();
    good = good && builder.key("b", ScalarStyle::PLAIN, at(1, 1)).ok();
    good = good && builder.scalar("1", ScalarStyle::PLAIN, at(1, 4)).ok();
    good = good && builder.key("a", ScalarStyle::PLAIN, at(2, 1)).ok();
    good = good && builder.begin_sequence(at(2, 4)).ok();
    good = good && builder.scalar("x", ScalarStyle::PLAIN, at(2, 3)).ok();
    good = good &&
           builder.scalar("y", ScalarStyle::SINGLE_QUOTED, at(3, 4, 1)).ok();
    good = good && builder.end_sequence().ok();
    good = good && builder.key("c", ScalarStyle::DOUBLE_QUOTED, at(4, 1)).ok();
    good = good && builder.begin_map(at(4, 4)).ok();
    good = good && builder.end_map().ok();
    good = good && builder.end_map().ok();
    EXPECT_TRUE(good);
    Result<Document> built = builder.finish();
    if (!built.ok()) {
        ADD_FAILURE() << "the sample does not build";
        DocumentBuilder empty;
        static_cast<void>(empty.add_file("one.yaml"));
        static_cast<void>(empty.begin_map(at(1, 1)));
        static_cast<void>(empty.end_map());
        return std::move(empty.finish()).value();
    }
    return std::move(built).value();
}

TEST(Node, ABuiltDocumentKeepsOrderTextAndPositions) {
    const Document document = sample();
    const NodeId root = document.root();
    EXPECT_EQ(document.kind(root), NodeKind::MAP);
    ASSERT_EQ(document.entry_count(root), 3U);
    const auto entries = document.entries(root);
    EXPECT_EQ(document.text(entries[0].key), "b");
    EXPECT_EQ(document.text(entries[1].key), "a");
    EXPECT_EQ(document.text(entries[2].key), "c");
    const NodeId list = entries[1].value;
    ASSERT_EQ(document.items(list).size(), 2U);
    EXPECT_EQ(document.entry_count(list), 2U);
    const NodeId y_item = document.items(list)[1];
    EXPECT_EQ(document.text(y_item), "y");
    EXPECT_EQ(document.style(y_item), ScalarStyle::SINGLE_QUOTED);
    EXPECT_EQ(document.location(y_item).file, "two.yaml");
    EXPECT_EQ(document.location(y_item).line, 3U);
    EXPECT_EQ(document.position(y_item).file, 1U);
    EXPECT_EQ(document.files().size(), 2U);
}

TEST(Node, AccessorsOfTheWrongKindAreEmpty) {
    const Document document = sample();
    const NodeId root = document.root();
    const NodeId scalar = document.entries(root)[0].value;
    EXPECT_TRUE(document.entries(scalar).empty());
    EXPECT_TRUE(document.items(scalar).empty());
    EXPECT_EQ(document.entry_count(scalar), 0U);
    EXPECT_TRUE(document.items(root).empty());
    EXPECT_TRUE(document.text(root).empty());
    EXPECT_FALSE(document.find(scalar, "b"));
    EXPECT_TRUE(document.entries(document.entries(root)[2].value).empty());
}

TEST(Node, FindLooksUpEveryKey) {
    const Document document = sample();
    const NodeId root = document.root();
    const auto entries = document.entries(root);
    EXPECT_EQ(document.find(root, "a"), entries[1].value);
    EXPECT_EQ(document.find(root, "b"), entries[0].value);
    EXPECT_EQ(document.find(root, "c"), entries[2].value);
    EXPECT_FALSE(document.find(root, ""));
    EXPECT_FALSE(document.find(root, "bb"));
    EXPECT_FALSE(document.find(root, "0"));
}

// A map of `count` keys `k<n>`, each with its key as its value, added in an
// order other than the keys' byte order.
Document big_map(std::size_t count) {
    constexpr std::size_t STRIDE = 7;
    DocumentBuilder builder;
    bool good = builder.add_file("f.yaml").ok();
    good = good && builder.begin_map(at(1, 1)).ok();
    for (std::size_t i = count; i > 0 && good; --i) {
        const std::string key = "k" + std::to_string(i * STRIDE % count);
        good = builder.key(key, ScalarStyle::PLAIN, at(1, 1)).ok() &&
               builder.scalar(key, ScalarStyle::PLAIN, at(1, 1)).ok();
    }
    good = good && builder.end_map().ok();
    EXPECT_TRUE(good);
    Result<Document> built = builder.finish();
    if (!built.ok()) {
        ADD_FAILURE() << "the map does not build";
        return sample();
    }
    return std::move(built).value();
}

TEST(Node, FindLooksUpEveryKeyOfALargeMap) {
    constexpr std::size_t KEYS = 1000;
    const Document document = big_map(KEYS);
    std::size_t found = 0;
    for (std::size_t i = 0; i < KEYS; ++i) {
        const std::string key = "k" + std::to_string(i);
        const std::optional<NodeId> value = document.find(document.root(), key);
        if (value.has_value() && document.text(*value) == key) {
            ++found;
        }
    }
    EXPECT_EQ(found, KEYS);
    EXPECT_FALSE(document.find(document.root(), "k1000"));
}

// The text of the value at `key` of the root, or "absent".
std::string value_text(const Document& document, std::string_view key) {
    const std::optional<NodeId> value = document.find(document.root(), key);
    return value ? std::string(document.text(*value)) : "absent";
}

// A small map is scanned and a larger one searched through its sorted
// index (#192): both give every key, and none that is absent, at sizes
// either side of the change (big_map needs a size that 7 does not divide).
TEST(Node, FindGivesTheSameOnEitherSideOfTheScan) {
    for (const std::size_t keys : {1U, 2U, 6U, 8U, 9U, 16U}) {
        const Document document = big_map(keys);
        std::size_t found = 0;
        for (std::size_t i = 0; i < keys; ++i) {
            const std::string key = "k" + std::to_string(i);
            found += value_text(document, key) == key ? 1U : 0U;
        }
        EXPECT_EQ(found, keys);
        EXPECT_EQ(value_text(document, "k"), "absent");
        EXPECT_EQ(value_text(document, "k" + std::to_string(keys)), "absent");
    }
}

// A map with the keys `16`, `others` keys `k<n>`, then `0x10`.
Document alike_keys(std::size_t others) {
    DocumentBuilder builder;
    bool good = builder.add_file("f.yaml").ok() &&
                builder.begin_map(at(1, 1)).ok() &&
                builder.key("16", ScalarStyle::PLAIN, at(1, 1)).ok() &&
                builder.scalar("a", ScalarStyle::PLAIN, at(1, 1)).ok();
    for (std::size_t i = 0; i < others && good; ++i) {
        good =
            builder.key("k" + std::to_string(i), ScalarStyle::PLAIN, at(1, 1))
                .ok() &&
            builder.scalar("x", ScalarStyle::PLAIN, at(1, 1)).ok();
    }
    good = good && builder.key("0x10", ScalarStyle::PLAIN, at(2, 1)).ok() &&
           builder.scalar("b", ScalarStyle::PLAIN, at(2, 1)).ok() &&
           builder.end_map().ok();
    EXPECT_TRUE(good);
    Result<Document> built = builder.finish();
    if (!built.ok()) {
        ADD_FAILURE() << "the map does not build";
        return sample();
    }
    return std::move(built).value();
}

// Two keys that type alike (`16` and `0x10`, CF-111 after typing) are two
// texts: each is found as itself, in a scanned map and a searched one. A
// key text given twice is refused by the builder (below), so no map holds
// one, and the scan and the search cannot differ on which entry they give.
TEST(Node, KeysThatTypeAlikeAreTwoTexts) {
    for (const std::size_t others : {0U, 10U}) {
        const Document document = alike_keys(others);
        EXPECT_EQ(value_text(document, "16"), "a");
        EXPECT_EQ(value_text(document, "0x10"), "b");
    }
}

TEST(Node, ADuplicateKeyIsRefusedAndTheBuilderStaysFailed) {
    DocumentBuilder builder;
    ASSERT_TRUE(builder.add_file("f.yaml").ok());
    ASSERT_TRUE(builder.begin_map(at(1, 1)).ok());
    ASSERT_TRUE(builder.key("a", ScalarStyle::PLAIN, at(1, 1)).ok());
    ASSERT_TRUE(builder.scalar("1", ScalarStyle::PLAIN, at(1, 4)).ok());
    const Result<NodeId> again =
        builder.key("a", ScalarStyle::SINGLE_QUOTED, at(2, 1));
    ASSERT_FALSE(again.ok());
    EXPECT_EQ(again.status().code(), StatusCode::ALREADY_EXISTS);
    EXPECT_FALSE(builder.scalar("2", ScalarStyle::PLAIN, at(2, 6)).ok());
    EXPECT_EQ(builder.finish().status().code(), StatusCode::ALREADY_EXISTS);
}

// The map {a: 1, b: 2}, or {a: 1, a: 2} if `duplicate`, built with
// `builder`: OK, or the first refusal.
StatusCode build_two_keys(DocumentBuilder& builder, bool duplicate) {
    const bool started = builder.add_file("f.yaml").ok() &&
                         builder.begin_map(at(1, 1)).ok() &&
                         builder.key("a", ScalarStyle::PLAIN, at(1, 1)).ok() &&
                         builder.scalar("1", ScalarStyle::PLAIN, at(1, 4)).ok();
    if (!started) {
        return StatusCode::INTERNAL;
    }
    const Result<NodeId> second =
        builder.key(duplicate ? "a" : "b", ScalarStyle::PLAIN, at(2, 1));
    if (!second.ok()) {
        return second.status().code();
    }
    const bool ended = builder.scalar("2", ScalarStyle::PLAIN, at(2, 4)).ok() &&
                       builder.end_map().ok();
    return ended ? StatusCode::OK : StatusCode::INTERNAL;
}

// True if `one` and `other` hold the same nodes: kind and text, in order.
bool same_nodes(const Document& one, const Document& other) {
    if (one.size() != other.size()) {
        return false;
    }
    for (NodeId node = 0; node < one.size(); ++node) {
        if (one.kind(node) != other.kind(node) ||
            one.text(node) != other.text(node)) {
            return false;
        }
    }
    return true;
}

// The builder of a copy of a validated Document (stage 7, D-192) does not
// look for a duplicate key, which its source cannot hold; it builds the same
// Document as the checking builder does from the same calls.
TEST(Node, ACopyOfAValidatedDocumentSkipsOnlyTheDuplicateCheck) {
    DocumentBuilder checked;
    DocumentBuilder copy{DocumentBuilder::ValidatedSource()};
    ASSERT_EQ(build_two_keys(checked, false), StatusCode::OK);
    ASSERT_EQ(build_two_keys(copy, false), StatusCode::OK);
    const Result<Document> one = checked.finish();
    const Result<Document> other = copy.finish();
    ASSERT_TRUE(one.ok());
    ASSERT_TRUE(other.ok());
    EXPECT_TRUE(same_nodes(one.value(), other.value()));
    EXPECT_EQ(value_text(other.value(), "b"), "2");
    // A default builder still refuses a duplicate; the copy's builder does
    // not look, as its contract says.
    DocumentBuilder checked_again;
    EXPECT_EQ(build_two_keys(checked_again, true), StatusCode::ALREADY_EXISTS);
    DocumentBuilder copy_again{DocumentBuilder::ValidatedSource()};
    EXPECT_EQ(build_two_keys(copy_again, true), StatusCode::OK);
}

TEST(Node, TheBuilderRefusesMisuse) {
    {
        DocumentBuilder builder;
        ASSERT_TRUE(builder.add_file("f.yaml").ok());
        ASSERT_TRUE(builder.begin_map(at(1, 1)).ok());
        // A value where a key is due.
        EXPECT_EQ(
            builder.scalar("x", ScalarStyle::PLAIN, at(1, 1)).status().code(),
            StatusCode::FAILED_PRECONDITION);
    }
    {
        DocumentBuilder builder;
        ASSERT_TRUE(builder.add_file("f.yaml").ok());
        ASSERT_TRUE(builder.begin_map(at(1, 1)).ok());
        ASSERT_TRUE(builder.key("a", ScalarStyle::PLAIN, at(1, 1)).ok());
        // A map ended while its last key waits for a value.
        EXPECT_EQ(builder.end_map().code(), StatusCode::FAILED_PRECONDITION);
    }
    {
        DocumentBuilder builder;
        ASSERT_TRUE(builder.add_file("f.yaml").ok());
        ASSERT_TRUE(builder.begin_sequence(at(1, 1)).ok());
        EXPECT_EQ(builder.end_map().code(), StatusCode::FAILED_PRECONDITION);
    }
    {
        DocumentBuilder builder;
        ASSERT_TRUE(builder.add_file("f.yaml").ok());
        // A file index that was not added.
        EXPECT_EQ(builder.scalar("x", ScalarStyle::PLAIN, at(1, 1, 1))
                      .status()
                      .code(),
                  StatusCode::INVALID_ARGUMENT);
    }
    {
        DocumentBuilder builder;
        ASSERT_TRUE(builder.add_file("f.yaml").ok());
        ASSERT_TRUE(builder.scalar("x", ScalarStyle::PLAIN, at(1, 1)).ok());
        // A second root.
        EXPECT_FALSE(builder.scalar("y", ScalarStyle::PLAIN, at(2, 1)).ok());
    }
    {
        DocumentBuilder builder;
        ASSERT_TRUE(builder.add_file("f.yaml").ok());
        ASSERT_TRUE(builder.begin_sequence(at(1, 1)).ok());
        // Not complete.
        EXPECT_EQ(builder.finish().status().code(),
                  StatusCode::FAILED_PRECONDITION);
    }
    {
        DocumentBuilder builder;
        EXPECT_EQ(builder.finish().status().code(),
                  StatusCode::FAILED_PRECONDITION);
    }
}

TEST(Node, TheBuilderCanBeUsedAgainAfterFinish) {
    DocumentBuilder builder;
    ASSERT_TRUE(builder.add_file("f.yaml").ok());
    ASSERT_TRUE(builder.scalar("x", ScalarStyle::PLAIN, at(1, 1)).ok());
    ASSERT_TRUE(builder.finish().ok());
    EXPECT_EQ(builder.size(), 0U);
    ASSERT_TRUE(builder.add_file("g.yaml").ok());
    ASSERT_TRUE(builder.scalar("y", ScalarStyle::PLAIN, at(1, 1)).ok());
    const Result<Document> second = builder.finish();
    ASSERT_TRUE(second.ok());
    EXPECT_EQ(second.value().files().size(), 1U);
    EXPECT_EQ(second.value().text(second.value().root()), "y");
}

}  // namespace
}  // namespace scada::conf
