#include "scada/common/json_strings.h"

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace scada::json {
namespace {

// The tokens of `input` in a compact text form, or "error <code> at <n>":
// `{` `}` `[` `]` `k:<text>` `s:<text>` `null` `end`.
// More tokens than any input of these tests has.
constexpr int MAX_TOKENS = 10000;

std::string tokens(std::string_view input, const ReaderLimits& limits = {}) {
    Reader reader(input, limits);
    std::string out;
    for (int guard = 0; guard < MAX_TOKENS; ++guard) {
        const Result<Token> token = reader.next();
        if (!token.ok()) {
            if (!out.empty()) {
                out += ' ';
            }
            out += "error ";
            out += to_string(token.status().code());
            out += " at " + std::to_string(reader.offset());
            return out;
        }
        if (!out.empty()) {
            out += ' ';
        }
        switch (token.value()) {
            case Token::BEGIN_OBJECT:
                out += '{';
                break;
            case Token::END_OBJECT:
                out += '}';
                break;
            case Token::BEGIN_ARRAY:
                out += '[';
                break;
            case Token::END_ARRAY:
                out += ']';
                break;
            case Token::KEY:
                out += "k:" + std::string(reader.text());
                break;
            case Token::STRING:
                out += "s:" + std::string(reader.text());
                break;
            case Token::NULL_VALUE:
                out += "null";
                break;
            case Token::END:
                out += "end";
                return out;
        }
    }
    return "loop";
}

TEST(JsonReader, ReadsObjectsArraysAndStrings) {
    EXPECT_EQ(tokens(R"({"a": "b", "c": ["d", [], {}]})"),
              "{ k:a s:b k:c [ s:d [ ] { } ] } end");
    EXPECT_EQ(tokens(" \t\r\n\"x\" \n"), "s:x end");
    EXPECT_EQ(tokens("[]"), "[ ] end");
    EXPECT_EQ(tokens("{}"), "{ } end");
}

TEST(JsonReader, RefusesEverythingButStringsByDefault) {
    for (const std::string_view input :
         {"1", "[1]", "true", "false", "null", R"({"a": null})", "-0",
          R"({"a": 1.5})", "[true]"}) {
        EXPECT_NE(tokens(input).find("error DATA_CORRUPT"), std::string::npos)
            << input;
    }
}

TEST(JsonReader, NullOnlyWhenAllowed) {
    ReaderLimits limits;
    limits.allow_null = true;
    EXPECT_EQ(tokens(R"({"a": null})", limits), "{ k:a null } end");
    EXPECT_EQ(tokens("nul", limits), "error DATA_CORRUPT at 0");
    EXPECT_EQ(tokens("nullx", limits), "null error DATA_CORRUPT at 4");
}

TEST(JsonReader, RefusesSyntaxOutsideTheSubset) {
    struct Case {
        std::string_view input;
        std::string_view expected;
    };
    for (const Case& one : std::vector<Case>{
             {"", "error DATA_CORRUPT at 0"},
             {"   ", "error DATA_CORRUPT at 3"},
             {"\xEF\xBB\xBF\"a\"", "error DATA_CORRUPT at 0"},  // a BOM
             {R"(["a",])", "[ s:a error DATA_CORRUPT at 5"},
             {R"({"a":"b",})", "{ k:a s:b error DATA_CORRUPT at 9"},
             {R"(["a" "b"])", "[ s:a error DATA_CORRUPT at 5"},
             {R"({"a" "b"})", "{ error DATA_CORRUPT at 5"},
             {R"({"a":})", "{ k:a error DATA_CORRUPT at 5"},
             {R"({"a"})", "{ error DATA_CORRUPT at 4"},
             {R"({,})", "{ error DATA_CORRUPT at 1"},
             {R"([,])", "[ error DATA_CORRUPT at 1"},
             {R"(["a"]])", "[ s:a ] error DATA_CORRUPT at 5"},
             {R"("a" "b")", "s:a error DATA_CORRUPT at 4"},
             {R"(['a'])", "[ error DATA_CORRUPT at 1"},
             {R"({a:"b"})", "{ error DATA_CORRUPT at 1"},
             {"[\"a\"\f]", "[ s:a error DATA_CORRUPT at 4"},  // form feed
             {"[\"a\"", "[ s:a error DATA_CORRUPT at 4"},     // cut short
             {"[\"a", "[ error DATA_CORRUPT at 3"},
             {R"({"a":"b")", "{ k:a s:b error DATA_CORRUPT at 8"},
         }) {
        EXPECT_EQ(tokens(one.input), one.expected) << one.input;
    }
}

TEST(JsonReader, Escapes) {
    EXPECT_EQ(tokens(R"("\"\\\/\b\f\n\r\t")"), "s:\"\\/\b\f\n\r\t end");
    EXPECT_EQ(tokens(R"("a\u00e9b")"),
              "s:a\xC3\xA9"
              "b end");
    EXPECT_EQ(tokens(R"("\u20AC")"), "s:\xE2\x82\xAC end");
    // A surrogate pair is one code point.
    EXPECT_EQ(tokens(R"("\ud83d\ude00")"), "s:\xF0\x9F\x98\x80 end");
    for (const std::string_view input :
         {R"("\x41")", R"("\a")", R"("\u12")", R"("\u12G4")", R"("\ud83d")",
          R"("\ud83dx")", R"("\ud83d\n")", R"("\ud83d\u0041")", R"("\ude00")",
          R"("\u0000")", R"("\U0041")", R"("\)"}) {
        EXPECT_EQ(tokens(input).substr(0, 18), "error DATA_CORRUPT") << input;
    }
}

// A high surrogate makes a pair only with a low one in a \u escape.
TEST(JsonReader, SurrogatePairs) {
    EXPECT_EQ(tokens(R"("\ud83d\udc00")"), "s:\xF0\x9F\x90\x80 end");
    // A high surrogate followed by the low one in another escape than \u,
    // or by a second high surrogate, is no pair.
    for (const std::string_view input :
         {R"("\ud83d\xdc00")", R"("\ud83d\ud83d")", R"("\ud83d\\udc00")"}) {
        EXPECT_EQ(tokens(input).substr(0, 18), "error DATA_CORRUPT") << input;
    }
}

TEST(JsonReader, RefusesRawControlsAndBadUtf8) {
    for (const std::string_view input : {
             std::string_view("\"a\nb\"", 5),
             std::string_view("\"a\tb\"", 5),
             std::string_view("\"a\0b\"", 5),
         }) {
        EXPECT_EQ(tokens(input), "error DATA_CORRUPT at 2") << input;
    }
    for (const std::string_view input : {
             std::string_view("\"\x80\"", 3),          // a lone continuation
             std::string_view("\"\xC0\xAF\"", 4),      // overlong
             std::string_view("\"\xE0\x80\xAF\"", 5),  // overlong
             std::string_view("\"\xED\xA0\x80\"", 5),  // a surrogate
             std::string_view("\"\xF4\x90\x80\x80\"", 6),  // above U+10FFFF
             std::string_view("\"\xF0\x8F\xBF\xBF\"", 6),  // overlong
             std::string_view("\"\xF5\x80\x80\x80\"", 6),
             std::string_view("\"\xE2\x82\"", 4),  // cut short
         }) {
        EXPECT_EQ(tokens(input), "error DATA_CORRUPT at 1") << input;
    }
    EXPECT_EQ(tokens("\"\xF0\x9F\x98\x80\""), "s:\xF0\x9F\x98\x80 end");
    EXPECT_EQ(tokens("\"\xEF\xBF\xBF\""), "s:\xEF\xBF\xBF end");
}

TEST(JsonReader, RefusesADuplicateKey) {
    EXPECT_EQ(tokens(R"({"a":"1","a":"2"})"),
              "{ k:a s:1 error DATA_CORRUPT at 9");
    // The same key text written with an escape is the same key.
    EXPECT_EQ(tokens(R"({"a":"1","\u0061":"2"})"),
              "{ k:a s:1 error DATA_CORRUPT at 9");
    // Keys of different objects do not meet.
    EXPECT_EQ(tokens(R"({"a":{"a":"1"},"b":"2"})"),
              "{ k:a { k:a s:1 } k:b s:2 } end");
}

TEST(JsonReader, Limits) {
    ReaderLimits limits;
    limits.bytes = std::string_view(R"(["ab"])").size();
    EXPECT_EQ(tokens(R"(["ab"])", limits), "[ s:ab ] end");
    EXPECT_EQ(tokens(R"([ "ab"])", limits), "error OUT_OF_RANGE at 0");

    limits = {};
    limits.depth = 2;
    EXPECT_EQ(tokens("[[]]", limits), "[ [ ] ] end");
    EXPECT_EQ(tokens("[[[]]]", limits), "[ [ error OUT_OF_RANGE at 2");

    limits = {};
    limits.string_bytes = 3;
    limits.key_bytes = 2;
    EXPECT_EQ(tokens(R"({"ab":"cde"})", limits), "{ k:ab s:cde } end");
    EXPECT_EQ(tokens(R"(["abcd"])", limits), "[ error OUT_OF_RANGE at 1");
    EXPECT_EQ(tokens(R"({"abc":"d"})", limits), "{ error OUT_OF_RANGE at 1");
    // The limit is on the text after unescaping: 3 bytes in 6 characters.
    EXPECT_EQ(tokens(R"(["\u00e9a"])", limits),
              "[ s:\xC3\xA9"
              "a ] end");
}

TEST(JsonReader, AnErrorStays) {
    Reader reader(R"(["a" x "b"])", {});
    ASSERT_TRUE(reader.next().ok());
    ASSERT_TRUE(reader.next().ok());
    EXPECT_FALSE(reader.next().ok());
    EXPECT_FALSE(reader.next().ok());
    EXPECT_EQ(reader.offset(), 5U);
}

TEST(JsonWriter, WritesAndReadsBack) {
    Writer writer;
    writer.begin_object();
    writer.key("a");
    writer.string("x\"y\\z\n\t\x01\xC3\xA9");
    writer.key("b");
    writer.begin_array();
    writer.string("");
    writer.begin_object();
    writer.end_object();
    writer.begin_array();
    writer.end_array();
    writer.end_array();
    writer.end_object();
    const Result<std::string> text = writer.finish();
    ASSERT_TRUE(text.ok());
    EXPECT_EQ(text.value(),
              "{\"a\":\"x\\\"y\\\\z\\n\\t\\u0001\xC3\xA9\",\"b\":[\"\",{},[]]}"
              "\n");
    EXPECT_EQ(tokens(text.value()),
              "{ k:a s:x\"y\\z\n\t\x01\xC3\xA9 k:b [ s: { } [ ] ] } end");
}

TEST(JsonWriter, LineBreaksWhereAsked) {
    Writer writer;
    writer.begin_object(true);
    writer.key("a");
    writer.begin_array();
    writer.string("1");
    writer.string("2");
    writer.end_array();
    writer.key("b");
    writer.null();
    writer.end_object();
    const Result<std::string> text = writer.finish();
    ASSERT_TRUE(text.ok());
    EXPECT_EQ(text.value(), "{\n\"a\":[\"1\",\"2\"],\n\"b\":null\n}\n");
}

TEST(JsonWriter, RefusesMisuseAndBadText) {
    {
        Writer writer;
        writer.begin_object();
        writer.string("a");  // a value where a key is due
        EXPECT_FALSE(writer.finish().ok());
    }
    {
        Writer writer;
        writer.begin_array();
        writer.key("a");
        EXPECT_FALSE(writer.finish().ok());
    }
    {
        Writer writer;
        writer.begin_array();
        writer.end_object();
        EXPECT_FALSE(writer.finish().ok());
    }
    {
        Writer writer;
        writer.begin_array();  // never ended
        EXPECT_FALSE(writer.finish().ok());
    }
    {
        Writer writer;
        writer.string("a");
        writer.string("b");  // a second value
        EXPECT_FALSE(writer.finish().ok());
    }
    {
        Writer writer;
        writer.string(std::string_view("a\0b", 3));
        EXPECT_FALSE(writer.finish().ok());
    }
    {
        Writer writer;
        writer.string("\xFF");
        EXPECT_FALSE(writer.finish().ok());
    }
    {
        Writer writer;
        EXPECT_FALSE(writer.finish().ok());  // nothing written
    }
}

// A value where a key is due, the object then ended: refused all the same.
TEST(JsonWriter, RefusesAValueWhereAKeyIsDueAndTheObjectEnded) {
    Writer writer;
    writer.begin_object();
    writer.string("a");
    writer.end_object();
    EXPECT_FALSE(writer.finish().ok());
}

// A refused string writes nothing: the output is what it was before, and
// every later call fails.
TEST(JsonWriter, ARefusedStringLeavesTheOutputUnchanged) {
    for (const std::string_view bad :
         {std::string_view("\x80"), std::string_view("ab\x80"),
          std::string_view("a\"\x80"), std::string_view("a\0b", 3),
          std::string_view("\xC3")}) {
        Writer writer;
        writer.begin_array();
        writer.string("ok");
        const std::size_t before = writer.size();
        writer.string(bad);
        EXPECT_EQ(writer.size(), before) << bad;
        writer.end_array();
        EXPECT_EQ(writer.size(), before) << bad;
        EXPECT_FALSE(writer.finish().ok()) << bad;
    }
}

// The same for a refused key: neither its separator nor its colon stays.
TEST(JsonWriter, ARefusedKeyLeavesTheOutputUnchanged) {
    Writer writer;
    writer.begin_object();
    writer.key("a");
    writer.string("1");
    const std::size_t before = writer.size();
    writer.key("b\x80");
    EXPECT_EQ(writer.size(), before);
    EXPECT_FALSE(writer.finish().ok());
}

TEST(JsonWriter, RefusesAKeyAfterAKeyAndAnEndAfterAKey) {
    {
        Writer writer;
        writer.begin_object();
        writer.key("a");
        writer.key("b");
        EXPECT_FALSE(writer.finish().ok());
    }
    {
        Writer writer;
        writer.begin_object();
        writer.key("a");
        writer.end_object();
        EXPECT_FALSE(writer.finish().ok());
    }
}

// The writer refuses a key its object has, as the reader would.
TEST(JsonWriter, RefusesADuplicateKey) {
    Writer writer;
    writer.begin_object();
    writer.key("a");
    writer.string("1");
    writer.key("a");
    writer.string("2");
    writer.end_object();
    EXPECT_FALSE(writer.finish().ok());
    // The same key in another object is no duplicate.
    Writer nested;
    nested.begin_object();
    nested.key("a");
    nested.begin_object();
    nested.key("a");
    nested.string("1");
    nested.end_object();
    nested.end_object();
    EXPECT_TRUE(nested.finish().ok());
}

TEST(JsonWriter, EmptyContainersWithLineBreaks) {
    {
        Writer writer;
        writer.begin_object(true);
        writer.end_object();
        const Result<std::string> text = writer.finish();
        EXPECT_EQ(text.ok() ? text.value() : std::string(), "{}\n");
    }
    {
        Writer writer;
        writer.begin_object(true);
        writer.key("a");
        writer.begin_array(true);
        writer.end_array();
        writer.end_object();
        const Result<std::string> text = writer.finish();
        EXPECT_EQ(text.ok() ? text.value() : std::string(), "{\n\"a\":[]\n}\n");
    }
}

// An object of `count` keys `k0`, `k1`, ... with string values.
std::string object_of(std::size_t count) {
    std::string text = "{";
    for (std::size_t i = 0; i < count; ++i) {
        text += (i == 0 ? R"("k)" : R"(,"k)") + std::to_string(i) + R"(":"v")";
    }
    return text + "}";
}

// True if `input` is read to its end with the default limits but its size.
bool reads_whole(std::string_view input) {
    ReaderLimits limits;
    limits.bytes = input.size();
    Reader reader(input, limits);
    while (true) {
        const Result<Token> token = reader.next();
        if (!token.ok()) {
            return false;
        }
        if (token.value() == Token::END) {
            return true;
        }
    }
}

// The keys held for the duplicate check are bounded, for one object and
// for every object open at once; an object's keys go when it closes.
TEST(JsonReader, TheKeysHeldAreBounded) {
    ReaderLimits limits;
    limits.keys = 3;
    EXPECT_EQ(tokens(object_of(3), limits).substr(0, 1), "{");
    EXPECT_NE(tokens(object_of(3), limits).find("end"), std::string::npos);
    EXPECT_NE(tokens(object_of(4), limits).find("error OUT_OF_RANGE"),
              std::string::npos);
    // Two keys outside and two inside: four held at once.
    EXPECT_NE(tokens(R"({"a":"1","b":{"c":"2","d":"3"}})", limits)
                  .find("error OUT_OF_RANGE"),
              std::string::npos);
    // Two siblings of three keys each: three at most held at once.
    EXPECT_NE(tokens(R"([{"a":"1","b":"2","c":"3"},{"a":"1","b":"2","c":"3"}])",
                     limits)
                  .find("end"),
              std::string::npos);
    // The default is the 65,536 entries of a map (1.3).
    EXPECT_TRUE(reads_whole(object_of(DEFAULT_MAX_KEYS)));
    EXPECT_FALSE(reads_whole(object_of(DEFAULT_MAX_KEYS + 1)));
}

TEST(JsonText, Valid) {
    EXPECT_TRUE(valid_text(""));
    EXPECT_TRUE(valid_text("abc\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80"));
    EXPECT_FALSE(valid_text(std::string_view("\0", 1)));
    EXPECT_FALSE(valid_text("\xC3"));
    // A lone continuation byte, alone and after ASCII.
    EXPECT_FALSE(valid_text("\x80"));
    EXPECT_FALSE(valid_text("abc\x80"));
    Writer writer;
    writer.string("\x80");
    EXPECT_FALSE(writer.finish().ok());
    EXPECT_FALSE(valid_text("\xED\xBF\xBF"));
}

}  // namespace
}  // namespace scada::json
