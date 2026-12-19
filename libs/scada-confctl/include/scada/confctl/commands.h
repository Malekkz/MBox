#ifndef SCADA_CONFCTL_COMMANDS_H
#define SCADA_CONFCTL_COMMANDS_H

// `scadactl config ...` (configuration schemas 13; reference 11.5): the entry
// of every config command. Each one first refuses a caller that is not root
// (C-1), then takes the store lock, runs the store part of recovery
// (`confcommit::recover`), and does its work. Decision D-208.

#include "scada/confctl/context.h"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>

namespace scada::confctl {

// Exit codes, as scadactl's.
inline constexpr int EXIT_OK = 0;
// The tree was refused, or the command failed: the message says which.
// `diff` gives EXIT_OK whether or not the trees differ (D-299).
inline constexpr int EXIT_FAILED = 1;
// Refused before any work, with nothing changed: not root; for a commit
// also a confirmation refused or not given in time, no comment, and --json
// without --confirm.
inline constexpr int EXIT_REFUSED = 2;
// A commit stands, `active` names it, and not every running service
// applied it within 30 s (the review of slice 102d, Q1; D-210).
inline constexpr int EXIT_INCOMPLETE = 3;

enum class ConfigCommand : unsigned char {
    STAGE,
    VALIDATE,
    COMMIT,
    ROLLBACK,
    HISTORY,
    DIFF,
};

// A config command and what it was given.
struct ConfigRequest {
    ConfigCommand command = ConfigCommand::VALIDATE;
    // `stage`: the operator's tree.
    std::string source;
    // Print JSON (one document) instead of lines.
    bool json = false;
    // `commit`: committed without the prompt (--confirm), and the comment
    // (--comment); without one, the comment is asked on the terminal.
    bool confirm = false;
    std::optional<std::string> comment;
    // `rollback`: the version restored; none restores the version active
    // before the current one (D-225).
    std::optional<std::uint64_t> version;
    // `history`: at most this many items, the newest; none shows all.
    std::optional<std::size_t> limit;
    // `diff` (D-299): the two stored versions compared, old then new; none
    // compares staging/ against the active version. Both or neither.
    std::optional<std::uint64_t> old_version;
    std::optional<std::uint64_t> new_version;
    // `diff --files`: the names and counts only, no line differences.
    bool files_only = false;
};

// Runs `request` with `context` and returns the exit code. Output goes to
// `out`, messages to `err`. The C-1 check comes first, before any path is
// opened.
[[nodiscard]] int run_config(const ConfigRequest& request,
                             const Context& context, std::ostream& out,
                             std::ostream& err);

// As above on the unit: the C-1 check on the process's credentials first,
// then the unit's context (`UnitContext`).
[[nodiscard]] int run_config_on_unit(const ConfigRequest& request,
                                     std::ostream& out, std::ostream& err);

// The help text of the config commands, for `scadactl --help`, with the
// longest the locks can be held computed from the limits of this build.
[[nodiscard]] std::string config_help();

// How long, in seconds, from the limits of this build (the help text says
// them): another config command waits at most `store_lock_wait` for the
// store lock, then fails naming its holder; `validate` holds the store lock
// and the host lock for up to `validate_hold`, the validation child's wall
// clock and each protocol's check one after the other.
struct LockTimes {
    std::uint64_t store_lock_wait = 0;
    // An apply an earlier command left unfinished, observed again by the
    // next command (13.4, 30 s).
    std::uint64_t earlier_observation = 0;
    std::uint64_t validation_child_wall = 0;
    std::uint64_t checks = 0;
    // The host lock: the child and the checks.
    std::uint64_t validate_host_hold = 0;
    // The store lock: an earlier apply, then the host lock's time.
    std::uint64_t validate_hold = 0;
    // A commit's prompts, each (5 min), and its own observation (30 s).
    std::uint64_t prompt = 0;
    std::uint64_t observation = 0;
    // The store lock of a commit: as `validate`, then the confirmation and
    // the comment, then the observation; the copy of the tree and its syncs
    // come on top.
    std::uint64_t commit_hold = 0;
};
[[nodiscard]] LockTimes lock_times();

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_COMMANDS_H
