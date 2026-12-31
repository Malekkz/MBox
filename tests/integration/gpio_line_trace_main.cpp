// scada-trace-lines PROGRAM [ARGUMENT...]: runs PROGRAM and records what it
// does to GPIO lines, with each line's level at the moment PROGRAM gives it
// up (#107 slice 107-g3d-2, D-411). For scada-io and scada-io-safe on a chip
// of gpio-sim: a line falls back to its pull once released, so the level
// written last can be read only while the process that is about to close the
// line's request is stopped there. A test executable: never installed, and
// PROGRAM is the product's own, unchanged.
//
// SCADA_TRACE_LINES_DIR names the chip's directory in sysfs, whose
// sim_gpioN/value is the level of line N.
//
// SIGTERM is passed on to PROGRAM. Its standard error is PROGRAM's. After the
// end of PROGRAM it writes to standard output, in the order of the calls, for
// each line N:
//   request N output|input|as-is   a request holds the line (the direction)
//   config N                       its request is configured in place
//   set N 0|1                      a value is written to it
//   close N 0|1|?                  its request is about to be closed
//   exit N 0|1|?                   PROGRAM ends and still holds it
// and exits with PROGRAM's exit code, or with 125 if PROGRAM could not be
// traced or was ended by a signal.
//
// The ioctl numbers are of <linux/gpio.h>, made by the kernel's asm-generic
// encoding, which x86-64 and ARM64 share.

#include "scada/test/syscall_trace.h"

#include <linux/gpio.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): sigaction is POSIX's, declared here
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using scada::test::CallStop;

constexpr int EXIT_NOT_TRACED = 125;
constexpr std::chrono::seconds LIMIT{120};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): the program a signal handler passes SIGTERM to
std::atomic<int> program{0};

void pass_on(int signal_number) noexcept {
    const int pid = program.load(std::memory_order_relaxed);
    if (pid > 0) {
        static_cast<void>(::kill(pid, signal_number));
    }
}

// The structure at `address` of the stopped process `pid`.
template <typename Structure>
std::optional<Structure> read_from(int pid, std::uint64_t address) {
    Structure out{};
    const iovec here{.iov_base = &out, .iov_len = sizeof out};
    // NOLINTNEXTLINE(performance-no-int-to-ptr,cppcoreguidelines-pro-type-reinterpret-cast): an address of the traced process, never used in this one
    const iovec there{.iov_base = reinterpret_cast<void*>(address),
                      .iov_len = sizeof out};
    if (::process_vm_readv(pid, &here, 1, &there, 1, 0) !=
        static_cast<ssize_t>(sizeof out)) {
        return std::nullopt;
    }
    return out;
}

class Lines {
public:
    explicit Lines(std::string directory) : directory_(std::move(directory)) {}

    void visit(const CallStop& stop) {
        if (stop.kind == CallStop::Kind::ENDING) {
            for (const auto& [descriptor, offsets] : held_) {
                give_up("exit", offsets);
            }
            return;
        }
        const int descriptor = static_cast<int>(
            static_cast<std::uint32_t>(stop.arguments.front()));
        if (stop.number == SYS_ioctl) {
            ioctl(stop, descriptor);
        } else if (stop.number == SYS_close &&
                   stop.kind == CallStop::Kind::ENTRY) {
            if (const auto held = held_.find(descriptor); held != held_.end()) {
                give_up("close", held->second);
                held_.erase(held);
            }
        }
    }

    [[nodiscard]] const std::vector<std::string>& done() const { return done_; }

private:
    void ioctl(const CallStop& stop, int descriptor) {
        constexpr std::size_t REQUEST = 1;
        constexpr std::size_t STRUCTURE = 2;
        // The kernel takes the request as 32 bits.
        const auto request =
            static_cast<std::uint32_t>(stop.arguments.at(REQUEST));
        const std::uint64_t address = stop.arguments.at(STRUCTURE);
        const bool entry = stop.kind == CallStop::Kind::ENTRY;
        if (request == GPIO_V2_GET_LINE_IOCTL) {
            // The kernel fills `fd` in: at the return, if it granted it.
            if (!entry && stop.result == 0) {
                requested(stop.process, address);
            }
            return;
        }
        const auto held = held_.find(descriptor);
        if (!entry || held == held_.end()) {
            return;
        }
        if (request == GPIO_V2_LINE_SET_CONFIG_IOCTL) {
            for (const std::uint32_t offset : held->second) {
                done_.push_back("config " + std::to_string(offset));
            }
        } else if (request == GPIO_V2_LINE_SET_VALUES_IOCTL) {
            const auto values =
                read_from<gpio_v2_line_values>(stop.process, address);
            for (std::size_t line = 0;
                 values.has_value() && line < held->second.size(); ++line) {
                const std::uint64_t bit = std::uint64_t{1} << line;
                if ((values->mask & bit) != 0) {
                    std::string set = "set ";
                    set.append(std::to_string(held->second[line]))
                        .append((values->bits & bit) != 0 ? " 1" : " 0");
                    done_.push_back(std::move(set));
                }
            }
        }
    }

    void requested(int pid, std::uint64_t address) {
        const auto made = read_from<gpio_v2_line_request>(pid, address);
        if (!made.has_value()) {
            return;
        }
        const char* direction = "as-is";
        if ((made->config.flags & GPIO_V2_LINE_FLAG_OUTPUT) != 0) {
            direction = "output";
        } else if ((made->config.flags & GPIO_V2_LINE_FLAG_INPUT) != 0) {
            direction = "input";
        }
        const std::span<const std::uint32_t> offsets(made->offsets);
        std::vector<std::uint32_t>& held = held_[made->fd];
        held.assign(offsets.begin(),
                    std::next(offsets.begin(),
                              static_cast<std::ptrdiff_t>(made->num_lines)));
        for (const std::uint32_t offset : held) {
            std::string request = "request ";
            request.append(std::to_string(offset))
                .append(" ")
                .append(direction);
            done_.push_back(std::move(request));
        }
    }

    // The level of each line now, with the process stopped before the kernel
    // releases it.
    void give_up(const std::string& how,
                 const std::vector<std::uint32_t>& offsets) {
        for (const std::uint32_t offset : offsets) {
            std::ifstream value(directory_ + "/sim_gpio" +
                                std::to_string(offset) + "/value");
            std::string level;
            if (!std::getline(value, level) || level.empty()) {
                level = "?";
            }
            std::string given_up = how;
            given_up.append(" ")
                .append(std::to_string(offset))
                .append(" ")
                .append(level);
            done_.push_back(std::move(given_up));
        }
    }

    std::string directory_;
    // The lines of each request held, by its descriptor.
    std::map<int, std::vector<std::uint32_t>> held_;
    std::vector<std::string> done_;
};

}  // namespace

int main(int argc, char** argv) {
    const std::span<char*> words(argv, static_cast<std::size_t>(argc));
    // NOLINTNEXTLINE(concurrency-mt-unsafe): no thread runs
    const char* const directory = std::getenv("SCADA_TRACE_LINES_DIR");
    if (words.size() < 2 || directory == nullptr) {
        std::cerr << "usage: SCADA_TRACE_LINES_DIR=DIR scada-trace-lines "
                     "PROGRAM [ARGUMENT...]\n";
        return EXIT_NOT_TRACED;
    }
    struct sigaction action {};
    action.sa_handler = &pass_on;
    if (::sigemptyset(&action.sa_mask) != 0 ||
        ::sigaction(SIGTERM, &action, nullptr) != 0) {
        std::cerr << "scada-trace-lines: no SIGTERM handler\n";
        return EXIT_NOT_TRACED;
    }
    const std::span<char*> rest = words.subspan(1);
    const std::vector<std::string> command(rest.begin(), rest.end());
    Lines lines(directory);
    const scada::test::FollowedResult result = scada::test::trace_every_call(
        command, LIMIT,
        [](int pid) { program.store(pid, std::memory_order_relaxed); },
        [&lines](const CallStop& stop) { lines.visit(stop); });
    program.store(0, std::memory_order_relaxed);
    if (!result.traced || !result.exit_code.has_value()) {
        std::cerr << "scada-trace-lines: "
                  << (result.traced ? "ended by a signal\n" : "not traced\n");
        return EXIT_NOT_TRACED;
    }
    for (const std::string& each : lines.done()) {
        std::cout << each << '\n';
    }
    std::cout << std::flush;
    return *result.exit_code;
}
