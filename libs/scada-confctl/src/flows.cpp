#include "scada/confctl/flows.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/static_string.h"
#include "scada/common/status.h"
#include "scada/conf/check_run.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tree.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/context.h"
#include "scada/confctl/locks.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <map>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confctl {

namespace {

// 13.2: `staging/` and its directories 2750, owner root, group
// `scada-check`; its files 0640.
constexpr mode_t STAGED_DIRECTORY_MODE = 02750;
constexpr mode_t STAGED_FILE_MODE = 0640;
// Made private, then given their owner and mode explicitly, whatever the
// umask.
constexpr mode_t PRIVATE_DIRECTORY_MODE = 0700;
constexpr mode_t PRIVATE_FILE_MODE = 0600;

// The status of a failed call: a full disk refuses the work ("no audit, no
// action"), and a file system without RENAME_EXCHANGE is named (D-208).
Status failed(int error, StaticString what) {
    switch (error) {
        case ENOSPC:
        case ENOMEM:
        case EMFILE:
        case ENFILE:
            return {StatusCode::RESOURCE_EXHAUSTED, what};
        case EACCES:
        case EPERM:
            return {StatusCode::PERMISSION_DENIED, what};
        default:
            return {StatusCode::IO_ERROR, what};
    }
}

// Writes the staged tree below `staging.tmp/` (`root`, already made and
// owned): directories first as each file needs them, then each file; then
// every directory synced, deepest first.
class StagedWriter {
public:
    StagedWriter(confcommit::FileOps& ops, uid_t uid, gid_t gid)
        : ops_(&ops), uid_(uid), gid_(gid) {}

    // Sets a directory made private to its staged owner and mode.
    Status own_directory(int dir) {
        if (const int error = ops_->set_owner(dir, uid_, gid_); error != 0) {
            return failed(error,
                          "a staged directory cannot be given its owner");
        }
        if (const int error = ops_->set_mode(dir, STAGED_DIRECTORY_MODE);
            error != 0) {
            return failed(error, "a staged directory cannot be given its mode");
        }
        return {};
    }

    Status write(int root, const conf::TreeFile& file) {
        std::vector<std::string> parts;
        std::size_t begin = 0;
        while (true) {
            const std::size_t slash = file.path.find('/', begin);
            if (slash == std::string::npos) {
                parts.push_back(file.path.substr(begin));
                break;
            }
            parts.push_back(file.path.substr(begin, slash - begin));
            begin = slash + 1;
        }
        int dir = root;
        std::string prefix;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            prefix += (prefix.empty() ? "" : "/") + parts[i];
            const Result<int> opened = directory(dir, parts[i], prefix);
            if (!opened.ok()) {
                return opened.status();
            }
            dir = opened.value();
        }
        return write_file(dir, parts.back(), file.content);
    }

    // Every directory made, deepest first, then `root`.
    Status sync_all(int root) {
        for (const std::string& path : std::views::reverse(order_)) {
            if (const int error = ops_->sync(directories_.at(path).get());
                error != 0) {
                return failed(error, "a staged directory cannot be synced");
            }
        }
        if (const int error = ops_->sync(root); error != 0) {
            return failed(error, "the staged tree cannot be synced");
        }
        return {};
    }

private:
    Result<int> directory(int parent, const std::string& name,
                          const std::string& path) {
        if (const auto found = directories_.find(path);
            found != directories_.end()) {
            return found->second.get();
        }
        if (const int error =
                ops_->make_directory(parent, name, PRIVATE_DIRECTORY_MODE);
            error != 0) {
            return failed(error, "a staged directory cannot be made");
        }
        Fd opened;
        if (const int error = ops_->open_directory(parent, name, opened);
            error != 0) {
            return failed(error, "a staged directory cannot be opened");
        }
        if (const Status status = own_directory(opened.get()); !status.ok()) {
            return status;
        }
        const int descriptor = opened.get();
        directories_.emplace(path, std::move(opened));
        order_.push_back(path);
        return descriptor;
    }

    Status write_file(int dir, const std::string& name,
                      const std::string& content) {
        Fd file;
        if (const int error =
                ops_->create_file(dir, name, PRIVATE_FILE_MODE, file);
            error != 0) {
            return failed(error, "a staged file cannot be made");
        }
        // Its group and mode before a byte is written (13.2).
        if (const int error = ops_->set_owner(file.get(), uid_, gid_);
            error != 0) {
            return failed(error, "a staged file cannot be given its owner");
        }
        if (const int error = ops_->set_mode(file.get(), STAGED_FILE_MODE);
            error != 0) {
            return failed(error, "a staged file cannot be given its mode");
        }
        if (const int error = ops_->write_all(
                file.get(),
                std::span<const char>(content.data(), content.size()));
            error != 0) {
            return failed(error, "a staged file cannot be written");
        }
        if (const int error = ops_->sync(file.get()); error != 0) {
            return failed(error, "a staged file cannot be synced");
        }
        return {};
    }

    confcommit::FileOps* ops_;
    uid_t uid_;
    gid_t gid_;
    // By path below the root; `order_` in the order made, parents first.
    std::map<std::string, Fd> directories_;
    std::vector<std::string> order_;
};

// What renameat2 gives where the kernel or the file system has no
// RENAME_EXCHANGE: EINVAL (the flag unknown to the file system), ENOSYS (no
// renameat2) or EOPNOTSUPP.
bool exchange_unsupported(int error) noexcept {
    return error == EINVAL || error == ENOSYS || error == EOPNOTSUPP;
}

bool exists(int dir, const std::string& name) {
    struct stat info {};
    return ::fstatat(dir, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0;
}

// Writes `tree` below the store's entry `name` (`staging.tmp`, or
// `rechecked.tmp` for an automatic commit, 13.2), owned and moded as
// `staging/` is before a byte is written.
Status write_tree_entry(const Context& context, const confstore::Store& store,
                        const conf::Tree& tree, std::string_view name) {
    confcommit::FileOps& ops = *context.ops;
    const int root = store.descriptor();
    const std::string temporary(name);
    if (const int error =
            ops.make_directory(root, temporary, PRIVATE_DIRECTORY_MODE);
        error != 0) {
        return failed(error, "a tree entry of the store cannot be made");
    }
    Fd staged;
    if (const int error = ops.open_directory(root, temporary, staged);
        error != 0) {
        return failed(error, "a tree entry of the store cannot be opened");
    }
    StagedWriter writer(ops, context.owner.uid, context.staging_group);
    if (const Status status = writer.own_directory(staged.get());
        !status.ok()) {
        return status;
    }
    for (const conf::TreeFile& file : tree.files) {
        if (const Status status = writer.write(staged.get(), file);
            !status.ok()) {
            return status;
        }
    }
    return writer.sync_all(staged.get());
}

}  // namespace

Result<StageOutcome> stage_tree(const Context& context,
                                const confstore::Store& store,
                                const confstore::StoreLock& lock, int source) {
    StageOutcome outcome;
    conf::ScanLimits limits = context.scan_limits;
    limits.refuse_hard_links = true;
    conf::Diagnostics diagnostics;
    Result<conf::Tree> tree = conf::scan_tree(source, diagnostics, limits);
    if (!tree.ok()) {
        return tree.status();
    }
    diagnostics.move_into(outcome.report);
    if (!conf::passed(outcome.report)) {
        return outcome;  // nothing is written
    }
    confcommit::FileOps& ops = *context.ops;
    const std::string temporary(confstore::STAGING_TMP);
    const std::string staging(confstore::STAGING_DIR);
    bool removed = false;
    if (const Status status =
            confcommit::remove_root_entry(store, lock, temporary, removed, ops);
        !status.ok()) {
        return status;
    }
    if (const Status status = write_tree_entry(context, store, tree.value(),
                                               confstore::STAGING_TMP);
        !status.ok()) {
        return status;
    }
    const int root = store.descriptor();
    const bool replace = exists(root, staging);
    if (const int error = replace ? ops.exchange(root, temporary, staging)
                                  : ops.rename(root, temporary, staging);
        error != 0) {
        if (replace && exchange_unsupported(error)) {
            // Nothing changed: the new tree goes, `staging/` stays (13.2).
            static_cast<void>(confcommit::remove_root_entry(
                store, lock, temporary, removed, ops));
            static_cast<void>(ops.sync(root));
            return Status(StatusCode::UNSUPPORTED,
                          "the store's file system cannot exchange two "
                          "names (renameat2 RENAME_EXCHANGE)");
        }
        return failed(error, "the staged tree cannot be put in place");
    }
    if (const int error = ops.sync(root); error != 0) {
        return failed(error, "the store cannot be synced");
    }
    if (replace) {
        // The old tree, now under staging.tmp.
        if (const Status status = confcommit::remove_root_entry(
                store, lock, temporary, removed, ops);
            !status.ok()) {
            return status;
        }
        if (const int error = ops.sync(root); error != 0) {
            return failed(error, "the store cannot be synced");
        }
    }
    outcome.staged = true;
    outcome.files = tree.value().files.size();
    for (const conf::TreeFile& file : tree.value().files) {
        outcome.bytes += file.content.size();
    }
    return outcome;
}

Result<StageOutcome> write_rechecked(const Context& context,
                                     const confstore::Store& store,
                                     const confstore::StoreLock& lock,
                                     int tree) {
    StageOutcome outcome;
    conf::ScanLimits limits = context.scan_limits;
    limits.refuse_hard_links = true;
    conf::Diagnostics diagnostics;
    Result<conf::Tree> scanned = conf::scan_tree(tree, diagnostics, limits);
    if (!scanned.ok()) {
        return scanned.status();
    }
    diagnostics.move_into(outcome.report);
    if (!conf::passed(outcome.report)) {
        return outcome;  // nothing is written
    }
    if (const Status status = remove_rechecked(context, store, lock);
        !status.ok()) {
        return status;
    }
    if (const Status status = write_tree_entry(context, store, scanned.value(),
                                               confstore::RECHECKED_TMP);
        !status.ok()) {
        return status;
    }
    if (const int error = context.ops->sync(store.descriptor()); error != 0) {
        return failed(error, "the store cannot be synced");
    }
    outcome.staged = true;
    outcome.files = scanned.value().files.size();
    for (const conf::TreeFile& file : scanned.value().files) {
        outcome.bytes += file.content.size();
    }
    return outcome;
}

Status remove_rechecked(const Context& context, const confstore::Store& store,
                        const confstore::StoreLock& lock) {
    bool removed = false;
    return confcommit::remove_root_entry(store, lock,
                                         std::string(confstore::RECHECKED_TMP),
                                         removed, *context.ops);
}

Result<ValidateOutcome> validate_staged(const Context& context,
                                        const confstore::Store& store,
                                        const confstore::StoreLock& lock) {
    if (!exists(store.descriptor(), std::string(confstore::STAGING_DIR))) {
        return Status(StatusCode::NOT_FOUND,
                      "nothing is staged: run scadactl config stage first");
    }
    Result<confchild::HostLock> host = take_host_lock_under(
        store, lock, context.host_lock, context.host_lock_wait);
    if (!host.ok()) {
        return host.status();
    }
    const Setups setup = setups(context, host.value());
    std::string check_errors;
    const conf::ValidatedFiles stage_seven =
        [&setup, &check_errors](int dir, conf::ChildValidation& result) {
            Result<std::unique_ptr<conf::ProcessCheckRunner>> runner =
                conf::ProcessCheckRunner::create(setup.checks);
            if (!runner.ok()) {
                return runner.status();
            }
            const Status status = conf::run_checks_from(
                result.report, dir, result.expanded, *runner.value(),
                /*offline=*/false);
            check_errors = runner.value()->last_errors();
            return status;
        };
    Result<conf::ChildValidation> validated = conf::validate_only_in_child(
        setup.child, context.temporary_parent, stage_seven);
    if (!validated.ok()) {
        return validated.status();
    }
    ValidateOutcome outcome;
    outcome.accepted =
        validated.value().accepted && conf::passed(validated.value().report);
    outcome.report = std::move(validated.value().report);
    outcome.config_id = std::move(validated.value().config_id);
    outcome.config_hash = std::move(validated.value().config_hash);
    outcome.child_errors = std::move(validated.value().errors);
    outcome.check_errors = std::move(check_errors);
    return outcome;
}

}  // namespace scada::confctl
