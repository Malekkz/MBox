#ifndef SCADA_CONFCTL_CONTEXT_H
#define SCADA_CONFCTL_CONTEXT_H

// Where the config commands find the store, the install tree and the users,
// and how long they wait. On the unit every field comes from `unit_context`;
// a test gives its own. Decision D-208.

#include "scada/conf/check_run.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tree.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/check_user.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/refused.h"
#include "scada/confcommit/tag_reports.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/caller.h"
#include "scada/confctl/prompt.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace scada::confctl {

// Whether a caller that is not root may run the validation child and the
// checks as itself (13.1, "A test build"; D-203). The commands refuse such a
// caller first (C-1), so a release build never needs it: it is false in
// every build, assigned in one place (`setups`), and taken from no option,
// environment variable or file.
inline constexpr bool ALLOW_TEST_BUILD = false;

// What a command needs.
struct Context {
    Credentials credentials;
    // The version store (13.2).
    std::filesystem::path store_root;
    // `scada-conf` (13.1's validation child), an absolute path.
    std::filesystem::path validation_executable;
    // The directory of the driver executables, for stage 7's checks.
    std::filesystem::path driver_dir;
    // The host lock of the children (13.1).
    std::string host_lock;
    // The store lock's bounded wait (13.2: 60 s); the host lock's too.
    std::chrono::milliseconds store_lock_wait{0};
    std::chrono::milliseconds host_lock_wait{0};
    // Who owns the store (root, group `scada`), and the group of
    // `staging/` (`scada-check`, 13.2).
    confcommit::StoreOwner owner;
    gid_t staging_group = 0;
    // The service users' uids, for stage 6; the user database the check
    // user is looked up in. Required.
    const conf::UidLookup* users = nullptr;
    const confchild::UserDirectory* check_users = nullptr;
    // Where a validation without a commit makes its private directory:
    // conf::PRIVATE_PARENT on the unit.
    std::filesystem::path temporary_parent;
    // The tree limits of 1.3 (tests make them smaller).
    conf::ScanLimits scan_limits;
    // Only ever ALLOW_TEST_BUILD outside a test (D-203).
    bool allow_test_build = ALLOW_TEST_BUILD;
    // The clock that stamps recovery's records, in ms since the epoch.
    std::function<std::int64_t()> now_ms;
    // The file operations of the store; the system's outside a test.
    confcommit::FileOps* ops = &confcommit::system_file_ops();
    // Where the reports of an apply are read (13.5): the tag database on
    // the unit; a test's fake. Required: every command finishes an apply
    // an earlier command left `started` (13.4) before its own work.
    confcommit::ReportSource* reports = nullptr;
    // The clocks of an observation; the system's outside a test.
    confcommit::ObserverClock* observer_clock =
        &confcommit::system_observer_clock();
    // Where `scada-tagd`'s refusal record is, and its uid (13.5).
    confcommit::RefusedRecordPlace refused;
    // Where a commit asks for its confirmation and comment; the process's
    // terminal outside a test.
    Prompter* prompter = &terminal_prompter();
    // The name of `credentials.real_uid` in the user database: a commit's
    // author (13.2), never taken from the environment.
    std::string author_name;
    // The tree `scada-conf --recover` commits at the first start (13.5):
    // `/usr/share/scada/initial-tree` on the unit.
    std::filesystem::path initial_tree;
};

// The unit's context: the process's credentials, the store at
// /var/lib/scada/conf, `scada-conf` in the install tree's libexec, the
// drivers in its bin directory, the host lock in /run/scada, 60 s waits,
// owner root:scada and `staging/`'s group `scada-check` from the system's
// user database, which `users` and `check_users` also read; the reports of
// an apply from the tag database, and `scada-tagd`'s uid for its refusal
// record; the author's name, the real uid's in the user database. An
// error if a group, `scada-tagd` or the author cannot be looked up. The
// credentials are read first and the rest only if they pass C-1, so a refused
// caller opens nothing.
class UnitContext {
public:
    UnitContext() = default;
    UnitContext(const UnitContext&) = delete;
    UnitContext& operator=(const UnitContext&) = delete;
    UnitContext(UnitContext&&) = delete;
    UnitContext& operator=(UnitContext&&) = delete;
    ~UnitContext() = default;

    // Fills `context()`; call once.
    [[nodiscard]] Status load();
    [[nodiscard]] const Context& context() const noexcept { return context_; }

private:
    conf::SystemUidLookup users_;
    confchild::SystemUserDirectory directory_;
    confcommit::TagReportSource reports_;
    Context context_;
};

// The setups of the validation child and of stage 7's checks for
// `context`, with the held host lock: the one place that assigns
// `allow_test_build` to either (D-203).
struct Setups {
    conf::ChildValidationSetup child;
    conf::ProcessCheckSetup checks;
};
[[nodiscard]] Setups setups(const Context& context,
                            const confchild::HostLock& held);

// The build of the executable at `path` (`conf::executable_build`, D-212),
// or none if it cannot be opened or read: a driver's checker.
[[nodiscard]] std::optional<std::string> build_at(
    const std::filesystem::path& path);

// The file identity of the executable at `path` (D-271: the validation
// child, a version's `validator`), from one `fstat` of it opened without
// following a link, or none if it cannot be opened or is not a regular file
// with a modification time after the epoch.
[[nodiscard]] std::optional<confstore::ValidatorIdentity> identity_at(
    const std::filesystem::path& path);

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_CONTEXT_H
