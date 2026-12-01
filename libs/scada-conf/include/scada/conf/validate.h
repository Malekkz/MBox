#ifndef SCADA_CONF_VALIDATE_H
#define SCADA_CONF_VALIDATE_H

// Validation of a whole configuration tree (configuration schemas contract,
// section 1.4). `scada-conf` validates a tree, never a single file.

#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tree.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace scada::conf {

// Validates the tree below `root` and returns what it found, in the order of
// section 1.4: the errors of the first stage that has any, otherwise the
// warnings. A stage runs only when the stages before it found no error.
//
// Implemented so far:
// - stage 1: paths, file kinds and sizes;
// - stage 2: the YAML subset of every YAML file; every `.st` file is CF-920,
//   as structured text is not available in this version (contract 9.3);
// - stage 3: the schema of every file type, a channel and a template with
//   their protocol's (Annexes A and B); CF-102, CF-111 once typed, CF-211,
//   `time.sync.servers`, the keys an object requires or refuses by the
//   value of another (rules.h) and CF-517 within one point object;
// - stage 4, when stages 1 to 3 found no error: the expansion of templates
//   and instances (expand.h);
// - stage 5, when stage 4 found no error: the names, duplicates, channel
//   rules and expression types that need no point tags (references.h), and
//   the checks of each merged point: CF-202, CF-504, CF-516, CF-517, and
//   each computed value against its key's rules (CF-204 and others), one
//   error for one cause at many instances (D-115); the tags of the expanded
//   tree and every reference to a tag outside an expression, a point within
//   a device or a poll group (CF-301, CF-302, CF-310, CF-312, CF-604; D-116);
//   every run-time expression against those tags, virtual tags typed first
//   (CF-310, CF-311, CF-521 to CF-525, CF-527; D-117).
// - stage 7, its first part, when stage 6 found no error: the expanded file
//   of each process (expanded_config.h), CF-1016 for one over the limits of
//   13.3 (D-192); the check modes of the protocols, the second part, are
//   run on these files by `run_checks` (check_run.h), a step of its own;
// - stage 6, when stage 5 found no error and the tags are complete: the
//   tag set and its `config_hash` (tag_set.h; CF-1002 to CF-1011, CF-1014;
//   D-161, D-163): the tags of the tree (12.4) and the generated tags
//   (12.5), and the map of generated names (12.3).
// `users` gives the uids of the service users, or none offline (12.2).
//
// Fails when the tree cannot be read (see `scan_tree`), when a uid lookup of
// `users` fails, and with INTERNAL
// when a computed value's key has no rule in its schema, or a `oneOf` gives
// it different rules, a defect of this software that the built-in schemas
// do not have; a tree that is wrong is a report with errors, not a failure.
// Memory that runs out in any stage, the YAML parser's included, is
// RESOURCE_EXHAUSTED; no exception leaves it.
[[nodiscard]] Result<Report> validate_tree(const std::filesystem::path& root,
                                           const Users& users,
                                           const ScanLimits& limits = {});

// What `validate_and_expand` gives: the report, and the expanded tree of
// stage 4 and the tag set of stage 6 when the report has no error.
// The work of stage 5 on run-time expressions (D-117), for tests of its
// bound: a pattern compared with a name, in the graph of virtual tags and
// interlocks and when a pattern is resolved; the patterns whose summary is
// kept; and the results of expression texts kept.
struct RunTimeCounts {
    std::size_t comparisons = 0;
    std::size_t kept_patterns = 0;
    std::size_t kept_results = 0;
    // The bytes of text those summaries and results hold.
    std::size_t kept_bytes = 0;
    // The work of matching patterns, in the units of
    // `ExpandLimits::run_time_pattern_work`.
    std::uint64_t pattern_work = 0;
};

// One expanded file (13.3): `expanded/<process>.json`.
struct ExpandedFile {
    std::string process;
    std::string text;
    // The names of its `files` table: the places its check may name
    // (13.1).
    std::vector<std::string> files;
};

struct Validation {
    Report report;
    std::optional<ExpandedTree> expanded;
    // What stage 4 held to report its errors (expand.h).
    ExpandCounts expansion;
    // The work of stage 5 on run-time expressions.
    RunTimeCounts run_time;
    // The tag set of stage 6, when the report has no error.
    std::optional<BuiltTagSet> tag_set;
    // `config_id` of the tree (12.8), once stage 1 read it without error.
    std::optional<Sha256Digest> config_id;
    // The expanded file of each process that loads one (13.3), by process
    // name, when the report has no error: what stage 7 checks and commit
    // step 1 writes. Offline its `config_hash` is null (13.1).
    std::vector<ExpandedFile> expanded_files;
};

// As `validate_tree`, and keeps the expanded tree, which the expanded files
// of contract 13.3 are written from (#102).
// `expand_limits` are the limits of the expanded tree, the contract's unless
// a test gives others.
[[nodiscard]] Result<Validation> validate_and_expand(
    const std::filesystem::path& root, const Users& users,
    const ScanLimits& limits = {}, const ExpandLimits& expand_limits = {});

// As above, for the tree whose root is the directory open on `dir`, which
// stays the caller's (`scan_tree` of a descriptor): the validation child
// reads the staged tree through the descriptor it is given (13.1).
[[nodiscard]] Result<Validation> validate_and_expand(
    int dir, const Users& users, const ScanLimits& limits = {},
    const ExpandLimits& expand_limits = {});

}  // namespace scada::conf

#endif  // SCADA_CONF_VALIDATE_H
