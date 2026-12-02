#ifndef SCADA_CONF_CHECK_RUN_H
#define SCADA_CONF_CHECK_RUN_H

// Stage 7's second part (configuration schemas 13.1): each protocol's check
// mode on its expanded file, run by a CheckRunner, and its output read as
// outside input into the report: the protocol's diagnostics, CF-1012 for a
// check that could not run or broke its format, CW-1013 offline for a
// driver that is not installed.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/validate.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

inline constexpr std::uint16_t CF_CHECK_FAILED = 1012;
inline constexpr std::uint16_t CW_NOT_CHECKED = 1013;

// One check, as stage 7 asks it.
struct CheckRequest {
    // `io` or `drv-<protocol>`.
    std::string_view process;
    // The expanded file's bytes, exactly as commit step 1 writes them.
    std::string_view text;
};

// How a check went, as its runner saw it.
struct CheckRun {
    enum class Kind : unsigned char {
        // The check ran and exited: `exit_status` and `output` hold.
        RAN,
        // The protocol's driver executable is not installed.
        NOT_INSTALLED,
        // The check could not run, crashed, passed a limit or was killed:
        // `reason` says which (CF-1012).
        FAILED,
    };
    Kind kind = Kind::FAILED;
    int exit_status = 0;
    std::string output;
    std::string reason;
    // True if a checker was started, so that its standard error is in the
    // caller's log: CF-1012 then says so.
    bool started = false;
    // RAN only: the build of the executable that ran, `executable_build` of
    // the descriptor it was run from (#259); empty otherwise.
    std::string build;
};

// The build of one protocol's checker, for meta.json's `checked` (13.1,
// "After a driver update").
struct CheckedBuild {
    // `modbus` for `drv-modbus`; `io` for `io`.
    std::string protocol;
    // 64 lowercase hexadecimal digits.
    std::string build;
};

// The largest driver executable digested; a larger one is not run.
inline constexpr std::uint64_t MAX_EXECUTABLE_BYTES = std::uint64_t{256}
                                                      << 20U;

// The build of the executable open on `fd`: the SHA-256 of its bytes, 64
// lowercase hexadecimal digits, read with pread from offset 0 to end of
// file (the descriptor's offset is not moved). FAILED_PRECONDITION for a
// file that is not regular, or whose size changed while it was read;
// OUT_OF_RANGE past MAX_EXECUTABLE_BYTES; IO_ERROR if it cannot be read.
[[nodiscard]] Result<std::string> executable_build(int fd);

// Runs one check; the process runner below runs it as a dropped child.
class CheckRunner {
public:
    CheckRunner() = default;
    virtual ~CheckRunner() = default;
    CheckRunner(const CheckRunner&) = delete;
    CheckRunner& operator=(const CheckRunner&) = delete;
    CheckRunner(CheckRunner&&) = delete;
    CheckRunner& operator=(CheckRunner&&) = delete;

    [[nodiscard]] virtual CheckRun run(const CheckRequest& request) = 0;
};

// Runs the check of each of `validation.expanded_files` with `runner` and
// adds what it finds to `validation.report`, at the place each diagnostic
// names, or for CF-1012 and CW-1013 at `system.yaml`:
// - exit 0 or 1 with output in the format of check_output.h: its
//   diagnostics; the `more` it counted as errors after exit 1 and warnings
//   after exit 0;
// - exit 2, any other status, FAILED, or output outside the format:
//   CF-1012 `protocol {name}: the check could not run: {reason}`, followed
//   by `; its standard error is in the log` when a checker was started;
// - NOT_INSTALLED: offline, CW-1013 `protocol {name}: not checked (driver
//   not installed)`; on the unit, CF-1012, as a commit always runs stage 7.
// Every protocol is checked, whatever another gave. Does nothing for a
// validation without expanded files (one that did not pass stage 6).
void run_checks(Validation& validation, CheckRunner& runner, bool offline);

// As `run_checks`, for the expanded files a validation in the child wrote
// below the directory `dir` (D-205: `expanded/<process>.json`, in the order
// of `files`, whose `files` tables give the places a check may name): each
// is read once, opened O_NOFOLLOW, a regular
// file of at most EXPANDED_MAX_BYTES, one at a time, and checked as its
// CheckRequest::text, so at most one is held. Root's own failure to read
// one is an error (IO_ERROR, OUT_OF_RANGE past the bound) and adds nothing
// for the files after it; the diagnostics of the checks before it stay.
[[nodiscard]] Status run_checks_from(Report& report, int dir,
                                     std::span<const ReceivedExpanded> files,
                                     CheckRunner& runner, bool offline);

// The limits of a check child (13.1): RLIMIT_DATA 512 MiB in a build
// without a sanitizer and none in a sanitizer build, a build setting not
// selectable at run time; RLIMIT_FSIZE 0 in every build (D-203).
struct CheckLimits {
    std::uint64_t data_bytes = 0;
    std::uint64_t file_bytes = 0;
    std::uint64_t cpu_seconds = 0;
    std::uint64_t open_files = 0;
    std::uint64_t wall_seconds = 0;
    std::uint64_t output_bytes = 0;
    std::uint64_t error_bytes = 0;
};
[[nodiscard]] CheckLimits check_limits() noexcept;

// What the process runner needs.
struct ProcessCheckSetup {
    // The directory of the driver executables in the install tree: the
    // check of `drv-<protocol>` runs `<dir>/scada-drv-<protocol> --check`,
    // that of `io` runs `<dir>/scada-io --check`.
    std::filesystem::path executables;
    // The private directory of `scada-conf` the files are written to for
    // the check (13.1: `/var/lib/scada/conf/check/`). Made if missing; set
    // to mode 2750, owner root, group `scada-check` before every check,
    // whatever the umask (13.2; owner and group are left in a test build).
    // A link in its place is refused. Each check's file has a name of its
    // own, `<process>.<boot>.<pid>.<n>.json` (the boot id, this process, n
    // counting this runner's checks from 1), mode 0400, and is removed when
    // the check ends, however it ends. Under the host lock, before each
    // check, the files of a process that is gone (another boot's, or a pid
    // that no longer runs) are removed; `scada-conf --recover` empties the
    // directory at boot.
    std::filesystem::path check_dir;
    // The user database the check user is looked up in; the system's when
    // null. A test gives its own.
    const confchild::UserDirectory* users = nullptr;
    // The host-wide lock of the check children (libscada-confchild), as
    // root: its directory is made, mode 0755, owner root, if it is missing
    // (`/run/scada`, which tmpfiles also makes). A test build uses
    // `confchild::test_build_lock_file()` instead.
    std::string host_lock = std::string(confchild::HOST_LOCK_FILE);
    std::chrono::milliseconds lock_wait = confchild::DEFAULT_LOCK_WAIT;
    // A host lock the caller took for validation and the checks after it,
    // held until they end: the runner then takes none, as a second flock of
    // the same process would wait for itself and give a false CF-1012 (the
    // review of 102c-5). Null: each check takes the lock itself.
    const confchild::HostLock* held_lock = nullptr;
    // Whether a caller that is not root may run the checks as itself (13.1,
    // "A test build"): the tests, and a `scada-conf` not built for release,
    // which sets it only from a compile-time constant a release build cannot
    // turn on, never from an option, the environment or a file (D-203).
    // Otherwise such a caller is refused before any check (`create`).
    bool allow_test_build = false;
};

// FAILED_PRECONDITION "scada-conf validation with checks must run as root"
// for a caller that would run the checks as itself (`drop`
// CALLER_TEST_BUILD) where a test build is not allowed; OK otherwise.
[[nodiscard]] Status caller_may_check(confchild::Drop drop,
                                      bool allow_test_build) noexcept;

// A runner that runs each check as a child of this process, dropped to
// `scada-check` (libscada-confchild): the user is looked up once here, and
// a refusal makes every check FAILED with its reason, so that no checker
// runs. A caller that is not root runs it as itself (the test build); the
// runner logs nothing itself, and `test_build()` tells the caller to log
// it. The expanded file reaches the child as descriptor 3, opened
// read-only on a file of mode 0400, so the checker can neither write it
// through descriptor 3 nor open it again for writing.
//
// The driver executable is opened once, O_RDONLY | O_CLOEXEC | O_NOFOLLOW,
// digested (`executable_build`) and run through that descriptor
// (ChildSpec::executable_fd), so its build is that of the file that ran.
// A missing file or one that is not a regular file is NOT_INSTALLED; a link
// in its place, a file past MAX_EXECUTABLE_BYTES, or one whose device,
// inode, size, ctime or mtime changed between the digest and the end of
// its check is FAILED.
class ProcessCheckRunner final : public CheckRunner {
    struct Made {};

public:
    // The runner, or why no check may run at all, refused once and up
    // front rather than as CF-1012 per protocol: `caller_may_check`; an
    // error reading the caller's credentials; FAILED_PRECONDITION for a
    // directory of the host lock that others could use, with `reason` (if
    // given) naming the directory and its owner or mode; IO_ERROR if it
    // cannot be made.
    [[nodiscard]] static Result<std::unique_ptr<ProcessCheckRunner>> create(
        ProcessCheckSetup setup, std::string* reason = nullptr);
    // For `create` only.
    ProcessCheckRunner(ProcessCheckSetup setup, Made /*unused*/);
    ~ProcessCheckRunner() override;
    ProcessCheckRunner(const ProcessCheckRunner&) = delete;
    ProcessCheckRunner& operator=(const ProcessCheckRunner&) = delete;
    ProcessCheckRunner(ProcessCheckRunner&&) = delete;
    ProcessCheckRunner& operator=(ProcessCheckRunner&&) = delete;

    [[nodiscard]] CheckRun run(const CheckRequest& request) override;

    // True if the checks run as the caller (13.1, "A test build").
    [[nodiscard]] bool test_build() const noexcept;
    // What the last check wrote to its standard error, up to 64 KiB, for
    // the caller's log; never parsed.
    [[nodiscard]] const std::string& last_errors() const noexcept;
    // The build of each protocol's last check that ran (RAN) since `create`,
    // one entry per protocol, in byte order of `protocol`: meta.json's
    // `checked` (13.1; D-196).
    [[nodiscard]] std::vector<CheckedBuild> builds() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace scada::conf

#endif  // SCADA_CONF_CHECK_RUN_H
