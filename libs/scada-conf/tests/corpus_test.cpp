// The conformance corpus of configuration schemas contract section 14: each
// case is a tree and the list of (file, line, column, code) it must give, in
// the order of section 1.4, and for a valid tree its expanded points if the
// case pins them. See corpus/README.md.

#include "expanded_text.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/tag/tag_set.h"
#include "tag_set_cases.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

std::vector<fs::path> case_directories() {
    std::vector<fs::path> cases;
    for (const fs::directory_entry& entry :
         fs::directory_iterator(SCADA_CONF_CORPUS_DIR)) {
        if (entry.is_directory()) {
            cases.push_back(entry.path());
        }
    }
    std::ranges::sort(cases);
    return cases;
}

std::vector<std::string> expected_lines(const fs::path& file) {
    std::ifstream input(file);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.front() != '#') {
            lines.push_back(line);
        }
    }
    return lines;
}

// `<file>:<line>:<column>: <code>`, the part of a diagnostic the corpus
// pins.
std::string corpus_line(const Diagnostic& diagnostic) {
    return diagnostic.location.file + ":" +
           std::to_string(diagnostic.location.line) + ":" +
           std::to_string(diagnostic.location.column) + ": " +
           code_text(diagnostic);
}

// The diagnostics of a tree as the corpus pins them, and its expanded
// points when it is valid.
struct Outcome {
    std::vector<std::string> diagnostics;
    std::vector<std::string> points;
};

Outcome outcome_of(const fs::path& tree) {
    const Result<Validation> validation =
        validate_and_expand(tree, Users::offline());
    EXPECT_TRUE(validation.ok()) << validation.status().message();
    Outcome got;
    if (!validation.ok()) {
        return got;
    }
    const Report& report = validation.value().report;
    for (const Diagnostic& diagnostic : report.errors) {
        got.diagnostics.push_back(corpus_line(diagnostic));
    }
    if (passed(report)) {
        for (const Diagnostic& diagnostic : report.warnings) {
            got.diagnostics.push_back(corpus_line(diagnostic));
        }
    }
    if (const std::optional<ExpandedTree>& expanded =
            validation.value().expanded) {
        got.points = points_of(*expanded, true);
    }
    // Conformance test 13: every tag set the corpus builds passes the
    // library's own check; a valid tree always has one.
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    EXPECT_EQ(built.has_value(), passed(report));
    if (built) {
        std::string detail;
        EXPECT_TRUE(scada::tag::validate(built->tag_set, detail).ok())
            << detail;
    }
    return got;
}

// The tag set and hex `config_hash` of a valid tree on the corpus's unit,
// the users of `unit_users` (contract 14: "for a fixed uid table").
struct UnitOutcome {
    std::vector<std::string> tag_set;
    std::vector<std::string> config_hash;
};

UnitOutcome unit_outcome_of(const fs::path& tree) {
    const FixedUidLookup lookup(unit_users());
    const Result<Validation> validation =
        validate_and_expand(tree, Users::on_unit(lookup));
    EXPECT_TRUE(validation.ok()) << validation.status().message();
    UnitOutcome got;
    if (!validation.ok()) {
        return got;
    }
    const std::optional<BuiltTagSet>& built = validation.value().tag_set;
    if (!built) {
        return got;
    }
    got.tag_set = tag_set_lines(built->tag_set);
    if (const std::optional<scada::tag::ConfigHash>& hash =
            built->config_hash) {
        got.config_hash = {hex_of(*hash)};
    }
    return got;
}

// A valid case may pin its tag set and config_hash (tests 1 and 13).
void check_tag_set_pins(const fs::path& dir) {
    const bool pins_tag_set = fs::is_regular_file(dir / "tag-set");
    const bool pins_hash = fs::is_regular_file(dir / "config-hash");
    if (!pins_tag_set && !pins_hash) {
        return;
    }
    const UnitOutcome unit = unit_outcome_of(dir / "tree");
    if (pins_tag_set) {
        EXPECT_EQ(unit.tag_set, expected_lines(dir / "tag-set"));
    }
    if (pins_hash) {
        EXPECT_EQ(unit.config_hash, expected_lines(dir / "config-hash"));
    }
}

// The other case that `dir`'s `relation` file names, or nothing if `dir`
// has no such file. The file holds one case name; lines that start with
// `#` are comments.
std::optional<fs::path> related_case(const fs::path& dir,
                                     std::string_view relation) {
    const fs::path file = dir / relation;
    if (!fs::is_regular_file(file)) {
        return std::nullopt;
    }
    const std::vector<std::string> lines = expected_lines(file);
    EXPECT_EQ(lines.size(), 1U) << file << " must name one case";
    if (lines.size() != 1) {
        return std::nullopt;
    }
    fs::path other = dir.parent_path() / lines.front();
    EXPECT_TRUE(fs::is_directory(other / "tree")) << "no case " << other;
    return other;
}

// Conformance test 13: a case may say that its `config_hash` on the
// corpus's unit equals another case's (`same-hash-as`) or differs from it
// (`other-hash-than`). Both hashes are computed, so the relation holds even
// if a pin is changed.
void check_hash_relation(const fs::path& dir, std::string_view relation,
                         bool same) {
    const std::optional<fs::path> other = related_case(dir, relation);
    if (!other) {
        return;
    }
    const std::vector<std::string> mine =
        unit_outcome_of(dir / "tree").config_hash;
    const std::vector<std::string> theirs =
        unit_outcome_of(*other / "tree").config_hash;
    EXPECT_EQ(mine.size(), 1U) << "no config_hash";
    EXPECT_EQ(theirs.size(), 1U) << "no config_hash of " << *other;
    if (same) {
        EXPECT_EQ(mine, theirs) << "a hash other than " << *other << "'s";
    } else {
        EXPECT_NE(mine, theirs) << "the hash of " << *other;
    }
}

void check_hash_relations(const fs::path& dir) {
    check_hash_relation(dir, "same-hash-as", true);
    check_hash_relation(dir, "other-hash-than", false);
}

void check_case(const fs::path& dir) {
    const Outcome got = outcome_of(dir / "tree");
    EXPECT_EQ(got.diagnostics, expected_lines(dir / "expected"));
    // A valid case may pin its expanded points (test 6).
    if (fs::is_regular_file(dir / "expanded")) {
        EXPECT_EQ(got.points, expected_lines(dir / "expanded"));
    }
    check_tag_set_pins(dir);
    check_hash_relations(dir);
}

TEST(Corpus, EveryCaseGivesItsExpectedDiagnostics) {
    const std::vector<fs::path> cases = case_directories();
    ASSERT_FALSE(cases.empty());
    for (const fs::path& dir : cases) {
        SCOPED_TRACE(dir.filename().string());
        ASSERT_TRUE(fs::is_directory(dir / "tree")) << "no tree/ in " << dir;
        ASSERT_TRUE(fs::is_regular_file(dir / "expected"))
            << "no expected in " << dir;
        check_case(dir);
    }
}

}  // namespace
}  // namespace scada::conf
