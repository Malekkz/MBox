#ifndef SCADA_TAGD_TAGD_H
#define SCADA_TAGD_TAGD_H

// scada-tagd: the service that creates the tag database from the tag-set
// definition and watches the liveness of every process (reference section 5;
// docs/contracts/tag-database.md, sections 3, 10 and 11.1).

#include <cstdint>
#include <iosfwd>
#include <span>
#include <string_view>

namespace scada::tag {
class RetainFileOps;
}  // namespace scada::tag

namespace scada::tagd {

// Process exit codes of `scada-tagd`.
inline constexpr int EXIT_OK = 0;
inline constexpr int EXIT_ERROR = 1;
inline constexpr int EXIT_USAGE = 2;
// The stop could not wait for a retain file still being written, for
// example in a hung fsync (decision D-59): retained values may be unsaved.
inline constexpr int EXIT_UNSAVED = 3;

// What `run` takes from `main`.
struct RunHooks {
    // Ends the process at once with `status`, without destructors, joins or
    // exit handlers; must not return. `main` passes a call of std::_Exit
    // (coding standard, section 7). Called only when a stop reached the
    // 5-s bound of the retain writer (EXIT_UNSAVED), after the log was
    // flushed: joining the writer could then wait for as long as the
    // kernel holds it. Null: `run` returns EXIT_UNSAVED and the writer is
    // joined on the way out.
    void (*exit_now)(int status) = nullptr;
    // Tests only: the file system calls of the retain writer, borrowed for
    // the call. Null: the operating system's.
    scada::tag::RetainFileOps* retain_file_ops = nullptr;
    // Tests only: replaces the pause between two looks at the clock while
    // the start waits for it (HostOptions::clock_wait_pause); true ends the
    // start as a stop would. Null: the wait on SIGTERM and SIGINT.
    bool (*clock_wait_pause)(std::int64_t timeout_ns) = nullptr;
    // Tests only: the period of the WARNING while the start's wait for a
    // usable version keeps failing (D-321). 0: 10 min. Never set by
    // scada-tagd's own `main`; only the test program
    // scada-tagd-test-failing-wait sets it.
    std::int64_t failing_warning_period_ns = 0;
};

// Runs the `scada-tagd` command. `args` are the command-line arguments
// without the program name and are treated as untrusted. Normal output goes
// to `out`, diagnostics to `err`. Returns the process exit code.
//
// With `--help` it prints the usage text and returns EXIT_OK. With unknown,
// repeated or incomplete arguments it returns EXIT_USAGE. Otherwise it runs
// as a service and blocks until it is told to stop:
// - it takes the tag set from the version store (`--store <directory>`,
//   default /var/lib/scada/conf): the `tag-set.json` of the version that
//   `active` names, read through that version's directory opened once
//   (configuration schemas contract 13.5; decision D-227). With no `active`
//   yet it waits for one, feeding the watchdog. The tag set must hold a
//   process named `tagd` with the user id this process runs as, and its
//   hash must equal the version's `config_hash`;
// - with `--tag-set <file>` it builds from that file instead and follows
//   no store, reports no `config_id` and writes no refusal record;
// - it reuses the current generation in the base directory
//   (`--base-dir <directory>`) if the tag set is unchanged, and creates the
//   next generation otherwise; built from the store, it then writes the
//   version's `config_id` with `config_state` 1 to its own tags;
// - if the store's tag set cannot be built (not valid, not the version's
//   `config_hash`, or no room in shared memory), it writes `refused.json`
//   to the run directory (`--run-dir <directory>`, default
//   /run/scada/tagd) and waits for the next version; the record is
//   removed before every build;
// - it reports readiness to the service manager named in the environment
//   (NOTIFY_SOCKET) once a generation is built or a refusal recorded;
// - from the main loop it follows `active` (an inotify watch and a look
//   every 5 s): a version with the generation's `config_hash` is reported
//   at once with its `config_id` and `config_state` 1; another tag set is
//   a generation change, built while it runs; a tag set it refuses, or a
//   change that fails, keeps the old generation and is reported with
//   `config_state` 2 (D-228);
// - at every liveness check it writes its own heartbeat, sets and clears
//   the `down` flag of every process, removes entries that do not belong in
//   the generation directory and logs every change; the first check of a
//   new generation also logs each process that has not attached; from the
//   same loop it feeds the service manager's watchdog four times in its
//   interval (WATCHDOG_USEC);
// - from the same loop it writes the retained values of the tags marked
//   retain to the retain directory (`--retain-dir <directory>`, default
//   /var/lib/scada/retain) when they changed, at most every
//   `--retain-interval-ms` (default 5000), and within 1 s for a tag marked
//   retain_now; it finishes the generations it retired: once an owner's
//   process has left one, it writes that owner's values there marked FINAL,
//   and once every process has left, or after 30 s, it removes it;
// - on SIGTERM or SIGINT it writes the retained values that changed, marks
//   itself as stopping, leaves the generation in place and returns EXIT_OK;
//   if the retain writer does not finish within 5 s it logs `values unsaved
//   at exit` at ERROR, flushes the log and ends through `hooks.exit_now`
//   with EXIT_UNSAVED;
// - it returns EXIT_ERROR if the tag-set file (with `--tag-set`), the
//   store, the run directory, the base directory, the retain directory or
//   the environment is not usable, or if another instance is running.
// Without a service manager it runs the same way and sends nothing. Log
// records go to the journal under a service manager and to the standard
// error stream otherwise.
//
// It blocks SIGTERM and SIGINT for the calling thread and leaves them
// blocked. Call it from the main thread before starting any other.
[[nodiscard]] int run(std::span<const std::string_view> args, std::ostream& out,
                      std::ostream& err, const RunHooks& hooks);

// `run` with no hooks.
[[nodiscard]] int run(std::span<const std::string_view> args, std::ostream& out,
                      std::ostream& err);

}  // namespace scada::tagd

#endif  // SCADA_TAGD_TAGD_H
