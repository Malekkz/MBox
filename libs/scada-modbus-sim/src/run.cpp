// The simulator's life (decision D-243): options, signals, server, map.

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/modbus_sim/options.h"
#include "scada/modbus_sim/server.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): pthread_sigmask and sigset_t are declared here, not in <csignal>
#include <sys/signalfd.h>
#include <sys/types.h>
#include <unistd.h>

namespace scada::modbus_sim {

namespace {

constexpr int EXIT_STOPPED = 0;
constexpr int EXIT_FAILED = 1;
constexpr int EXIT_USAGE = 2;

// Writes `text` whole to `out_fd`; the test reads each line as it comes.
void write_all(int out_fd, std::string_view text) {
    while (!text.empty()) {
        const ssize_t wrote = ::write(out_fd, text.data(), text.size());
        if (wrote < 0 && errno == EINTR) {
            continue;
        }
        if (wrote <= 0) {
            return;  // the reader is gone; nothing to tell
        }
        text.remove_prefix(static_cast<std::size_t>(wrote));
    }
}

void say(std::string_view line) {
    std::string text(line);
    text.push_back('\n');
    write_all(STDOUT_FILENO, text);
}

void complain(std::string_view text) {
    write_all(STDERR_FILENO, "scada-modbus-sim: " + std::string(text) + "\n");
}

}  // namespace

int run(std::span<const std::string_view> arguments) {
    std::string why;
    const std::optional<Options> options = parse_options(arguments, why);
    if (!options) {
        complain(why);
        write_all(STDERR_FILENO, usage());
        return EXIT_USAGE;
    }
    if (options->help) {
        write_all(STDOUT_FILENO, usage());
        return EXIT_STOPPED;
    }
    // The stop signals are taken synchronously, as a descriptor the loop
    // polls; SIGPIPE is not needed (every send is MSG_NOSIGNAL).
    sigset_t stops{};
    sigemptyset(&stops);
    sigaddset(&stops, SIGTERM);
    sigaddset(&stops, SIGINT);
    sigaddset(&stops, SIGHUP);
    if (pthread_sigmask(SIG_BLOCK, &stops, nullptr) != 0) {
        complain("cannot block the stop signals");
        return EXIT_FAILED;
    }
    const Fd stop(::signalfd(-1, &stops, SFD_CLOEXEC));
    if (!stop.valid()) {
        complain("signalfd failed");
        return EXIT_FAILED;
    }
    Result<std::unique_ptr<Server>> server =
        Server::create(options->server, &say);
    if (!server.ok()) {
        complain(std::string(server.status().message()));
        return EXIT_FAILED;
    }
    if (!options->map_file.empty()) {
        if (!apply_map(*server.value(), options->map_file, why).ok()) {
            complain(why);
            return EXIT_USAGE;
        }
    }
    say("ready");
    if (!server.value()->run(stop.get()).ok()) {
        complain("the server loop failed");
        return EXIT_FAILED;
    }
    return EXIT_STOPPED;
}

}  // namespace scada::modbus_sim
