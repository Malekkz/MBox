#include "scada/conf/check_run.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/validate.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::conf {
namespace {

constexpr std::uint64_t MIB = std::uint64_t{1} << 20U;
constexpr std::uint64_t KIB = std::uint64_t{1} << 10U;
// 13.1's limits of a check child.
constexpr std::uint64_t CHECK_DATA_BYTES = 512 * MIB;
constexpr std::uint64_t CHECK_CPU_SECONDS = 10;
constexpr std::uint64_t CHECK_OPEN_FILES = 16;
constexpr std::uint64_t CHECK_WALL_SECONDS = 30;
constexpr std::uint64_t CHECK_ERROR_BYTES = 64 * KIB;
constexpr std::string_view DRIVER_PREFIX = "drv-";

// The protocol of a process: `x` for `drv-x`, `io` for `io`.
[[nodiscard]] std::string_view protocol_of(std::string_view process) noexcept {
    return process.starts_with(DRIVER_PREFIX)
               ? process.substr(DRIVER_PREFIX.size())
               : process;
}

// The location CF-1012 and CW-1013 stand at (13.1: "at system.yaml").
[[nodiscard]] Location system_location() {
    return Location{.file = "system.yaml", .line = 1, .column = 1};
}

// What CF-1012 adds when a checker ran: where to look next (13.1).
constexpr std::string_view SEE_LOG = "; its standard error is in the log";

void check_failed(Diagnostics& diagnostics, std::string_view process,
                  std::string_view reason, bool started = false) {
    diagnostics.error(CF_CHECK_FAILED, system_location(),
                      "protocol " + std::string(protocol_of(process)) +
                          ": the check could not run: " + std::string(reason) +
                          std::string(started ? SEE_LOG : std::string_view()));
}

// The diagnostics of one check, into `diagnostics`.
void take_run(const CheckRun& run, const ExpandedFile& file, bool offline,
              Diagnostics& diagnostics) {
    switch (run.kind) {
        case CheckRun::Kind::NOT_INSTALLED:
            if (offline) {
                diagnostics.warning(CW_NOT_CHECKED, system_location(),
                                    "protocol " +
                                        std::string(protocol_of(file.process)) +
                                        ": not checked (driver not installed)");
            } else {
                check_failed(diagnostics, file.process,
                             "the driver is not installed");
            }
            return;
        case CheckRun::Kind::FAILED:
            check_failed(diagnostics, file.process, run.reason, run.started);
            return;
        case CheckRun::Kind::RAN:
            break;
    }
    // Exit 2 (could not run) and any other status but 0 and 1, whatever
    // was written.
    if (run.exit_status != 0 && run.exit_status != 1) {
        check_failed(diagnostics, file.process,
                     "it exited with status " + std::to_string(run.exit_status),
                     run.started);
        return;
    }
    CheckParse parse =
        parse_check_output(run.output, run.exit_status, file.files);
    if (!parse.ok) {
        check_failed(diagnostics, file.process,
                     "its output is refused: " + parse.reason, run.started);
        return;
    }
    for (Diagnostic& diagnostic : parse.output.diagnostics) {
        diagnostics.add(std::move(diagnostic));
    }
    // A `more` after exit 1 may hide errors, after exit 0 only warnings.
    if (run.exit_status == 1) {
        diagnostics.count_unlisted_errors(
            static_cast<std::size_t>(parse.output.not_written));
    } else {
        diagnostics.count_unlisted_warnings(
            static_cast<std::size_t>(parse.output.not_written));
    }
}

}  // namespace

void run_checks(Validation& validation, CheckRunner& runner, bool offline) {
    Diagnostics diagnostics;
    for (const ExpandedFile& file : validation.expanded_files) {
        const CheckRun run = runner.run(
            CheckRequest{.process = file.process, .text = file.text});
        take_run(run, file, offline, diagnostics);
    }
    diagnostics.move_into(validation.report);
}

CheckLimits check_limits() noexcept {
    CheckLimits limits{.data_bytes = CHECK_DATA_BYTES,
                       .file_bytes = 0,
                       .cpu_seconds = CHECK_CPU_SECONDS,
                       .open_files = CHECK_OPEN_FILES,
                       .wall_seconds = CHECK_WALL_SECONDS,
                       .output_bytes = CHECK_OUTPUT_MAX_BYTES,
                       .error_bytes = CHECK_ERROR_BYTES};
#if defined(SCADA_CHECK_NO_DATA_LIMIT)
    // A sanitizer reserves address space beyond any useful bound (13.1).
    limits.data_bytes = 0;
#endif
    return limits;
}

namespace {

// Who the children run as, or why none may run.
struct Chosen {
    confchild::ChildTarget target;
    std::optional<std::string> refused;
};

Chosen choose_target(const ProcessCheckSetup& setup) {
    Chosen chosen;
    const Result<confchild::CallerCredentials> caller =
        confchild::caller_credentials();
    if (!caller.ok()) {
        chosen.refused = std::string(caller.status().message());
        return chosen;
    }
    if (confchild::drop_for(caller.value()) ==
        confchild::Drop::CALLER_TEST_BUILD) {
        chosen.target = {.drop = confchild::Drop::CALLER_TEST_BUILD,
                         .user = {.uid = caller.value().real_uid,
                                  .gid = caller.value().real_gid}};
        return chosen;
    }
    const confchild::SystemUserDirectory system;
    const confchild::UserDirectory& users =
        setup.users != nullptr ? *setup.users : system;
    std::string reason;
    const Result<confchild::ChildUser> user =
        confchild::look_up_check_user(users, reason);
    if (!user.ok()) {
        chosen.refused = reason;
        return chosen;
    }
    chosen.target = {.drop = confchild::Drop::TO_CHECK_USER,
                     .user = user.value()};
    return chosen;
}

}  // namespace

struct ProcessCheckRunner::State {
    ProcessCheckSetup setup;
    confchild::ChildTarget target;
    // Set when the check user is refused: no checker runs.
    std::optional<std::string> refused;
    std::string last_errors;
    // The checks this runner started, for the names of their files.
    std::uint64_t runs = 0;
};

ProcessCheckRunner::ProcessCheckRunner(ProcessCheckSetup setup)
    : state_(std::make_unique<State>()) {
    Chosen chosen = choose_target(setup);
    state_->setup = std::move(setup);
    state_->target = chosen.target;
    state_->refused = std::move(chosen.refused);
}

ProcessCheckRunner::~ProcessCheckRunner() = default;

bool ProcessCheckRunner::test_build() const noexcept {
    return !state_->refused &&
           state_->target.drop == confchild::Drop::CALLER_TEST_BUILD;
}

const std::string& ProcessCheckRunner::last_errors() const noexcept {
    return state_->last_errors;
}

namespace {

// 13.2's mode of a directory beside the versions that `scada-check` may
// read: rwxr-s---.
constexpr mode_t CHECK_DIR_MODE = S_ISGID | S_IRWXU | S_IRGRP | S_IXGRP;

// The check directory, made if missing and set to CHECK_DIR_MODE, owner
// root and group `scada-check` (but in a test build), whatever the umask; a
// link or another kind of file in its place is refused.
[[nodiscard]] Result<Fd> open_check_dir(const std::filesystem::path& path,
                                        const confchild::ChildTarget& target) {
    const std::filesystem::path parent_path =
        path.has_parent_path() ? path.parent_path() : ".";
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd parent(
        ::open(parent_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    const std::string name = path.filename().string();
    if (!parent.valid() || name.empty()) {
        return Status(StatusCode::IO_ERROR,
                      "the check directory could not be opened");
    }
    if (::mkdirat(parent.get(), name.c_str(), CHECK_DIR_MODE) != 0 &&
        errno != EEXIST) {
        return Status(StatusCode::IO_ERROR,
                      "the check directory could not be made");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    Fd dir(::openat(parent.get(), name.c_str(),
                    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!dir.valid()) {
        return Status(StatusCode::IO_ERROR,
                      "the check directory is not a directory");
    }
    struct stat status {};
    if (::fstat(dir.get(), &status) != 0 || status.st_uid != ::geteuid()) {
        return Status(StatusCode::IO_ERROR,
                      "the check directory is not this process's");
    }
    // Owner and group before the mode: chown clears the set-group-id bit.
    if (target.drop == confchild::Drop::TO_CHECK_USER &&
        ::fchown(dir.get(), 0, target.user.gid) != 0) {
        return Status(StatusCode::IO_ERROR,
                      "the check directory's owner could not be set");
    }
    if (::fchmod(dir.get(), CHECK_DIR_MODE) != 0) {
        return Status(StatusCode::IO_ERROR,
                      "the check directory's mode could not be set");
    }
    return dir;
}

// A check's file in the check directory, removed when this goes, on every
// path out of the check.
class CheckFile {
public:
    CheckFile(int dir, std::string name) : dir_(dir), name_(std::move(name)) {}
    ~CheckFile() { ::unlinkat(dir_, name_.c_str(), 0); }
    CheckFile(const CheckFile&) = delete;
    CheckFile& operator=(const CheckFile&) = delete;
    CheckFile(CheckFile&&) = delete;
    CheckFile& operator=(CheckFile&&) = delete;

private:
    int dir_;
    std::string name_;
};

// Creates `name` in `dir` for writing, mode 0400. A name already there is
// what a process with this pid left: a file or a link is removed first (a
// link is never followed), anything else refused.
[[nodiscard]] Fd create_check_file(int dir, const std::string& name) {
    constexpr int FLAGS = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    Fd out(::openat(dir, name.c_str(), FLAGS, S_IRUSR));
    if (!out.valid() && errno == EEXIST &&
        ::unlinkat(dir, name.c_str(), 0) == 0) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        out = Fd(::openat(dir, name.c_str(), FLAGS, S_IRUSR));
    }
    return out;
}

// `text` written to `out`, and the same file opened read-only for the
// child (a file of mode 0400: the owner may read it).
[[nodiscard]] Result<Fd> fill_check_file(int dir, const std::string& name,
                                         const Fd& out, std::string_view text) {
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t written =
            ::write(out.get(), text.data() + done, text.size() - done);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return Status(StatusCode::IO_ERROR,
                          "the file to check could not be written");
        }
        done += static_cast<std::size_t>(written);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    Fd readable(::openat(dir, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    struct stat written {};
    struct stat opened {};
    if (!readable.valid() || ::fstat(out.get(), &written) != 0 ||
        ::fstat(readable.get(), &opened) != 0 ||
        written.st_dev != opened.st_dev || written.st_ino != opened.st_ino) {
        return Status(StatusCode::IO_ERROR,
                      "the file to check could not be opened");
    }
    return readable;
}

[[nodiscard]] CheckRun failed(std::string reason, bool started = false) {
    CheckRun run;
    run.kind = CheckRun::Kind::FAILED;
    run.reason = std::move(reason);
    run.started = started;
    return run;
}

}  // namespace

CheckRun ProcessCheckRunner::run(const CheckRequest& request) {
    try {
        State& state = *state_;
        state.last_errors.clear();
        if (state.refused) {
            return failed(*state.refused);
        }
        const std::string name =
            request.process == "io"
                ? std::string("scada-io")
                : "scada-drv-" + std::string(protocol_of(request.process));
        const std::filesystem::path executable = state.setup.executables / name;
        std::error_code error;
        if (!std::filesystem::is_regular_file(executable, error)) {
            CheckRun run;
            run.kind = CheckRun::Kind::NOT_INSTALLED;
            return run;
        }
        const Result<Fd> dir =
            open_check_dir(state.setup.check_dir, state.target);
        if (!dir.ok()) {
            return failed(std::string(dir.status().message()));
        }
        // A name of its own: another `scada-conf` on the host may check the
        // same process at the same time (13.1).
        ++state.runs;
        const std::string file_name = std::string(request.process) + "." +
                                      std::to_string(::getpid()) + "." +
                                      std::to_string(state.runs) + ".json";
        const Fd out = create_check_file(dir.value().get(), file_name);
        if (!out.valid()) {
            return failed("the file to check could not be created");
        }
        const CheckFile removed(dir.value().get(), file_name);
        const Result<Fd> input =
            fill_check_file(dir.value().get(), file_name, out, request.text);
        if (!input.ok()) {
            return failed(std::string(input.status().message()));
        }
        const CheckLimits limits = check_limits();
        confchild::ChildSpec spec;
        spec.executable = executable.string();
        spec.arguments = {"--check"};
        spec.input = input.value().get();
        spec.limits = {.data_bytes = limits.data_bytes,
                       .cpu_seconds = limits.cpu_seconds,
                       .open_files = limits.open_files,
                       .file_bytes = limits.file_bytes,
                       .wall = std::chrono::seconds(limits.wall_seconds)};
        spec.output_limit = static_cast<std::size_t>(limits.output_bytes);
        spec.error_limit = static_cast<std::size_t>(limits.error_bytes);
        spec.host_lock = state.setup.host_lock;
        spec.lock_wait = state.setup.lock_wait;
        const Result<confchild::ChildOutcome> outcome =
            confchild::run_child(spec, state.target);
        if (!outcome.ok()) {
            return failed(std::string(outcome.status().message()));
        }
        state.last_errors = outcome.value().errors;
        // A child that never reached exec wrote nothing to its standard
        // error.
        const bool started =
            outcome.value().ending != confchild::Ending::NOT_STARTED;
        if (outcome.value().ending != confchild::Ending::EXITED) {
            return failed(confchild::describe(outcome.value(), spec.limits),
                          started);
        }
        CheckRun run;
        run.kind = CheckRun::Kind::RAN;
        run.exit_status = outcome.value().code;
        run.output = outcome.value().output;
        run.started = true;
        return run;
    } catch (const std::bad_alloc&) {
        return failed("no memory");
    }
}

}  // namespace scada::conf
