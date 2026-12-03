#include "scada/conf/validation_child.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/config_id.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/schema.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tag_set_names.h"
#include "scada/conf/tree.h"
#include "scada/conf/validate.h"
#include "scada/conf/validation_stream.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "tag_set_builder.h"
#include "validate_internal.h"
#include "validation_child_internal.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): mkdtemp is POSIX, declared here

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {

namespace {

constexpr std::uint16_t CF_CHECK_FAILED = 1012;
// What CF-1012 adds when the child ran: where to look next (13.1).
constexpr std::string_view SEE_LOG = "; its standard error is in the log";
constexpr std::string_view SERVICE_PREFIX = "scada-";
constexpr std::string_view DRIVER_PREFIX = "drv-";
constexpr std::string_view CMD_PREFIX = "cmd.";
constexpr std::string_view CMD_SOURCE = "cmd";
// 12.2: the processes always in the tag set; those of channels are the
// others.
constexpr std::array<std::string_view, 7> ALWAYS = {
    "tagd", "control", "cmd", "alarm", "hist", "api", "audit"};
// The built-in protocols (section 1: Annexes A and B).
constexpr std::array<std::string_view, 2> PROTOCOLS = {"io", "modbus"};
constexpr std::size_t MAX_UID_DIGITS = 10;
constexpr unsigned DECIMAL = 10;

constexpr std::uint64_t MIB = std::uint64_t{1} << 20U;
constexpr std::uint64_t KIB = std::uint64_t{1} << 10U;
// The lead's ruling of 2026-12-02 (D-205): the worst tree measured (the most
// text) needs 897 to 960 MiB of data; the CPU limit is 3x the every-budget
// tree's ARM64 CPU (81.0 s) x 1.3 for the variation between runs, rounded
// up; the wall clock twice that.
constexpr std::uint64_t CHILD_DATA_BYTES = 1280 * MIB;
constexpr std::uint64_t CHILD_CPU_SECONDS = 320;
constexpr std::uint64_t CHILD_OPEN_FILES = 16;
constexpr std::chrono::seconds CHILD_WALL{640};
constexpr std::size_t CHILD_ERROR_BYTES = 64 * KIB;
// 13.1: the child is the first the kernel kills on a small unit.
constexpr int CHILD_OOM_SCORE = 1000;

// --- The child -------------------------------------------------------------

Status write_all(int out_fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t wrote = ::write(out_fd, bytes.data(), bytes.size());
        if (wrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            return {StatusCode::IO_ERROR, "the stream could not be written"};
        }
        bytes.remove_prefix(static_cast<std::size_t>(wrote));
    }
    return {};
}

Status write_part(int out_fd, PartKind kind, std::string_view name,
                  std::string_view text) {
    if (Status status = write_all(out_fd, part_header(kind, name, text.size()));
        !status.ok()) {
        return status;
    }
    return write_all(out_fd, text);
}

std::optional<std::uint32_t> uid_of(std::string_view text) {
    if (text.empty() || text.size() > MAX_UID_DIGITS ||
        (text.size() > 1 && text.front() == '0') ||
        !std::ranges::all_of(
            text, [](char chr) { return chr >= '0' && chr <= '9'; })) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char chr : text) {
        value = value * DECIMAL + static_cast<std::uint64_t>(chr - '0');
    }
    if (value > scada::tag::MAX_UID) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(value);
}

// The users the arguments give, by user name; nothing for an argument
// outside its form.
std::optional<std::map<std::string, std::uint32_t, std::less<>>> users_of(
    std::span<const std::string> arguments) {
    const std::vector<std::string> processes = unit_processes();
    std::map<std::string, std::uint32_t, std::less<>> users;
    for (const std::string& argument : arguments) {
        const std::size_t equals = argument.find('=');
        if (equals == std::string::npos) {
            return std::nullopt;
        }
        const std::string_view process =
            std::string_view(argument).substr(0, equals);
        const std::optional<std::uint32_t> uid =
            uid_of(std::string_view(argument).substr(equals + 1));
        if (!uid || std::ranges::find(processes, process) == processes.end() ||
            !users
                 .emplace(std::string(SERVICE_PREFIX) + std::string(process),
                          *uid)
                 .second) {
            return std::nullopt;
        }
    }
    return users;
}

// The parts before the expanded files, for an accepted tree: ids,
// `tag-set.json` and `tag-set-names.json`. Why it failed in `message`.
Status write_tag_set_parts(const Validation& validation, int out_fd,
                           std::string& message) {
    if (!validation.tag_set || !validation.tag_set->config_hash ||
        !validation.config_id) {
        message = "no tag set or config_id";
        return {StatusCode::INTERNAL, "no tag set or config_id"};
    }
    std::string detail;
    const Result<std::string> tag_set =
        tag_set_file(*validation.tag_set, detail);
    if (!tag_set.ok()) {
        message = "tag-set.json: " + detail;
        return tag_set.status();
    }
    const std::string config_hash = hex_text(*validation.tag_set->config_hash);
    const Result<std::string> names = write_tag_set_names(TagSetNames{
        .config_hash = config_hash, .names = validation.tag_set->names});
    if (!names.ok()) {
        message =
            "tag-set-names.json: " + std::string(names.status().message());
        return names.status();
    }
    Status status =
        write_part(out_fd, PartKind::IDS, {},
                   ids_part(hex_text(*validation.config_id), config_hash));
    if (status.ok()) {
        status = write_part(out_fd, PartKind::TAG_SET, {}, tag_set.value());
    }
    if (status.ok()) {
        status = write_part(out_fd, PartKind::NAMES, {}, names.value());
    }
    if (!status.ok()) {
        message = std::string(status.message());
    }
    return status;
}

// --- Root ------------------------------------------------------------------

Location system_location() {
    return Location{.file = "system.yaml", .line = 1, .column = 1};
}

// The result with CF-1012 alone (13.1, configuration schemas 0.14).
ChildValidation could_not_run(std::string_view reason) {
    Diagnostics diagnostics;
    diagnostics.error(CF_CHECK_FAILED, system_location(),
                      "validation could not run: " + std::string(reason));
    ChildValidation out;
    diagnostics.move_into(out.report);
    return out;
}

Result<confchild::ChildTarget> child_target(const ChildValidationSetup& setup,
                                            std::string& refused) {
    const Result<confchild::CallerCredentials> caller =
        confchild::caller_credentials();
    if (!caller.ok()) {
        return caller.status();
    }
    const confchild::Drop drop = confchild::drop_for(caller.value());
    if (drop == confchild::Drop::CALLER_TEST_BUILD) {
        if (!setup.allow_test_build) {
            return Status(StatusCode::FAILED_PRECONDITION,
                          "scada-conf validation must run as root");
        }
        return confchild::ChildTarget{.drop = drop,
                                      .user = {.uid = caller.value().real_uid,
                                               .gid = caller.value().real_gid}};
    }
    const confchild::SystemUserDirectory system;
    const confchild::UserDirectory& users =
        setup.check_users != nullptr ? *setup.check_users : system;
    const Result<confchild::ChildUser> user =
        confchild::look_up_check_user(users, refused);
    if (!user.ok()) {
        return user.status();
    }
    return confchild::ChildTarget{.drop = drop, .user = user.value()};
}

// Reads the file `name` of `dir`, at most `limit` bytes, not following a
// link. Nothing if it is missing or larger.
Result<std::string> read_part_file(int dir, const std::string& name,
                                   std::size_t limit) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd file(::openat(dir, name.c_str(),
                           O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY));
    if (!file.valid()) {
        return Status(StatusCode::IO_ERROR,
                      "a file of the validation could not be read");
    }
    struct stat status {};
    if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode) ||
        static_cast<std::uint64_t>(status.st_size) > limit) {
        return Status(StatusCode::IO_ERROR,
                      "a file of the validation could not be read");
    }
    std::string text(static_cast<std::size_t>(status.st_size), '\0');
    std::size_t done = 0;
    while (done < text.size()) {
        const std::span<char> rest = std::span<char>(text).subspan(done);
        const ssize_t got = ::read(file.get(), rest.data(), rest.size());
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return Status(StatusCode::IO_ERROR,
                          "a file of the validation could not be read");
        }
        done += static_cast<std::size_t>(got);
    }
    return text;
}

// The checks of root on what the child sent (B1 of the review of 102c-5).
class CrossCheck {
public:
    // `tree_files` are the files root's stage 1 kept, in byte order.
    CrossCheck(const ChildValidationSetup& setup,
               const std::map<std::string, std::uint32_t, std::less<>>& uids,
               const ReceivedStream& received, std::string root_config_id,
               std::span<const std::string> tree_files)
        : setup_(&setup),
          uids_(&uids),
          received_(&received),
          config_id_(std::move(root_config_id)),
          tree_files_(tree_files) {}

    // Empty if every check passed; otherwise why one did not. An error
    // for root's own failure.
    Result<std::string> run(std::vector<ReceivedExpanded>& expanded) {
        if (!received_->has_ids) {
            return std::string("its stream has no ids for an accepted tree");
        }
        if (received_->config_id != config_id_) {
            return std::string("its config_id is not that of the staged tree");
        }
        Result<std::string> problem = tag_set();
        if (!problem.ok() || !problem.value().empty()) {
            return problem;
        }
        problem = names();
        if (!problem.ok() || !problem.value().empty()) {
            return problem;
        }
        return expanded_files(expanded);
    }

private:
    Result<std::string> tag_set() {
        Result<std::string> text =
            read_part_file(setup_->out_dir, "tag-set.json", MAX_TAG_SET_PART);
        if (!text.ok()) {
            return text.status();
        }
        std::string detail;
        Result<scada::tag::TagSet> parsed =
            scada::tag::parse_tag_set_json(text.value(), detail);
        if (!parsed.ok()) {
            return "its tag-set.json was refused: " + detail;
        }
        // The text goes before the next part is read: the peak is one part.
        text = std::string();
        tag_set_ = std::move(parsed).value();
        const Result<scada::tag::ConfigHash> hash =
            scada::tag::config_hash(tag_set_, detail);
        if (!hash.ok() || hex_text(hash.value()) != received_->config_hash) {
            return std::string(
                "the config_hash of its tag-set.json is not the one it gave");
        }
        for (const scada::tag::ProcessDefinition& process :
             tag_set_.processes) {
            const auto uid =
                uids_->find(std::string(SERVICE_PREFIX) + process.name);
            if (uid == uids_->end() || uid->second != process.uid) {
                return "the uid of process " + process.name +
                       " in its tag-set.json is not the unit's";
            }
        }
        return std::string();
    }

    Result<std::string> names() {
        const Result<std::string> text = read_part_file(
            setup_->out_dir, "tag-set-names.json", MAX_NAMES_PART);
        if (!text.ok()) {
            return text.status();
        }
        std::string detail;
        const Result<TagSetNames> parsed =
            parse_tag_set_names(text.value(), detail);
        if (!parsed.ok()) {
            return "its tag-set-names.json was refused: " + detail;
        }
        const TagSetNames& names = parsed.value();
        if (names.config_hash != received_->config_hash) {
            return std::string(
                "the config_hash of its tag-set-names.json is not the one "
                "it gave");
        }
        // Each owner and queue exactly once, and nothing else (Q6).
        std::size_t found = 0;
        const auto has = [&](const std::string& name) {
            ++found;
            return names.names.contains(name);
        };
        for (const scada::tag::OwnerDefinition& owner : tag_set_.owners) {
            if (!has(owner.name)) {
                return "its tag-set-names.json does not name owner " +
                       owner.name;
            }
        }
        for (const scada::tag::QueueDefinition& queue : tag_set_.queues) {
            if (!has(queue.name)) {
                return "its tag-set-names.json does not name queue " +
                       queue.name;
            }
        }
        if (found != names.names.size()) {
            return std::string(
                "its tag-set-names.json names what is no owner or queue of "
                "the tag set");
        }
        return std::string();
    }

    // The sources of the command queues of `process` (12.3): `cmd` first,
    // then the others in byte order, each once.
    [[nodiscard]] std::vector<std::string> sources_of(
        std::string_view process) const {
        std::set<std::string> sources;
        bool cmd = false;
        for (const scada::tag::QueueDefinition& queue : tag_set_.queues) {
            if (queue.consumer != process ||
                !queue.name.starts_with(CMD_PREFIX)) {
                continue;
            }
            const std::string source =
                queue.name.substr(queue.name.rfind('.') + 1);
            if (source == CMD_SOURCE) {
                cmd = true;
            } else {
                sources.insert(source);
            }
        }
        std::vector<std::string> out;
        if (cmd) {
            out.emplace_back(CMD_SOURCE);
        }
        out.insert(out.end(), sources.begin(), sources.end());
        return out;
    }

    Result<std::string> expanded_files(std::vector<ReceivedExpanded>& out) {
        // The processes that load an expanded file: those of the tag set's
        // channels, all but the ones always in it.
        std::vector<std::string> wanted;
        for (const scada::tag::ProcessDefinition& process :
             tag_set_.processes) {
            if (std::ranges::find(ALWAYS, process.name) == ALWAYS.end()) {
                wanted.push_back(process.name);
            }
        }
        std::ranges::sort(wanted);
        if (wanted != received_->expanded) {
            return std::string(
                "its expanded files are not those of the tag set's "
                "processes");
        }
        std::map<std::string_view, std::string_view> owner_process;
        for (const scada::tag::OwnerDefinition& owner : tag_set_.owners) {
            owner_process.emplace(owner.name, owner.process);
        }
        std::map<std::string_view, std::string_view> tag_owner;
        for (const scada::tag::TagDefinition& tag : tag_set_.tags) {
            tag_owner.emplace(tag.name, tag.owner);
        }
        for (const std::string& process : wanted) {
            Result<std::string> problem =
                expanded_file(process, owner_process, tag_owner, out);
            if (!problem.ok() || !problem.value().empty()) {
                return problem;
            }
        }
        return std::string();
    }

    Result<std::string> expanded_file(
        const std::string& process,
        const std::map<std::string_view, std::string_view>& owner_process,
        const std::map<std::string_view, std::string_view>& tag_owner,
        std::vector<ReceivedExpanded>& out) {
        const std::string path = "expanded/" + process + ".json";
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        const Fd file(::openat(setup_->out_dir, path.c_str(),
                               O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY));
        if (!file.valid()) {
            return Status(StatusCode::IO_ERROR,
                          "a file of the validation could not be read");
        }
        ExpandedLoadError error;
        const Result<ExpandedConfig> loaded =
            read_expanded_file(file.get(), process, {}, &error);
        if (!loaded.ok()) {
            return "its expanded file of " + process +
                   " was refused: " + error.reason;
        }
        const ExpandedConfig& config = loaded.value();
        if (config.config_id != config_id_ ||
            config.config_hash != received_->config_hash) {
            return "the config_id or config_hash of its expanded file of " +
                   process + " is not the tree's";
        }
        if (config.sources != sources_of(process)) {
            return "the sources of its expanded file of " + process +
                   " are not the command queues of the tag set";
        }
        const Document& document = config.tree.document;
        // Its places are files root scanned itself (S3).
        for (const std::string& name : document.files()) {
            if (!std::ranges::binary_search(tree_files_, name)) {
                return "its expanded file of " + process +
                       " names a file that is not in the tree";
            }
        }
        if (!targets_are_own(document, process, owner_process, tag_owner)) {
            return "an output target of its expanded file of " + process +
                   " is not a tag of that process";
        }
        std::string problem = authority_problem(config, process, tag_owner);
        if (!problem.empty()) {
            return problem;
        }
        const std::int64_t limit =
            config.process_settings.generation_change_limit_ns;
        if (!out.empty() && out.front().generation_change_limit_ns != limit) {
            return "the generation_change_limit of its expanded file of " +
                   process + " is not that of the other files";
        }
        const std::span<const std::string> files = document.files();
        out.push_back(ReceivedExpanded{
            .process = process,
            .files = std::vector<std::string>(files.begin(), files.end()),
            .generation_change_limit_ns = limit});
        return std::string();
    }

    // True if every output target of `document` is a tag of an owner of
    // `process`.
    [[nodiscard]] static bool targets_are_own(
        const Document& document, std::string_view process,
        const std::map<std::string_view, std::string_view>& owner_process,
        const std::map<std::string_view, std::string_view>& tag_owner) {
        const std::optional<NodeId> outputs =
            document.find(document.root(), "outputs");
        if (!outputs) {
            return true;
        }
        return std::ranges::all_of(
            document.items(*outputs), [&](const NodeId output) {
                const std::optional<NodeId> target =
                    document.find(output, "target");
                const auto owner = target
                                       ? tag_owner.find(document.text(*target))
                                       : tag_owner.end();
                const auto owned = owner == tag_owner.end()
                                       ? owner_process.end()
                                       : owner_process.find(owner->second);
                return owned != owner_process.end() && owned->second == process;
            });
    }

    // Why the authority of `config` is wrong, or empty: a panel input that
    // is no tag, an area with another authority than in an earlier file.
    std::string authority_problem(
        const ExpandedConfig& config, std::string_view process,
        const std::map<std::string_view, std::string_view>& tag_owner) {
        for (const OutputAuthority& authority : config.authority) {
            if (!authority.panel_input.empty() &&
                !tag_owner.contains(authority.panel_input)) {
                return "a panel input of its expanded file of " +
                       std::string(process) + " is not a tag";
            }
            const std::array<std::string, 3> values{authority.local_blocks_auto,
                                                    authority.panel_input,
                                                    authority.panel_active};
            const auto [area, added] = areas_.emplace(authority.area, values);
            if (!added && area->second != values) {
                return "area " + authority.area +
                       " has another authority in another place";
            }
        }
        return {};
    }

    const ChildValidationSetup* setup_;
    const std::map<std::string, std::uint32_t, std::less<>>* uids_;
    const ReceivedStream* received_;
    std::string config_id_;
    std::span<const std::string> tree_files_;
    scada::tag::TagSet tag_set_;
    // The authority of each area, as the first file gave it.
    std::map<std::string, std::array<std::string, 3>, std::less<>> areas_;
};

// The places a report may name: the files root's stage 1 kept or refused,
// and system.yaml.
std::vector<std::string> places_of(const TreeDigest& digest,
                                   const Report& stage_one) {
    std::set<std::string> places(digest.files.begin(), digest.files.end());
    places.emplace("system.yaml");
    for (const auto* list : {&stage_one.errors, &stage_one.warnings}) {
        for (const Diagnostic& diagnostic : *list) {
            places.insert(diagnostic.location.file);
        }
    }
    return {places.begin(), places.end()};
}

// What root has of a child that ended, for `judge`.
struct ChildRun {
    const confchild::ChildOutcome* ended = nullptr;
    const confchild::ChildLimits* limits = nullptr;
    const StreamReceiver* receiver = nullptr;
    const std::vector<std::string>* places = nullptr;
    const Report* root_report = nullptr;
    const TreeDigest* digest = nullptr;
    const std::map<std::string, std::uint32_t, std::less<>>* uids = nullptr;
};

// Why the child's end or stream is refused before its files are read, or
// empty (13.1; the review of 102c-5, S1 and S4).
std::string end_problem(const ChildRun& run) {
    const confchild::ChildOutcome& ended = *run.ended;
    if (ended.ending == confchild::Ending::OUTPUT_REFUSED) {
        return "its output was refused: " + run.receiver->refusal();
    }
    if (ended.ending != confchild::Ending::EXITED ||
        (ended.code != 0 && ended.code != 1)) {
        // As a check child's (13.1): where to look next.
        const bool started = ended.ending != confchild::Ending::NOT_STARTED;
        return confchild::describe(ended, *run.limits) +
               std::string(started ? SEE_LOG : std::string_view());
    }
    if (!run.receiver->complete()) {
        return "its output ended before its end mark";
    }
    const ReceivedStream& received = run.receiver->received();
    if (ended.code == 1 && (received.has_ids || received.has_tag_set ||
                            received.has_names || !received.expanded.empty())) {
        return "its stream carries files for a refused tree" +
               std::string(SEE_LOG);
    }
    return {};
}

// The result of a child that ended: refused, could not run, or accepted
// once every check of root's passed.
Result<ChildValidation> judge(const ChildValidationSetup& setup,
                              const ChildRun& run) {
    if (const std::string problem = end_problem(run); !problem.empty()) {
        return could_not_run(problem);
    }
    const int code = run.ended->code;
    const ReceivedStream& received = run.receiver->received();
    ReportParse report =
        parse_validation_report(received.report, code, *run.places);
    if (!report.ok) {
        return could_not_run("its report was refused: " + report.reason);
    }
    // Root's own stage 1 refuses what it found, whatever the child says
    // (the review of 102c-5, S1).
    if (code == 0 && run.root_report->error_count > 0) {
        return could_not_run("it accepted a tree whose stage 1 root refuses: " +
                             format(run.root_report->errors.front()));
    }
    ChildValidation result;
    result.config_id = hex_text(run.digest->config_id);
    if (code == 1) {
        result.report = std::move(report.report);
        return result;
    }
    CrossCheck check(setup, *run.uids, received, result.config_id,
                     run.digest->files);
    const Result<std::string> problem = check.run(result.expanded);
    if (!problem.ok()) {
        return problem.status();
    }
    if (!problem.value().empty()) {
        return could_not_run(problem.value());
    }
    result.report = std::move(report.report);
    result.config_hash = received.config_hash;
    result.accepted = true;
    return result;
}

}  // namespace

std::vector<std::string> unit_processes() {
    std::vector<std::string> out(ALWAYS.begin(), ALWAYS.end());
    for (const std::string_view protocol : PROTOCOLS) {
        out.push_back(protocol == "io"
                          ? std::string(protocol)
                          : std::string(DRIVER_PREFIX) + std::string(protocol));
    }
    std::ranges::sort(out);
    return out;
}

ChildExit validation_child_main(std::span<const std::string> arguments,
                                int tree_fd, int out_fd) {
    return validation_child_main_with(arguments, tree_fd, out_fd,
                                      ExpandedFileLimits{});
}

ChildExit validation_child_main_with(
    std::span<const std::string> arguments, int tree_fd, int out_fd,
    const ExpandedFileLimits& limits,
    const std::optional<ExpandedFileLimits>& second_pass_limits) {
    try {
        std::optional<std::map<std::string, std::uint32_t, std::less<>>> users =
            users_of(arguments);
        if (!users) {
            return {.status = 2,
                    .message =
                        "an argument is not <process>=<uid> of a "
                        "process of the unit, or is given twice"};
        }
        const FixedUidLookup lookup(std::move(*users));
        // Stage 7 hands over each expanded file as it is written, after the
        // tag set's parts, so that at most one is held; the report, final
        // only after them, comes last (D-205).
        std::string message;
        bool files_sent = false;
        StageSevenHooks stage7;
        stage7.limits = limits;
        stage7.second_pass_limits = second_pass_limits;
        stage7.before_files = [&](const Validation& accepted) {
            files_sent = true;
            return write_tag_set_parts(accepted, out_fd, message);
        };
        stage7.on_file = [&](const ExpandedFile& file) {
            const Status status =
                write_part(out_fd, PartKind::EXPANDED, file.process, file.text);
            if (!status.ok()) {
                message = std::string(status.message());
            }
            return status;
        };
        const Result<Validation> validation = validate_and_expand_with(
            TreeSource{.path = nullptr, .dir = tree_fd}, Users::on_unit(lookup),
            ScanLimits{}, ExpandLimits{}, SchemaSet::builtin(), StageSixHooks{},
            stage7);
        if (!validation.ok()) {
            return {.status = 2,
                    .message = message.empty()
                                   ? std::string(validation.status().message())
                                   : message};
        }
        const bool accepted = passed(validation.value().report);
        if (accepted != files_sent) {
            return {.status = 2,
                    .message = "the tree was accepted without its files"};
        }
        Status status =
            write_part(out_fd, PartKind::REPORT, {},
                       validation_report_lines(validation.value().report));
        if (status.ok()) {
            status = write_all(out_fd, END_MARK);
        }
        if (!status.ok()) {
            return {.status = 2, .message = std::string(status.message())};
        }
        return {.status = accepted ? 0 : 1, .message = {}};
    } catch (const std::bad_alloc&) {
        return {.status = 2, .message = "no memory"};
    }
}

confchild::ChildLimits validation_child_limits() noexcept {
    confchild::ChildLimits limits{.data_bytes = CHILD_DATA_BYTES,
                                  .cpu_seconds = CHILD_CPU_SECONDS,
                                  .open_files = CHILD_OPEN_FILES,
                                  .file_bytes = 0,
                                  .wall = CHILD_WALL};
#if defined(SCADA_CHECK_NO_DATA_LIMIT)
    // A sanitizer reserves address space beyond any useful bound (13.1).
    limits.data_bytes = 0;
#endif
    return limits;
}

Result<ChildValidation> validate_in_child(const ChildValidationSetup& setup) {
    return validate_in_child_with(setup,
                                  [](const confchild::ChildSpec& spec,
                                     const confchild::ChildTarget& target) {
                                      return confchild::run_child(spec, target);
                                  });
}

namespace {

// The most entries a private directory holds that its removal reads, per
// directory: the stream's files are a handful (D-205).
constexpr std::size_t MAX_PRIVATE_ENTRIES = 4096;

// The names in the directory `dir`, but `.` and `..`, read through a copy
// of its descriptor.
std::vector<std::string> names_in(int dir) {
    std::vector<std::string> names;
    const int copy = ::fcntl(dir, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) {
        return names;
    }
    DIR* const stream = ::fdopendir(copy);
    if (stream == nullptr) {
        static_cast<void>(::close(copy));
        return names;
    }
    for (std::size_t seen = 0; seen < MAX_PRIVATE_ENTRIES; ++seen) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the stream belongs to this call alone; readdir is safe on separate streams
        const dirent* entry = ::readdir(stream);
        if (entry == nullptr) {
            break;
        }
        const std::string_view name(static_cast<const char*>(entry->d_name));
        if (name != "." && name != "..") {
            names.emplace_back(name);
        }
    }
    static_cast<void>(::closedir(stream));
    return names;
}

bool is_directory_at(int dir, const std::string& name) {
    struct stat info {};
    return ::fstatat(dir, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISDIR(info.st_mode);
}

// Removes the entries of `dir` that are not directories, never following a
// link (a link is removed itself); a directory left is removed if empty.
void remove_files_in(int dir) {
    for (const std::string& name : names_in(dir)) {
        static_cast<void>(::unlinkat(
            dir, name.c_str(), is_directory_at(dir, name) ? AT_REMOVEDIR : 0));
    }
}

// Removes what the private directory `dir` holds, through descriptors only:
// its files, and each directory in it (`expanded/`) with its files.
void remove_contents(int dir) {
    for (const std::string& name : names_in(dir)) {
        if (is_directory_at(dir, name)) {
            constexpr int FLAGS =
                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
            const Fd inner(::openat(dir, name.c_str(), FLAGS));
            if (inner.valid()) {
                remove_files_in(inner.get());
            }
            static_cast<void>(::unlinkat(dir, name.c_str(), AT_REMOVEDIR));
        } else {
            static_cast<void>(::unlinkat(dir, name.c_str(), 0));
        }
    }
}

// The private directory of a validation that no commit follows (the review
// of PR 255, C++ S5): made with mkdtemp, mode 0700, below a parent that is
// the caller's and that others cannot write but for the sticky bit (as
// /var/tmp), checked before; opened by its name in the parent, never
// followed; and removed with what it holds through descriptors when this
// goes, one line on standard error naming it if that fails.
class PrivateDirectory {
public:
    PrivateDirectory() = default;
    PrivateDirectory(const PrivateDirectory&) = delete;
    PrivateDirectory& operator=(const PrivateDirectory&) = delete;
    PrivateDirectory(PrivateDirectory&&) = delete;
    PrivateDirectory& operator=(PrivateDirectory&&) = delete;
    ~PrivateDirectory() {
        if (dir_.valid()) {
            remove_contents(dir_.get());
            dir_ = Fd();
        }
        if (parent_.valid() && !name_.empty() &&
            ::unlinkat(parent_.get(), name_.c_str(), AT_REMOVEDIR) != 0 &&
            errno != ENOENT) {
            // Expanded files left below /var/tmp are not left silently (the
            // review of PR 255). The line was made in make(), so nothing is
            // allocated here; nothing more can be done if the write fails.
            const ssize_t ignored = ::write(STDERR_FILENO, not_removed_.data(),
                                            not_removed_.size());
            static_cast<void>(ignored);
        }
    }

    // Makes it below `parent`. IO_ERROR if the parent cannot be opened or
    // the directory made; FAILED_PRECONDITION for a parent that is not the
    // caller's or that others may write without the sticky bit.
    Status make(const std::filesystem::path& parent) {
        constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        parent_ = Fd(::open(parent.c_str(), FLAGS));
        if (!parent_.valid()) {
            return {StatusCode::IO_ERROR,
                    "a temporary directory could not be made"};
        }
        struct stat info {};
        if (::fstat(parent_.get(), &info) != 0 || info.st_uid != ::geteuid() ||
            ((info.st_mode & (S_IWGRP | S_IWOTH)) != 0 &&
             (info.st_mode & S_ISVTX) == 0)) {
            return {StatusCode::FAILED_PRECONDITION,
                    "the parent of a private directory must be the caller's, "
                    "and sticky if others may write it"};
        }
        std::string made = (parent / "scada-validate-XXXXXX").string();
        if (::mkdtemp(made.data()) == nullptr) {
            return {StatusCode::IO_ERROR,
                    "a temporary directory could not be made"};
        }
        name_ = std::filesystem::path(made).filename().string();
        not_removed_ =
            "the private validation directory " + made + " was not removed\n";
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        dir_ = Fd(::openat(parent_.get(), name_.c_str(), FLAGS));
        constexpr mode_t PRIVATE_MODE = S_IRWXU;
        constexpr mode_t PERMISSIONS = 07777;
        if (!dir_.valid() || ::fstat(dir_.get(), &info) != 0 ||
            info.st_uid != ::geteuid() ||
            (info.st_mode & PERMISSIONS) != PRIVATE_MODE) {
            return {StatusCode::IO_ERROR,
                    "a temporary directory could not be opened"};
        }
        return {};
    }

    [[nodiscard]] int descriptor() const noexcept { return dir_.get(); }

private:
    Fd parent_;
    std::string name_;
    // The line written to standard error if the directory cannot be removed.
    std::string not_removed_;
    Fd dir_;
};

}  // namespace

Result<ChildValidation> validate_only_in_child(
    const ChildValidationSetup& setup, const std::filesystem::path& parent,
    const ValidatedFiles& with_files) {
    return validate_only_in_child_with(
        setup, parent,
        [](const confchild::ChildSpec& spec,
           const confchild::ChildTarget& target) {
            return confchild::run_child(spec, target);
        },
        with_files);
}

Result<ChildValidation> validate_only_in_child_with(
    const ChildValidationSetup& setup, const std::filesystem::path& parent,
    const ChildRunner& run, const ValidatedFiles& with_files) {
    // Removed with what it holds however this returns.
    PrivateDirectory dir;
    if (const Status status = dir.make(parent); !status.ok()) {
        return status;
    }
    ChildValidationSetup own = setup;
    own.out_dir = dir.descriptor();
    Result<ChildValidation> result = validate_in_child_with(own, run);
    if (result.ok() && result.value().accepted && with_files) {
        if (const Status status = with_files(dir.descriptor(), result.value());
            !status.ok()) {
            return status;
        }
    }
    return result;
}

Result<ChildValidation> validate_in_child_with(
    const ChildValidationSetup& setup, const ChildRunner& run) {
    try {
        if (setup.held_lock == nullptr || !setup.held_lock->held() ||
            setup.users == nullptr || setup.out_dir < 0) {
            return Status(StatusCode::INVALID_ARGUMENT,
                          "validation needs the host lock held, the users "
                          "and the directory of the version");
        }
        std::string refused;
        const Result<confchild::ChildTarget> target =
            child_target(setup, refused);
        if (!target.ok()) {
            if (!refused.empty()) {
                return could_not_run(refused);
            }
            return target.status();
        }
        // Root's lookup, given to the child and checked against what it
        // returns (Q1).
        std::map<std::string, std::uint32_t, std::less<>> uids;
        std::vector<std::string> arguments{"--validate-child"};
        const std::vector<std::string> processes = unit_processes();
        for (const std::string& process : processes) {
            const std::string user = std::string(SERVICE_PREFIX) + process;
            const Result<std::optional<std::uint32_t>> uid =
                setup.users->uid_of(user);
            if (!uid.ok()) {
                return uid.status();
            }
            if (const std::optional<std::uint32_t> found = uid.value()) {
                uids.emplace(user, *found);
                arguments.push_back(process + "=" + std::to_string(*found));
            }
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd staging(::open(setup.staging.c_str(), O_RDONLY | O_DIRECTORY |
                                                           O_NOFOLLOW |
                                                           O_CLOEXEC));
        if (!staging.valid()) {
            return Status(StatusCode::NOT_FOUND,
                          "staging/ could not be opened");
        }
        // Root's own config_id and places, streamed: the child's are not
        // taken on trust (Q2, Q3).
        Diagnostics stage_one;
        const Result<TreeDigest> digest =
            digest_tree(staging.get(), stage_one, setup.scan_limits);
        if (!digest.ok()) {
            return digest.status();
        }
        Report root_report;
        stage_one.move_into(root_report);
        const std::vector<std::string> places =
            places_of(digest.value(), root_report);

        StreamReceiver receiver(setup.out_dir, processes);
        confchild::ChildSpec spec;
        spec.executable = setup.executable.string();
        spec.arguments = std::move(arguments);
        spec.input = staging.get();
        spec.limits = setup.limits;
        spec.output_limit = max_stream_bytes(processes.size());
        spec.output_sink = [&receiver](std::string_view chunk) {
            return receiver.take(chunk);
        };
        spec.error_limit = CHILD_ERROR_BYTES;
        spec.held_lock = setup.held_lock;
        spec.oom_score_adj = CHILD_OOM_SCORE;
        const Result<confchild::ChildOutcome> outcome =
            run(spec, target.value());
        if (!outcome.ok()) {
            return outcome.status();
        }
        if (!receiver.failure().ok()) {
            return receiver.failure();
        }
        const ChildRun run_of{.ended = &outcome.value(),
                              .limits = &spec.limits,
                              .receiver = &receiver,
                              .places = &places,
                              .root_report = &root_report,
                              .digest = &digest.value(),
                              .uids = &uids};
        Result<ChildValidation> judged = judge(setup, run_of);
        if (judged.ok()) {
            // Its standard error, made safe to log, goes with every result.
            judged.value().errors = outcome.value().errors;
        }
        return judged;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED, "no memory");
    }
}

}  // namespace scada::conf
