// Validation's survives_scaling against the driver framework's to_raw_value
// (configuration schemas 7.2; driver interface contract 8.4): one shared
// set of golden vectors, run by both test suites (the committee on the
// 8a-2c plan). The vectors are the `write` lines of the driver's shared
// file (libs/scada-driver/tests/golden/driver-vectors.txt, whose header
// states the format). This test runs every `write` line whose rule is a
// scaling alone (`tag`, `gain`, `offset`, `gain_i`, `offset_i`,
// `divide_by`), or a BOOL point's (`invert` too), and whose value
// validation can write as text: validation
// must accept exactly the values the driver writes, and refuse the values
// it refuses. A line of either kind that does not parse fails the test.

#include "output_values.h"

#include <gtest/gtest.h>

#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace scada::conf {
namespace {

// A rule of the file that is a scaling alone, its texts owned here.
struct ScalingRule {
    std::string tag;
    std::string gain;
    std::string offset;
    std::string divide_by;
};

std::vector<std::string> words_of(std::string text) {
    const std::size_t hash = text.find('#');
    if (hash != std::string::npos) {
        text.erase(hash);
    }
    std::istringstream words(text);
    std::vector<std::string> fields;
    for (std::string word; words >> word;) {
        fields.push_back(word);
    }
    return fields;
}

// `rules <name> <key>=<value>...`: a scaling rule, or nothing when it has a
// key other than a scaling's (a marker, an enumeration, `invert`, ...) or
// a tag that is no number.
std::optional<ScalingRule> scaling_of(const std::vector<std::string>& fields) {
    static const std::set<std::string> TAGS{"int64", "uint64", "float64",
                                            "bool"};
    ScalingRule rule;
    for (std::size_t index = 2; index < fields.size(); ++index) {
        const std::string& field = fields[index];
        const std::size_t equals = field.find('=');
        if (equals == std::string::npos) {
            if (field == "invert") {
                continue;  // a BOOL point's, which no scaling touches
            }
            return std::nullopt;
        }
        const std::string key = field.substr(0, equals);
        const std::string value = field.substr(equals + 1);
        if (key == "tag") {
            rule.tag = value;
        } else if (key == "gain" || key == "gain_i") {
            rule.gain = value;
        } else if (key == "offset" || key == "offset_i") {
            rule.offset = value;
        } else if (key == "divide_by") {
            rule.divide_by = value;
        } else if (key == "raw_type") {
            continue;  // the raw type, which the scaling does not take
        } else {
            return std::nullopt;
        }
    }
    if (!TAGS.contains(rule.tag)) {
        return std::nullopt;
    }
    return rule;
}

// The raw type's name (2.3) of `<kind>:<width>`.
std::optional<std::string> raw_name(std::string_view text) {
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view kind = text.substr(0, colon);
    const std::string width(text.substr(colon + 1));
    if (kind == "signed") {
        return "int" + width;
    }
    if (kind == "unsigned") {
        return "uint" + width;
    }
    if (kind == "float") {
        return "float" + width;
    }
    if (kind == "bool") {
        return "bool";
    }
    return std::nullopt;
}

// The text validation reads for `<type>:<payload>`: the integer as
// written, or the binary64 as the shortest fixed decimal that reads back
// as the same bits. Nothing for a value no text gives (NaN, an infinity)
// or one that does not parse.
std::optional<std::string> value_text(std::string_view value) {
    const std::size_t colon = value.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view type = value.substr(0, colon);
    const std::string_view payload = value.substr(colon + 1);
    if (type == "int64" || type == "uint64") {
        return std::string(payload);
    }
    if (type == "bool") {
        return payload == "1" ? "true" : "false";
    }
    if (type != "float64" || !payload.starts_with("0x")) {
        return std::nullopt;
    }
    std::uint64_t bits = 0;
    const std::string_view hex = payload.substr(2);
    const auto [end, error] =
        std::from_chars(hex.data(), hex.data() + hex.size(), bits, 16);
    if (error != std::errc{} || end != hex.data() + hex.size()) {
        return std::nullopt;
    }
    const auto number = std::bit_cast<double>(bits);
    if (!std::isfinite(number)) {
        return std::nullopt;
    }
    constexpr std::size_t MOST_DIGITS = 400;
    std::string text(MOST_DIGITS, '\0');
    const auto written = std::to_chars(text.data(), std::to_address(text.end()),
                                       number, std::chars_format::fixed);
    if (written.ec != std::errc{}) {
        return std::nullopt;
    }
    text.resize(static_cast<std::size_t>(written.ptr - text.data()));
    return text;
}

// `<key>=<value>` of the fields before the arrow.
std::string field_value(const std::vector<std::string>& fields,
                        std::string_view key) {
    for (const std::string& field : fields) {
        if (field == "->") {
            break;
        }
        if (field.starts_with(key) && field.size() > key.size() &&
            field[key.size()] == '=') {
            return field.substr(key.size() + 1);
        }
    }
    return {};
}

struct Counts {
    int run = 0;
    int skipped = 0;
};

// Runs one `write` line of a scaling rule.
void run_write(const ScalingRule& rule, const std::vector<std::string>& fields,
               int line, Counts& counts) {
    const std::string value = field_value(fields, "value");
    const std::string raw_type = field_value(fields, "raw_type");
    std::size_t arrow = 0;
    while (arrow < fields.size() && fields[arrow] != "->") {
        ++arrow;
    }
    if (value.empty() || raw_type.empty() || arrow + 1 >= fields.size()) {
        ADD_FAILURE() << "line " << line << " does not parse";
        return;
    }
    const std::optional<std::string> raw = raw_name(raw_type);
    const std::optional<std::string> text = value_text(value);
    if (!raw || !text) {
        ++counts.skipped;  // a value no text gives
        return;
    }
    const bool written = fields[arrow + 1] != "refused";
    const Scaling scaling{
        .gain = rule.gain, .offset = rule.offset, .divide_by = rule.divide_by};
    EXPECT_EQ(survives_scaling(*text, rule.tag, *raw, scaling), written)
        << "line " << line << ": " << *text << " as " << rule.tag << " into "
        << *raw;
    ++counts.run;
}

TEST(ScalingVectors, ValidationAcceptsExactlyWhatTheDriverWrites) {
    std::ifstream file(SCADA_SHARED_DRIVER_VECTORS);
    ASSERT_TRUE(file.is_open()) << SCADA_SHARED_DRIVER_VECTORS;
    std::map<std::string, std::optional<ScalingRule>> rules;
    Counts counts;
    std::string text;
    int line = 0;
    while (std::getline(file, text)) {
        ++line;
        const std::vector<std::string> fields = words_of(text);
        if (fields.size() < 2) {
            continue;
        }
        if (fields[0] == "rules") {
            rules[fields[1]] = scaling_of(fields);
            continue;
        }
        if (fields[0] != "write") {
            continue;
        }
        const auto rule = rules.find(fields[1]);
        if (rule == rules.end()) {
            ADD_FAILURE() << "line " << line << " names no rule";
            continue;
        }
        const std::optional<ScalingRule>& scaling = rule->second;
        if (!scaling) {
            ++counts.skipped;  // not a scaling alone
            continue;
        }
        run_write(*scaling, fields, line, counts);
    }
    // The file holds at least the 31 lines this test was written against;
    // fewer means lines are skipped silently.
    constexpr int AT_LEAST = 31;
    EXPECT_GE(counts.run, AT_LEAST) << "skipped " << counts.skipped;
}

}  // namespace
}  // namespace scada::conf
