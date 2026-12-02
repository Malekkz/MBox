#include "scada/conf/check_run.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/validate.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): kill is declared here, not in <csignal>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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

namespace {

// The bytes of `name` below `dir`, read through the descriptor that was
// checked: a regular file, at most `limit` bytes.
Result<std::string> read_expanded(int dir, const std::string& name,
                                  std::size_t limit) {
    constexpr int FLAGS = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd file(::openat(dir, name.c_str(), FLAGS));
    if (!file.valid()) {
        return Status(StatusCode::IO_ERROR,
                      "an expanded file cannot be opened");
    }
    struct stat info {};
    if (::fstat(file.get(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return Status(StatusCode::IO_ERROR,
                      "an expanded file is not a regular file");
    }
    if (info.st_size < 0 || static_cast<std::uintmax_t>(info.st_size) > limit) {
        return Status(StatusCode::OUT_OF_RANGE,
                      "an expanded file is over its limit");
    }
    std::string text(static_cast<std::size_t>(info.st_size), '\0');
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t got =
            ::read(file.get(), std::span<char>(text).subspan(done).data(),
                   text.size() - done);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return Status(StatusCode::IO_ERROR,
                          "an expanded file cannot be read");
        }
        done += static_cast<std::size_t>(got);
    }
    // A file that grew after fstat is read to its first size only; one
    // byte more would show it.
    char extra = 0;
    if (::read(file.get(), &extra, 1) != 0) {
        return Status(StatusCode::IO_ERROR,
                      "an expanded file changed while it was read");
    }
    return text;
}

}  // namespace

Status run_checks_from(Report& report, int dir,
                       std::span<const ReceivedExpanded> files,
                       CheckRunner& runner, bool offline) {
    Diagnostics diagnostics;
    Status failed;
    for (const ReceivedExpanded& received : files) {
        Result<std::string> text = read_expanded(
            dir, "expanded/" + received.process + ".json", EXPANDED_MAX_BYTES);
        if (!text.ok()) {
            failed = text.status();
            break;
        }
        const ExpandedFile file{.process = received.process,
                                .text = std::move(text).value(),
                                .files = received.files};
        const CheckRun run = runner.run(
            CheckRequest{.process = file.process, .text = file.text});
        take_run(run, file, offline, diagnostics);
    }
    diagnostics.move_into(report);
    return failed;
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

Status caller_may_check(confchild::Drop drop, bool allow_test_build) noexcept {
    if (drop == confchild::Drop::CALLER_TEST_BUILD && !allow_test_build) {
        return {StatusCode::FAILED_PRECONDITION,
                "scada-conf validation with checks must run as root"};
    }
    return {};
}

namespace {

// The mode of the host lock's directory when it is made: `/run/scada`'s
// (13.2: `d /run/scada 0755 root root -`).
constexpr mode_t LOCK_DIR_MODE =
    S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH;
// The boot id: its file, and its form (36 characters, hex digits and
// dashes).
constexpr const char* BOOT_ID_FILE = "/proc/sys/kernel/random/boot_id";
constexpr std::size_t BOOT_ID_BYTES = 36;
// The id of a boot that cannot be read: every file then has the same, and
// only the pid tells a live run from a dead one.
constexpr std::string_view UNKNOWN_BOOT = "unknown";
// The most entries of `check/` one sweep looks at: one per process that
// died, which a unit does not reach between two boots.
constexpr std::size_t MAX_SWEPT_ENTRIES = 4096;

// Why the directory `dir` of the host lock is refused, from its `lstat`.
[[nodiscard]] std::string lock_dir_refused(const std::string& dir, bool read,
                                           const struct stat& status) {
    if (!read) {
        return dir + " cannot be read";
    }
    if (!S_ISDIR(status.st_mode)) {
        return dir + " is not a directory (a link is not followed)";
    }
    constexpr unsigned OCTAL = 8;
    const auto mode = static_cast<unsigned>(status.st_mode & ALLPERMS);
    return dir + " belongs to uid " + std::to_string(status.st_uid) +
           " with mode 0" + std::to_string(mode / (OCTAL * OCTAL)) +
           std::to_string(mode / OCTAL % OCTAL) + std::to_string(mode % OCTAL) +
           "; it must be root's, with no group or other write";
}

// The directory of the host lock `path`, made as root if missing, mode
// LOCK_DIR_MODE whatever the umask. One that exists (tmpfiles makes it at
// boot) must be a directory of root's that no group or other user may
// write, or another user could replace the lock file (the systems re-check
// of #240).
[[nodiscard]] Status make_lock_dir(const std::string& path,
                                   std::string* reason) {
    const std::filesystem::path dir = std::filesystem::path(path).parent_path();
    if (::mkdir(dir.c_str(), LOCK_DIR_MODE) != 0) {
        if (errno != EEXIST) {
            return {StatusCode::IO_ERROR,
                    "the directory of the host lock could not be made"};
        }
        struct stat status {};
        const bool read = ::lstat(dir.c_str(), &status) == 0;
        if (!read || !S_ISDIR(status.st_mode) || status.st_uid != 0 ||
            (status.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
            if (reason != nullptr) {
                *reason = lock_dir_refused(dir.string(), read, status);
            }
            return {StatusCode::FAILED_PRECONDITION,
                    "the directory of the host lock is not root's alone"};
        }
        return {};
    }
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd made(
        ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (!made.valid() || ::fchown(made.get(), 0, 0) != 0 ||
        ::fchmod(made.get(), LOCK_DIR_MODE) != 0) {
        return {StatusCode::IO_ERROR,
                "the directory of the host lock could not be made"};
    }
    return {};
}

// This boot's id, or UNKNOWN_BOOT.
[[nodiscard]] std::string boot_id() {
    std::ifstream file(BOOT_ID_FILE);
    std::string text;
    std::getline(file, text);
    const bool valid =
        text.size() == BOOT_ID_BYTES &&
        std::all_of(text.begin(), text.end(), [](char character) {
            return (character >= '0' && character <= '9') ||
                   (character >= 'a' && character <= 'f') || character == '-';
        });
    return valid ? text : std::string(UNKNOWN_BOOT);
}

}  // namespace

struct ProcessCheckRunner::State {
    ProcessCheckSetup setup;
    confchild::ChildTarget target;
    // Set when the check user is refused: no checker runs.
    std::optional<std::string> refused;
    // The host lock this runner takes: the setup's as root, the test
    // build's own otherwise.
    std::string lock_file;
    std::string boot;
    std::string last_errors;
    // The checks this runner started, for the names of their files.
    std::uint64_t runs = 0;
    // The build of each protocol's last check that ran, by protocol.
    std::map<std::string, std::string, std::less<>> builds;
};

Result<std::unique_ptr<ProcessCheckRunner>> ProcessCheckRunner::create(
    ProcessCheckSetup setup, std::string* reason) {
    try {
        const Result<confchild::CallerCredentials> caller =
            confchild::caller_credentials();
        if (!caller.ok()) {
            return caller.status();
        }
        const confchild::Drop drop = confchild::drop_for(caller.value());
        if (const Status allowed =
                caller_may_check(drop, setup.allow_test_build);
            !allowed.ok()) {
            return allowed;
        }
        auto runner =
            std::make_unique<ProcessCheckRunner>(std::move(setup), Made{});
        State& state = *runner->state_;
        state.boot = boot_id();
        if (drop == confchild::Drop::CALLER_TEST_BUILD) {
            state.target = {.drop = drop,
                            .user = {.uid = caller.value().real_uid,
                                     .gid = caller.value().real_gid}};
            Result<std::string> lock = confchild::test_build_lock_file(reason);
            if (!lock.ok()) {
                return lock.status();
            }
            state.lock_file = std::move(lock).value();
            return runner;
        }
        state.lock_file = state.setup.host_lock;
        if (const Status made = make_lock_dir(state.lock_file, reason);
            !made.ok()) {
            return made;
        }
        const confchild::SystemUserDirectory system;
        const confchild::UserDirectory& users =
            state.setup.users != nullptr ? *state.setup.users : system;
        std::string user_refused;
        const Result<confchild::ChildUser> user =
            confchild::look_up_check_user(users, user_refused);
        if (!user.ok()) {
            // Per protocol, as 13.1 says: CF-1012 with the reason.
            state.refused = user_refused;
            return runner;
        }
        state.target = {.drop = drop, .user = user.value()};
        return runner;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED, "no memory");
    }
}

ProcessCheckRunner::ProcessCheckRunner(ProcessCheckSetup setup, Made /*unused*/)
    : state_(std::make_unique<State>()) {
    state_->setup = std::move(setup);
}

ProcessCheckRunner::~ProcessCheckRunner() = default;

bool ProcessCheckRunner::test_build() const noexcept {
    return !state_->refused &&
           state_->target.drop == confchild::Drop::CALLER_TEST_BUILD;
}

const std::string& ProcessCheckRunner::last_errors() const noexcept {
    return state_->last_errors;
}

std::vector<CheckedBuild> ProcessCheckRunner::builds() const {
    std::vector<CheckedBuild> out;
    out.reserve(state_->builds.size());
    for (const auto& [protocol, build] : state_->builds) {
        out.push_back(CheckedBuild{.protocol = protocol, .build = build});
    }
    return out;
}

Result<std::string> executable_build(int file) {
    struct stat before {};
    if (file < 0 || ::fstat(file, &before) != 0) {
        return Status(StatusCode::IO_ERROR,
                      "the driver executable could not be read");
    }
    if (!S_ISREG(before.st_mode)) {
        return Status(StatusCode::FAILED_PRECONDITION,
                      "the driver executable is not a regular file");
    }
    if (static_cast<std::uint64_t>(before.st_size) > MAX_EXECUTABLE_BYTES) {
        return Status(StatusCode::OUT_OF_RANGE,
                      "the driver executable is larger than 256 MiB");
    }
    // pread from 0: the descriptor's offset is neither used nor moved.
    constexpr std::size_t BLOCK = std::size_t{64} * KIB;
    std::vector<std::uint8_t> buffer(BLOCK);
    Sha256 digest;
    std::uint64_t total = 0;
    while (true) {
        const ssize_t count = ::pread(file, buffer.data(), buffer.size(),
                                      static_cast<off_t>(total));
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return Status(StatusCode::IO_ERROR,
                          "the driver executable could not be read");
        }
        if (count == 0) {
            break;
        }
        total += static_cast<std::uint64_t>(count);
        if (total > MAX_EXECUTABLE_BYTES) {
            return Status(StatusCode::OUT_OF_RANGE,
                          "the driver executable is larger than 256 MiB");
        }
        digest.update(std::span<const std::uint8_t>(
            buffer.data(), static_cast<std::size_t>(count)));
    }
    if (total != static_cast<std::uint64_t>(before.st_size)) {
        return Status(StatusCode::FAILED_PRECONDITION,
                      "the driver executable changed while it was read");
    }
    constexpr std::string_view HEX = "0123456789abcdef";
    constexpr unsigned NIBBLE_BITS = 4U;
    constexpr unsigned NIBBLE_MASK = 0xFU;
    std::string text;
    text.reserve(2 * SHA256_DIGEST_BYTES);
    for (const std::uint8_t byte : digest.finish()) {
        text.push_back(HEX[byte >> NIBBLE_BITS]);
        text.push_back(HEX[byte & NIBBLE_MASK]);
    }
    return text;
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

// The boot and the pid of a check file's name,
// `<process>.<boot>.<pid>.<n>.json`; nothing for another name.
struct FileOwner {
    std::string_view boot;
    pid_t pid = 0;
};
[[nodiscard]] std::optional<FileOwner> owner_of(std::string_view name) {
    constexpr std::string_view SUFFIX = ".json";
    if (!name.ends_with(SUFFIX)) {
        return std::nullopt;
    }
    name.remove_suffix(SUFFIX.size());
    // From the end: n, the pid, the boot; the process before them.
    std::array<std::string_view, 3> parts{};
    for (std::string_view& part : parts) {
        const std::size_t dot = name.rfind('.');
        if (dot == std::string_view::npos || dot == 0) {
            return std::nullopt;
        }
        part = name.substr(dot + 1);
        name = name.substr(0, dot);
    }
    FileOwner owner{.boot = parts[2], .pid = 0};
    const std::string_view pid = parts[1];
    const auto [end, error] =
        std::from_chars(pid.data(), pid.data() + pid.size(), owner.pid);
    if (error != std::errc() || end != pid.data() + pid.size() ||
        owner.pid <= 0) {
        return std::nullopt;
    }
    return owner;
}

// Removes the check files of runs that are gone (the review of #240):
// another boot's, or one whose pid no longer runs (kill(pid, 0) gives
// ESRCH; the boot id in the name keeps a pid used again after a reboot
// from passing for the old one). Called under the host lock, so no run can
// start between the test and the removal; a run of this boot that is alive
// keeps its file. A name not of this form is left for `--recover`.
void sweep_dead_runs(int dir, std::string_view boot) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    const int copy = ::fcntl(dir, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) {
        return;
    }
    DIR* const stream = ::fdopendir(copy);
    if (stream == nullptr) {
        static_cast<void>(::close(copy));
        return;
    }
    ::rewinddir(stream);
    std::vector<std::string> dead;
    for (std::size_t seen = 0; seen < MAX_SWEPT_ENTRIES; ++seen) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the stream belongs to this call alone; readdir is safe on separate streams
        const dirent* entry = ::readdir(stream);
        if (entry == nullptr) {
            break;
        }
        const std::string_view name(static_cast<const char*>(entry->d_name));
        const std::optional<FileOwner> owner = owner_of(name);
        if (!owner) {
            continue;
        }
        if (owner->boot != boot ||
            (::kill(owner->pid, 0) != 0 && errno == ESRCH)) {
            dead.emplace_back(name);
        }
    }
    static_cast<void>(::closedir(stream));
    for (const std::string& name : dead) {
        // A directory of that name is not removed (unlinkat without
        // AT_REMOVEDIR).
        static_cast<void>(::unlinkat(dir, name.c_str(), 0));
    }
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
        // Opened once and run through this descriptor (execveat), so the
        // build digested is the file that runs, whatever its path names by
        // then (#259). O_NONBLOCK: a FIFO in its place must not wait for
        // a writer, holding the store lock, before its type is checked.
        constexpr int PROGRAM_FLAGS =
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd program(::open(executable.c_str(), PROGRAM_FLAGS));
        if (!program.valid()) {
            if (errno == ENOENT) {
                CheckRun run;
                run.kind = CheckRun::Kind::NOT_INSTALLED;
                return run;
            }
            return failed(errno == ELOOP
                              ? "the driver executable is a link"
                              : "the driver executable could not be opened");
        }
        struct stat before {};
        if (::fstat(program.get(), &before) != 0) {
            return failed("the driver executable could not be read");
        }
        if (!S_ISREG(before.st_mode)) {
            return failed("the driver executable is not a regular file");
        }
        Result<std::string> build = executable_build(program.get());
        if (!build.ok()) {
            return failed(std::string(build.status().message()));
        }
        const Result<Fd> dir =
            open_check_dir(state.setup.check_dir, state.target);
        if (!dir.ok()) {
            return failed(std::string(dir.status().message()));
        }
        // The host lock, from before the sweep and the file until the file
        // is removed: declared before the file, it goes after it.
        // Or the caller's, held across validation and the checks.
        Result<confchild::HostLock> own_lock = confchild::HostLock();
        const confchild::HostLock* lock = state.setup.held_lock;
        if (lock == nullptr) {
            own_lock = confchild::take_host_lock(state.lock_file,
                                                 state.setup.lock_wait);
            if (!own_lock.ok()) {
                return failed("it could not start: " +
                              std::string(own_lock.status().message()));
            }
            lock = &own_lock.value();
        } else if (!lock->held()) {
            return failed("it could not start: the host lock is not held");
        }
        sweep_dead_runs(dir.value().get(), state.boot);
        // A name of its own: another `scada-conf` on the host may check the
        // same process (13.1).
        ++state.runs;
        const std::string file_name = std::string(request.process) + "." +
                                      state.boot + "." +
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
        spec.executable_fd = program.get();
        spec.arguments = {"--check"};
        spec.input = input.value().get();
        spec.limits = {.data_bytes = limits.data_bytes,
                       .cpu_seconds = limits.cpu_seconds,
                       .open_files = limits.open_files,
                       .file_bytes = limits.file_bytes,
                       .wall = std::chrono::seconds(limits.wall_seconds)};
        spec.output_limit = static_cast<std::size_t>(limits.output_bytes);
        spec.error_limit = static_cast<std::size_t>(limits.error_bytes);
        spec.held_lock = lock;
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
        // A write to the file, or a change of its times, while it was
        // digested or ran would make the build a guess: refused. (Device
        // and inode cannot differ: both come from this descriptor.)
        struct stat after {};
        if (::fstat(program.get(), &after) != 0 ||
            after.st_size != before.st_size ||
            after.st_ctim.tv_sec != before.st_ctim.tv_sec ||
            after.st_ctim.tv_nsec != before.st_ctim.tv_nsec ||
            after.st_mtim.tv_sec != before.st_mtim.tv_sec ||
            after.st_mtim.tv_nsec != before.st_mtim.tv_nsec) {
            return failed("the driver executable changed during its check",
                          true);
        }
        CheckRun run;
        run.kind = CheckRun::Kind::RAN;
        run.exit_status = outcome.value().code;
        run.output = outcome.value().output;
        run.started = true;
        run.build = std::move(build.value());
        state.builds.insert_or_assign(std::string(protocol_of(request.process)),
                                      run.build);
        return run;
    } catch (const std::bad_alloc&) {
        return failed("no memory");
    }
}

}  // namespace scada::conf
