// The heap probe of scada-drv-test-counted (#400, D-261). The one-arena
// memory gate held the size of the brk mapping equal change to change; with
// the drop-in's MALLOC_TOP_PAD_ and MALLOC_TRIM_THRESHOLD_ the C library
// keeps up to 128 KiB free at the heap's top untrimmed, so that size can
// move within that band with nothing more in use. The probe gives the
// bytes in use, which do not.

#include "heap_probe.h"

#include "counting_allocator.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <span>
#include <stop_token>
#include <string_view>
#include <system_error>

#include <malloc.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <unistd.h>

namespace scada::driver::test {
namespace {

// mallinfo2 is in glibc from 2.33; the build looks for it
// (SCADA_HAVE_MALLINFO2, tests/CMakeLists.txt).
#ifdef SCADA_HAVE_MALLINFO2
constexpr bool HAS_MALLINFO2 = true;
#else
constexpr bool HAS_MALLINFO2 = false;
#endif

// Room for the longest line: the prefix and five figures of 20 digits.
constexpr std::size_t LINE_BYTES = 512;

// A line built without the heap, so that answering does not move it.
class Line {
public:
    void text(std::string_view part) noexcept {
        const std::span<char> room = std::span(buffer_).subspan(used_);
        const std::size_t taken = std::min(part.size(), room.size());
        std::ranges::copy(part.substr(0, taken), room.begin());
        used_ += taken;
    }
    void number(std::size_t value) noexcept {
        const std::span<char> room = std::span(buffer_).subspan(used_);
        const std::to_chars_result result =
            std::to_chars(room.data(), room.data() + room.size(), value);
        if (result.ec == std::errc{}) {
            used_ += static_cast<std::size_t>(result.ptr - room.data());
        }
    }
    // Written whole or not at all: stderr is a pipe the gate reads.
    void write() const noexcept {
        std::size_t done = 0;
        while (done < used_) {
            const ssize_t wrote =
                ::write(STDERR_FILENO, buffer_.data() + done, used_ - done);
            if (wrote < 0 && errno == EINTR) {
                continue;
            }
            if (wrote <= 0) {
                return;
            }
            done += static_cast<std::size_t>(wrote);
        }
    }

private:
    std::array<char, LINE_BYTES> buffer_{};
    std::size_t used_ = 0;
};

void answer() noexcept {
    Line line;
    line.text(HEAP_PROBE_PREFIX);
    if constexpr (HAS_MALLINFO2) {
        const struct mallinfo2 figures = ::mallinfo2();
        line.number(figures.uordblks);
        line.text(" B, held ");
        line.number(figures.arena - figures.keepcost);
        line.text(" B, arena ");
        line.number(figures.arena);
        line.text(" B, free top ");
        line.number(figures.keepcost);
        line.text(" B, free ");
        line.number(figures.fordblks);
        // DIAGNOSTIC (PR 484, #485; revert before merge).
        line.text(" B, mmapped ");
        line.number(figures.hblkhd);
        line.text(" B in ");
        line.number(figures.hblks);
        line.text(", free chunks ");
        line.number(figures.ordblks);
        const RecentAllocations recent = take_recent();
        line.text(", since the last probe: largest ");
        line.number(recent.largest);
        line.text(" B, ");
        line.number(recent.count);
        line.text(" news of ");
        line.number(recent.bytes);
        line.text(" B\n");
    } else {
        line.text("unavailable\n");
    }
    line.write();
}

sigset_t probe_signals() noexcept {
    sigset_t signals;
    ::sigemptyset(&signals);
    ::sigaddset(&signals, SIGUSR2);
    return signals;
}

}  // namespace

HeapProbe::HeapProbe() {
    // The probe's thread starts with every signal blocked, so that none the
    // driver handles itself (SIGTERM, read from its signalfd) is delivered
    // to it; then this thread, which starts every other one, keeps SIGUSR2
    // blocked only.
    sigset_t all;
    ::sigfillset(&all);
    sigset_t before;
    static_cast<void>(::pthread_sigmask(SIG_BLOCK, &all, &before));
    thread_ = std::jthread([](const std::stop_token& stop) {
        const sigset_t wanted = probe_signals();
        while (!stop.stop_requested()) {
            int signal_number = 0;
            if (::sigwait(&wanted, &signal_number) != 0 ||
                stop.stop_requested()) {
                continue;
            }
            answer();
        }
    });
    const sigset_t signals = probe_signals();
    static_cast<void>(::pthread_sigmask(SIG_SETMASK, &before, nullptr));
    static_cast<void>(::pthread_sigmask(SIG_BLOCK, &signals, nullptr));
}

HeapProbe::~HeapProbe() {
    thread_.request_stop();
    // Wakes the probe's sigwait; it sees the stop and ends.
    static_cast<void>(::pthread_kill(thread_.native_handle(), SIGUSR2));
}

}  // namespace scada::driver::test
