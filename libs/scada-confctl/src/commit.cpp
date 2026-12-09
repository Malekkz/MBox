#include "commit.h"

#include "output.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/static_string.h"
#include "scada/common/status.h"
#include "scada/conf/check_run.h"
#include "scada/conf/config_id.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/commit.h"
#include "scada/confctl/context.h"
#include "scada/confctl/interrupt.h"
#include "scada/confctl/locks.h"
#include "scada/confctl/prompt.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <errno.h>  // NOLINT(modernize-deprecated-headers): EDQUOT is POSIX, declared here and not by <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confctl {

std::vector<std::string> not_installed_of(
    std::span<const std::string> processes) {
    std::vector<std::string> out;
    for (const std::string_view name : NOT_SHIPPED) {
        if (std::ranges::find(processes, name) != processes.end()) {
            out.emplace_back(name);
        }
    }
    std::ranges::sort(out);
    return out;
}

confstore::ApplyKind kind_of(const std::optional<std::string>& generation_hash,
                             std::string_view config_hash) noexcept {
    return generation_hash.has_value() && *generation_hash == config_hash
               ? confstore::ApplyKind::RELOAD
               : confstore::ApplyKind::RESTART;
}

namespace detail {

namespace {

// Made private while they are filled; `commit_prepared` gives each its
// owner and mode (13.2).
constexpr mode_t PRIVATE_DIRECTORY_MODE = 0700;
constexpr mode_t PRIVATE_FILE_MODE = 0600;
constexpr std::int64_t NS_PER_MS = 1'000'000;

// The status of a failed call.
Status failed(int error, StaticString what) {
    return {code_of_error(error), what};
}

// `versions/<n>.tmp`, removed on every way out until the commit took it.
class Prepared {
public:
    Prepared(const confstore::Store& store, const confstore::StoreLock& lock,
             confstore::VersionNumber version, const Context& context)
        : store_(&store), lock_(&lock), version_(version), context_(&context) {}
    Prepared(const Prepared&) = delete;
    Prepared& operator=(const Prepared&) = delete;
    Prepared(Prepared&&) = delete;
    Prepared& operator=(Prepared&&) = delete;
    ~Prepared() {
        if (!kept_) {
            // A failure here leaves a `.tmp` that the next command's
            // recovery removes.
            static_cast<void>(confcommit::discard_prepared(
                *store_, *lock_, version_, *context_->ops));
        }
    }

    // `commit_prepared` took it: `<n>.tmp` is now `<n>`, or was removed.
    void keep() noexcept { kept_ = true; }

private:
    const confstore::Store* store_;
    const confstore::StoreLock* lock_;
    confstore::VersionNumber version_;
    const Context* context_;
    bool kept_ = false;
};

// Writes what the second pass of stage 1 reads of `staging/` below
// `<n>.tmp/tree/` (B1): each directory made as a file needs it, each file
// created private and written; `commit_prepared` syncs them.
class TreeCopier final : public conf::TreeSink {
public:
    explicit TreeCopier(int tree) : tree_(tree) {}

    Status begin_file(std::string_view path,
                      std::uint64_t /*length*/) override {
        Fd parent;
        std::string_view rest = path;
        for (std::size_t slash = rest.find('/');
             slash != std::string_view::npos; slash = rest.find('/')) {
            const std::string name(rest.substr(0, slash));
            const int base = parent.valid() ? parent.get() : tree_;
            if (::mkdirat(base, name.c_str(), PRIVATE_DIRECTORY_MODE) != 0 &&
                errno != EEXIST) {
                return failed(errno, "a directory of the tree cannot be made");
            }
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
            Fd next(::openat(base, name.c_str(),
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!next.valid()) {
                return failed(errno,
                              "a directory of the tree cannot be opened");
            }
            parent = std::move(next);
            rest.remove_prefix(slash + 1);
        }
        const std::string name(rest);
        const int base = parent.valid() ? parent.get() : tree_;
        constexpr int FILE_FLAGS =
            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        file_ = Fd(::openat(base, name.c_str(), FILE_FLAGS, PRIVATE_FILE_MODE));
        if (!file_.valid()) {
            return failed(errno, "a file of the tree cannot be made");
        }
        return {};
    }

    Status write(std::string_view bytes) override {
        while (!bytes.empty()) {
            const ssize_t wrote =
                ::write(file_.get(), bytes.data(), bytes.size());
            if (wrote < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return failed(errno, "a file of the tree cannot be written");
            }
            bytes.remove_prefix(static_cast<std::size_t>(wrote));
        }
        return {};
    }

    Status end_file() override {
        file_ = Fd();
        return {};
    }

private:
    int tree_;
    Fd file_;
};

// What a validation into `<n>.tmp` gave, stage 7 included.
struct Validated {
    conf::Report report;
    bool accepted = false;
    std::string config_id;
    std::string config_hash;
    std::vector<std::string> processes;
    // The build of each protocol's checker (D-212), for `meta.json`.
    std::vector<confstore::CheckedBuild> checked;
    std::int64_t generation_change_limit_ns = 0;
    std::string child_errors;
    std::string check_errors;
};

// The validation child into `<n>.tmp` and stage 7 on what it wrote, under
// the host lock, released before this returns (Q3: before the prompt).
Result<Validated> validate_into(const Context& context,
                                const confstore::Store& store,
                                const confstore::StoreLock& lock,
                                const std::filesystem::path& tree,
                                int prepared) {
    Result<confchild::HostLock> host = take_host_lock_under(
        store, lock, context.host_lock, context.host_lock_wait);
    if (!host.ok()) {
        return host.status();
    }
    Setups setup = setups(context, host.value());
    setup.child.staging = tree;
    setup.child.out_dir = prepared;
    Result<conf::ChildValidation> validated =
        conf::validate_in_child(setup.child);
    if (!validated.ok()) {
        return validated.status();
    }
    conf::ChildValidation& child = validated.value();
    Validated out;
    if (child.accepted) {
        Result<std::unique_ptr<conf::ProcessCheckRunner>> runner =
            conf::ProcessCheckRunner::create(setup.checks);
        if (!runner.ok()) {
            return runner.status();
        }
        const Status checked = conf::run_checks_from(
            child.report, prepared, child.expanded, *runner.value(),
            /*offline=*/false);
        out.check_errors = runner.value()->last_errors();
        if (!checked.ok()) {
            return checked;
        }
        for (const conf::CheckedBuild& build : runner.value()->builds()) {
            out.checked.push_back(confstore::CheckedBuild{
                .protocol = build.protocol, .build = build.build});
        }
    }
    out.accepted = child.accepted && conf::passed(child.report);
    for (const conf::ReceivedExpanded& file : child.expanded) {
        out.processes.push_back(file.process);
        out.generation_change_limit_ns = file.generation_change_limit_ns;
    }
    out.report = std::move(child.report);
    out.config_id = std::move(child.config_id);
    out.config_hash = std::move(child.config_hash);
    out.child_errors = std::move(child.errors);
    return out;
}

// The processes of the tag set the validation wrote into `<n>.tmp`.
Result<std::vector<std::string>> tag_set_processes(int prepared) {
    const Result<std::string> text =
        confstore::read_file_at(prepared, std::string(confstore::TAG_SET_FILE),
                                tag::MAX_TAG_SET_JSON_BYTES);
    if (!text.ok()) {
        return text.status();
    }
    std::string detail;
    const Result<tag::TagSet> set =
        tag::parse_tag_set_json(text.value(), detail);
    if (!set.ok()) {
        return Status(StatusCode::DATA_CORRUPT,
                      "the validated tag set cannot be read back");
    }
    std::vector<std::string> names;
    for (const tag::ProcessDefinition& process : set.value().processes) {
        names.push_back(process.name);
    }
    return names;
}

// The protocol whose checker ran for an expanded file's process: `io` for
// `io`, `<p>` for `drv-<p>` (13.1); none for a process no check runs for.
std::optional<std::string_view> protocol_of(std::string_view process) {
    constexpr std::string_view DRIVER_PREFIX = "drv-";
    if (process == "io") {
        return process;
    }
    if (process.starts_with(DRIVER_PREFIX)) {
        return process.substr(DRIVER_PREFIX.size());
    }
    return std::nullopt;
}

}  // namespace
}  // namespace detail

Status every_check_has_a_build(
    std::span<const std::string> processes,
    std::span<const confstore::CheckedBuild> checked) {
    for (const std::string& process : processes) {
        const std::optional<std::string_view> protocol =
            detail::protocol_of(process);
        if (protocol.has_value() &&
            std::ranges::none_of(
                checked, [&protocol](const confstore::CheckedBuild& build) {
                    return build.protocol == *protocol;
                })) {
            return {StatusCode::INTERNAL,
                    "a protocol was checked without the build of its driver: "
                    "nothing was committed"};
        }
    }
    return {};
}

StatusCode code_of_error(int error) noexcept {
    switch (error) {
        case ENOSPC:
        case ENOMEM:
        case EMFILE:
        case ENFILE:
        case EDQUOT:  // NOLINT(misc-include-cleaner): POSIX declares it in <errno.h>, included above
            return StatusCode::RESOURCE_EXHAUSTED;
        default:
            return StatusCode::IO_ERROR;
    }
}

bool is_blank_comment(std::string_view comment) noexcept {
    return comment.find_first_not_of(" \t") == std::string_view::npos;
}

std::optional<std::chrono::milliseconds> restart_limit_of(
    std::int64_t generation_change_limit_ns) noexcept {
    if (generation_change_limit_ns <= 0) {
        return std::nullopt;
    }
    return std::chrono::milliseconds(generation_change_limit_ns /
                                     detail::NS_PER_MS);
}

namespace detail {
namespace {

// What the operator is asked to confirm: the kind, and what it does.
struct Decision {
    confstore::ApplyKind kind = confstore::ApplyKind::RESTART;
    std::vector<std::string> not_installed;

    friend bool operator==(const Decision&, const Decision&) = default;
};

Result<Decision> decide(const Context& context, const Validated& validated,
                        int prepared) {
    const Result<std::vector<std::string>> processes =
        tag_set_processes(prepared);
    if (!processes.ok()) {
        return processes.status();
    }
    return Decision{.kind = kind_of(context.reports->generation_hash(),
                                    validated.config_hash),
                    .not_installed = not_installed_of(processes.value())};
}

// An output the commit removes, and what its writer does with it: the
// `on_shutdown` of the active version's fail-safe table (7.4; Q3).
struct RemovedOutput {
    std::string name;
    std::string on_shutdown;
};

// The `on_shutdown` of each output of the expanded files of `processes`
// below the version directory `version`, by output name. A process with no
// expanded file has no outputs. Each file is read and loaded whole, one at
// a time, as the drivers read it (13.3).
Status shutdown_actions(int version, const std::vector<std::string>& processes,
                        std::map<std::string, std::string>& actions) {
    const std::string name(confstore::EXPANDED_DIR);
    constexpr int DIRECTORY_FLAGS =
        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd expanded(::openat(version, name.c_str(), DIRECTORY_FLAGS));
    if (!expanded.valid()) {
        return errno == ENOENT ? Status{}
                               : failed(errno,
                                        "a version's expanded/ cannot "
                                        "be opened");
    }
    for (const std::string& process : processes) {
        const Result<std::string> text = confstore::read_file_at(
            expanded.get(), process + ".json", conf::EXPANDED_MAX_BYTES);
        if (!text.ok()) {
            if (text.status().code() == StatusCode::NOT_FOUND) {
                continue;
            }
            return text.status();
        }
        const Result<conf::ExpandedConfig> loaded =
            conf::load_expanded_config(text.value(), process);
        if (!loaded.ok()) {
            return {StatusCode::DATA_CORRUPT,
                    "an expanded file of a version cannot be read back"};
        }
        for (const conf::FailSafeActions& entry : loaded.value().fail_safe) {
            actions[entry.output] = entry.on_shutdown;
        }
    }
    return {};
}

// The outputs of the active version that the version in `prepared` does
// not have, in byte order of their names, each with its `on_shutdown` in
// the active version; none on a first commit.
Result<std::vector<RemovedOutput>> removed_outputs(
    const confstore::Store& store, const Validated& validated, int prepared) {
    const Result<confstore::Version> active = store.open_active();
    if (!active.ok()) {
        return active.status().code() == StatusCode::NOT_FOUND
                   ? Result<std::vector<RemovedOutput>>(
                         std::vector<RemovedOutput>{})
                   : Result<std::vector<RemovedOutput>>(active.status());
    }
    const Result<std::vector<std::string>> old_processes =
        tag_set_processes(active.value().dir.get());
    if (!old_processes.ok()) {
        return old_processes.status();
    }
    std::map<std::string, std::string> old_actions;
    if (const Status status = shutdown_actions(
            active.value().dir.get(), old_processes.value(), old_actions);
        !status.ok()) {
        return status;
    }
    std::map<std::string, std::string> new_actions;
    if (const Status status =
            shutdown_actions(prepared, validated.processes, new_actions);
        !status.ok()) {
        return status;
    }
    std::vector<RemovedOutput> removed;
    for (const auto& [name, on_shutdown] : old_actions) {
        if (!new_actions.contains(name)) {
            removed.push_back({.name = name, .on_shutdown = on_shutdown});
        }
    }
    return removed;
}

std::string joined(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& name : names) {
        out += (out.empty() ? "" : ", ") + name;
    }
    return out;
}

std::string seconds_text(std::int64_t nanoseconds) {
    constexpr std::int64_t NS_PER_S = 1'000'000'000;
    return std::to_string(nanoseconds / NS_PER_S) + " s";
}

// The question of Q3: what the commit does, then whether to go on. A
// rollback's names the version whose tree it restores and, if that version
// was refused at boot, when and why (D-225).
std::string question(confstore::VersionNumber version,
                     const CommitSource& source, const Validated& validated,
                     const Decision& decision,
                     const std::vector<RemovedOutput>& removed) {
    std::string text = "Commit version " + std::to_string(version) +
                       " (config_id " + validated.config_id + ")";
    if (source.rollback_of.has_value()) {
        text += ", the tree of version " + std::to_string(*source.rollback_of) +
                " again";
    }
    text += ": ";
    if (decision.kind == confstore::ApplyKind::RELOAD) {
        text += "a reload: the tag set is that of the running generation.\n";
    } else {
        text += "a restart: a new generation of the tag database.\n";
        if (removed.empty()) {
            text += "  It removes no output.\n";
        } else {
            text +=
                "  The outputs it removes, each to its on_shutdown action of "
                "the active version:\n";
            for (const RemovedOutput& output : removed) {
                text += "    " + output.name + ": " + output.on_shutdown + "\n";
            }
        }
        // A tree with no expanded file has no output and no writer.
        if (validated.generation_change_limit_ns > 0) {
            text +=
                "  Hold outputs go to their safe value if the change takes "
                "longer\n  than generation_change_limit (" +
                seconds_text(validated.generation_change_limit_ns) + ").\n";
        }
    }
    if (!source.refused_at_boot.empty()) {
        text += "  " + source.refused_at_boot + ".\n";
    }
    if (!decision.not_installed.empty()) {
        text += "  Not installed, not waited for: " +
                joined(decision.not_installed) + ".\n";
    }
    text += "  " + std::to_string(validated.report.warning_count) +
            " warnings.\nCommit? [y/N] ";
    return text;
}

// The copy of the source tree (`staging/`, or the tree of an automatic
// commit) into `<n>.tmp/tree/`, with its `config_id`: the bytes committed
// are the bytes validated (B1).
Status copy_tree(const Context& context, const std::filesystem::path& source,
                 int prepared, const std::string& validated_id) {
    if (::mkdirat(prepared, std::string(confstore::TREE_DIR).c_str(),
                  PRIVATE_DIRECTORY_MODE) != 0) {
        return failed(errno, "the version's tree/ cannot be made");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd tree(::openat(prepared, std::string(confstore::TREE_DIR).c_str(),
                           O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd staging(::open(source.c_str(),
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!tree.valid() || !staging.valid()) {
        return failed(
            errno, "the source tree or the version's tree/ cannot be opened");
    }
    TreeCopier copier(tree.get());
    conf::Diagnostics diagnostics;
    const Result<conf::TreeDigest> digest = conf::digest_tree(
        staging.get(), diagnostics, context.scan_limits, copier);
    if (!digest.ok()) {
        return digest.status();
    }
    conf::Report report;
    diagnostics.move_into(report);
    if (report.error_count != 0 ||
        conf::hex_text(digest.value().config_id) != validated_id) {
        return {StatusCode::FAILED_PRECONDITION,
                "staging/ changed after it was validated: nothing was "
                "committed; validate and commit again"};
    }
    return {};
}

// The file `name` of `<n>.tmp`, open as `prepared`, made with `bytes`,
// private until the commit settles it.
Status write_private_file(int prepared, std::string_view name,
                          std::string_view bytes) {
    const std::string path(name);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd file(::openat(prepared, path.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                           PRIVATE_FILE_MODE));
    if (!file.valid()) {
        return failed(errno, "a file of the version cannot be made");
    }
    while (!bytes.empty()) {
        const ssize_t wrote = ::write(file.get(), bytes.data(), bytes.size());
        if (wrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            return failed(errno, "a file of the version cannot be written");
        }
        bytes.remove_prefix(static_cast<std::size_t>(wrote));
    }
    return {};
}

// `meta.json` of the version (13.2), private until the commit settles it.
Status write_meta(const Context& context, const confstore::Store& store,
                  int prepared, confstore::VersionNumber version,
                  const Validated& validated, const std::string& comment) {
    confstore::Meta meta;
    meta.version = version;
    const Result<confstore::VersionNumber> active = store.active_number();
    if (active.ok()) {
        meta.parent = active.value();
    } else if (active.status().code() != StatusCode::NOT_FOUND) {
        return active.status();
    }
    meta.author = confstore::Author{.uid = context.credentials.real_uid,
                                    .name = context.author_name};
    meta.time_ms = context.now_ms();
    meta.comment = comment;
    meta.config_id = validated.config_id;
    meta.config_hash = validated.config_hash;
    meta.expanded_format = std::string(conf::EXPANDED_FORMAT_VERSION);
    meta.checked = validated.checked;
    const Result<std::string> text = confstore::write_meta(meta);
    if (!text.ok()) {
        return {StatusCode::INVALID_ARGUMENT,
                "the comment or the author cannot be recorded (a comment is "
                "at most 1,024 bytes of text)"};
    }
    return write_private_file(prepared, confstore::META_FILE, text.value());
}

// `validator` of the version (13.2, D-271): `identity`, the file identity
// of the validator read before it validated, so that `--observe` makes the
// tag set again only after an update of it. A validator replaced during the
// validation then differs from the record, and the next start validates
// again; read after, the record would name the new file for tags the old one
// made. False, and no file, when the validator could not be looked at: the
// next start then validates, as for a version made before 0.21.
Result<bool> write_validator(
    const std::optional<confstore::ValidatorIdentity>& identity, int prepared) {
    if (!identity.has_value()) {
        return false;
    }
    const Result<std::string> text = confstore::write_validator(*identity);
    if (!text.ok()) {
        return text.status();
    }
    if (const Status status = write_private_file(
            prepared, confstore::VALIDATOR_FILE, text.value());
        !status.ok()) {
        return status;
    }
    return true;
}

// Whether the staged tree is the active version's (D-210: a manual commit
// of the active tree is refused).
Result<bool> is_active_tree(const confstore::Store& store,
                            const std::string& config_id) {
    const Result<confstore::Version> active = store.open_active();
    if (!active.ok()) {
        return active.status().code() == StatusCode::NOT_FOUND
                   ? Result<bool>(false)
                   : Result<bool>(active.status());
    }
    return active.value().meta.config_id == config_id;
}

void print_errors(const Validated& validated, std::ostream& err) {
    if (!validated.child_errors.empty()) {
        err << "scadactl: the validation child wrote:\n"
            << validated.child_errors << "\n";
    }
    if (!validated.check_errors.empty()) {
        err << "scadactl: the last check wrote:\n"
            << validated.check_errors << "\n";
    }
}

int exit_code_of(confstore::ApplyState result) noexcept {
    switch (result) {
        case confstore::ApplyState::APPLIED:
        case confstore::ApplyState::LATE:
            return EXIT_OK;
        case confstore::ApplyState::INCOMPLETE:
            return EXIT_INCOMPLETE;
        default:
            return EXIT_FAILED;
    }
}

std::string result_json(const ConfigRequest& request,
                        const confcommit::ObservedApply& observed,
                        const Validated& validated) {
    std::string out = R"({"command":)";
    append_json_string(out, short_name(request.command));
    out += R"(,"outcome":)";
    append_json_string(out, confstore::to_text(observed.result));
    out += R"(,"version":)" + std::to_string(observed.version);
    out += R"(,"config_id":)";
    append_json_string(out, validated.config_id);
    out += R"(,"kind":)";
    append_json_string(out, confstore::to_text(observed.kind));
    out += R"(,"elapsed_ms":)" + std::to_string(observed.elapsed_ms);
    if (observed.switched_back_to.has_value()) {
        out += R"(,"switched_back_to":)" +
               std::to_string(*observed.switched_back_to);
    }
    out += R"(,"warning_count":)" +
           std::to_string(validated.report.warning_count) + "}\n";
    return out;
}

std::string result_lines(const confcommit::ObservedApply& observed) {
    std::string text = "version " + std::to_string(observed.version) + ": " +
                       std::string(confstore::to_text(observed.result));
    if (observed.result == confstore::ApplyState::APPLIED ||
        observed.result == confstore::ApplyState::LATE) {
        text += " in " + std::to_string(observed.elapsed_ms) + " ms";
    }
    text += "\n";
    if (!observed.not_installed.empty()) {
        text += "not installed: " + joined(observed.not_installed) + "\n";
    }
    return text;
}

// The answer to a refused tree: its report, exit 1.
int tell_refused(const ConfigRequest& request, const Validated& validated,
                 std::ostream& out, std::ostream& err) {
    if (request.json) {
        return write_text(out, err,
                          report_json(short_name(request.command), false,
                                      validated.report, validated.config_id),
                          EXIT_FAILED);
    }
    return write_text(out, err,
                      report_lines(validated.report) + "refused: " +
                          std::to_string(validated.report.error_count) +
                          " errors; nothing was committed\n",
                      EXIT_FAILED);
}

// Asks the question of Q3, and takes the decision again after the answer:
// the exit code if the commit must not go on, none if it may.
std::optional<int> ask_to_go_on(
    const ConfigRequest& request, const Context& context,
    const confstore::Store& store, const Validated& validated, int dir,
    confstore::VersionNumber version, const CommitSource& source,
    const Decision& decision, std::ostream& out, std::ostream& err) {
    std::vector<RemovedOutput> removed;
    if (decision.kind == confstore::ApplyKind::RESTART) {
        Result<std::vector<RemovedOutput>> found =
            removed_outputs(store, validated, dir);
        if (!found.ok()) {
            return fail(request, out, err, found.status());
        }
        removed = std::move(found).value();
    }
    out << std::flush;
    err << std::flush;
    const std::optional<std::string> answer = context.prompter->ask(
        question(version, source, validated, decision, removed), PROMPT_WAIT);
    if (!answer.has_value() || !agrees(*answer)) {
        return fail(request, out, err, "not confirmed: nothing was committed",
                    EXIT_REFUSED);
    }
    // The answer may have taken minutes: what was confirmed must still hold.
    const Result<Decision> again = decide(context, validated, dir);
    if (!again.ok()) {
        return fail(request, out, err, again.status());
    }
    if (!(again.value() == decision)) {
        return fail(request, out, err,
                    "the running generation changed while the question was "
                    "open: nothing was committed; commit again");
    }
    return std::nullopt;
}

// `rechecked.tmp/` removed if `source` was it (0.18): its copy is in
// `<n>.tmp`, and `active` has not moved yet. The store's root is synced
// before `active` is renamed: POSIX does not order the removal and the
// rename on disk, and the power-cut row of 13.4 needs the removal first
// (the systems review of PR 279).
Status drop_rechecked(const Context& context, const confstore::Store& store,
                      const confstore::StoreLock& lock,
                      const CommitSource& source) {
    if (!source.remove_rechecked) {
        return {};
    }
    bool removed = false;
    if (const Status status = confcommit::remove_root_entry(
            store, lock, std::string(confstore::RECHECKED_TMP), removed,
            *context.ops);
        !status.ok() || !removed) {
        return status;
    }
    if (const int error = context.ops->sync(store.descriptor()); error != 0) {
        return failed(error,
                      "the store's directory cannot be synced after "
                      "rechecked.tmp/ was removed");
    }
    return {};
}

// The confirmation: --confirm, or the question of Q3. With --confirm, a
// boot refusal of a rollback's restored version is said on `err` instead
// (D-225). The exit code if the commit must not go on, none if it may.
std::optional<int> confirm_commit(
    const ConfigRequest& request, const Context& context,
    const confstore::Store& store, const Validated& validated, int dir,
    confstore::VersionNumber version, const CommitSource& source,
    const Decision& decision, std::ostream& out, std::ostream& err) {
    if (!request.confirm) {
        return ask_to_go_on(request, context, store, validated, dir, version,
                            source, decision, out, err);
    }
    if (!source.refused_at_boot.empty()) {
        err << "scadactl: " << source.refused_at_boot << "\n";
    }
    return std::nullopt;
}

// The comment of --comment, or asked; empty if none was given. A
// rollback's question offers a start the operator types or replaces
// (D-225): nothing is taken without an answer.
std::string take_comment(const ConfigRequest& request, const Context& context,
                         const CommitSource& source) {
    if (request.comment.has_value()) {
        return *request.comment;
    }
    std::string asked =
        "Comment (what changed and why; name yourself under sudo";
    if (source.rollback_of.has_value()) {
        asked += "; for example \"rollback to version " +
                 std::to_string(*source.rollback_of) + ": <why>, <name>\"";
    }
    asked += "): ";
    return context.prompter->ask(asked, PROMPT_WAIT).value_or("");
}

// The observation of the commit renamed at `renamed_ms` (steady clock).
confcommit::ObserveSetup observe_setup(const Context& context,
                                       const Validated& validated,
                                       std::int64_t renamed_ms) {
    confcommit::ObserveSetup setup;
    setup.start_steady_ms = renamed_ms;
    if (const std::optional<std::chrono::milliseconds> limit =
            restart_limit_of(validated.generation_change_limit_ns);
        limit.has_value()) {
        setup.restart_limit = *limit;
    }
    setup.stop = &InterruptGuard::flag();
    setup.refused = context.refused;
    return setup;
}

// The commit stands but its apply could not be observed: exit 3, as for
// `incomplete`, so that a script never reads it as nothing committed (the
// review of PR 262); the next config command observes it again (13.4).
int tell_unobserved(const ConfigRequest& request,
                    confstore::VersionNumber version,
                    const Validated& validated, const Status& reason,
                    std::ostream& out, std::ostream& err) {
    err << "scadactl: version " << version
        << " is committed and active, but its apply could not be observed: "
        << reason.message() << "; the next config command observes it\n";
    if (!request.json) {
        return EXIT_INCOMPLETE;
    }
    std::string text = R"({"command":)";
    append_json_string(text, short_name(request.command));
    text += R"(,"outcome":"unobserved","version":)" + std::to_string(version);
    text += R"(,"config_id":)";
    append_json_string(text, validated.config_id);
    text += R"(,"error":)";
    append_json_string(text, reason.message());
    text += "}\n";
    return write_text(out, err, text, EXIT_INCOMPLETE);
}

// Why `source` cannot be committed before any work, or none.
std::optional<std::string_view> missing_source(const CommitSource& source) {
    struct stat found {};
    if (::lstat(source.tree.c_str(), &found) == 0) {
        return std::nullopt;
    }
    return source.origin == confstore::Origin::COMMIT
               ? "nothing is staged: run scadactl config stage first"
               : "the tree to commit cannot be found";
}

// An automatic commit commits the active tree again (13.2, 0.16) through
// its explicit flag; a manual one may not.
Status not_the_active_tree(const confstore::Store& store,
                           const CommitSource& source,
                           const Validated& validated) {
    if (source.allow_active_tree) {
        return {};
    }
    const Result<bool> same = is_active_tree(store, validated.config_id);
    if (!same.ok()) {
        return same.status();
    }
    if (same.value()) {
        return {StatusCode::FAILED_PRECONDITION,
                "nothing to commit: the staged tree is the active one"};
    }
    return {};
}

// What a stop of the operator between the answer and the commit gives.
constexpr Status STOPPED{StatusCode::FAILED_PRECONDITION,
                         "interrupted: nothing was committed"};

}  // namespace

int run_commit(const ConfigRequest& request, const Context& context,
               const confstore::Store& store, const confstore::StoreLock& lock,
               std::ostream& out, std::ostream& err) {
    return run_commit(
        request, context, store, lock,
        CommitSource{.tree = context.store_root / confstore::STAGING_DIR,
                     .origin = confstore::Origin::COMMIT,
                     .allow_active_tree = false,
                     .observe = true,
                     .rollback_of = std::nullopt,
                     .refused_at_boot = {},
                     .remove_rechecked = false},
        out, err);
}

int run_commit(const ConfigRequest& request, const Context& context,
               const confstore::Store& store, const confstore::StoreLock& lock,
               const CommitSource& source, std::ostream& out,
               std::ostream& err) {
    if (context.reports == nullptr || context.prompter == nullptr ||
        context.observer_clock == nullptr) {
        return fail(request, out, err,
                    "no source of reports, prompts or time was given");
    }
    if (const std::optional<std::string_view> missing = missing_source(source);
        missing.has_value()) {
        return fail(request, out, err, *missing);
    }
    const Result<confstore::VersionNumber> number =
        confcommit::next_version_number(store);
    if (!number.ok()) {
        return fail(request, out, err, number.status());
    }
    const confstore::VersionNumber version = number.value();
    const Result<Fd> made = confcommit::make_prepared(
        store, lock, version, context.owner, *context.ops);
    if (!made.ok()) {
        return fail(request, out, err, made.status());
    }
    Prepared prepared(store, lock, version, context);
    const int dir = made.value().get();

    // Before the validation, so that the record never names a validator
    // newer than the one that made the tag set (D-271).
    const std::optional<confstore::ValidatorIdentity> validator =
        identity_at(context.validation_executable);
    const Result<Validated> validation =
        validate_into(context, store, lock, source.tree, dir);
    if (!validation.ok()) {
        return fail(request, out, err, validation.status());
    }
    const Validated& validated = validation.value();
    print_errors(validated, err);
    if (!validated.accepted) {
        return tell_refused(request, validated, out, err);
    }
    if (const Status status =
            every_check_has_a_build(validated.processes, validated.checked);
        !status.ok()) {
        return fail(request, out, err, status);
    }
    if (const Status status = not_the_active_tree(store, source, validated);
        !status.ok()) {
        return fail(request, out, err, status);
    }
    const Result<Decision> decision = decide(context, validated, dir);
    if (!decision.ok()) {
        return fail(request, out, err, decision.status());
    }

    // From here a Ctrl-C or SIGTERM never leaves the store half done: before
    // the commit it refuses, after it it ends the observation (Q1).
    const InterruptGuard interrupt;
    if (const std::optional<int> refused =
            confirm_commit(request, context, store, validated, dir, version,
                           source, decision.value(), out, err);
        refused.has_value()) {
        return *refused;
    }
    const std::string comment = take_comment(request, context, source);
    if (is_blank_comment(comment)) {
        return fail(request, out, err,
                    "a " + std::string(short_name(request.command)) +
                        " needs a comment: nothing was committed",
                    EXIT_REFUSED);
    }
    if (const Status status =
            copy_tree(context, source.tree, dir, validated.config_id);
        !status.ok()) {
        return fail(request, out, err, status);
    }
    if (const Status status =
            write_meta(context, store, dir, version, validated, comment);
        !status.ok()) {
        return fail(request, out, err, status,
                    status.code() == StatusCode::INVALID_ARGUMENT
                        ? EXIT_REFUSED
                        : EXIT_FAILED);
    }
    const Result<bool> recorded = write_validator(validator, dir);
    if (!recorded.ok()) {
        return fail(request, out, err, recorded.status());
    }
    if (InterruptGuard::flag().load()) {
        return fail(request, out, err, STOPPED);
    }
    // A cut from here on may leave `<n>.tmp`, which recovery removes, but
    // never `rechecked.tmp/` beside a moved `active`.
    if (const Status removed = drop_rechecked(context, store, lock, source);
        !removed.ok()) {
        return fail(request, out, err, removed);
    }
    confcommit::PreparedCommit commit;
    commit.version = version;
    commit.processes = validated.processes;
    commit.origin = source.origin;
    commit.rollback_of = source.rollback_of;
    commit.validator = recorded.value();
    commit.kind = decision.value().kind;
    commit.not_installed = decision.value().not_installed;
    for (const conf::Diagnostic& warning : validated.report.warnings) {
        commit.warnings.push_back(conf::format(warning));
    }
    const Result<confcommit::CommitOutcome> committed =
        confcommit::commit_prepared(store, lock, commit, context.owner,
                                    *context.ops);
    const std::int64_t renamed = context.observer_clock->steady_ms();
    if (!committed.ok()) {
        return fail(request, out, err, committed.status());
    }
    prepared.keep();
    if (!committed.value().durable) {
        err << "scadactl: active names version " << version
            << ", but the store's directory could not be synced: a power cut "
               "now may bring back the version before it\n";
    }
    if (!source.observe) {
        // `--recover` waits for no report: `--observe` records the result
        // (13).
        err << "scadactl: version " << version
            << " is committed and active; scada-conf --observe observes its "
               "apply\n";
        return EXIT_OK;
    }
    err << "scadactl: version " << version
        << " is committed and active; Ctrl-C is safe now: it ends the "
           "observation and records the apply incomplete\n";

    const confcommit::ObserveSetup setup =
        observe_setup(context, validated, renamed);
    const Result<confcommit::ObservedApply> observed =
        confcommit::observe_apply(store, lock, *context.reports,
                                  *context.observer_clock, setup, context.owner,
                                  *context.ops);
    if (!observed.ok()) {
        return tell_unobserved(request, version, validated, observed.status(),
                               out, err);
    }
    tell_result(observed.value(), err);
    const int code = exit_code_of(observed.value().result);
    if (request.json) {
        return write_text(
            out, err, result_json(request, observed.value(), validated), code);
    }
    return write_text(
        out, err,
        report_lines(validated.report) + result_lines(observed.value()), code);
}

}  // namespace detail
}  // namespace scada::confctl
