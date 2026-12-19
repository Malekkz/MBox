#ifndef SCADA_CONFCTL_SRC_DIFF_H
#define SCADA_CONFCTL_SRC_DIFF_H

// `scadactl config diff` (decision D-299): two raw trees compared under the
// store lock into a bounded result, which is printed once the lock is
// released. Shared by commands.cpp, which takes and releases the lock.

#include "scada/conf/tree.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/store.h"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace scada::confctl::detail {

// The bounds of D-299: line differences only for files of at most
// `max_text_bytes` on both sides and at most `max_changed_lines` removed
// and added lines; once the files shown with lines would pass
// `max_output_bytes` of difference text, the rest are listed without.
inline constexpr std::size_t DIFF_MAX_TEXT_BYTES = conf::MIB;
inline constexpr std::size_t DIFF_MAX_CHANGED_LINES = 2000;
inline constexpr std::size_t DIFF_MAX_OUTPUT_BYTES = 4 * conf::MIB;
// Kept lines around each change, as diff -u shows them.
inline constexpr std::size_t DIFF_CONTEXT_LINES = 3;
// The work of all line diffs of one command, in the units of `WorkBudget`
// plus four a line split: about 2 s on x86-64 at the slowest rate measured
// (165 million units a second, D-299). The slowest pair measured, two 1 MiB
// files of alternating lines at 2,000 changes, takes about 276 million.
inline constexpr std::uint64_t DIFF_MAX_WORK = 330'000'000;

struct DiffLimits {
    std::size_t max_text_bytes = DIFF_MAX_TEXT_BYTES;
    std::size_t max_changed_lines = DIFF_MAX_CHANGED_LINES;
    std::size_t max_output_bytes = DIFF_MAX_OUTPUT_BYTES;
    std::size_t context = DIFF_CONTEXT_LINES;
    std::uint64_t max_work = DIFF_MAX_WORK;
};

// One side of the comparison.
struct DiffSide {
    enum class Source : std::uint8_t { NONE, STAGING, VERSION };
    Source source = Source::NONE;
    confstore::VersionNumber version = 0;
    bool active = false;
    std::string config_id;
    std::size_t files = 0;
};

enum class FileChange : std::uint8_t { CHANGED, ADDED, REMOVED };
enum class FileContent : std::uint8_t { TEXT, NOT_TEXT, LINE_ENDS_ONLY };
// Why a text file is shown without lines.
enum class LinesOmitted : std::uint8_t {
    NONE,
    TOO_LARGE,
    TOO_MANY_DIFFERENCES,
    OUTPUT_LIMIT,
    WORK_LIMIT,
    FILES_ONLY,
};

// A hunk as JSON gives it: its lines as they are, a carriage return kept.
struct DiffHunk {
    std::size_t old_start = 0;
    std::size_t old_lines = 0;
    std::size_t new_start = 0;
    std::size_t new_lines = 0;
    std::vector<std::string> lines;
};

// One file that differs. The sizes and hashes of a side the file is not
// on are left empty (0, "").
struct FileDiff {
    std::string path;
    FileChange change = FileChange::CHANGED;
    std::uint64_t old_bytes = 0;
    std::uint64_t new_bytes = 0;
    std::string old_sha256;
    std::string new_sha256;
    FileContent content = FileContent::TEXT;
    LinesOmitted omitted = LinesOmitted::NONE;
    // The text output's hunks, from `@@` to their last line, for a text file
    // shown with lines; the hunks of the JSON output in `hunks` instead.
    std::string hunk_text;
    std::vector<DiffHunk> hunks;
};

// What `diff` found, or why it refused or failed.
struct Comparison {
    // Not empty: refused before any tree was read (exit 2), and nothing
    // else is set.
    std::string refused;
    // Not empty: failed (exit 1), and nothing else is to be used.
    std::string failed;
    DiffSide old_side;
    DiffSide new_side;
    // In byte order of the path.
    std::vector<FileDiff> files;
};

// Compares the trees `request` names in `store`, whose lock the caller
// holds: staging/ against the active version, or two stored versions. Both
// trees are read as stage 1 reads them and each differing file again, one
// pair at a time, checked against what stage 1 read. Writes nothing.
// Fails if a tree cannot be read or holds anything stage 1 refuses.
[[nodiscard]] Comparison compare_trees(const ConfigRequest& request,
                                       const Context& context,
                                       const confstore::Store& store,
                                       const DiffLimits& limits = {});

// The comparison as text: the two sides, the files that differ and the
// counts, then each file's differences unless they were left out for
// --files.
[[nodiscard]] std::string diff_text(const Comparison& comparison,
                                    const DiffLimits& limits = {});

// The comparison as one JSON document (D-299).
[[nodiscard]] std::string diff_json(const Comparison& comparison);

// `config diff` on `store`: the store lock taken, both trees compared under
// it, the lock released, then the result printed; returns the exit code.
// Memory that runs out is a failure, "out of memory" (exit 1), reported
// once the lock is released.
[[nodiscard]] int run_diff(const ConfigRequest& request, const Context& context,
                           const confstore::Store& store, std::ostream& out,
                           std::ostream& err);

}  // namespace scada::confctl::detail

#endif  // SCADA_CONFCTL_SRC_DIFF_H
