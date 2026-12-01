// Validation against the compile on the same random devices (the review of
// PR 248): configuration schemas 0.13 bound the health rules of a point by
// 16 (CF-617) and resolve `applies_to` in a way the compile repeats
// (D-204). Each device is written twice, as a template for validation
// (`validate_and_expand`) and as the expanded file the compile reads, and
// both must give the same answer: accepted by both, or refused by both,
// and on CF-617 for the same point at the same rule. The one difference
// allowed is a pattern that matches nothing where its rule already holds
// every point: validation still matches it (CF-311), the compile skips it.
// A fixed seed and small devices: deterministic, and quick.

#include "compile_fixture.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace scada::driver {
namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t SEED = 0x5ca1'ab1e'0248;
// The first 60 devices of the seed reach every outcome too; the
// sanitizers make each case about 12 times slower (the review of PR 248).
#if defined(SCADA_TEST_SANITIZER)
constexpr int CASES = 60;
#else
constexpr int CASES = 300;
#endif
constexpr std::size_t MIN_POINTS = 2;
constexpr std::size_t MAX_POINTS = 12;
constexpr std::size_t MAX_RULES = 24;
constexpr std::size_t MAX_ENTRIES = 3;
constexpr std::size_t MAX_HEALTH_POINTS = 3;
constexpr unsigned DIGITS = 10;
constexpr unsigned PERCENT = 100;
constexpr unsigned ALL_PERCENT = 40;
// Of a rule's list: now and then `[ "*", <no match> ]`, whose second
// pattern the compile skips; of its entries, names, patterns made from a
// name, and patterns that match nothing.
constexpr unsigned SKIP_PERCENT = 6;
constexpr unsigned NAME_PERCENT = 45;
constexpr unsigned NO_MATCH_PERCENT = 5;
constexpr unsigned PATTERN_FORMS = 4;
// The line of the first rule: in the template, after its three header
// lines, the points, `bit_order` and `health:`; in the expanded file,
// after the eight lines before the points (compile_fixture.h).
constexpr std::size_t TEMPLATE_HEADER_LINES = 3;
constexpr std::size_t TEMPLATE_LINES_BEFORE_RULES = 3;
constexpr std::size_t EXPANDED_FIRST_RULE_LINE = 9;

constexpr std::array<std::string_view, 5> PREFIXES{"a", "b", "ab", "ba", "h"};
// Patterns that match no name the devices can have.
constexpr std::array<std::string_view, 3> NO_MATCH{"z*", "?z", "a?b"};

// One entry of `applies_to`: a point's name, or a pattern.
struct Entry {
    std::string text;
    bool pattern = false;
};

struct Rule {
    std::string health_point;
    bool all = false;
    std::vector<Entry> entries;
};

struct Device {
    std::vector<std::string> points;
    std::vector<Rule> rules;
};

class Random {
public:
    explicit Random(std::uint64_t seed) : engine_(seed) {}
    // 0 to `count` - 1; the modulo of the engine's output, so the same on
    // every standard library.
    std::size_t below(std::size_t count) {
        return static_cast<std::size_t>(engine_() % count);
    }
    bool percent(unsigned chance) { return below(PERCENT) < chance; }

private:
    std::mt19937_64 engine_;
};

// A pattern that matches `name`: `*`, a prefix and `*`, `*` and a suffix,
// or the name with one character `?`.
std::string pattern_of(Random& random, const std::string& name) {
    const std::size_t cut = random.below(name.size());
    switch (random.below(PATTERN_FORMS)) {
        case 0:
            return "*";
        case 1:
            return name.substr(0, cut) + "*";
        case 2:
            return "*" + name.substr(cut);
        default: {
            std::string text = name;
            text[cut] = '?';
            return text;
        }
    }
}

std::string no_match(Random& random) {
    return std::string(NO_MATCH.at(random.below(NO_MATCH.size())));
}

Device random_device(Random& random) {
    Device device;
    const std::size_t points =
        MIN_POINTS + random.below(MAX_POINTS - MIN_POINTS + 1);
    std::set<std::string> names;
    while (names.size() < points) {
        names.insert(std::string(PREFIXES.at(random.below(PREFIXES.size()))) +
                     std::to_string(random.below(DIGITS)));
    }
    device.points.assign(names.begin(), names.end());
    const std::size_t health_points =
        1 + random.below(std::min(MAX_HEALTH_POINTS, points - 1));
    const std::size_t rules = 1 + random.below(MAX_RULES);
    for (std::size_t number = 0; number < rules; ++number) {
        Rule rule;
        rule.health_point = device.points[random.below(health_points)];
        rule.all = random.percent(ALL_PERCENT);
        if (!rule.all && random.percent(SKIP_PERCENT)) {
            rule.entries = {{.text = "*", .pattern = true},
                            {.text = no_match(random), .pattern = true}};
        } else if (!rule.all) {
            const std::size_t entries = 1 + random.below(MAX_ENTRIES);
            for (std::size_t entry = 0; entry < entries; ++entry) {
                const std::string& name = device.points[random.below(points)];
                const std::size_t kind = random.below(PERCENT);
                if (kind < NAME_PERCENT) {
                    rule.entries.push_back({.text = name, .pattern = false});
                } else if (kind < PERCENT - NO_MATCH_PERCENT) {
                    rule.entries.push_back(
                        {.text = pattern_of(random, name), .pattern = true});
                } else {
                    rule.entries.push_back(
                        {.text = no_match(random), .pattern = true});
                }
            }
        }
        device.rules.push_back(rule);
    }
    return device;
}

// `*` any run of characters, `?` one (CS 2.5), for the test's model: the
// usual walk that goes back to the last `*` on a mismatch.
bool matches(std::string_view pattern, std::string_view name) {
    std::size_t at_pattern = 0;
    std::size_t at_name = 0;
    std::size_t star = std::string_view::npos;
    std::size_t star_name = 0;
    while (at_name < name.size()) {
        if (at_pattern < pattern.size() &&
            (pattern[at_pattern] == '?' ||
             pattern[at_pattern] == name[at_name])) {
            ++at_pattern;
            ++at_name;
        } else if (at_pattern < pattern.size() && pattern[at_pattern] == '*') {
            star = at_pattern++;
            star_name = at_name;
        } else if (star != std::string_view::npos) {
            at_pattern = star + 1;
            at_name = ++star_name;
        } else {
            return false;
        }
    }
    while (at_pattern < pattern.size() && pattern[at_pattern] == '*') {
        ++at_pattern;
    }
    return at_pattern == pattern.size();
}

bool matches_any(const Device& device, std::string_view pattern) {
    return std::ranges::any_of(device.points, [&](const std::string& name) {
        return matches(pattern, name);
    });
}

// The patterns that match nothing: those the compile skips, as their rule
// already holds every point (D-204), and the others.
struct Unmatched {
    std::size_t skipped = 0;
    std::size_t matched = 0;
};

Unmatched unmatched_patterns(const Device& device) {
    Unmatched found;
    for (const Rule& rule : device.rules) {
        std::set<std::string> held;
        for (const Entry& entry : rule.entries) {
            const bool full = held.size() == device.points.size();
            if (entry.pattern && !matches_any(device, entry.text)) {
                ++(full ? found.skipped : found.matched);
            }
            for (const std::string& name : device.points) {
                if (entry.pattern ? matches(entry.text, name)
                                  : entry.text == name) {
                    held.insert(name);
                }
            }
        }
    }
    return found;
}

std::string scope_of(const Rule& rule) {
    if (rule.all) {
        return "all";
    }
    std::string text = "[ ";
    for (std::size_t place = 0; place < rule.entries.size(); ++place) {
        const Entry& entry = rule.entries[place];
        text += place == 0 ? "" : ", ";
        text += entry.pattern ? "\"" + entry.text + "\"" : entry.text;
    }
    return text + " ]";
}

std::string point_line(const std::string& name, std::size_t place,
                       std::string_view indent) {
    return std::string(indent) + "- { name: " + name +
           ", address: { table: holding, register: " +
           std::to_string(place + 1) + ", type: uint16 } }\n";
}

std::string rule_line(const Rule& rule, std::string_view indent) {
    return std::string(indent) + "- { point: " + rule.health_point +
           ", good_when: 1, applies_to: " + scope_of(rule) + " }\n";
}

// The device as validation reads it: a template and a channel.
std::map<std::string, std::string> source_of(const Device& device) {
    std::string meter = "template: meter_a\nprotocol: modbus\npoints:\n";
    for (std::size_t place = 0; place < device.points.size(); ++place) {
        meter += point_line(device.points[place], place, "  ");
    }
    meter += "bit_order: lsb0\nhealth:\n";
    for (const Rule& rule : device.rules) {
        meter += rule_line(rule, "  ");
    }
    return {{"system.yaml",
             "unit: { id: site-0042, name: Test unit }\n"
             "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
            {"templates/meter_a.yaml", meter},
            {"drivers/modbus/line1.yaml",
             "channel:\n"
             "  name: line1\n"
             "  type: rtu\n"
             "  device: /dev/serial/by-path/platform-serial1\n"
             "  baud: 9600\n"
             "devices:\n"
             "  - name: ps1.m1\n"
             "    template: meter_a\n"
             "    unit_id: 1\n"}};
}

// The device as the compile reads it, expanded.
std::string expanded_of(const Device& device) {
    std::string health = "        health:\n";
    for (const Rule& rule : device.rules) {
        health += rule_line(rule, "          ");
    }
    std::string points;
    for (std::size_t place = 0; place < device.points.size(); ++place) {
        points += point_line(device.points[place], place, "          ");
    }
    return test::one_device(points, health);
}

// What one side said: accepted, or refused with its errors; and on
// CF-617, the point and the rule (from 0).
struct Answer {
    bool accepted = false;
    std::vector<std::string> errors;
    std::optional<std::string> point_617;
    std::optional<std::size_t> rule_617;
    std::size_t cf_311 = 0;
};

std::optional<std::string> quoted_point(const std::string& line) {
    const std::string_view mark = "point \"";
    const std::size_t start = line.find(mark);
    if (start == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t from = start + mark.size();
    const std::size_t end = line.find('"', from);
    return end == std::string::npos
               ? std::nullopt
               : std::optional(line.substr(from, end - from));
}

// The line number after `file:` in `line`.
std::optional<std::size_t> line_in(const std::string& line,
                                   std::string_view file) {
    const std::size_t found = line.find(std::string(file) + ":");
    if (found == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t from = found + file.size() + 1;
    std::size_t end = from;
    while (end < line.size() && line[end] >= '0' && line[end] <= '9') {
        ++end;
    }
    return end == from
               ? std::nullopt
               : std::optional(std::stoul(line.substr(from, end - from)));
}

void note_617(Answer& answer, const std::string& line, std::string_view file,
              std::size_t first_rule_line) {
    if (line.find("CF-617") == std::string::npos) {
        return;
    }
    answer.point_617 = quoted_point(line);
    const std::optional<std::size_t> number = line_in(line, file);
    if (number && *number >= first_rule_line) {
        answer.rule_617 = *number - first_rule_line;
    }
}

Answer validated(const Device& device) {
    Answer answer;
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-driver-health-");
    if (!temp) {
        ADD_FAILURE() << "no temporary directory";
        return answer;
    }
    for (const auto& [path, content] : source_of(device)) {
        const fs::path full = temp->path() / path;
        fs::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
    }
    const Result<conf::Validation> validation =
        conf::validate_and_expand(temp->path(), conf::Users::offline());
    if (!validation.ok()) {
        ADD_FAILURE() << "not validated: " << validation.status().message();
        return answer;
    }
    const std::size_t first_rule = TEMPLATE_HEADER_LINES +
                                   device.points.size() +
                                   TEMPLATE_LINES_BEFORE_RULES;
    for (const conf::Diagnostic& error : validation.value().report.errors) {
        const std::string line = conf::format(error);
        answer.errors.push_back(line);
        note_617(answer, line, "templates/meter_a.yaml", first_rule);
        answer.cf_311 += line.find("CF-311") != std::string::npos ? 1U : 0U;
    }
    answer.accepted = answer.errors.empty();
    return answer;
}

Answer compiled(const Device& device) {
    Answer answer;
    const test::Compiled compiled = test::compile_yaml(expanded_of(device));
    answer.accepted = compiled.status.ok();
    answer.errors = compiled.errors;
    for (const std::string& line : compiled.errors) {
        note_617(answer, line, "drivers/modbus/c1.yaml",
                 EXPANDED_FIRST_RULE_LINE);
    }
    return answer;
}

std::string described(const Device& device) {
    std::string text;
    for (const std::string& name : device.points) {
        text += name + " ";
    }
    text += "\n";
    for (const Rule& rule : device.rules) {
        text += rule.health_point + ": " + scope_of(rule) + "\n";
    }
    return text;
}

// What the cases reached, so that the test can show it covers each
// outcome.
struct Reached {
    int refused = 0;
    int over_16 = 0;
    int skipped = 0;
};

// Validation refused what the compile accepted: only for patterns the
// compile skips, each CF-311.
void expect_only_skipped(const Answer& expected, const Unmatched& unmatched) {
    EXPECT_EQ(unmatched.matched, 0U);
    EXPECT_GT(unmatched.skipped, 0U);
    EXPECT_EQ(expected.cf_311, expected.errors.size());
}

// The same CF-617, or none on both sides.
void expect_same_617(const Answer& expected, const Answer& actual) {
    EXPECT_EQ(actual.point_617, expected.point_617);
    EXPECT_EQ(actual.rule_617, expected.rule_617);
    EXPECT_EQ(expected.rule_617.has_value(), expected.point_617.has_value());
}

// One case: validation and the compile on `device` agree.
void expect_agreement(const Device& device, Reached& reached) {
    const Answer expected = validated(device);
    const Answer actual = compiled(device);
    const Unmatched unmatched = unmatched_patterns(device);
    SCOPED_TRACE(described(device) + "validation:\n" +
                 test::joined(expected.errors) + "compile:\n" +
                 test::joined(actual.errors));
    reached.refused += expected.accepted ? 0 : 1;
    reached.over_16 += expected.point_617 ? 1 : 0;
    if (!expected.accepted && actual.accepted) {
        ++reached.skipped;
        expect_only_skipped(expected, unmatched);
        return;
    }
    ASSERT_EQ(actual.accepted, expected.accepted);
    // A pattern that matches nothing is refused on both sides, and may
    // come before CF-617 on one of them.
    if (unmatched.matched == 0) {
        expect_same_617(expected, actual);
    }
}

TEST(CompileHealthDifferential, ValidationAndTheCompileAgree) {
    Random random(SEED);
    Reached reached;
    for (int number = 0; number < CASES; ++number) {
        SCOPED_TRACE("case " + std::to_string(number));
        expect_agreement(random_device(random), reached);
    }
    // The cases reach each outcome.
    EXPECT_GT(reached.refused, 0);
    EXPECT_GT(reached.over_16, 0);
    EXPECT_GT(reached.skipped, 0);
    EXPECT_LT(reached.refused, CASES);
}

}  // namespace
}  // namespace scada::driver
