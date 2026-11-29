// scada-tagd-test-clock-wait: scada-tagd whose clock reads not synchronised
// at start, for the integration tests of the wait for the clock (tag
// database contract 1.2, section 3.4; decision D-171). Everything else is the
// real service: the same arguments, the same log and the same stop. Test
// code; not installed.
//
// The first argument is the mode, the rest are those of scada-tagd:
//   syncs   the clock reads synchronised from the fourth look on; the pauses
//           between the looks return at once, and the monotonic clock the
//           wait is bounded on moves by each pause's timeout
//   never   the clock never reads synchronised; the pauses return at once
//           and move that clock as in `syncs`, so the whole wait takes no
//           real time
//   signal  the clock never reads synchronised; the first pause prints
//           "clock wait began" to the standard error stream, and every pause
//           waits for SIGTERM or SIGINT as the real one does

#include "retain_file.h"

#include "scada/common/clock.h"
#include "scada/tag/generation_host.h"
#include "scada/tagd/tagd.h"

#include <signal.h>  // NOLINT(modernize-deprecated-headers): sigtimedwait is declared here, not in <csignal>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using scada::tag::RetainClockSample;
using scada::tag::RetainFileOps;
using scada::tag::RetainWriteFile;

constexpr std::int64_t NANOSECONDS_PER_SECOND = 1'000'000'000;
// Looks at the clock before it reads synchronised, in the mode `syncs`.
constexpr int UNSYNCED_LOOKS = 3;

enum class Mode : std::uint8_t { SYNCS, NEVER, SIGNAL };

// The monotonic clock of the modes `syncs` and `never`: it moves only by
// the pauses' timeouts.
std::atomic<std::int64_t>& test_mono() {
    static std::atomic<std::int64_t> mono{1};
    return mono;
}

// The system's calls, with a clock that reads not synchronised as the mode
// says.
class ClockOps final : public RetainFileOps {
public:
    explicit ClockOps(Mode mode) noexcept : mode_(mode) {}

    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        return system().create(dir_fd, name, out);
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return system().rename(dir_fd, from, target);
    }
    int sync_directory(int dir_fd) noexcept override {
        return system().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return system().unlink(dir_fd, name);
    }
    RetainClockSample clock_now() noexcept override {
        RetainClockSample sample = scada::tag::retain_clock_now();
        const int looks = looks_.fetch_add(1);
        sample.clock_synced = mode_ == Mode::SYNCS && looks >= UNSYNCED_LOOKS;
        return sample;
    }
    std::int64_t now_mono_ns() noexcept override {
        return mode_ == Mode::SIGNAL ? scada::monotonic_ns()
                                     : test_mono().load();
    }

private:
    static RetainFileOps& system() noexcept {
        return scada::tag::system_retain_file_ops();
    }
    Mode mode_;
    std::atomic<int> looks_{0};
};

bool return_at_once(std::int64_t timeout_ns) {
    test_mono().fetch_add(timeout_ns);
    return false;
}

// As scada-tagd's own pause: SIGTERM and SIGINT, blocked by `run`, end it.
bool wait_for_stop(std::int64_t timeout_ns) {
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) {
        std::cerr << "clock wait began\n";  // std::cerr is unbuffered
    }
    sigset_t signals{};
    static_cast<void>(::sigemptyset(&signals));
    static_cast<void>(::sigaddset(&signals, SIGTERM));
    static_cast<void>(::sigaddset(&signals, SIGINT));
    timespec limit{};
    limit.tv_sec =
        static_cast<std::time_t>(timeout_ns / NANOSECONDS_PER_SECOND);
    limit.tv_nsec = static_cast<long>(timeout_ns % NANOSECONDS_PER_SECOND);
    return ::sigtimedwait(&signals, nullptr, &limit) >= 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    const std::span<char*> raw_args(
        argv, argc > 0 ? static_cast<std::size_t>(argc) : 0);
    if (raw_args.size() < 2) {
        std::cerr << "usage: scada-tagd-test-clock-wait syncs|never|signal "
                     "<scada-tagd arguments>\n";
        return 2;
    }
    const std::string_view mode_name = raw_args[1];
    Mode mode = Mode::NEVER;
    if (mode_name == "syncs") {
        mode = Mode::SYNCS;
    } else if (mode_name == "signal") {
        mode = Mode::SIGNAL;
    } else if (mode_name != "never") {
        std::cerr << "unknown mode\n";
        return 2;
    }
    const std::span<char*> options = raw_args.subspan(2);
    const std::vector<std::string_view> args(options.begin(), options.end());
    ClockOps ops(mode);
    scada::tagd::RunHooks hooks;
    hooks.retain_file_ops = &ops;
    hooks.clock_wait_pause =
        mode == Mode::SIGNAL ? &wait_for_stop : &return_at_once;
    // As in the real main (coding standard, section 7).
    hooks.exit_now = [](int status) { std::_Exit(status); };
    return scada::tagd::run(args, std::cout, std::cerr, hooks);
}
