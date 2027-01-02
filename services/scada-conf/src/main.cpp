// Thin executable: all logic is in libscada-conf and libscada-confctl. Its
// modes (configuration schemas 13, 13.1; decisions D-205, D-215):
// - `--validate-child`: the validation child, which root's commands start
//   with the staged tree as descriptor 3;
// - `--recover` and `--observe`: the boot oneshots, run as root by their
//   units.

#include "scada/common/core_dump.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/thread_policy.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"
#include "scada/confctl/boot.h"

#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

constexpr std::string_view USAGE =
    "usage: scada-conf --recover | --observe\n"
    "       scada-conf --validate-child <process>=<uid> ...\n"
    "  --recover   at boot, before every service: repairs the configuration\n"
    "              store and commits the installed tree at the first start.\n"
    "              Exit 0, or 1 on a failure.\n"
    "  --observe   at boot, after scada-tagd: records the apply of the\n"
    "              active version, switches back a version scada-tagd\n"
    "              refused, and checks the active version again after a\n"
    "              driver update. Exit 0; 1 on its own failure; 2 a driver\n"
    "              update refuses the active version; 3 no version to\n"
    "              switch back to; 4 an automatic commit refused; 5 a switch\n"
    "              back that could not be recorded.\n"
    "  --validate-child\n"
    "              started by scada-conf itself, with the staged tree as\n"
    "              descriptor 3.\n";
// How long the oneshot waits for its last records to reach the journal.
constexpr std::chrono::seconds LOG_FLUSH_WAIT{5};

int validation_child(std::span<char*> options) {
    // Its CPU limit ends it with SIGXCPU, which must start no core_pattern
    // helper (D-418).
    if (!scada::forbid_core_dump().ok()) {
        const int error = errno;
        std::cerr << "scada-conf --validate-child: it could not be made "
                     "non-dumpable: "
                  << std::generic_category().message(error) << '\n';
        // 2: it could not run.
        return scada::conf::ChildExit{}.status;
    }
    const std::vector<std::string> arguments(options.begin(), options.end());
    const scada::conf::ChildExit ended = scada::conf::validation_child_main(
        arguments, scada::confchild::INPUT_FD, STDOUT_FILENO);
    if (!ended.message.empty()) {
        std::cerr << "scada-conf --validate-child: " << ended.message << '\n';
    }
    return ended.status;
}

// A boot oneshot, logging to the journal (or standard error without one).
template <typename Run>
int oneshot(Run run) {
    scada::Result<std::unique_ptr<scada::LogSink>> sink =
        scada::make_default_sink();
    if (!sink.ok()) {
        std::cerr << "scada-conf: no log: " << sink.status().message() << '\n';
        return scada::confctl::BOOT_FAILED;
    }
    scada::Result<scada::Logger> log = scada::Logger::create(
        std::move(sink).value(),
        scada::LoggerOptions{
            .component = "scada-conf",
            .min_level = scada::LogLevel::INFO,
            .queue_capacity = scada::LOG_DEFAULT_QUEUE_CAPACITY});
    if (!log.ok()) {
        std::cerr << "scada-conf: no log: " << log.status().message() << '\n';
        return scada::confctl::BOOT_FAILED;
    }
    scada::record_kept_scheduler_policy(log.value(),
                                        "conf-thread-policy-inherited");
    const int code = run(log.value());
    static_cast<void>(log.value().flush(LOG_FLUSH_WAIT));
    return code;
}

}  // namespace

int main(int argc, char* argv[]) {
    // First, before any thread exists, so that none inherits the policy the
    // process was started with (#545, D-360); a refusal is recorded once a
    // mode's logger exists; the validation child has none and records nothing.
    (void)scada::use_normal_scheduler();
    // argv is the one C array the language hands us; wrap it with its length
    // at once so that nothing below indexes a raw pointer.
    const std::span<char*> raw_args(
        argv, argc > 0 ? static_cast<std::size_t>(argc) : 0);
    const std::string_view mode =
        raw_args.size() >= 2 ? std::string_view(raw_args[1]) : "";
    if (mode == "--validate-child") {
        return validation_child(raw_args.subspan(2));
    }
    if (raw_args.size() == 2 && mode == "--recover") {
        return oneshot(scada::confctl::run_recover_on_unit);
    }
    if (raw_args.size() == 2 && mode == "--observe") {
        return oneshot(scada::confctl::run_observe_on_unit);
    }
    std::cerr << USAGE;
    return 2;
}
