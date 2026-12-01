#include "scada/conf/tag_set_names.h"

#include "scada/common/json_strings.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/names.h"
#include "scada/conf/tag_set.h"
#include "scada/tag/tag_set.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::conf {

namespace {

constexpr std::string_view FORMAT = "scada-tag-set-names";
constexpr std::string_view FORMAT_VERSION = "1";
constexpr std::size_t HASH_DIGITS = 64;
// The document, the names map and one entry.
constexpr std::size_t DEPTH = 3;

struct KindText {
    GeneratedKind kind;
    std::string_view text;
};
constexpr std::array<KindText, 4> KINDS{{
    {.kind = GeneratedKind::PROCESS, .text = "process"},
    {.kind = GeneratedKind::CHANNEL, .text = "channel"},
    {.kind = GeneratedKind::TASK, .text = "task"},
    {.kind = GeneratedKind::SCAN, .text = "scan"},
}};

std::string_view kind_text(GeneratedKind kind) noexcept {
    for (const KindText& entry : KINDS) {
        if (entry.kind == kind) {
            return entry.text;
        }
    }
    return {};
}

std::optional<GeneratedKind> kind_of(std::string_view text) noexcept {
    for (const KindText& entry : KINDS) {
        if (entry.text == text) {
            return entry.kind;
        }
    }
    return std::nullopt;
}

bool is_hash(std::string_view text) noexcept {
    return text.size() == HASH_DIGITS &&
           std::ranges::all_of(text, [](char chr) {
               return (chr >= '0' && chr <= '9') || (chr >= 'a' && chr <= 'f');
           });
}

// Why an entry is not one the file may hold; nullptr if it may.
const char* entry_problem(std::string_view name,
                          const GeneratedName& entry) noexcept {
    if (!scada::tag::is_valid_name(name,
                                   scada::tag::MAX_SHORT_NAME_LENGTH)) {
        return "a name outside the names of the tag database";
    }
    bool of_ok = false;
    switch (entry.kind) {
        case GeneratedKind::PROCESS:
            of_ok = is_process_name(entry.of);
            break;
        case GeneratedKind::SCAN:
            of_ok = entry.of == "io";
            break;
        case GeneratedKind::CHANNEL:
        case GeneratedKind::TASK:
            of_ok = is_identifier(entry.of);
            break;
    }
    if (!of_ok) {
        return "what a name stands for is not a name of its kind";
    }
    if (!entry.protocol.empty() && !is_protocol_name(entry.protocol)) {
        return "a protocol that is not a protocol name";
    }
    return nullptr;
}

// Reads the file, one token at a time, in the one order it may have.
class Parser {
public:
    Parser(std::string_view text, std::string& detail)
        : reader_(text, limits()), detail_(&detail) {}

    Result<TagSetNames> run() {
        TagSetNames out;
        if (!expect(json::Token::BEGIN_OBJECT) ||
            !member("format", FORMAT) ||
            !member("format_version", FORMAT_VERSION) ||
            !expect_key("config_hash") || !expect(json::Token::STRING)) {
            return failure();
        }
        out.config_hash = std::string(reader_.text());
        if (!is_hash(out.config_hash)) {
            return refuse("config_hash is not 64 lower-case hex digits");
        }
        if (!expect_key("names") || !expect(json::Token::BEGIN_OBJECT)) {
            return failure();
        }
        while (true) {
            const Result<json::Token> token = next();
            if (!token.ok()) {
                return failure();
            }
            if (token.value() == json::Token::END_OBJECT) {
                break;
            }
            if (token.value() != json::Token::KEY) {
                return refuse("the file is not in its form");
            }
            if (out.names.size() == MAX_TAG_SET_NAMES) {
                *detail_ = "more names than a tag set has";
                return Status(StatusCode::OUT_OF_RANGE,
                              "tag-set-names.json holds too many names");
            }
            std::string name(reader_.text());
            std::optional<GeneratedName> entry = read_entry();
            if (!entry) {
                return failure();
            }
            if (const char* problem = entry_problem(name, *entry)) {
                return refuse(std::string(problem) + ": " + name);
            }
            // The reader refuses a duplicate key.
            out.names.emplace(std::move(name), std::move(*entry));
        }
        if (!expect(json::Token::END_OBJECT) || !expect(json::Token::END)) {
            return failure();
        }
        return out;
    }

private:
    static json::ReaderLimits limits() {
        json::ReaderLimits limits;
        limits.bytes = MAX_TAG_SET_NAMES_BYTES;
        limits.depth = DEPTH;
        limits.string_bytes = HASH_DIGITS;
        limits.key_bytes = scada::tag::MAX_SHORT_NAME_LENGTH;
        // The names, the document's four members and an entry's three.
        limits.keys = MAX_TAG_SET_NAMES + 4 + 3;
        return limits;
    }

    std::optional<GeneratedName> read_entry() {
        GeneratedName entry;
        if (!expect(json::Token::BEGIN_OBJECT) || !expect_key("kind") ||
            !expect(json::Token::STRING)) {
            return std::nullopt;
        }
        const std::optional<GeneratedKind> kind = kind_of(reader_.text());
        if (!kind) {
            static_cast<void>(refuse("a kind that is not one of the four"));
            return std::nullopt;
        }
        entry.kind = *kind;
        if (!expect_key("of") || !expect(json::Token::STRING)) {
            return std::nullopt;
        }
        entry.of = std::string(reader_.text());
        if (!expect_key("protocol") || !expect(json::Token::STRING)) {
            return std::nullopt;
        }
        entry.protocol = std::string(reader_.text());
        if (!expect(json::Token::END_OBJECT)) {
            return std::nullopt;
        }
        return entry;
    }

    Result<json::Token> next() {
        Result<json::Token> token = reader_.next();
        if (!token.ok()) {
            status_ = token.status();
            *detail_ = std::string(token.status().message()) + " at byte " +
                       std::to_string(reader_.offset());
        }
        return token;
    }

    bool expect(json::Token wanted) {
        const Result<json::Token> token = next();
        if (!token.ok()) {
            return false;
        }
        if (token.value() != wanted) {
            static_cast<void>(refuse("the file is not in its form"));
            return false;
        }
        return true;
    }

    bool expect_key(std::string_view key) {
        if (!expect(json::Token::KEY)) {
            return false;
        }
        if (reader_.text() != key) {
            static_cast<void>(
                refuse("the member " + std::string(key) + " is not next"));
            return false;
        }
        return true;
    }

    bool member(std::string_view key, std::string_view value) {
        if (!expect_key(key) || !expect(json::Token::STRING)) {
            return false;
        }
        if (reader_.text() != value) {
            static_cast<void>(refuse(std::string(key) + " is not " +
                                     std::string(value)));
            return false;
        }
        return true;
    }

    Status refuse(std::string text) {
        *detail_ = std::move(text);
        status_ = Status(StatusCode::DATA_CORRUPT,
                         "tag-set-names.json is not in its form");
        return status_;
    }

    [[nodiscard]] Status failure() const { return status_; }

    json::Reader reader_;
    std::string* detail_;
    Status status_;
};

}  // namespace

Result<std::string> write_tag_set_names(const TagSetNames& names) {
    if (!is_hash(names.config_hash) ||
        names.names.size() > MAX_TAG_SET_NAMES) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "a config_hash or a number of names the file may not "
                      "hold");
    }
    json::Writer writer;
    writer.begin_object(true);
    writer.key("format");
    writer.string(FORMAT);
    writer.key("format_version");
    writer.string(FORMAT_VERSION);
    writer.key("config_hash");
    writer.string(names.config_hash);
    writer.key("names");
    writer.begin_object(true);
    for (const auto& [name, entry] : names.names) {
        if (entry_problem(name, entry) != nullptr) {
            return Status(StatusCode::INVALID_ARGUMENT,
                          "a name the file may not hold");
        }
        writer.key(name);
        writer.begin_object();
        writer.key("kind");
        writer.string(kind_text(entry.kind));
        writer.key("of");
        writer.string(entry.of);
        writer.key("protocol");
        writer.string(entry.protocol);
        writer.end_object();
    }
    writer.end_object();
    writer.end_object();
    Result<std::string> text = writer.finish();
    if (text.ok() && text.value().size() > MAX_TAG_SET_NAMES_BYTES) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the names exceed the file's bound");
    }
    return text;
}

Result<TagSetNames> parse_tag_set_names(std::string_view text,
                                        std::string& detail) {
    Parser parser(text, detail);
    return parser.run();
}

}  // namespace scada::conf
