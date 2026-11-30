// The conformance corpus of configuration schemas contract section 14: each
// case is a tree and the list of (file, line, column, code) it must give, in
// the order of section 1.4, and for a valid tree its expanded points if the
// case pins them. See corpus/README.md.

#include "expanded_compare.h"
#include "expanded_text.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/schema.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/tag/tag_set.h"
#include "tag_set_cases.h"
#include "validate_internal.h"

#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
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
// points and expanded files when it is valid.
struct Outcome {
    std::vector<std::string> diagnostics;
    std::vector<std::string> points;
    std::vector<ExpandedFile> files;
};

// `text` with the value of its `writer` field replaced by `*`, so that a
// pinned file does not change with the build (D-192).
std::string masked_writer(std::string text) {
    constexpr std::string_view KEY = R"("writer":")";
    const std::size_t start = text.find(KEY);
    if (start == std::string::npos) {
        return text;
    }
    const std::size_t value = start + KEY.size();
    const std::size_t end = text.find('"', value);
    if (end != std::string::npos) {
        text.replace(value, end - value, "*");
    }
    return text;
}

// Conformance test 21 for one file: read back, it equals the configuration
// in memory, field for field, and is written again to the same text.
void check_one_round_trip(const ExpandedFile& file,
                          const ExpandedConfig& kept) {
    SCOPED_TRACE(file.process);
    ExpandedLoadError error;
    const Result<ExpandedConfig> loaded =
        load_expanded_config(file.text, file.process, {}, &error);
    ASSERT_TRUE(loaded.ok()) << error.reason << " at " << error.offset;
    EXPECT_EQ(config_difference(loaded.value(), kept), "");
    const Result<std::string> again = write_expanded_config(loaded.value());
    EXPECT_EQ(again.ok() ? again.value() : std::string(), file.text);
}

void check_round_trip(const Validation& validation,
                      const std::vector<ExpandedConfig>& kept) {
    ASSERT_EQ(validation.expanded_files.size(), kept.size());
    for (std::size_t i = 0; i < kept.size(); ++i) {
        check_one_round_trip(validation.expanded_files[i], kept[i]);
    }
}

Outcome outcome_of(const fs::path& tree) {
    std::vector<ExpandedConfig> kept;
    StageSevenHooks stage7;
    stage7.keep = &kept;
    const Result<Validation> validation = validate_and_expand_with(
        tree, Users::offline(), {}, {}, SchemaSet::builtin(), {}, stage7);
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
    check_round_trip(validation.value(), kept);
    got.files = validation.value().expanded_files;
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
    std::vector<std::string> names;  // the map of generated names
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
    got.names = name_map_lines(*built);
    // Conformance test 14: the map lists every generated name.
    EXPECT_TRUE(lists_every_generated_name(*built));
    if (const std::optional<scada::tag::ConfigHash>& hash =
            built->config_hash) {
        got.config_hash = {hex_of(*hash)};
    }
    return got;
}

// A valid case may pin its tag set and config_hash (tests 1 and 13) and
// its map of generated names (test 14).
void check_tag_set_pins(const fs::path& dir) {
    const bool pins_tag_set = fs::is_regular_file(dir / "tag-set");
    const bool pins_hash = fs::is_regular_file(dir / "config-hash");
    const bool pins_names = fs::is_regular_file(dir / "names");
    if (!pins_tag_set && !pins_hash && !pins_names) {
        return;
    }
    const UnitOutcome unit = unit_outcome_of(dir / "tree");
    if (pins_tag_set) {
        EXPECT_EQ(unit.tag_set, expected_lines(dir / "tag-set"));
    }
    if (pins_hash) {
        EXPECT_EQ(unit.config_hash, expected_lines(dir / "config-hash"));
    }
    if (pins_names) {
        EXPECT_EQ(unit.names, expected_lines(dir / "names"));
    }
}

// The lines of `dir`'s `relation` file, or none if it has no such file.
// Its first line names another case; lines that start with `#` are
// comments.
std::vector<std::string> relation_lines(const fs::path& dir,
                                        std::string_view relation) {
    const fs::path file = dir / relation;
    if (!fs::is_regular_file(file)) {
        return {};
    }
    std::vector<std::string> lines = expected_lines(file);
    if (lines.empty()) {
        ADD_FAILURE() << file << " must name a case";
        return {};
    }
    if (!fs::is_directory(dir.parent_path() / lines.front() / "tree")) {
        ADD_FAILURE() << "no case " << lines.front();
        return {};
    }
    return lines;
}

// The other case that `dir`'s `relation` file names, which holds that name
// only, or nothing if `dir` has no such file.
std::optional<fs::path> related_case(const fs::path& dir,
                                     std::string_view relation) {
    const std::vector<std::string> lines = relation_lines(dir, relation);
    if (lines.empty()) {
        return std::nullopt;
    }
    EXPECT_EQ(lines.size(), 1U) << dir / relation << " must name one case";
    return dir.parent_path() / lines.front();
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

// The lines of `names` whose name, the first word, is not in `changed`.
std::vector<std::string> names_except(const std::vector<std::string>& names,
                                      const std::set<std::string>& changed) {
    std::vector<std::string> kept;
    for (const std::string& line : names) {
        if (!changed.contains(line.substr(0, line.find(' ')))) {
            kept.push_back(line);
        }
    }
    return kept;
}

// The line of `name` in the map `names`, or nothing.
std::optional<std::string> line_of(const std::vector<std::string>& names,
                                   const std::string& name) {
    for (const std::string& line : names) {
        if (line.substr(0, line.find(' ')) == name) {
            return line;
        }
    }
    return std::nullopt;
}

// Conformance test 14: a case may say, in `same-names-as`, that its map of
// generated names is another case's but for the names listed after that
// case's name, those of the channel or task it adds, removes or renames.
// Every other owner and queue name, and what it stands for, is unchanged,
// and every listed name does change (is in one map only, or stands for
// something else), so that the list cannot outgrow the change.
void check_names_relation(const fs::path& dir) {
    const std::vector<std::string> lines = relation_lines(dir, "same-names-as");
    if (lines.empty()) {
        return;
    }
    const std::set<std::string> changed(std::next(lines.begin()), lines.end());
    const std::vector<std::string> all_mine =
        unit_outcome_of(dir / "tree").names;
    const std::vector<std::string> all_theirs =
        unit_outcome_of(dir.parent_path() / lines.front() / "tree").names;
    EXPECT_FALSE(all_mine.empty()) << "no map of generated names";
    EXPECT_EQ(names_except(all_mine, changed),
              names_except(all_theirs, changed))
        << "names other than those of " << lines.front();
    for (const std::string& name : changed) {
        EXPECT_NE(line_of(all_mine, name), line_of(all_theirs, name))
            << name << " is listed but does not change";
    }
}

// The bytes of the file at `path`, or "" if it cannot be read. Read by
// its size: an istreambuf_iterator here gives GCC 13 a false
// -Wnull-dereference at -O2.
std::string file_text(const fs::path& path) {
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    if (error) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    return input.gcount() == static_cast<std::streamsize>(text.size())
               ? text
               : std::string();
}

// A valid case may pin its expanded files (13.3; test 21), offline, the
// writer masked: `expanded-files/<process>.json`, one per process, no more.
void check_expanded_files(const fs::path& dir, const Outcome& got) {
    const fs::path pinned = dir / "expanded-files";
    if (!fs::is_directory(pinned)) {
        return;
    }
    std::set<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator(pinned)) {
        names.insert(entry.path().filename().string());
    }
    std::set<std::string> made;
    for (const ExpandedFile& file : got.files) {
        made.insert(file.process + ".json");
        EXPECT_EQ(masked_writer(file.text),
                  file_text(pinned / (file.process + ".json")))
            << "the expanded file of " << file.process;
    }
    EXPECT_EQ(made, names) << "the expanded files pinned";
}

void check_case(const fs::path& dir) {
    const Outcome got = outcome_of(dir / "tree");
    EXPECT_EQ(got.diagnostics, expected_lines(dir / "expected"));
    // A valid case may pin its expanded points (test 6).
    if (fs::is_regular_file(dir / "expanded")) {
        EXPECT_EQ(got.points, expected_lines(dir / "expanded"));
    }
    check_expanded_files(dir, got);
    check_tag_set_pins(dir);
    check_hash_relations(dir);
    check_names_relation(dir);
}

// The failures that checking the case `dir` gives, caught.
std::vector<std::string> failures_of(const fs::path& dir) {
    ::testing::TestPartResultArray results;
    {
        const ::testing::ScopedFakeTestPartResultReporter reporter(
            ::testing::ScopedFakeTestPartResultReporter::
                INTERCEPT_ONLY_CURRENT_THREAD,
            &results);
        check_case(dir);
    }
    std::vector<std::string> failures;
    failures.reserve(static_cast<std::size_t>(results.size()));
    for (int i = 0; i < results.size(); ++i) {
        failures.emplace_back(results.GetTestPartResult(i).message());
    }
    return failures;
}

// The runner itself: each kind of relation and pin that a case can get
// wrong fails the run (corpus_broken/, which the corpus run does not read).
TEST(Corpus, ABrokenRelationOrPinFailsTheRun) {
    const fs::path broken(SCADA_CONF_CORPUS_BROKEN_DIR);
    EXPECT_TRUE(failures_of(broken / "base").empty());
    for (const auto& [name, message] :
         std::vector<std::pair<std::string, std::string>>{
             {"same-hash-broken", "a hash other than"},
             {"other-hash-broken", "the hash of"},
             {"same-names-unlisted", "names other than those of"},
             {"same-names-stale", "is listed but does not change"},
             {"names-pin-wrong", "unit.names"},
             {"expanded-pin-wrong", "the expanded file of drv-modbus"},
             {"expanded-pin-missing", "the expanded files pinned"},
             {"relation-to-missing", "no case no-such-case"}}) {
        SCOPED_TRACE(name);
        const std::vector<std::string> failures = failures_of(broken / name);
        EXPECT_TRUE(std::ranges::any_of(failures,
                                        [&message](const std::string& failure) {
                                            return failure.find(message) !=
                                                   std::string::npos;
                                        }))
            << "no failure with '" << message << "'";
    }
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
