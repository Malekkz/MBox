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

void check_failed(Diagnostics& diagnostics, std::string_view process,
                  std::string_view reason) {
    diagnostics.error(CF_CHECK_FAILED, system_location(),
                      "protocol " + std::string(protocol_of(process)) +
                          ": the check could not run: " + std::string(reason));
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
            check_failed(diagnostics, file.process, run.reason);
            return;
        case CheckRun::Kind::RAN:
            break;
    }
    // Exit 2 (could not run) and any other status but 0 and 1, whatever
    // was written.
    if (run.exit_status != 0 && run.exit_status != 1) {
        check_failed(
            diagnostics, file.process,
            "it exited with status " + std::to_string(run.exit_status));
        return;
    }
    CheckParse parse =
        parse_check_output(run.output, run.exit_status, file.files);
    if (!parse.ok) {
        check_failed(diagnostics, file.process,
                     "its output is refused: " + parse.reason);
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

// `text` in a new file `path`, open read-only for the child; the file is
// removed by the caller after the check.
[[nodiscard]] Result<Fd> write_check_file(const std::filesystem::path& path,
                                          std::string_view text) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd out(::open(path.c_str(),
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        S_IRUSR | S_IWUSR));
    if (!out.valid()) {
        return Status(StatusCode::IO_ERROR,
                      "the file to check could not be created");
    }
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
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    Fd readable(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (!readable.valid()) {
        return Status(StatusCode::IO_ERROR,
                      "the file to check could not be opened");
    }
    return readable;
}

[[nodiscard]] CheckRun failed(std::string reason) {
    CheckRun run;
    run.kind = CheckRun::Kind::FAILED;
    run.reason = std::move(reason);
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
        std::filesystem::create_directories(state.setup.check_dir, error);
        const std::filesystem::path path =
            state.setup.check_dir / (std::string(request.process) + ".json");
        std::filesystem::remove(path, error);
        Result<Fd> input = write_check_file(path, request.text);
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
        const Result<confchild::ChildOutcome> outcome =
            confchild::run_child(spec, state.target);
        std::filesystem::remove(path, error);
        if (!outcome.ok()) {
            return failed(std::string(outcome.status().message()));
        }
        state.last_errors = outcome.value().errors;
        if (outcome.value().ending != confchild::Ending::EXITED) {
            return failed(confchild::describe(outcome.value(), spec.limits));
        }
        CheckRun run;
        run.kind = CheckRun::Kind::RAN;
        run.exit_status = outcome.value().code;
        run.output = outcome.value().output;
        return run;
    } catch (const std::bad_alloc&) {
        CheckRun run;
        run.kind = CheckRun::Kind::FAILED;
        run.reason = "no memory";
        return run;
    }
}

}  // namespace scada::conf
