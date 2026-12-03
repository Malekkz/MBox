#ifndef SCADA_CONF_VALIDATION_CHILD_H
#define SCADA_CONF_VALIDATION_CHILD_H

// The validation child (configuration schemas 13.1, "The validation child";
// owner decision 3 as amended; decision D-205): stages 1 to 6 and the
// expanded files of a staged tree, run in a child of `scada-conf` as
// `scada-check` under limits of its own, so that a tree that exhausts memory
// or trips a parser bug takes down the child and not the caller. The child
// writes the stream of validation_stream.h; root takes it as outside input,
// writes its files itself, and re-checks what is cheap to re-check.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tree.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

// The processes a tag set of this build can have (12.2), sorted: those
// always in it, `io`, and `drv-<protocol>` for each built-in protocol other
// than `io`. Root looks up their users and passes the uids to the child,
// and an expanded part of any other process is refused.
[[nodiscard]] std::vector<std::string> unit_processes();

// What `validation_child_main` ends with: the exit status (0 accepted,
// 1 refused, 2 could not run) and, for 2, a line for standard error.
struct ChildExit {
    int status = 2;
    std::string message;
};

// The child (`scada-conf --validate-child <process>=<uid> ...`): reads the
// tree below the directory `tree_fd` (13.1: descriptor 3), with the users
// whose uids the arguments give, one per process of `unit_processes` at
// most, the uid decimal up to scada::tag::MAX_UID; a process without one
// has no user (CF-1005 if the tree needs it). Writes the stream to
// `out_fd`. Exit 2 for arguments outside that form, a tree that cannot be
// read, memory that runs out, or a stream that cannot be written.
[[nodiscard]] ChildExit validation_child_main(
    std::span<const std::string> arguments, int tree_fd, int out_fd);

// The limits of the validation child (D-205): its own, not the check
// child's; no data limit in a sanitizer build (13.1).
[[nodiscard]] confchild::ChildLimits validation_child_limits() noexcept;

// What root needs to run the child.
struct ChildValidationSetup {
    // `scada-conf` in the install tree's libexec, an absolute path.
    std::filesystem::path executable;
    // `staging/` of the store, opened here O_DIRECTORY | O_NOFOLLOW and
    // given to the child as its descriptor 3.
    std::filesystem::path staging;
    // The directory the files are written to: the version's `<n>.tmp`
    // (13.2), empty. Stays the caller's.
    int out_dir = -1;
    // Root's lookup of the service users; required.
    const UidLookup* users = nullptr;
    // The host lock, taken by the caller for validation and the checks
    // after it, held; required (the review of 102c-5).
    const confchild::HostLock* held_lock = nullptr;
    // The user database the check user is looked up in; the system's when
    // null.
    const confchild::UserDirectory* check_users = nullptr;
    // As ProcessCheckSetup::allow_test_build (D-203).
    bool allow_test_build = false;
    confchild::ChildLimits limits = validation_child_limits();
    // Root's own stage 1, for config_id and the places of the report.
    ScanLimits scan_limits;
};

// An expanded file root wrote and read back.
struct ReceivedExpanded {
    std::string process;
    // Its `files` table: the places its check may name (13.1).
    std::vector<std::string> files;
    // `data_plane.generation_change_limit` as its header resolves it, in
    // ns: one value for the tree, which root checks every file gives (the
    // limit a commit's observer uses, D-210).
    std::int64_t generation_change_limit_ns = 0;
};

// What root has of a validation in the child.
struct ChildValidation {
    // The child's report, or CF-1012 alone (13.1: "validation could not
    // run: {reason}", at system.yaml 1:1).
    Report report;
    // Exit 0, the stream whole, no CF line, and every check of root passed:
    // the files are in `out_dir` and may be checked and committed.
    bool accepted = false;
    // Root's `config_id` of the staged tree, lower-case hex; the
    // `config_hash` of the tag set when accepted.
    std::string config_id;
    std::string config_hash;
    // The expanded files written, in byte order of the process.
    std::vector<ReceivedExpanded> expanded;
    // The child's standard error, up to 64 KiB, made safe to log
    // (confchild::ChildOutcome::errors): the caller logs it. A CF-1012 for a
    // child that ran says so.
    std::string errors;
};

// Runs the child on `staging/` and checks what it returns (the review of
// 102c-5): the report through the strict parser with root's own places;
// `config_id` against root's own, streamed from `staging/`; the uids of
// `tag-set.json` against root's lookup and `config_hash` recomputed;
// `tag-set-names.json` against the owners and queues both ways; the
// expanded files read back by their loader, their `config_id` and
// `config_hash`, their set against the tag set's processes, their sources
// against its command queues, their output targets against its tags and
// their areas against each other. A failure of the child or of any check is
// CF-1012, with the files the child sent left in `out_dir` for the caller to
// remove with the version's `<n>.tmp`. An error is root's own failure: a
// lock not held, a lookup or a file that failed.
[[nodiscard]] Result<ChildValidation> validate_in_child(
    const ChildValidationSetup& setup);

// What a caller does with the files of an accepted validation while they
// are there: stage 7's checks (`run_checks_from` on `dir`), adding to the
// result's report. An error is the caller's own failure.
using ValidatedFiles = std::function<Status(int dir, ChildValidation&)>;

// The parent of a validation's private directory on the unit: disk-backed,
// as the files of the stream can reach about 1 GiB (not /run, which is
// memory), and fixed, never taken from the environment (TMPDIR; the review
// of PR 255).
inline constexpr std::string_view PRIVATE_PARENT = "/var/tmp";

// A validation that no commit follows (`scadactl config validate`; the
// review of 102c-5): as `validate_in_child`, but the files go to a private
// directory below `parent`, never to the version store, so no version
// number is used and nothing is written in the store. The parent must be
// the caller's (root's on the unit), and others may write it only if it is
// sticky; the directory is made with mkdtemp (mode 0700), opened by its
// name in the parent without following a link, and removed with everything
// in it through descriptors (unlinkat), never by path, on every path out.
// `setup.out_dir` is not used; the result's `expanded` names files that are
// gone once this returns. If the tree was accepted, `with_files` runs on
// the directory first (102d: stage 7); its error is returned. IO_ERROR if
// the parent cannot be opened or the directory made; FAILED_PRECONDITION
// for a parent that fails the check.
[[nodiscard]] Result<ChildValidation> validate_only_in_child(
    const ChildValidationSetup& setup,
    const std::filesystem::path& parent = PRIVATE_PARENT,
    const ValidatedFiles& with_files = {});

}  // namespace scada::conf

#endif  // SCADA_CONF_VALIDATION_CHILD_H
